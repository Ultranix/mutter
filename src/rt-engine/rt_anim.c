/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "rt_anim.h"

#include <string.h>

void
rt_anim_init (RtAnimTable *table)
{
  memset (table, 0, sizeof (*table));
  pthread_mutex_init (&table->lock, NULL);
  atomic_init (&table->active_count, 0);
}

void
rt_anim_destroy (RtAnimTable *table)
{
  pthread_mutex_destroy (&table->lock);
}

bool
rt_anim_start (RtAnimTable *table,
               uint64_t     surface_id,
               const float  start_rect[4],
               const float  end_rect[4],
               float        start_opacity,
               float        end_opacity,
               uint64_t     now_ns,
               uint64_t     duration_ns)
{
  if (!table || surface_id == 0 || !start_rect || !end_rect || duration_ns == 0)
    return false;

  pthread_mutex_lock (&table->lock);
  int slot_idx = -1;
  for (int i = 0; i < RT_MAX_ANIMS; i++)
    {
      if (table->slots[i].active && table->slots[i].surface_id == surface_id)
        {
          slot_idx = i;
          break;
        }
      if (!table->slots[i].active && slot_idx < 0)
        slot_idx = i;
    }

  if (slot_idx < 0)
    {
      pthread_mutex_unlock (&table->lock);
      return false;
    }

  RtAnimSlot *s = &table->slots[slot_idx];
  bool was_active = s->active;
  s->surface_id = surface_id;
  memcpy (s->start_rect, start_rect, sizeof (s->start_rect));
  memcpy (s->end_rect, end_rect, sizeof (s->end_rect));
  s->start_opacity = start_opacity;
  s->end_opacity = end_opacity;
  s->start_ns = now_ns;
  s->duration_ns = duration_ns;
  s->active = true;
  if (!was_active)
    atomic_fetch_add_explicit (&table->active_count, 1, memory_order_release);

  pthread_mutex_unlock (&table->lock);
  return true;
}

void
rt_anim_cancel (RtAnimTable *table, uint64_t surface_id)
{
  if (!table || surface_id == 0)
    return;

  pthread_mutex_lock (&table->lock);
  for (int i = 0; i < RT_MAX_ANIMS; i++)
    {
      if (table->slots[i].active && table->slots[i].surface_id == surface_id)
        {
          table->slots[i].active = false;
          atomic_fetch_sub_explicit (&table->active_count, 1, memory_order_release);
          break;
        }
    }
  pthread_mutex_unlock (&table->lock);
}

bool
rt_anim_has_active (const RtAnimTable *table)
{
  return table && atomic_load_explicit (&table->active_count, memory_order_acquire) > 0;
}

static inline float
ease_out_cubic (float t)
{
  float inv = 1.0f - t;
  return 1.0f - inv * inv * inv;
}

uint32_t
rt_anim_apply (RtAnimTable            *table,
               ImmutableSceneSnapshot *snapshot,
               uint64_t                now_ns)
{
  if (!table || !snapshot || !rt_anim_has_active (table))
    return 0;

  uint32_t applied = 0;
  pthread_mutex_lock (&table->lock);
  for (int i = 0; i < RT_MAX_ANIMS; i++)
    {
      RtAnimSlot *s = &table->slots[i];
      if (!s->active)
        continue;

      float t;
      if (now_ns <= s->start_ns)
        t = 0.0f;
      else if (now_ns >= s->start_ns + s->duration_ns)
        t = 1.0f;
      else
        t = (float) (now_ns - s->start_ns) / (float) s->duration_ns;

      float e = ease_out_cubic (t);
      float cur_rect[4];
      for (int k = 0; k < 4; k++)
        cur_rect[k] = s->start_rect[k] + (s->end_rect[k] - s->start_rect[k]) * e;
      float cur_opacity = s->start_opacity + (s->end_opacity - s->start_opacity) * e;

      for (uint32_t l = 0; l < snapshot->layer_count; l++)
        {
          if (snapshot->layers[l].surface_id == s->surface_id)
            {
              memcpy (snapshot->layers[l].gpu.dst_rect, cur_rect, sizeof (cur_rect));
              snapshot->layers[l].gpu.opacity = cur_opacity;
              if (cur_opacity < 0.999f)
                snapshot->layers[l].gpu.flags &= ~TILE_LAYER_FLAG_OPAQUE;
              applied++;
            }
        }

      if (t >= 1.0f)
        {
          s->active = false;
          atomic_fetch_sub_explicit (&table->active_count, 1, memory_order_release);
        }
    }
  pthread_mutex_unlock (&table->lock);
  return applied;
}
