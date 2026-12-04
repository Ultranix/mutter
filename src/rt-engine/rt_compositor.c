/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "rt_compositor.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* Fixed-point 16.16 scale for lock-free atomic float delta accumulation. */
#define LATCH_FP16_SCALE 65536.0f

/* Only the producer touches layer references. A snapshot moves intact from
 * producer to mailbox to consumer and back. Three slots cover a writer, a
 * pending publication, and an active reader without unbounded retirement. */
struct RtCompositor
{
  TileVkContext context;
  TileExecState executor;
  CommitBypassTable bypass;
  RtAnimTable anims;
  RtKmsPlanePool overlay_pool;
  atomic_bool has_overlay_target;

  /* Optional RT-owned Vulkan dynamic-rendering target & command resources. */
  pthread_mutex_t vk_target_lock;
  RtVkPresentTarget vk_target;
  bool has_vk_target;
  VkCommandBuffer rt_cmd;
  VkFence rt_fence;

  pthread_t thread;
  sem_t started;
  int wake[2];
  ImmutableSceneSnapshot slots[3];
  ImmutableSceneSnapshot active_copy; /* RT-thread-only retained geometry copy */
  bool have_active_copy;
  _Atomic (ImmutableSceneSnapshot *) pending;
  TileRecycleRing recycled;
  atomic_bool stop;
  atomic_int result;
  atomic_uint_fast64_t heartbeats;
  atomic_uint_fast64_t last_sequence;
  atomic_uint_fast64_t consumed;
  atomic_uint_fast64_t binned_tiles;
  atomic_uint_fast64_t layers_processed;
  atomic_uint_fast64_t mode_switches;
  atomic_uint_fast64_t ewma_comp_us;
  atomic_uint_fast64_t late_latch_frames;
  atomic_uint_fast64_t direct_flips;
  atomic_uint_fast64_t rt_anim_frames;
  atomic_uint_fast64_t rt_vk_submits;
  atomic_int exec_mode;

  /* Lock-free Late Latching input delta for active dragged surface. */
  atomic_uint_fast64_t latch_surface_id;
  _Atomic int64_t latch_dx_fp16;
  _Atomic int64_t latch_dy_fp16;
  atomic_bool latch_dirty;

  /* Lock-free GPU timing mailbox for hysteresis (ROP <-> Async Compute). */
  atomic_uint_fast64_t timing_gfx_wait_us;
  atomic_uint_fast64_t timing_budget_us;
  atomic_bool timing_missed_vblank;
  atomic_bool timing_dirty;

  uint64_t tid;
  atomic_bool measure_heartbeat;
};

static uint64_t
monotonic_ns (void)
{
  struct timespec ts;
  clock_gettime (CLOCK_MONOTONIC, &ts);
  return (uint64_t) ts.tv_sec * 1000000000ull + (uint64_t) ts.tv_nsec;
}

static uint64_t
monotonic_us (void)
{
  return monotonic_ns () / 1000ull;
}

static void
release_buffer (TileBufferRef *buffer)
{
  if (buffer && atomic_fetch_sub (&buffer->ref_count, 1) == 1)
    {
      if (buffer->main_thread_destroy_cb)
        buffer->main_thread_destroy_cb (buffer->owner_userdata);
      free (buffer);
    }
}

static void
release_layers (ImmutableSceneSnapshot *snapshot)
{
  for (uint32_t i = 0; i < snapshot->layer_count; i++)
    release_buffer (snapshot->layers[i].buf_ref);
  snapshot->layer_count = 0;
  snapshot->damage_rect_count = 0;
}

static void
drain_recycled (TileRecycleRing *ring)
{
  uint32_t tail = atomic_load (&ring->tail);
  uint32_t head = atomic_load_explicit (&ring->head, memory_order_acquire);

  while (tail != head)
    {
      release_buffer (ring->slots[tail % TILE_RECYCLE_RING_CAP]);
      tail++;
    }
  atomic_store_explicit (&ring->tail, tail, memory_order_release);
}

