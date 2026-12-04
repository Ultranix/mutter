/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "tile_vk_types.h"

typedef struct
{
  uint32_t tile_xy;
  uint32_t list_offset;
  uint32_t layer_count;
  uint32_t flags;
} TileDrawInstance;

typedef struct
{
  TileDrawInstance *instances;
  uint32_t *indices;
  uint32_t n_indices;
  uint32_t opaque_count;
  VkDrawIndirectCommand draw;
} TileDrawList;

/* Rectangles and layers use top-left framebuffer pixel coordinates. Layers
 * arrive front to back. An empty damage list means there is no work. */
bool tile_bin_layers (uint32_t width, uint32_t height,
                      const TileGpuLayer *layers, uint32_t n_layers,
                      const int32_t (*damage)[4], uint32_t n_damage,
                      TileDrawList *out);
void tile_draw_list_clear (TileDrawList *list);
