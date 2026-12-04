/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "tile_binner.h"
#include "tile_vk_types.h"

#include <stdbool.h>
#include <stdint.h>

typedef enum
{
  TILE_EXEC_MODE_ROP = 0,
  TILE_EXEC_MODE_ASYNC_COMPUTE = 1,
} TileExecMode;

typedef struct
{
  TileExecMode mode;
  bool has_dedicated_async_compute;
  uint32_t high_load_streak;
  uint32_t low_load_streak;
  uint32_t async_frame_counter;
  uint64_t mode_switches;
  uint64_t total_binned_tiles;
  uint64_t total_layers_processed;

  /* EWMA composition time and jitter variance (microseconds). */
  double ewma_comp_us;
  double ewma_var_us;
  uint64_t last_margin_us;
  uint64_t last_lead_us;
} TileExecState;

void tile_exec_init (TileExecState *state, bool has_dedicated_async_compute);

/* Updates dual-mode hysteresis (ROP vs Async Compute) and EWMA deadline lead.
 * Returns true if the execution mode changed on this frame. */
bool tile_exec_update_timing (TileExecState *state,
                              uint64_t       gfx_wait_us,
                              uint64_t       budget_us,
                              bool           missed_vblank);

/* Returns true when in Async Compute mode and a periodic Graphics timestamp
 * probe (every 8 frames) should be emitted to check for load recovery. */
bool tile_exec_should_probe_graphics (const TileExecState *state);

/* Applies lock-free Late Latching input delta (dx, dy) to the matching surface
 * right before tile binning and GPU upload. */
void tile_exec_apply_late_latch (ImmutableSceneSnapshot *snapshot,
                                 uint64_t                surface_id,
                                 float                   dx,
                                 float                   dy);

/* Runs 32x32 Dirty-Tile forward culling on a published snapshot. */
bool tile_exec_bin_snapshot (TileExecState                *state,
                             const ImmutableSceneSnapshot *snapshot,
                             TileDrawList                 *out_list);
