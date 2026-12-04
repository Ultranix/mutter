/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "tile_binner.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

_Static_assert (sizeof (TileDrawInstance) == 16, "Tile instance std430 stride");

static void
mark_damage (uint64_t *bits, uint32_t cols, uint32_t width, uint32_t height,
             const int32_t rect[4])
{
  int64_t x1 = rect[0] < 0 ? 0 : rect[0];
  int64_t y1 = rect[1] < 0 ? 0 : rect[1];
  int64_t x2 = (int64_t) rect[0] + rect[2];
  int64_t y2 = (int64_t) rect[1] + rect[3];

  if (x2 > width) x2 = width;
  if (y2 > height) y2 = height;
  if (x2 <= x1 || y2 <= y1)
    return;

  for (uint32_t y = y1 / TILE_SIZE_PX; y <= (y2 - 1) / TILE_SIZE_PX; y++)
    for (uint32_t x = x1 / TILE_SIZE_PX; x <= (x2 - 1) / TILE_SIZE_PX; x++)
      {
        size_t i = (size_t) y * cols + x;
        bits[i / 64] |= UINT64_C (1) << (i % 64);
      }
}

static bool
covers_tile (const TileGpuLayer *layer, float x, float y, float right, float bottom)
{
  const float *r = layer->dst_rect;
  const float *corners = layer->corner_radii;
  float radius = fmaxf (fmaxf (corners[0], corners[1]), fmaxf (corners[2], corners[3]));

  /* A partially transparent layer can never hide its background completely.
   * Leave fractional edge pixels and the rounded corners to the shader. */
  return (layer->flags & TILE_LAYER_FLAG_OPAQUE) && layer->opacity == 1.0f &&
         x >= r[0] && y >= r[1] && right <= r[0]+r[2] && bottom <= r[1]+r[3] &&
         ((x >= r[0]+radius && right <= r[0]+r[2]-radius) ||
          (y >= r[1]+radius && bottom <= r[1]+r[3]-radius));
}

bool
tile_bin_layers (uint32_t width, uint32_t height,
                 const TileGpuLayer *layers, uint32_t n_layers,
                 const int32_t (*damage)[4], uint32_t n_damage,
                 TileDrawList *out)
{
  uint32_t cols = width / TILE_SIZE_PX + (width % TILE_SIZE_PX != 0);
  uint32_t rows = height / TILE_SIZE_PX + (height % TILE_SIZE_PX != 0);
  size_t n_words, dirty = 0;
  uint64_t stack_bits[576];
  uint64_t *heap_bits = NULL;
  uint64_t *bits;
  TileDrawList list = { .draw.vertexCount = 4 };

  *out = list;
  if (cols > 65536 || rows > 65536 || n_layers > TILE_MAX_LAYERS ||
      (uint64_t) cols * rows > UINT32_MAX / TILE_MAX_LAYERS_PER_TILE)
    return false;
  if (!cols || !rows || !n_damage || !n_layers)
    return true;

  n_words = ((size_t) cols * rows + 63) / 64;
  if (n_words <= sizeof (stack_bits) / sizeof (stack_bits[0]))
    {
      memset (stack_bits, 0, n_words * sizeof (*stack_bits));
      bits = stack_bits;
    }
  else
    {
      heap_bits = calloc (n_words, sizeof *heap_bits);
      if (!heap_bits)
        return false;
      bits = heap_bits;
    }
  for (uint32_t i = 0; i < n_damage; i++)
    mark_damage (bits, cols, width, height, damage[i]);
  for (size_t word = 0; word < n_words; word++)
    dirty += __builtin_popcountll (bits[word]);
  if (!dirty)
    {
      free (heap_bits);
      return true;
    }

  uint32_t capacity = n_layers < TILE_MAX_LAYERS_PER_TILE ? n_layers : TILE_MAX_LAYERS_PER_TILE;
  list.instances = calloc (dirty, sizeof *list.instances);
  list.indices = calloc (dirty * capacity, sizeof *list.indices);
  if (!list.instances || !list.indices)
    goto failed;
  uint32_t opaque_write = 0;
  uint32_t blended_write = (uint32_t) dirty;
  for (size_t word = 0; word < n_words; word++)
    for (uint64_t active = bits[word]; active; active &= active - 1)
      {
        size_t i = word * 64 + __builtin_ctzll (active);
        uint32_t x = i % cols, y = i / cols;
        float left = x * TILE_SIZE_PX, top = y * TILE_SIZE_PX;
        float right = fminf (left + TILE_SIZE_PX, width);
        float bottom = fminf (top + TILE_SIZE_PX, height);
        TileDrawInstance inst = { .tile_xy = (y << 16) | x, .list_offset = list.n_indices };
        bool tile_opaque = false;

        for (uint32_t j = 0; j < n_layers; j++)
          {
            const TileGpuLayer *layer = &layers[j];
            const float *r = layer->dst_rect;
            if (layer->opacity <= 0.0f || r[2] <= 0 || r[3] <= 0 ||
                r[0] >= right || r[1] >= bottom || r[0]+r[2] <= left || r[1]+r[3] <= top)
              continue;
            /* Preserve all contributors. The caller replays the original
             * draws if a tile exceeds the compact-list representation. */
            if (inst.layer_count == capacity)
              goto failed;
            list.indices[list.n_indices++] = j;
            inst.layer_count++;
            inst.flags |= layer->flags;
            if (covers_tile (layer, left, top, right, bottom))
              {
                tile_opaque = true;
                break;
              }
          }
        if (inst.layer_count)
          {
            if (tile_opaque)
              list.instances[opaque_write++] = inst;
            else
              list.instances[--blended_write] = inst;
          }
      }
  /* Compact blended tiles right after opaque tiles: [0..opaque) opaque, [opaque..total) blended. */
  uint32_t blended_count = (uint32_t) dirty - blended_write;
  if (blended_count > 0 && opaque_write != blended_write)
    memmove (&list.instances[opaque_write], &list.instances[blended_write],
             blended_count * sizeof (*list.instances));
  list.opaque_count = opaque_write;
  list.draw.instanceCount = opaque_write + blended_count;
  free (heap_bits);
  *out = list;
  return true;

failed:
  free (heap_bits);
  tile_draw_list_clear (&list);
  return false;
}

void
tile_draw_list_clear (TileDrawList *list)
{
  free (list->instances);
  free (list->indices);
  *list = (TileDrawList) { 0 };
}
