/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "backends/meta-tile-vk.h"
#include "backends/native/meta-thread-private.h"
#include "clutter/clutter-mutter.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include "rt-engine/rt_compositor.h"

typedef struct
{
  CoglContext *owner;
  VkDevice device;
  RtCompositor *rt;
  guint stall_ms;
  gint64 stall_after_us;
  gboolean disabled;
  gboolean measured;
} TileView;

static void
tile_view_free (gpointer data)
{
  TileView *state = data;

  g_clear_pointer (&state->rt, rt_compositor_free);
  g_clear_object (&state->owner);
  g_free (state);
}

static gboolean
start_worker (TileView *state, const CoglVkSharedContext *shared)
{
  TileVkDevice device = {
    .physical_device = shared->physical_device,
    .update_after_bind = shared->has_update_after_bind,
    .device = shared->device, .graphics_family = shared->graphics_queue_family,
    .graphics_queue = shared->graphics_queue,
    .begin_rendering = shared->begin_rendering, .end_rendering = shared->end_rendering,
    .submit2 = shared->submit2, .barrier2 = shared->barrier2,
  };
  const char *stall = g_getenv ("MUTTER_TILE_VK_INJECT_STALL_MS");
  guint64 duration;
  VkResult result;

  if (!shared->has_indexing || !shared->has_timeline ||
      !shared->has_dynamic_rendering || !shared->has_sync2 ||
      !shared->has_dmabuf || !shared->has_modifiers)
    {
      g_message ("Tile-VK unavailable (indexing=%d timeline=%d dynamic=%d sync2=%d dmabuf=%d modifiers=%d)",
                 shared->has_indexing, shared->has_timeline,
                 shared->has_dynamic_rendering, shared->has_sync2,
                 shared->has_dmabuf, shared->has_modifiers);
      return FALSE;
    }
  if (!state->measured && stall && g_ascii_string_to_unsigned (stall, 10, 1, 60000, &duration, NULL))
    state->stall_ms = duration;
  result = rt_compositor_new (&device, shared->has_dedicated_async_compute,
                              state->stall_ms > 0, &state->rt);
  if (result != VK_SUCCESS)
    {
      if (result == VK_ERROR_DEVICE_LOST)
        cogl_vk_report_device_loss (state->owner);
      g_warning ("Tile-VK initialization failed (%d)", result);
      return FALSE;
    }
  if (!rt_compositor_get_stats (state->rt).realtime)
    {
      g_autoptr (GError) error = NULL;
      if (!meta_thread_request_realtime_for_tid (rt_compositor_get_tid (state->rt),
                                                 "Tile-VK", &error))
        g_message ("Tile-VK using normal scheduling: %s", error->message);
    }
  /* Allow virtual and physical cursor/input devices to settle before the
   * one-shot stall. Account for the interval with the monotonic clock. */
  state->stall_after_us = g_get_monotonic_time () + 2 * G_USEC_PER_SEC;
  g_message ("Tile-VK started (compute family %u, independent queue %d, "
             "dedicated family %d, descriptor indexing %d, dynamic rendering %d, sync2 %d, high priority %d)",
             shared->compute_queue_family,
             shared->compute_queue && shared->compute_queue != shared->graphics_queue,
             shared->has_dedicated_async_compute, shared->has_indexing,
             shared->has_dynamic_rendering, shared->has_sync2, shared->has_global_priority);
  return TRUE;
}

static void
on_device_resetting (CoglDriver *driver, ClutterStageView *view)
{
  TileView *state = g_object_get_data (G_OBJECT (view), "mutter-tile-vk");

  g_clear_pointer (&state->rt, rt_compositor_free);
  clutter_stage_view_set_tile_rendering (view, FALSE);
  state->device = VK_NULL_HANDLE;
}

static void
invalidate_subtree (ClutterActor *actor)
{
  ClutterActorIter iter;
  ClutterActor *child;

  clutter_actor_iter_init (&iter, actor);
  while (clutter_actor_iter_next (&iter, &child))
    invalidate_subtree (child);
  clutter_actor_queue_redraw (actor);
}

