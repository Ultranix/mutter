/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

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
  bool valid;
} RtKmsPlaneTarget;

/* Resolves DRM atomic plane property IDs once on setup (main thread). */
bool rt_present_init_plane_target (RtKmsPlaneTarget *target,
                                   int               drm_fd,
                                   uint32_t          crtc_id,
                                   uint32_t          plane_id);

/* Submits a non-blocking DRM_MODE_ATOMIC_NONBLOCK plane update directly from
 * the RT thread, completely bypassing GMainContext and ClutterFrameClock.
 * Takes ownership of in_fence_fd (closes it after commit). */
bool rt_present_direct_flip (const RtKmsPlaneTarget *target,
                             uint32_t                fb_id,
                             int                     in_fence_fd,
                             uint32_t                src_w,
                             uint32_t                src_h,
                             int32_t                 dst_x,
                             int32_t                 dst_y,
                             uint32_t                dst_w,
                             uint32_t                dst_h);
