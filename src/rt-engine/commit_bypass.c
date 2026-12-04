/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "commit_bypass.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
close_fd_if_valid (int fd)
{
  if (fd >= 0)
    close (fd);
}

void
commit_bypass_init (CommitBypassTable *table)
{
  memset (table, 0, sizeof (*table));
  for (int i = 0; i < BYPASS_MAX_SURFACES; i++)
    {
      atomic_init (&table->slots[i].surface_id, 0);
      atomic_init (&table->slots[i].active, false);
      atomic_init (&table->slots[i].acquire_eventfd, -1);
      atomic_init (&table->slots[i].pending_fb_id, 0);
      atomic_init (&table->slots[i].pending_sync_fd, -1);
      atomic_init (&table->slots[i].pending_buf, NULL);
      atomic_init (&table->slots[i].delivered_frames, 0);
    }
  atomic_init (&table->total_delivered, 0);
}

void
commit_bypass_clear (CommitBypassTable *table)
{
  for (int i = 0; i < BYPASS_MAX_SURFACES; i++)
    {
      BypassSurfaceSlot *slot = &table->slots[i];
      atomic_store (&slot->active, false);
      atomic_store (&slot->surface_id, 0);
      close_fd_if_valid (atomic_exchange (&slot->acquire_eventfd, -1));
      close_fd_if_valid (atomic_exchange (&slot->pending_sync_fd, -1));
      TileBufferRef *buf = atomic_exchange (&slot->pending_buf, NULL);
      if (buf && atomic_fetch_sub (&buf->ref_count, 1) == 1)
        {
          if (buf->main_thread_destroy_cb)
            buf->main_thread_destroy_cb (buf->owner_userdata);
          free (buf);
        }
    }
}

static BypassSurfaceSlot *
find_or_alloc_slot (CommitBypassTable *table, uint64_t surface_id)
{
  BypassSurfaceSlot *empty = NULL;

  for (int i = 0; i < BYPASS_MAX_SURFACES; i++)
    {
      uint64_t sid = atomic_load (&table->slots[i].surface_id);
      if (sid == surface_id)
        return &table->slots[i];
      if (!empty && sid == 0)
        empty = &table->slots[i];
    }
  if (empty)
    {
      empty->consecutive_fast_commits = 0;
      empty->width = 0;
      empty->height = 0;
      atomic_store (&empty->surface_id, surface_id);
    }
  return empty;
}

bool
commit_bypass_arm (CommitBypassTable *table,
                   uint64_t           surface_id,
                   uint32_t           width,
                   uint32_t           height,
                   int32_t            dst_x,
                   int32_t            dst_y,
                   uint32_t           dst_w,
                   uint32_t           dst_h,
                   int                acquire_eventfd,
                   uint32_t           fb_id,
                   int                sync_fd,
                   TileBufferRef     *buf_ref)
{
  if (!table || surface_id == 0 || acquire_eventfd < 0)
    {
      close_fd_if_valid (acquire_eventfd);
      close_fd_if_valid (sync_fd);
      return false;
    }

  BypassSurfaceSlot *slot = find_or_alloc_slot (table, surface_id);
  if (!slot)
    {
      close_fd_if_valid (acquire_eventfd);
      close_fd_if_valid (sync_fd);
      return false;
    }

  /* Auto-unsubscribe if geometry changed; otherwise promote after consecutive frames. */
  if (slot->width != width || slot->height != height)
    {
      slot->width = width;
      slot->height = height;
      slot->consecutive_fast_commits = 1;
      atomic_store (&slot->active, false);
    }
  else
    {
      slot->consecutive_fast_commits++;
    }

  slot->dst_x = dst_x;
  slot->dst_y = dst_y;
  slot->dst_w = dst_w ? dst_w : width;
  slot->dst_h = dst_h ? dst_h : height;

  if (slot->consecutive_fast_commits < BYPASS_PROMOTE_FRAMES)
    {
      close_fd_if_valid (acquire_eventfd);
      close_fd_if_valid (sync_fd);
      return false;
    }

  atomic_store (&slot->pending_fb_id, fb_id);
  close_fd_if_valid (atomic_exchange (&slot->pending_sync_fd, sync_fd));
  if (buf_ref)
    {
      TileBufferRef *old = atomic_exchange (&slot->pending_buf, buf_ref);
      if (old && atomic_fetch_sub (&old->ref_count, 1) == 1)
        {
          if (old->main_thread_destroy_cb)
            old->main_thread_destroy_cb (old->owner_userdata);
          free (old);
        }
    }
  close_fd_if_valid (atomic_exchange (&slot->acquire_eventfd, acquire_eventfd));
  atomic_store_explicit (&slot->active, true, memory_order_release);
  return true;
}

