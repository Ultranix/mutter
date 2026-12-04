/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define RT_MAX_OVERLAY_PLANES 4

/* Pure C KMS direct-flip descriptor for RT-thread non-blocking atomic commits.
 * Zero GObject dependencies; safe to invoke directly from mutter-tile-rt. */
typedef struct
{
  int drm_fd;
  uint32_t crtc_id;
  uint32_t plane_id;
  uint32_t prop_fb_id;
  uint32_t prop_crtc_id;
  uint32_t prop_in_fence_fd;
  uint32_t prop_src_x;
  uint32_t prop_src_y;
  uint32_t prop_src_w;
  uint32_t prop_src_h;
  uint32_t prop_crtc_x;
  uint32_t prop_crtc_y;
  uint32_t prop_crtc_w;
  uint32_t prop_crtc_h;

  /* Cached last TEST_ONLY geometry to avoid redundant kernel tests. */
  uint32_t tested_src_w;
  uint32_t tested_src_h;
  int32_t tested_dst_x;
  int32_t tested_dst_y;
  uint32_t tested_dst_w;
  uint32_t tested_dst_h;
  bool tested_ok;
  bool valid;
} RtKmsPlaneTarget;

typedef struct
{
  RtKmsPlaneTarget planes[RT_MAX_OVERLAY_PLANES];
  uint32_t count;
} RtKmsPlanePool;

/* Lock-free CRTC commit arbitration between Mutter's KMS thread and mutter-tile-rt.
 * Calling begin/end around KMS thread drmModeAtomicCommit prevents -EBUSY races. */
void rt_present_kms_commit_begin (void);
void rt_present_kms_commit_end (void);
bool rt_present_is_kms_busy (void);

/* Resolves DRM atomic plane property IDs once on setup (main thread). */
bool rt_present_init_plane_target (RtKmsPlaneTarget *target,
                                   int               drm_fd,
                                   uint32_t          crtc_id,
                                   uint32_t          plane_id);

/* Adds a plane to a multi-plane pool (up to RT_MAX_OVERLAY_PLANES). */
bool rt_present_pool_add_plane (RtKmsPlanePool *pool,
                                int             drm_fd,
                                uint32_t        crtc_id,
                                uint32_t        plane_id);

/* Submits a non-blocking DRM_MODE_ATOMIC_NONBLOCK plane update directly from
 * the RT thread, running DRM_MODE_ATOMIC_TEST_ONLY on geometry changes and
 * yielding cleanly when Mutter's KMS thread owns the CRTC commit.
 * Takes ownership of in_fence_fd (closes it after commit). */
bool rt_present_direct_flip (RtKmsPlaneTarget *target,
                             uint32_t          fb_id,
                             int               in_fence_fd,
                             uint32_t          src_w,
                             uint32_t          src_h,
                             int32_t           dst_x,
                             int32_t           dst_y,
                             uint32_t          dst_w,
                             uint32_t          dst_h);

/* Picks a plane from the pool (indexed by slot_idx % pool->count) and flips it. */
bool rt_present_pool_direct_flip (RtKmsPlanePool *pool,
                                  uint32_t        slot_idx,
                                  uint32_t        fb_id,
                                  int             in_fence_fd,
                                  uint32_t        src_w,
                                  uint32_t        src_h,
                                  int32_t         dst_x,
                                  int32_t         dst_y,
                                  uint32_t        dst_w,
                                  uint32_t        dst_h);
