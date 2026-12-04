/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "tile-vk/tile_executor.h"
#include "tile-vk/tile_vk_context.h"

typedef struct RtCompositor RtCompositor;

typedef struct
{
  uint64_t heartbeats;
  uint64_t last_sequence;
  uint64_t consumed;
  uint64_t binned_tiles;
  uint64_t layers_processed;
  uint64_t mode_switches;
  uint64_t ewma_comp_us;
  TileExecMode exec_mode;
  bool realtime;
  VkResult result;
} RtCompositorStats;

VkResult rt_compositor_new (const TileVkDevice *vk, bool has_dedicated_async_compute,
                            bool measure_heartbeat, RtCompositor **out);
void rt_compositor_free (RtCompositor *rt);
ImmutableSceneSnapshot * rt_compositor_begin (RtCompositor *rt);
void rt_compositor_publish (RtCompositor *rt, ImmutableSceneSnapshot *snapshot);
void rt_compositor_set_late_latch (RtCompositor *rt, uint64_t surface_id,
                                   float dx, float dy);
void rt_compositor_report_gpu_timing (RtCompositor *rt, uint64_t gfx_wait_us,
                                      uint64_t budget_us, bool missed_vblank);
uint64_t rt_compositor_get_tid (RtCompositor *rt);
void rt_compositor_end_measurement (RtCompositor *rt);
VkResult rt_compositor_get_result (RtCompositor *rt);
RtCompositorStats rt_compositor_get_stats (RtCompositor *rt);
