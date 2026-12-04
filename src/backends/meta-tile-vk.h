/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "clutter/clutter.h"
#include "mtk/mtk.h"

#include <stdint.h>

typedef struct _MetaWaylandBuffer MetaWaylandBuffer;

void meta_tile_vk_publish_view (ClutterActor *stage, ClutterStageView *view, int64_t sequence,
                                const MtkRegion *output_damage);

/* Window drag Late Latching hooks (main thread begin/end, input thread delta). */
void meta_tile_vk_drag_begin (uint64_t surface_id);
void meta_tile_vk_drag_end (void);
void meta_tile_vk_input_add_delta (float dx, float dy);

/* Autonomous RT-thread animation hooks (main thread). */
void meta_tile_vk_start_anim (uint64_t    surface_id,
                              const float start_rect[4],
                              const float end_rect[4],
                              float       start_opacity,
                              float       end_opacity,
                              uint64_t    duration_us);
void meta_tile_vk_cancel_anim (uint64_t surface_id);

/* Active Wayland surface explicit-sync bypass hooks (main thread). */
void meta_tile_vk_arm_syncobj_bypass (uint64_t surface_id,
                                      uint32_t width,
                                      uint32_t height,
                                      int32_t  dst_x,
                                      int32_t  dst_y,
                                      uint32_t dst_w,
                                      uint32_t dst_h,
                                      int      acquire_eventfd,
                                      uint32_t fb_id,
                                      int      sync_fd);
void meta_tile_vk_arm_syncobj_bypass_buffer (uint64_t           surface_id,
                                             MetaWaylandBuffer *buffer,
                                             uint32_t           width,
                                             uint32_t           height,
                                             int32_t            dst_x,
                                             int32_t            dst_y,
                                             uint32_t           dst_w,
                                             uint32_t           dst_h,
                                             int                acquire_eventfd,
                                             int                sync_fd);
void meta_tile_vk_disarm_syncobj_bypass (uint64_t surface_id);