void
commit_bypass_disarm (CommitBypassTable *table, uint64_t surface_id)
{
  if (!table || surface_id == 0)
    return;

  for (int i = 0; i < BYPASS_MAX_SURFACES; i++)
    {
      BypassSurfaceSlot *slot = &table->slots[i];
      if (atomic_load (&slot->surface_id) != surface_id)
        continue;

      atomic_store (&slot->active, false);
      close_fd_if_valid (atomic_exchange (&slot->acquire_eventfd, -1));
      close_fd_if_valid (atomic_exchange (&slot->pending_sync_fd, -1));
      atomic_store (&slot->pending_fb_id, 0);
      slot->consecutive_fast_commits = 0;
      atomic_store (&slot->surface_id, 0);
      break;
    }
}

int
commit_bypass_fill_pollfds (CommitBypassTable *table,
                            struct pollfd     *out_fds,
                            int               *out_slot_indices,
                            int                max_fds)
{
  int count = 0;

  if (!table || !out_fds || !out_slot_indices || max_fds <= 0)
    return 0;

  for (int i = 0; i < BYPASS_MAX_SURFACES && count < max_fds; i++)
    {
      BypassSurfaceSlot *slot = &table->slots[i];
      if (!atomic_load_explicit (&slot->active, memory_order_acquire))
        continue;
      int fd = atomic_load (&slot->acquire_eventfd);
      if (fd < 0)
        continue;
      out_fds[count].fd = fd;
      out_fds[count].events = POLLIN;
      out_fds[count].revents = 0;
      out_slot_indices[count] = i;
      count++;
    }
  return count;
}

bool
commit_bypass_consume_ready (CommitBypassTable      *table,
                             int                     slot_index,
                             ImmutableSceneSnapshot *snapshot,
                             TileRecycleRing        *recycle_ring,
                             uint32_t               *out_fb_id,
                             int                    *out_sync_fd,
                             uint32_t               *out_src_w,
                             uint32_t               *out_src_h,
                             int32_t                *out_dst_x,
                             int32_t                *out_dst_y,
                             uint32_t               *out_dst_w,
                             uint32_t               *out_dst_h)
{
  if (!table || slot_index < 0 || slot_index >= BYPASS_MAX_SURFACES)
    return false;

  BypassSurfaceSlot *slot = &table->slots[slot_index];
  int fd = atomic_exchange (&slot->acquire_eventfd, -1);
  if (fd < 0)
    return false;

  uint64_t val = 0;
  ssize_t n;
  do
    n = read (fd, &val, sizeof (val));
  while (n < 0 && errno == EINTR);
  close (fd);

  uint64_t sid = atomic_load (&slot->surface_id);
  TileBufferRef *new_buf = atomic_exchange (&slot->pending_buf, NULL);
  if (new_buf && snapshot)
    {
      bool replaced = false;
      for (uint32_t i = 0; i < snapshot->layer_count; i++)
        {
          if (snapshot->layers[i].surface_id != sid)
            continue;
          TileBufferRef *old_buf = snapshot->layers[i].buf_ref;
          snapshot->layers[i].buf_ref = new_buf;
          snapshot->layers[i].gpu.bindless_slot = new_buf->bindless_slot;
          snapshot->layers[i].gpu.flags |= TILE_LAYER_FLAG_BYPASS_ACTIVE;
          if (old_buf && recycle_ring)
            {
              uint32_t head = atomic_load (&recycle_ring->head);
              uint32_t tail = atomic_load_explicit (&recycle_ring->tail, memory_order_acquire);
              if ((head - tail) < TILE_RECYCLE_RING_CAP)
                {
                  recycle_ring->slots[head % TILE_RECYCLE_RING_CAP] = old_buf;
                  atomic_store_explicit (&recycle_ring->head, head + 1, memory_order_release);
                }
            }
          replaced = true;
          break;
        }
      if (!replaced && recycle_ring)
        {
          uint32_t head = atomic_load (&recycle_ring->head);
          uint32_t tail = atomic_load_explicit (&recycle_ring->tail, memory_order_acquire);
          if ((head - tail) < TILE_RECYCLE_RING_CAP)
            {
              recycle_ring->slots[head % TILE_RECYCLE_RING_CAP] = new_buf;
              atomic_store_explicit (&recycle_ring->head, head + 1, memory_order_release);
            }
        }
    }

  if (out_fb_id)
    *out_fb_id = atomic_exchange (&slot->pending_fb_id, 0);
  if (out_sync_fd)
    *out_sync_fd = atomic_exchange (&slot->pending_sync_fd, -1);
  if (out_src_w)
    *out_src_w = slot->width;
  if (out_src_h)
    *out_src_h = slot->height;
  if (out_dst_x)
    *out_dst_x = slot->dst_x;
  if (out_dst_y)
    *out_dst_y = slot->dst_y;
  if (out_dst_w)
    *out_dst_w = slot->dst_w;
  if (out_dst_h)
    *out_dst_h = slot->dst_h;

  atomic_fetch_add (&slot->delivered_frames, 1);
  atomic_fetch_add (&table->total_delivered, 1);
  return true;
}