static void
retire_snapshot (TileRecycleRing *ring, ImmutableSceneSnapshot *snapshot)
{
  uint32_t head = atomic_load (&ring->head);
  uint32_t tail = atomic_load_explicit (&ring->tail, memory_order_acquire);

  /* If the main thread is stalled, return a full slot with its refs intact
   * instead of blocking or dropping a destructor when the ring is full. */
  if (snapshot->layer_count <= TILE_RECYCLE_RING_CAP - (head - tail))
    {
      for (uint32_t i = 0; i < snapshot->layer_count; i++)
        ring->slots[head++ % TILE_RECYCLE_RING_CAP] = snapshot->layers[i].buf_ref;
      atomic_store_explicit (&ring->head, head, memory_order_release);
      snapshot->layer_count = 0;
    }
  atomic_store (&snapshot->ref_count, 0);
}

static void
wake_worker (RtCompositor *rt)
{
  char byte = 1;
  ssize_t written;

  do
    written = write (rt->wake[1], &byte, 1);
  while (written < 0 && errno == EINTR);
  /* EAGAIN means an unread notification already exists. */
}

static void
rt_submit_vk_frame_if_bound (RtCompositor *rt)
{
  RtVkPresentTarget tgt;
  bool bound = false;

  pthread_mutex_lock (&rt->vk_target_lock);
  if (rt->has_vk_target && rt->vk_target.image != VK_NULL_HANDLE &&
      rt->vk_target.image_view != VK_NULL_HANDLE &&
      rt->vk_target.width > 0 && rt->vk_target.height > 0)
    {
      tgt = rt->vk_target;
      bound = true;
    }
  pthread_mutex_unlock (&rt->vk_target_lock);

  if (!bound || rt->rt_cmd == VK_NULL_HANDLE || rt->rt_fence == VK_NULL_HANDLE ||
      !rt->context.vk.begin_rendering || !rt->context.vk.end_rendering ||
      !rt->context.vk.submit2 || !rt->context.vk.barrier2)
    return;

  VkDevice dev = rt->context.vk.device;
  vkResetFences (dev, 1, &rt->rt_fence);
  vkResetCommandBuffer (rt->rt_cmd, 0);

  VkCommandBufferBeginInfo bi = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  if (vkBeginCommandBuffer (rt->rt_cmd, &bi) != VK_SUCCESS)
    return;

  VkImageMemoryBarrier2 to_att = {
    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
    .srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
    .srcAccessMask = 0,
    .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
    .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .image = tgt.image,
    .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
  };
  VkDependencyInfo dep_in = {
    .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
    .imageMemoryBarrierCount = 1,
    .pImageMemoryBarriers = &to_att,
  };
  rt->context.vk.barrier2 (rt->rt_cmd, &dep_in);

  VkRenderingAttachmentInfo color = {
    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
    .imageView = tgt.image_view,
    .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
  };
  VkRenderingInfo ri = {
    .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
    .renderArea = { { 0, 0 }, { tgt.width, tgt.height } },
    .layerCount = 1,
    .colorAttachmentCount = 1,
    .pColorAttachments = &color,
  };
  rt->context.vk.begin_rendering (rt->rt_cmd, &ri);
  rt->context.vk.end_rendering (rt->rt_cmd);

  VkImageMemoryBarrier2 to_gen = {
    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
    .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
    .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
    .dstStageMask = VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT,
    .dstAccessMask = 0,
    .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
    .image = tgt.image,
    .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
  };
  VkDependencyInfo dep_out = {
    .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
    .imageMemoryBarrierCount = 1,
    .pImageMemoryBarriers = &to_gen,
  };
  rt->context.vk.barrier2 (rt->rt_cmd, &dep_out);

  if (vkEndCommandBuffer (rt->rt_cmd) != VK_SUCCESS)
    return;

  VkCommandBufferSubmitInfo cbsi = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
    .commandBuffer = rt->rt_cmd,
  };
  VkSubmitInfo2 si = {
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
    .commandBufferInfoCount = 1,
    .pCommandBufferInfos = &cbsi,
  };
  if (rt->context.vk.submit2 (rt->context.vk.graphics_queue, 1, &si, rt->rt_fence) == VK_SUCCESS)
    {
      vkWaitForFences (dev, 1, &rt->rt_fence, VK_TRUE, 100000000ull);
      atomic_fetch_add (&rt->rt_vk_submits, 1);
      if (tgt.drm_fb_id != 0 &&
          atomic_load_explicit (&rt->has_overlay_target, memory_order_acquire))
        {
          if (rt_present_pool_direct_flip (&rt->overlay_pool, 0, tgt.drm_fb_id, -1,
                                           tgt.width, tgt.height,
                                           0, 0, tgt.width, tgt.height))
            atomic_fetch_add (&rt->direct_flips, 1);
        }
    }
}

