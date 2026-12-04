/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "tile-vk/tile_binner.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define RT_MAX_ANIMS 16

typedef struct
{
  uint64_t surface_id;
  float start_rect[4];
  float end_rect[4];
  float start_opacity;
  float end_opacity;
  uint64_t start_ns;
  uint64_t duration_ns;
  bool active;
} RtAnimSlot;

typedef struct
{
  pthread_mutex_t lock;
  RtAnimSlot slots[RT_MAX_ANIMS];
  _Atomic uint32_t active_count;
} RtAnimTable;

void rt_anim_init (RtAnimTable *table);
void rt_anim_destroy (RtAnimTable *table);

/* Main thread: starts or updates an autonomous RT-thread window animation
 * (cubic ease-out) for surface_id. */
bool rt_anim_start (RtAnimTable *table,
                    uint64_t     surface_id,
                    const float  start_rect[4],
                    const float  end_rect[4],
                    float        start_opacity,
                    float        end_opacity,
                    uint64_t     now_ns,
                    uint64_t     duration_ns);

void rt_anim_cancel (RtAnimTable *table, uint64_t surface_id);

/* Lock-free check for RT thread poll() pacing (8ms when animating, -1 when idle). */
bool rt_anim_has_active (const RtAnimTable *table);

/* RT thread: evaluates all active animations at now_ns and applies interpolated
 * dst_rect + opacity to matching layers in snapshot. Returns count applied. */
uint32_t rt_anim_apply (RtAnimTable            *table,
                        ImmutableSceneSnapshot *snapshot,
                        uint64_t                now_ns);
