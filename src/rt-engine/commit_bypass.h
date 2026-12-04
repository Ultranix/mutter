/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "tile-vk/tile_vk_types.h"

#include <poll.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define BYPASS_MAX_SURFACES 16
#define BYPASS_PROMOTE_FRAMES 3

typedef struct
{
  _Atomic uint64_t surface_id;
  _Atomic bool active;
  _Atomic int acquire_eventfd;
  _Atomic uint32_t pending_fb_id;
  _Atomic int pending_sync_fd;
  _Atomic (TileBufferRef *) pending_buf;
  _Atomic uint64_t delivered_frames;

  /* Producer-only (main thread) tracking for auto-subscribe / auto-unsubscribe. */
  uint32_t consecutive_fast_commits;
  uint32_t width;
  uint32_t height;
  int32_t dst_x;
  int32_t dst_y;
  uint32_t dst_w;
  uint32_t dst_h;
} BypassSurfaceSlot;

typedef struct
{
  BypassSurfaceSlot slots[BYPASS_MAX_SURFACES];
  _Atomic uint64_t total_delivered;
} CommitBypassTable;

void commit_bypass_init (CommitBypassTable *table);
void commit_bypass_clear (CommitBypassTable *table);

/* Called from main thread on buffer-only explicit-sync surface commits.
 * Takes ownership of acquire_eventfd and sync_fd (or closes them if unused).
 * Returns true if the surface is promoted to BYPASS_ACTIVE and armed. */
bool commit_bypass_arm (CommitBypassTable *table,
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
                        TileBufferRef     *buf_ref);

/* Called from main thread when a surface resizes, unmaps, or changes topology. */
void commit_bypass_disarm (CommitBypassTable *table, uint64_t surface_id);

/* Called on RT thread to populate pollfd array with armed acquire eventfds.
 * Returns number of fds appended into out_fds (up to max_fds). */
int commit_bypass_fill_pollfds (CommitBypassTable *table,
                                struct pollfd     *out_fds,
                                int               *out_slot_indices,
                                int                max_fds);

/* Called on RT thread when a bypass slot's acquire_eventfd becomes readable.
 * Drains the eventfd, swaps any pending TileBufferRef into snapshot (retiring
 * old ref to recycle_ring), and outputs optional direct-flip FB/sync_fd. */
bool commit_bypass_consume_ready (CommitBypassTable      *table,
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
                                  uint32_t               *out_dst_h);