static void
process_snapshot_binning (RtCompositor *rt, ImmutableSceneSnapshot *snap, bool is_late_latch)
{
  uint64_t t0 = monotonic_us ();
  uint64_t sid = atomic_load (&rt->latch_surface_id);
  if (sid != 0)
    {
      float dx = (float) atomic_load (&rt->latch_dx_fp16) / LATCH_FP16_SCALE;
      float dy = (float) atomic_load (&rt->latch_dy_fp16) / LATCH_FP16_SCALE;
      if (dx != 0.0f || dy != 0.0f)
        tile_exec_apply_late_latch (snap, sid, dx, dy);
    }
  if (snap->layer_count > 0 && snap->damage_rect_count > 0)
    {
      TileDrawList list;
      if (tile_exec_bin_snapshot (&rt->executor, snap, &list))
        {
          atomic_store (&rt->binned_tiles, rt->executor.total_binned_tiles);
          atomic_store (&rt->layers_processed, rt->executor.total_layers_processed);
          tile_draw_list_clear (&list);
        }
    }
  uint64_t dt_us = monotonic_us () - t0;
  if (!atomic_load (&rt->timing_dirty))
    {
      tile_exec_update_timing (&rt->executor, dt_us, 0, false);
      atomic_store (&rt->ewma_comp_us, (uint64_t) rt->executor.ewma_comp_us);
    }
  if (is_late_latch)
    atomic_fetch_add (&rt->late_latch_frames, 1);
}

