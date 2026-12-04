/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "commit_bypass.h"
#include "rt_anim.h"
#include "rt_present.h"
#include "tile-vk/tile_executor.h"
#include "tile-vk/tile_vk_context.h"

typedef struct RtCompositor RtCompositor;

typedef struct
{
  VkImage image;
  VkImageView image_view;
  uint32_t width;
  uint32_t height;
  uint32_t drm_fb_id;
} RtVkPresentTarget;

typedef struct
{
  uint64_t heartbeats;
  uint64_t last_sequence;
  uint64_t consumed;
  uint64_t binned_tiles;
  uint64_t layers_processed;
  uint64_t mode_switches;
  uint64_t ewma_comp_us;
  uint64_t late_latch_frames;
  uint64_t bypass_delivered;
  uint64_t direct_flips;
  uint64_t rt_anim_frames;
  uint64_t rt_vk_submits;
  TileExecMode exec_mode;
  bool realtime;
  VkResult result;
} RtCompositorStats;

VkResult rt_compositor_new (const TileVkDevice *vk, bool has_dedicated_async_compute,
                            bool measure_heartbeat, RtCompositor **out);
void rt_compositor_free (RtCompositor *rt);
ImmutableSceneSnapshot * rt_compositor_begin (RtCompositor *rt);
void rt_compositor_publish (RtCompositor *rt, ImmutableSceneSnapshot *snapshot);

/* Lock-free Late Latching API: set_late_latch from main thread on drag start/end,
 * add_late_latch_delta directly from the independent MetaSeatImpl input thread. */
void rt_compositor_set_late_latch (RtCompositor *rt, uint64_t surface_id,
                                   float dx, float dy);
void rt_compositor_add_late_latch_delta (RtCompositor *rt, float dx, float dy);

/* Optional KMS direct-flip overlay plane pool for zero-main-thread presents. */
bool rt_compositor_set_kms_overlay_target (RtCompositor *rt,
                                           int           drm_fd,
                                           uint32_t      crtc_id,
                                           uint32_t      overlay_plane_id);
bool rt_compositor_add_kms_overlay_plane (RtCompositor *rt,
                                          int           drm_fd,
                                          uint32_t      crtc_id,
                                          uint32_t      overlay_plane_id);
bool rt_compositor_has_kms_overlay (RtCompositor *rt);

/* Optional RT-owned Vulkan dynamic-rendering target for autonomous RT submits. */
void rt_compositor_set_vk_target (RtCompositor            *rt,
                                  const RtVkPresentTarget *target);

/* Autonomous RT-thread animation API (window open/close/move/workspace slide). */
bool rt_compositor_start_anim (RtCompositor *rt,
                               uint64_t      surface_id,
                               const float   start_rect[4],
                               const float   end_rect[4],
                               float         start_opacity,
                               float         end_opacity,
                               uint64_t      duration_us);
void rt_compositor_cancel_anim (RtCompositor *rt, uint64_t surface_id);

/* Active Wayland surface explicit-sync commit bypass API. */
bool rt_compositor_arm_bypass (RtCompositor  *rt,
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
                               TileBufferRef *buf_ref);
void rt_compositor_disarm_bypass (RtCompositor *rt, uint64_t surface_id);

void rt_compositor_report_gpu_timing (RtCompositor *rt, uint64_t gfx_wait_us,
                                      uint64_t budget_us, bool missed_vblank);
uint64_t rt_compositor_get_tid (RtCompositor *rt);
void rt_compositor_end_measurement (RtCompositor *rt);
VkResult rt_compositor_get_result (RtCompositor *rt);
RtCompositorStats rt_compositor_get_stats (RtCompositor *rt);