static void
on_scene_device_restored (CoglDriver *driver, ClutterActor *stage)
{
  invalidate_subtree (stage);
}

static void
on_device_restored (CoglDriver *driver, ClutterStageView *view)
{
  clutter_stage_view_add_redraw_clip (view, NULL);
  clutter_stage_view_schedule_update_now (view);
}

static void
collect_stage_layers (ClutterActor           *actor,
                      const MtkRectangle     *view_layout,
                      float                   scale,
                      ImmutableSceneSnapshot *snapshot)
{
  ClutterActorIter iter;
  ClutterActor *child;

  if (!clutter_actor_is_mapped (actor) ||
      snapshot->layer_count >= TILE_MAX_LAYERS)
    return;

  /* Walk front-to-back (last child first) so Tile-VK binner can early-out. */
  clutter_actor_iter_init (&iter, actor);
  while (clutter_actor_iter_prev (&iter, &child))
    {
      if (snapshot->layer_count >= TILE_MAX_LAYERS)
        break;
      if (!clutter_actor_is_mapped (child))
        continue;

      if (clutter_actor_get_n_children (child) > 0)
        {
          collect_stage_layers (child, view_layout, scale, snapshot);
          continue;
        }

      ClutterActorBox box;
      if (!clutter_actor_get_paint_box (child, &box))
        continue;

      float x1 = (box.x1 - view_layout->x) * scale;
      float y1 = (box.y1 - view_layout->y) * scale;
      float x2 = (box.x2 - view_layout->x) * scale;
      float y2 = (box.y2 - view_layout->y) * scale;
      if (x2 <= 0.0f || y2 <= 0.0f ||
          x1 >= (float) snapshot->viewport_width ||
          y1 >= (float) snapshot->viewport_height)
        continue;

      TileLayerCpuNode *node = &snapshot->layers[snapshot->layer_count++];
      memset (node, 0, sizeof (*node));
      node->surface_id = (uint64_t) (uintptr_t) child;
      node->gpu.dst_rect[0] = x1;
      node->gpu.dst_rect[1] = y1;
      node->gpu.dst_rect[2] = x2 - x1;
      node->gpu.dst_rect[3] = y2 - y1;
      node->gpu.src_uv[2] = 1.0f;
      node->gpu.src_uv[3] = 1.0f;
      node->gpu.opacity = clutter_actor_get_paint_opacity (child) / 255.0f;
      if (node->gpu.opacity >= 0.999f)
        node->gpu.flags = TILE_LAYER_FLAG_OPAQUE;
    }
}