static void *
run (void *data)
{
  RtCompositor *rt = data;
  struct pollfd fds[1 + BYPASS_MAX_SURFACES];
  int slot_map[BYPASS_MAX_SURFACES];
  struct sched_param param = { .sched_priority = sched_get_priority_min (SCHED_FIFO) };
  VkResult result = tile_vk_context_submit_probe (&rt->context);

  rt->tid = gettid ();
  pthread_setname_np (pthread_self (), "mutter-tile-rt");
  if (pthread_setschedparam (pthread_self (), SCHED_FIFO, &param) != 0)
    {
      struct sched_param normal = { 0 };
      sched_setscheduler (0, SCHED_OTHER | SCHED_RESET_ON_FORK, &normal);
    }
  if (result == VK_SUCCESS)
    result = vkWaitForFences (rt->context.vk.device, 1, &rt->context.startup_fence,
                              VK_TRUE, UINT64_MAX);
  if (result == VK_SUCCESS)
    {
      VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = rt->context.commands,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
      };
      VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
      if (vkAllocateCommandBuffers (rt->context.vk.device, &cbai, &rt->rt_cmd) != VK_SUCCESS ||
          vkCreateFence (rt->context.vk.device, &fci, NULL, &rt->rt_fence) != VK_SUCCESS)
        {
          rt->rt_cmd = VK_NULL_HANDLE;
          rt->rt_fence = VK_NULL_HANDLE;
        }
    }
  atomic_store (&rt->result, result);
  sem_post (&rt->started); /* Return queue ownership and the completed probe result. */
  if (result != VK_SUCCESS)
    return NULL;
  while (!atomic_load (&rt->stop))
    {
      fds[0].fd = rt->wake[0];
      fds[0].events = POLLIN;
      fds[0].revents = 0;
      int n_bypass = commit_bypass_fill_pollfds (&rt->bypass, &fds[1], slot_map,
                                                 BYPASS_MAX_SURFACES);
      int nfds = 1 + n_bypass;
      int timeout_ms = -1;
      if (rt->measure_heartbeat)
        timeout_ms = 5;
      else if (rt_anim_has_active (&rt->anims))
        timeout_ms = 8; /* ~120Hz autonomous RT animation pacing */

      int ready = poll (fds, (nfds_t) nfds, timeout_ms);
      ImmutableSceneSnapshot *snapshot;

      if (ready < 0)
        {
          if (errno == EINTR)
            continue;
          atomic_store (&rt->result, VK_ERROR_INITIALIZATION_FAILED);
          break;
        }
      if (fds[0].revents & POLLIN)
        {
          char bytes[64];
          ssize_t n = read (fds[0].fd, bytes, sizeof bytes);
          if (n < 0 && errno != EINTR && errno != EAGAIN)
            {
              atomic_store (&rt->result, VK_ERROR_INITIALIZATION_FAILED);
              break;
            }
        }
      if (atomic_exchange (&rt->timing_dirty, false))
        {
          uint64_t wait_us = atomic_load (&rt->timing_gfx_wait_us);
          uint64_t budget_us = atomic_load (&rt->timing_budget_us);
          bool missed = atomic_load (&rt->timing_missed_vblank);
          tile_exec_update_timing (&rt->executor, wait_us, budget_us, missed);
          atomic_store (&rt->exec_mode, (int) rt->executor.mode);
          atomic_store (&rt->mode_switches, rt->executor.mode_switches);
          atomic_store (&rt->ewma_comp_us, (uint64_t) rt->executor.ewma_comp_us);
        }

      /* 1. Consume any newly published main-thread snapshot. */
      snapshot = atomic_exchange (&rt->pending, NULL);
      if (snapshot)
        {
          /* Retain geometry-only copy (buf_ref NULLed) so RT thread can keep
           * driving Late Latching, animations & bypass frames during main stalls. */
          rt->active_copy = *snapshot;
          for (uint32_t i = 0; i < rt->active_copy.layer_count; i++)
            rt->active_copy.layers[i].buf_ref = NULL;
          rt->have_active_copy = true;

          process_snapshot_binning (rt, snapshot, false);
          atomic_store (&rt->last_sequence, snapshot->sequence_id);
          atomic_fetch_add (&rt->consumed, 1);
          retire_snapshot (&rt->recycled, snapshot);
        }

      /* 2. Consume any explicit-sync bypass surfaces that just became ready
       * on the GPU (completely bypassing GMainContext / GJS GC). */
      for (int i = 0; i < n_bypass; i++)
        {
          if (!(fds[1 + i].revents & POLLIN))
            continue;
          uint32_t fb_id = 0, src_w = 0, src_h = 0, dst_w = 0, dst_h = 0;
          int32_t dst_x = 0, dst_y = 0;
          int sync_fd = -1;
          ImmutableSceneSnapshot *target_snap = rt->have_active_copy ? &rt->active_copy : NULL;
          if (commit_bypass_consume_ready (&rt->bypass, slot_map[i], target_snap,
                                           &rt->recycled, &fb_id, &sync_fd,
                                           &src_w, &src_h, &dst_x, &dst_y, &dst_w, &dst_h))
            {
              if (fb_id != 0 && atomic_load_explicit (&rt->has_overlay_target, memory_order_acquire))
                {
                  if (rt_present_pool_direct_flip (&rt->overlay_pool, (uint32_t) slot_map[i],
                                                   fb_id, sync_fd,
                                                   src_w, src_h, dst_x, dst_y, dst_w, dst_h))
                    atomic_fetch_add (&rt->direct_flips, 1);
                  sync_fd = -1;
                }
              else if (sync_fd >= 0)
                {
                  close (sync_fd);
                }
              if (target_snap)
                {
                  process_snapshot_binning (rt, target_snap, false);
                  rt_submit_vk_frame_if_bound (rt);
                }
            }
        }

      /* 3. Drive autonomous RT-thread window animations (120Hz paced) while
       * main thread may be stalled or idle. */
      if (rt->have_active_copy && rt_anim_has_active (&rt->anims))
        {
          ImmutableSceneSnapshot animated = rt->active_copy;
          if (rt_anim_apply (&rt->anims, &animated, monotonic_ns ()) > 0)
            {
              process_snapshot_binning (rt, &animated, false);
              rt_submit_vk_frame_if_bound (rt);
              atomic_fetch_add (&rt->rt_anim_frames, 1);
            }
        }

      /* 4. Handle independent input-thread Late Latching deltas during drags
       * even when no new main-thread snapshot arrived (e.g. GJS GC stall). */
      if (atomic_exchange (&rt->latch_dirty, false) && rt->have_active_copy)
        {
          ImmutableSceneSnapshot latched = rt->active_copy;
          process_snapshot_binning (rt, &latched, true);
          rt_submit_vk_frame_if_bound (rt);
        }

      atomic_fetch_add (&rt->heartbeats, 1);
    }
  return NULL;
}

