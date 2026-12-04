/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <vulkan/vulkan.h>

#define TILE_SIZE_PX 32
#define TILE_MAX_LAYERS 256
#define TILE_MAX_LAYERS_PER_TILE 16
#define TILE_BINDLESS_POOL_SIZE 4096
#define TILE_RECYCLE_RING_CAP 1024

typedef enum {
  TILE_LAYER_FLAG_NONE          = 0,
  TILE_LAYER_FLAG_OPAQUE        = 1u << 0,
  TILE_LAYER_FLAG_BAKED_SUBTREE = 1u << 1,
  TILE_LAYER_FLAG_NEEDS_BLUR    = 1u << 2,
  TILE_LAYER_FLAG_HDR_LINEAR    = 1u << 3,
  TILE_LAYER_FLAG_YUV_VIDEO     = 1u << 4,
  TILE_LAYER_FLAG_BYPASS_ACTIVE = 1u << 5,
} TileLayerFlags;

typedef struct TileBufferRef {
  _Atomic uint32_t ref_count;
  uint32_t bindless_slot;
  VkImage image;
  VkImageView view;
  VkImageLayout current_layout;
  uint64_t drm_modifier;
  uint32_t drm_format;
  uint32_t width;
  uint32_t height;
  int dmabuf_fd; /* Borrowed from owner_userdata until its destroy callback. */

  VkSemaphore acquire_timeline_sem;
  uint64_t acquire_value;
  VkSemaphore release_timeline_sem;
  uint64_t release_value;

  void *owner_userdata;
  void (*main_thread_destroy_cb)(void *userdata);
} TileBufferRef;

typedef struct TileGpuLayer {
  _Alignas (16) float dst_rect[4];
  float src_uv[4];
  float corner_radii[4];
  float shadow_params[4];
  float opacity;
  uint32_t bindless_slot;
  uint32_t color_state_id;
  uint32_t flags;
} TileGpuLayer;

typedef struct TileLayerCpuNode {
  uint64_t surface_id;
  TileGpuLayer gpu;
  TileBufferRef *buf_ref;
  uint32_t update_freq_hz;
} TileLayerCpuNode;

typedef struct ImmutableSceneSnapshot {
  _Atomic uint32_t ref_count;
  uint64_t sequence_id;
  uint32_t viewport_width;
  uint32_t viewport_height;
  uint32_t layer_count;
  TileLayerCpuNode layers[TILE_MAX_LAYERS];

  uint32_t damage_rect_count;
  int32_t damage_rects[64][4];
} ImmutableSceneSnapshot;

/* The consumer returns references here only after their GPU use completes.
 * The producer alone drains the ring and destroys Cogl-owned resources. */
typedef struct
{
  _Atomic uint32_t head, tail;
  TileBufferRef *slots[TILE_RECYCLE_RING_CAP];
} TileRecycleRing;

_Static_assert (sizeof (TileGpuLayer) == 80, "TileGpuLayer std430 stride");
