/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "tile_executor.h"

#include <math.h>
#include <string.h>

void
tile_exec_init (TileExecState *state, bool has_dedicated_async_compute)
{
  memset (state, 0, sizeof (*state));
  state->mode = TILE_EXEC_MODE_ROP;
  state->has_dedicated_async_compute = has_dedicated_async_compute;
  state->ewma_comp_us = 1000.0;
  state->ewma_var_us = 0.0;
  state->last_margin_us = 500;
  state->last_lead_us = 1500;
}

bool
tile_exec_update_timing (TileExecState *state,
                         uint64_t       gfx_wait_us,
                         uint64_t       budget_us,
                         bool           missed_vblank)
{
  /* EWMA composition duration: T_hat = 0.2 * T_last + 0.8 * T_hat */
  double sample = (double) gfx_wait_us;
  double diff = sample - state->ewma_comp_us;
  state->ewma_comp_us = 0.2 * sample + 0.8 * state->ewma_comp_us;
  state->ewma_var_us = 0.2 * (diff * diff) + 0.8 * state->ewma_var_us;

  double std_dev = sqrt (state->ewma_var_us);
  uint64_t margin = (uint64_t) (300.0 + 1.5 * std_dev);
  if (budget_us > 0 && margin > budget_us / 4)
    margin = budget_us / 4;
  state->last_margin_us = margin;
  state->last_lead_us = (uint64_t) state->ewma_comp_us + margin;

  if (!state->has_dedicated_async_compute || budget_us == 0)
    return false;

  if (state->mode == TILE_EXEC_MODE_ROP)
    {
      uint64_t high_threshold = (budget_us * 65u) / 100u;
      if (missed_vblank || gfx_wait_us > high_threshold)
        {
          state->high_load_streak++;
          if (state->high_load_streak >= 2)
            {
              state->mode = TILE_EXEC_MODE_ASYNC_COMPUTE;
              state->high_load_streak = 0;
              state->low_load_streak = 0;
              state->async_frame_counter = 0;
              state->mode_switches++;
              return true;
            }
        }
      else
        {
          state->high_load_streak = 0;
        }
    }
  else
    {
      uint64_t low_threshold = (budget_us * 25u) / 100u;
      state->async_frame_counter++;
      if (!missed_vblank && gfx_wait_us < low_threshold)
        {
          state->low_load_streak++;
          if (state->low_load_streak >= 16)
            {
              state->mode = TILE_EXEC_MODE_ROP;
              state->low_load_streak = 0;
              state->high_load_streak = 0;
              state->mode_switches++;
              return true;
            }
        }
      else
        {
          state->low_load_streak = 0;
        }
    }

  return false;
}

bool
tile_exec_should_probe_graphics (const TileExecState *state)
{
  return state->mode == TILE_EXEC_MODE_ASYNC_COMPUTE &&
         (state->async_frame_counter % 8u) == 0u;
}

void
tile_exec_apply_late_latch (ImmutableSceneSnapshot *snapshot,
                            uint64_t                surface_id,
                            float                   dx,
                            float                   dy)
{
  if (!snapshot || surface_id == 0 || (dx == 0.0f && dy == 0.0f))
    return;

  for (uint32_t i = 0; i < snapshot->layer_count; i++)
    {
      TileLayerCpuNode *node = &snapshot->layers[i];
      if (node->surface_id != surface_id)
        continue;

      float old_x = node->gpu.dst_rect[0];
      float old_y = node->gpu.dst_rect[1];
      float w = node->gpu.dst_rect[2];
      float h = node->gpu.dst_rect[3];
      node->gpu.dst_rect[0] = old_x + dx;
      node->gpu.dst_rect[1] = old_y + dy;

      /* Expand damage to cover both old and displaced rects. */
      if (snapshot->damage_rect_count < 64)
        {
          int32_t x1 = (int32_t) floorf (fminf (old_x, old_x + dx));
          int32_t y1 = (int32_t) floorf (fminf (old_y, old_y + dy));
          int32_t x2 = (int32_t) ceilf (fmaxf (old_x + w, old_x + dx + w));
          int32_t y2 = (int32_t) ceilf (fmaxf (old_y + h, old_y + dy + h));
          int32_t *d = snapshot->damage_rects[snapshot->damage_rect_count++];
          d[0] = x1;
          d[1] = y1;
          d[2] = x2 - x1;
          d[3] = y2 - y1;
        }
    }
}

bool
tile_exec_bin_snapshot (TileExecState                *state,
                        const ImmutableSceneSnapshot *snapshot,
                        TileDrawList                 *out_list)
{
  TileGpuLayer gpu_layers[TILE_MAX_LAYERS];

  if (!snapshot || !out_list)
    return false;

  uint32_t n = snapshot->layer_count;
  if (n > TILE_MAX_LAYERS)
    n = TILE_MAX_LAYERS;

  for (uint32_t i = 0; i < n; i++)
    gpu_layers[i] = snapshot->layers[i].gpu;

  if (!tile_bin_layers (snapshot->viewport_width, snapshot->viewport_height,
                        gpu_layers, n,
                        snapshot->damage_rects, snapshot->damage_rect_count,
                        out_list))
    return false;

  state->total_layers_processed += n;
  state->total_binned_tiles += out_list->draw.instanceCount;
  return true;
}