VkResult
rt_compositor_new (const TileVkDevice *vk, bool has_dedicated_async_compute,
                   bool measure_heartbeat, RtCompositor **out)
{
  RtCompositor *rt = calloc (1, sizeof *rt);
  VkResult result;

  *out = NULL;
  if (!rt)
    return VK_ERROR_OUT_OF_HOST_MEMORY;
  rt->measure_heartbeat = measure_heartbeat;
  tile_exec_init (&rt->executor, has_dedicated_async_compute);
  commit_bypass_init (&rt->bypass);
  rt_anim_init (&rt->anims);
  pthread_mutex_init (&rt->vk_target_lock, NULL);
  atomic_init (&rt->has_overlay_target, false);
  for (size_t i = 0; i < 3; i++)
    atomic_init (&rt->slots[i].ref_count, 0);
  result = tile_vk_context_init (&rt->context, vk);
  if (result != VK_SUCCESS)
    goto fail_context;
  result = VK_ERROR_INITIALIZATION_FAILED;
  if (pipe2 (rt->wake, O_NONBLOCK | O_CLOEXEC) < 0)
    goto fail_context;
  if (sem_init (&rt->started, 0, 0) != 0)
    goto fail_pipe;
  if (pthread_create (&rt->thread, NULL, run, rt) != 0)
    goto fail_semaphore;
  while (sem_wait (&rt->started) < 0 && errno == EINTR)
    ;
  result = atomic_load (&rt->result);
  if (result != VK_SUCCESS)
    {
      pthread_join (rt->thread, NULL);
      goto fail_semaphore;
    }
  *out = rt;
  return VK_SUCCESS;

fail_semaphore:
  sem_destroy (&rt->started);
fail_pipe:
  close (rt->wake[0]);
  close (rt->wake[1]);
fail_context:
  pthread_mutex_destroy (&rt->vk_target_lock);
  rt_anim_destroy (&rt->anims);
  commit_bypass_clear (&rt->bypass);
  tile_vk_context_clear (&rt->context);
  free (rt);
  return result;
}

ImmutableSceneSnapshot *
rt_compositor_begin (RtCompositor *rt)
{
  drain_recycled (&rt->recycled);
  for (size_t i = 0; i < 3; i++)
    {
      ImmutableSceneSnapshot *snapshot = &rt->slots[i];
      uint32_t available = 0;

      if (atomic_compare_exchange_strong (&snapshot->ref_count, &available, 1))
        {
          release_layers (snapshot);
          return snapshot;
        }
    }
  return NULL;
}

void
rt_compositor_publish (RtCompositor *rt, ImmutableSceneSnapshot *snapshot)
{
  ImmutableSceneSnapshot *unused = atomic_exchange (&rt->pending, snapshot);

  if (unused)
    atomic_store (&unused->ref_count, 0);
  wake_worker (rt);
}