void
meta_tile_vk_publish_view (ClutterActor *stage, ClutterStageView *view, int64_t sequence,
                           const MtkRegion *output_damage)
{
  CoglFramebuffer *fb = clutter_stage_view_get_onscreen (view);
  CoglContext *owner = cogl_framebuffer_get_context (fb);
  TileView *state = g_object_get_data (G_OBJECT (view), "mutter-tile-vk");
  CoglVkSharedContext shared;
  ImmutableSceneSnapshot *snapshot;
  VkResult result;
  uint32_t width = cogl_framebuffer_get_width (fb);
  uint32_t height = cogl_framebuffer_get_height (fb);
  MtkRectangle view_layout;
  float view_scale = clutter_stage_view_get_scale (view);

  clutter_stage_view_get_layout (view, &view_layout);

  if (!state)
    {
      CoglDriver *driver = cogl_context_get_driver (owner);

      if (!g_signal_lookup ("vk-device-resetting", G_OBJECT_TYPE (driver)))
        return;
      state = g_new0 (TileView, 1);
      if (!g_signal_handler_find (driver, G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA,
                                  0, 0, NULL, on_scene_device_restored, stage))
        g_signal_connect_object (driver, "vk-device-restored",
                                 G_CALLBACK (on_scene_device_restored), stage, 0);
      g_signal_connect_object (driver, "vk-device-resetting",
                               G_CALLBACK (on_device_resetting), view, 0);
      g_signal_connect_object (driver, "vk-device-restored",
                               G_CALLBACK (on_device_restored), view, 0);
      state->owner = g_object_ref (owner);
      g_object_set_data_full (G_OBJECT (view), "mutter-tile-vk", state, tile_view_free);
    }
  if (!cogl_vk_get_shared_context (owner, &shared))
    {
      if (state->rt)
        {
          g_clear_pointer (&state->rt, rt_compositor_free);
          clutter_stage_view_set_tile_rendering (view, FALSE);
          g_warning ("Tile-VK stopped consuming snapshots after Cogl device loss");
          clutter_stage_view_add_redraw_clip (view, NULL);
        }
      return;
    }
  if (shared.device != state->device || state->owner != owner)
    {
      g_clear_pointer (&state->rt, rt_compositor_free);
      g_set_object (&state->owner, owner);
      state->device = shared.device;
      state->disabled = !start_worker (state, &shared);
      clutter_stage_view_set_tile_rendering (view, !state->disabled);
    }
  if (state->disabled || !state->rt)
    return;
  result = rt_compositor_get_result (state->rt);
  if (result != VK_SUCCESS)
    {
      g_warning ("Tile-VK worker stopped (%d)", result);
      g_clear_pointer (&state->rt, rt_compositor_free);
      state->disabled = TRUE;
      clutter_stage_view_set_tile_rendering (view, FALSE);
      clutter_stage_view_add_redraw_clip (view, NULL);
      return;
    }

  /* Only publish value data. The current buffer can rotate immediately
   * after this call; no borrowed target view escapes to the worker. */
  snapshot = rt_compositor_begin (state->rt);
  if (!snapshot)
    return;
  snapshot->sequence_id = sequence;
  snapshot->viewport_width = width;
  snapshot->viewport_height = height;
  snapshot->layer_count = 0;
  collect_stage_layers (stage, &view_layout, view_scale, snapshot);
  int n_rects = mtk_region_num_rectangles (output_damage);
  gboolean use_extents = n_rects > G_N_ELEMENTS (snapshot->damage_rects);

  snapshot->damage_rect_count = 0;
  for (int i = 0; i < (use_extents ? 1 : n_rects); i++)
    {
      MtkRectangle rect = use_extents ? mtk_region_get_extents (output_damage) :
                                        mtk_region_get_rectangle (output_damage, i);
      MtkRectangle viewport = { 0, 0, width, height };

      if (mtk_rectangle_intersect (&rect, &viewport, &rect))
        {
          int32_t *dst = snapshot->damage_rects[snapshot->damage_rect_count++];

          dst[0] = rect.x;
          dst[1] = rect.y;
          dst[2] = rect.width;
          dst[3] = rect.height;
        }
    }
  rt_compositor_publish (state->rt, snapshot);
  if (state->stall_ms && g_get_monotonic_time () >= state->stall_after_us)
    {
      RtCompositorStats stats = rt_compositor_get_stats (state->rt);
      gint64 start_us = g_get_monotonic_time ();
      g_usleep ((gulong) state->stall_ms * 1000);
      gint64 end_us = g_get_monotonic_time ();
      RtCompositorStats after = rt_compositor_get_stats (state->rt);
      g_message ("Tile-VK main thread stall %u ms, worker heartbeats +%" G_GUINT64_FORMAT
                 ", consumed %" G_GUINT64_FORMAT " snapshots, sequence %" G_GUINT64_FORMAT
                 ", realtime %d, VkResult %d, monotonic interval [%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT "] us",
                 state->stall_ms, after.heartbeats - stats.heartbeats,
                 after.consumed, after.last_sequence, after.realtime, after.result, start_us, end_us);
      rt_compositor_end_measurement (state->rt);
      state->stall_ms = 0;
      state->measured = TRUE;
    }
}