void
rt_compositor_set_late_latch (RtCompositor *rt, uint64_t surface_id,
                              float dx, float dy)
{
  atomic_store (&rt->latch_dx_fp16, (int64_t) llroundf (dx * LATCH_FP16_SCALE));
  atomic_store (&rt->latch_dy_fp16, (int64_t) llroundf (dy * LATCH_FP16_SCALE));
  atomic_store (&rt->latch_surface_id, surface_id);
  if (surface_id != 0)
    {
      atomic_store (&rt->latch_dirty, true);
      wake_worker (rt);
    }
}

void
rt_compositor_add_late_latch_delta (RtCompositor *rt, float dx, float dy)
{
  if (!rt || atomic_load (&rt->latch_surface_id) == 0)
    return;
  if (dx == 0.0f && dy == 0.0f)
    return;
  atomic_fetch_add (&rt->latch_dx_fp16, (int64_t) llroundf (dx * LATCH_FP16_SCALE));
  atomic_fetch_add (&rt->latch_dy_fp16, (int64_t) llroundf (dy * LATCH_FP16_SCALE));
  atomic_store (&rt->latch_dirty, true);
  wake_worker (rt);
}

bool
rt_compositor_set_kms_overlay_target (RtCompositor *rt,
                                      int           drm_fd,
                                      uint32_t      crtc_id,
                                      uint32_t      overlay_plane_id)
{
  if (!rt)
    return false;
  atomic_store (&rt->has_overlay_target, false);
  memset (&rt->overlay_pool, 0, sizeof (rt->overlay_pool));
  bool ok = rt_present_pool_add_plane (&rt->overlay_pool, drm_fd,
                                       crtc_id, overlay_plane_id);
  atomic_store_explicit (&rt->has_overlay_target, ok, memory_order_release);
  return ok;
}

bool
rt_compositor_add_kms_overlay_plane (RtCompositor *rt,
                                     int           drm_fd,
                                     uint32_t      crtc_id,
                                     uint32_t      overlay_plane_id)
{
  if (!rt)
    return false;
  bool ok = rt_present_pool_add_plane (&rt->overlay_pool, drm_fd,
                                       crtc_id, overlay_plane_id);
  if (ok)
    atomic_store_explicit (&rt->has_overlay_target, true, memory_order_release);
  return ok;
}

bool
rt_compositor_has_kms_overlay (RtCompositor *rt)
{
  return rt && atomic_load_explicit (&rt->has_overlay_target, memory_order_acquire);
}

void
rt_compositor_set_vk_target (RtCompositor            *rt,
                             const RtVkPresentTarget *target)
{
  if (!rt)
    return;
  pthread_mutex_lock (&rt->vk_target_lock);
  if (target && target->image != VK_NULL_HANDLE && target->image_view != VK_NULL_HANDLE)
    {
      rt->vk_target = *target;
      rt->has_vk_target = true;
    }
  else
    {
      memset (&rt->vk_target, 0, sizeof (rt->vk_target));
      rt->has_vk_target = false;
    }
  pthread_mutex_unlock (&rt->vk_target_lock);
}

bool
rt_compositor_start_anim (RtCompositor *rt,
                          uint64_t      surface_id,
                          const float   start_rect[4],
                          const float   end_rect[4],
                          float         start_opacity,
                          float         end_opacity,
                          uint64_t      duration_us)
{
  if (!rt || duration_us == 0)
    return false;
  bool ok = rt_anim_start (&rt->anims, surface_id, start_rect, end_rect,
                           start_opacity, end_opacity,
                           monotonic_ns (), duration_us * 1000ull);
  if (ok)
    wake_worker (rt);
  return ok;
}

void
rt_compositor_cancel_anim (RtCompositor *rt, uint64_t surface_id)
{
  if (!rt)
    return;
  rt_anim_cancel (&rt->anims, surface_id);
}

bool
rt_compositor_arm_bypass (RtCompositor  *rt,
                          uint64_t       surface_id,
                          uint32_t       width,
                          uint32_t       height,
                          int32_t        dst_x,
                          int32_t        dst_y,
                          uint32_t       dst_w,
                          uint32_t       dst_h,
                          int            acquire_eventfd,
                          uint32_t       fb_id,
                          int            sync_fd,
                          TileBufferRef *buf_ref)
{
  if (!rt)
    {
      if (acquire_eventfd >= 0) close (acquire_eventfd);
      if (sync_fd >= 0) close (sync_fd);
      return false;
    }
  bool armed = commit_bypass_arm (&rt->bypass, surface_id, width, height,
                                  dst_x, dst_y, dst_w, dst_h,
                                  acquire_eventfd, fb_id, sync_fd, buf_ref);
  if (armed)
    wake_worker (rt);
  return armed;
}

void
rt_compositor_disarm_bypass (RtCompositor *rt, uint64_t surface_id)
{
  if (!rt)
    return;
  commit_bypass_disarm (&rt->bypass, surface_id);
  wake_worker (rt);
}

void
rt_compositor_report_gpu_timing (RtCompositor *rt, uint64_t gfx_wait_us,
                                 uint64_t budget_us, bool missed_vblank)
{
  atomic_store (&rt->timing_gfx_wait_us, gfx_wait_us);
  atomic_store (&rt->timing_budget_us, budget_us);
  atomic_store (&rt->timing_missed_vblank, missed_vblank);
  atomic_store (&rt->timing_dirty, true);
}

uint64_t
rt_compositor_get_tid (RtCompositor *rt)
{
  return rt->tid;
}

void
rt_compositor_end_measurement (RtCompositor *rt)
{
  atomic_store (&rt->measure_heartbeat, false);
  wake_worker (rt);
}

VkResult
rt_compositor_get_result (RtCompositor *rt)
{
  return atomic_load (&rt->result);
}

RtCompositorStats
rt_compositor_get_stats (RtCompositor *rt)
{
  int policy = sched_getscheduler (rt->tid);
  return (RtCompositorStats) {
    .heartbeats = atomic_load (&rt->heartbeats),
    .last_sequence = atomic_load (&rt->last_sequence),
    .consumed = atomic_load (&rt->consumed),
    .binned_tiles = atomic_load (&rt->binned_tiles),
    .layers_processed = atomic_load (&rt->layers_processed),
    .mode_switches = atomic_load (&rt->mode_switches),
    .ewma_comp_us = atomic_load (&rt->ewma_comp_us),
    .late_latch_frames = atomic_load (&rt->late_latch_frames),
    .bypass_delivered = atomic_load (&rt->bypass.total_delivered),
    .direct_flips = atomic_load (&rt->direct_flips),
    .rt_anim_frames = atomic_load (&rt->rt_anim_frames),
    .rt_vk_submits = atomic_load (&rt->rt_vk_submits),
    .exec_mode = (TileExecMode) atomic_load (&rt->exec_mode),
    .realtime = policy >= 0 && ((policy & ~SCHED_RESET_ON_FORK) == SCHED_FIFO ||
                                (policy & ~SCHED_RESET_ON_FORK) == SCHED_RR),
    .result = atomic_load (&rt->result),
  };
}

void
rt_compositor_free (RtCompositor *rt)
{
  atomic_store (&rt->stop, true);
  wake_worker (rt);
  pthread_join (rt->thread, NULL);
  if (rt->rt_fence != VK_NULL_HANDLE)
    vkDestroyFence (rt->context.vk.device, rt->rt_fence, NULL);
  pthread_mutex_destroy (&rt->vk_target_lock);
  rt_anim_destroy (&rt->anims);
  commit_bypass_clear (&rt->bypass);
  drain_recycled (&rt->recycled);
  for (size_t i = 0; i < 3; i++)
    release_layers (&rt->slots[i]);
  sem_destroy (&rt->started);
  close (rt->wake[0]);
  close (rt->wake[1]);
  tile_vk_context_clear (&rt->context);
  free (rt);
}
