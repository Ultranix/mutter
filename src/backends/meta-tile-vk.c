/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "backends/meta-tile-vk.h"
#include "backends/meta-renderer-view.h"
#include "backends/native/meta-thread-private.h"
#ifdef HAVE_NATIVE_BACKEND
#include "backends/native/meta-crtc-kms.h"
#include "backends/native/meta-drm-buffer.h"
#include "backends/native/meta-kms-device-private.h"
#include "backends/native/meta-kms-impl-device.h"
#include "backends/native/meta-kms-plane.h"
#include "backends/native/meta-kms-private.h"
#endif
#ifdef HAVE_WAYLAND
#include "wayland/meta-wayland-buffer.h"
#include "wayland/meta-wayland-dma-buf.h"
#endif
#include "clutter/clutter-mutter.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include "meta/meta-window-actor.h"
#include "rt-engine/rt_compositor.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Lock-free active RT handle for input-thread Late Latching and syncobj bypass. */
static _Atomic (RtCompositor *) g_active_rt = NULL;
static _Atomic uint32_t g_rt_readers = 0;

/* Main-thread-only weak pointer to primary stage view for scanout fb_id lookup. */
static ClutterStageView *g_primary_view = NULL;

static void
detach_global_rt (RtCompositor *rt)
{
  RtCompositor *expected = rt;
  if (rt && atomic_compare_exchange_strong (&g_active_rt, &expected, NULL))
    {
      while (atomic_load_explicit (&g_rt_readers, memory_order_acquire) != 0)
        g_thread_yield ();
    }
}

void
meta_tile_vk_drag_begin (uint64_t surface_id)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    rt_compositor_set_late_latch (rt, surface_id, 0.0f, 0.0f);
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

void
meta_tile_vk_drag_end (void)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    rt_compositor_set_late_latch (rt, 0, 0.0f, 0.0f);
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

void
meta_tile_vk_input_add_delta (float dx, float dy)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    rt_compositor_add_late_latch_delta (rt, dx, dy);
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

void
meta_tile_vk_start_anim (uint64_t    surface_id,
                         const float start_rect[4],
                         const float end_rect[4],
                         float       start_opacity,
                         float       end_opacity,
                         uint64_t    duration_us)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    rt_compositor_start_anim (rt, surface_id, start_rect, end_rect,
                              start_opacity, end_opacity, duration_us);
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

void
meta_tile_vk_cancel_anim (uint64_t surface_id)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    rt_compositor_cancel_anim (rt, surface_id);
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

void
meta_tile_vk_arm_syncobj_bypass (uint64_t surface_id,
                                 uint32_t width,
                                 uint32_t height,
                                 int32_t  dst_x,
                                 int32_t  dst_y,
                                 uint32_t dst_w,
                                 uint32_t dst_h,
                                 int      acquire_eventfd,
                                 uint32_t fb_id,
                                 int      sync_fd)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    {
      rt_compositor_arm_bypass (rt, surface_id, width, height,
                                dst_x, dst_y, dst_w, dst_h,
                                acquire_eventfd, fb_id, sync_fd, NULL);
    }
  else
    {
      if (acquire_eventfd >= 0) close (acquire_eventfd);
      if (sync_fd >= 0) close (sync_fd);
    }
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

#if defined(HAVE_WAYLAND) && defined(HAVE_NATIVE_BACKEND)
static void
unref_scanout_on_main (void *userdata)
{
  g_object_unref (userdata);
}
#endif

void
meta_tile_vk_arm_syncobj_bypass_buffer (uint64_t           surface_id,
                                        MetaWaylandBuffer *buffer,
                                        uint32_t           width,
                                        uint32_t           height,
                                        int32_t            dst_x,
                                        int32_t            dst_y,
                                        uint32_t           dst_w,
                                        uint32_t           dst_h,
                                        int                acquire_eventfd,
                                        int                sync_fd)
{
  uint32_t fb_id = 0;
  TileBufferRef *buf_ref = NULL;

#if defined(HAVE_WAYLAND) && defined(HAVE_NATIVE_BACKEND)
  if (buffer && buffer->type == META_WAYLAND_BUFFER_TYPE_DMA_BUF && g_primary_view)
    {
      CoglFramebuffer *fb = clutter_stage_view_get_onscreen (g_primary_view);
      if (fb && COGL_IS_ONSCREEN (fb))
        {
          graphene_rect_t src_rect = GRAPHENE_RECT_INIT (0.0f, 0.0f,
                                                         (float) width,
                                                         (float) height);
          MtkRectangle dst_rect = { dst_x, dst_y, (int) dst_w, (int) dst_h };
          CoglScanout *scanout =
            meta_wayland_dma_buf_try_acquire_scanout (buffer,
                                                      COGL_ONSCREEN (fb),
                                                      g_primary_view,
                                                      &src_rect,
                                                      &dst_rect);
          if (scanout)
            {
              if (META_IS_DRM_BUFFER (scanout) &&
                  meta_drm_buffer_ensure_fb_id (META_DRM_BUFFER (scanout), NULL))
                {
                  fb_id = meta_drm_buffer_get_fb_id (META_DRM_BUFFER (scanout));
                  if (fb_id != 0)
                    {
                      buf_ref = calloc (1, sizeof (*buf_ref));
                      if (buf_ref)
                        {
                          atomic_init (&buf_ref->ref_count, 1);
                          buf_ref->owner_userdata = scanout;
                          buf_ref->main_thread_destroy_cb = unref_scanout_on_main;
                          scanout = NULL;
                        }
                      else
                        {
                          fb_id = 0;
                        }
                    }
                }
              g_clear_object (&scanout);
            }
        }
    }
#endif

  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    {
      rt_compositor_arm_bypass (rt, surface_id, width, height,
                                dst_x, dst_y, dst_w, dst_h,
                                acquire_eventfd, fb_id, sync_fd, buf_ref);
    }
  else
    {
      if (acquire_eventfd >= 0) close (acquire_eventfd);
      if (sync_fd >= 0) close (sync_fd);
      if (buf_ref)
        {
          if (buf_ref->main_thread_destroy_cb)
            buf_ref->main_thread_destroy_cb (buf_ref->owner_userdata);
          free (buf_ref);
        }
    }
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

void
meta_tile_vk_disarm_syncobj_bypass (uint64_t surface_id)
{
  atomic_fetch_add_explicit (&g_rt_readers, 1, memory_order_acquire);
  RtCompositor *rt = atomic_load_explicit (&g_active_rt, memory_order_acquire);
  if (rt)
    rt_compositor_disarm_bypass (rt, surface_id);
  atomic_fetch_sub_explicit (&g_rt_readers, 1, memory_order_release);
}

typedef struct
{
  CoglContext *owner;
  VkDevice device;
  RtCompositor *rt;
  int kms_fd;
  gboolean kms_target_probed;
  guint stall_ms;
  gint64 stall_after_us;
  gboolean disabled;
  gboolean measured;

  /* Retained flat scene layer table to avoid full ClutterActor tree walks
   * on steady-state frames (invalidated on stage relayout / topology change). */
  TileLayerCpuNode retained_layers[TILE_MAX_LAYERS];
  uint32_t retained_layer_count;
  uint32_t retained_width;
  uint32_t retained_height;
  float retained_scale;
  MtkRectangle retained_layout;
  gboolean retained_valid;
  uint64_t retained_hits;
  uint64_t full_rebuilds;
} TileView;

static void
on_stage_scene_dirty (ClutterActor *stage, gpointer user_data)
{
  TileView *state = g_object_get_data (G_OBJECT (user_data), "mutter-tile-vk");
  if (state)
    state->retained_valid = FALSE;
}

static void
on_stage_actor_changed (ClutterActor *stage, ClutterActor *child, gpointer user_data)
{
  TileView *state = g_object_get_data (G_OBJECT (user_data), "mutter-tile-vk");
  if (state)
    state->retained_valid = FALSE;
}

static void
close_tile_view_kms_fd (TileView *state)
{
  if (state->kms_fd >= 0)
    {
      close (state->kms_fd);
      state->kms_fd = -1;
    }
  state->kms_target_probed = FALSE;
}

#ifdef HAVE_NATIVE_BACKEND
static gpointer
dup_kms_fd_in_impl (MetaThreadImpl  *thread_impl,
                    gpointer         user_data,
                    GError         **error)
{
  MetaKmsDevice *kms_device = user_data;
  MetaKmsImplDevice *impl_device = meta_kms_device_get_impl_device (kms_device);
  int fd = impl_device ? meta_kms_impl_device_get_fd (impl_device) : -1;
  int dup_fd = (fd >= 0) ? fcntl (fd, F_DUPFD_CLOEXEC, 0) : -1;
  return GINT_TO_POINTER (dup_fd);
}

static void
maybe_configure_kms_overlay_target (TileView *state, ClutterStageView *view)
{
  if (state->kms_target_probed || !state->rt)
    return;
  state->kms_target_probed = TRUE;

  if (!META_IS_RENDERER_VIEW (view))
    return;

  MetaCrtc *crtc = meta_renderer_view_get_crtc (META_RENDERER_VIEW (view));
  if (!crtc || !META_IS_CRTC_KMS (crtc))
    return;

  MetaCrtcKms *crtc_kms = META_CRTC_KMS (crtc);
  MetaKmsCrtc *kms_crtc = meta_crtc_kms_get_kms_crtc (crtc_kms);
  if (!kms_crtc)
    return;

  MetaKmsDevice *kms_device = meta_kms_crtc_get_device (kms_crtc);
  MetaKms *kms = kms_device ? meta_kms_device_get_kms (kms_device) : NULL;
  if (!kms)
    return;

  int dup_fd = GPOINTER_TO_INT (meta_kms_run_impl_task_sync (kms,
                                                             dup_kms_fd_in_impl,
                                                             kms_device,
                                                             NULL));
  if (dup_fd < 0)
    return;

  state->kms_fd = dup_fd;
  uint32_t crtc_id = meta_kms_crtc_get_id (kms_crtc);
  uint32_t armed_count = 0;

  MetaKmsPlane *assigned = meta_crtc_kms_get_assigned_overlay_plane (crtc_kms);
  if (assigned &&
      rt_compositor_add_kms_overlay_plane (state->rt, state->kms_fd, crtc_id,
                                           meta_kms_plane_get_id (assigned)))
    armed_count++;

  for (GList *l = meta_kms_device_get_planes (kms_device); l; l = l->next)
    {
      MetaKmsPlane *plane = l->data;
      if (meta_kms_plane_get_plane_type (plane) == META_KMS_PLANE_TYPE_OVERLAY &&
          meta_kms_plane_is_usable_with (plane, kms_crtc))
        {
          if (rt_compositor_add_kms_overlay_plane (state->rt, state->kms_fd, crtc_id,
                                                   meta_kms_plane_get_id (plane)))
            armed_count++;
        }
    }

  if (armed_count > 0)
    {
      g_message ("Tile-VK RT KMS direct-flip overlay pool armed (crtc=%u planes=%u)",
                 crtc_id, armed_count);
    }
}
#endif

static void
tile_view_free (gpointer data)
{
  TileView *state = data;

  detach_global_rt (state->rt);
  g_clear_pointer (&state->rt, rt_compositor_free);
  close_tile_view_kms_fd (state);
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
  atomic_store_explicit (&g_active_rt, state->rt, memory_order_release);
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

  detach_global_rt (state->rt);
  g_clear_pointer (&state->rt, rt_compositor_free);
  close_tile_view_kms_fd (state);
  clutter_stage_view_set_tile_rendering (view, FALSE);
  state->device = VK_NULL_HANDLE;
  state->retained_valid = FALSE;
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
                      uint64_t                owner_id,
                      const MtkRectangle     *view_layout,
                      float                   scale,
                      uint32_t                viewport_width,
                      uint32_t                viewport_height,
                      TileLayerCpuNode       *out_layers,
                      uint32_t               *out_count)
{
  ClutterActorIter iter;
  ClutterActor *child;

  if (!clutter_actor_is_mapped (actor) || *out_count >= TILE_MAX_LAYERS)
    return;

  /* Walk front-to-back (last child first) so Tile-VK binner can early-out. */
  clutter_actor_iter_init (&iter, actor);
  while (clutter_actor_iter_prev (&iter, &child))
    {
      if (*out_count >= TILE_MAX_LAYERS)
        break;
      if (!clutter_actor_is_mapped (child))
        continue;

      uint64_t child_owner_id = META_IS_WINDOW_ACTOR (child)
        ? (uint64_t) (uintptr_t) child
        : owner_id;

      if (clutter_actor_get_n_children (child) > 0)
        {
          collect_stage_layers (child, child_owner_id, view_layout, scale,
                                viewport_width, viewport_height,
                                out_layers, out_count);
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
          x1 >= (float) viewport_width ||
          y1 >= (float) viewport_height)
        continue;

      TileLayerCpuNode *node = &out_layers[(*out_count)++];
      memset (node, 0, sizeof (*node));
      node->surface_id = child_owner_id ? child_owner_id : (uint64_t) (uintptr_t) child;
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

  if (!g_primary_view)
    {
      g_primary_view = view;
      g_object_add_weak_pointer (G_OBJECT (view), (gpointer *) &g_primary_view);
    }

  if (!state)
    {
      CoglDriver *driver = cogl_context_get_driver (owner);

      if (!g_signal_lookup ("vk-device-resetting", G_OBJECT_TYPE (driver)))
        return;
      state = g_new0 (TileView, 1);
      state->kms_fd = -1;
      if (!g_signal_handler_find (driver, G_SIGNAL_MATCH_FUNC | G_SIGNAL_MATCH_DATA,
                                  0, 0, NULL, on_scene_device_restored, stage))
        g_signal_connect_object (driver, "vk-device-restored",
                                 G_CALLBACK (on_scene_device_restored), stage, 0);
      g_signal_connect_object (driver, "vk-device-resetting",
                               G_CALLBACK (on_device_resetting), view, 0);
      g_signal_connect_object (driver, "vk-device-restored",
                               G_CALLBACK (on_device_restored), view, 0);
      g_signal_connect_object (stage, "queue-relayout",
                               G_CALLBACK (on_stage_scene_dirty), view, 0);
      g_signal_connect_object (stage, "actor-added",
                               G_CALLBACK (on_stage_actor_changed), view, 0);
      g_signal_connect_object (stage, "actor-removed",
                               G_CALLBACK (on_stage_actor_changed), view, 0);
      state->owner = g_object_ref (owner);
      g_object_set_data_full (G_OBJECT (view), "mutter-tile-vk", state, tile_view_free);
    }
  if (!cogl_vk_get_shared_context (owner, &shared))
    {
      if (state->rt)
        {
          detach_global_rt (state->rt);
          g_clear_pointer (&state->rt, rt_compositor_free);
          close_tile_view_kms_fd (state);
          clutter_stage_view_set_tile_rendering (view, FALSE);
          g_warning ("Tile-VK stopped consuming snapshots after Cogl device loss");
          clutter_stage_view_add_redraw_clip (view, NULL);
        }
      return;
    }
  if (shared.device != state->device || state->owner != owner)
    {
      detach_global_rt (state->rt);
      g_clear_pointer (&state->rt, rt_compositor_free);
      close_tile_view_kms_fd (state);
      g_set_object (&state->owner, owner);
      state->device = shared.device;
      state->disabled = !start_worker (state, &shared);
      clutter_stage_view_set_tile_rendering (view, !state->disabled);
    }
  if (state->disabled || !state->rt)
    return;
#ifdef HAVE_NATIVE_BACKEND
  maybe_configure_kms_overlay_target (state, view);
#endif
  result = rt_compositor_get_result (state->rt);
  if (result != VK_SUCCESS)
    {
      g_warning ("Tile-VK worker stopped (%d)", result);
      detach_global_rt (state->rt);
      g_clear_pointer (&state->rt, rt_compositor_free);
      close_tile_view_kms_fd (state);
      state->disabled = TRUE;
      clutter_stage_view_set_tile_rendering (view, FALSE);
      clutter_stage_view_add_redraw_clip (view, NULL);
      return;
    }

  /* Reuse retained flat layer table on steady-state frames; rebuild only when
   * stage topology/layout or viewport geometry changed. */
  if (!state->retained_valid ||
      state->retained_width != width ||
      state->retained_height != height ||
      state->retained_scale != view_scale ||
      state->retained_layout.x != view_layout.x ||
      state->retained_layout.y != view_layout.y ||
      state->retained_layout.width != view_layout.width ||
      state->retained_layout.height != view_layout.height)
    {
      state->retained_layer_count = 0;
      collect_stage_layers (stage, 0, &view_layout, view_scale, width, height,
                            state->retained_layers, &state->retained_layer_count);
      state->retained_width = width;
      state->retained_height = height;
      state->retained_scale = view_scale;
      state->retained_layout = view_layout;
      state->retained_valid = TRUE;
      state->full_rebuilds++;
    }
  else
    {
      state->retained_hits++;
    }

  /* Only publish value data. The current buffer can rotate immediately
   * after this call; no borrowed target view escapes to the worker. */
  snapshot = rt_compositor_begin (state->rt);
  if (!snapshot)
    return;
  snapshot->sequence_id = sequence;
  snapshot->viewport_width = width;
  snapshot->viewport_height = height;
  snapshot->layer_count = state->retained_layer_count;
  if (snapshot->layer_count > 0)
    memcpy (snapshot->layers, state->retained_layers,
            snapshot->layer_count * sizeof (TileLayerCpuNode));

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
                 ", retained_hits %" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT
                 ", realtime %d, VkResult %d, monotonic interval [%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT "] us",
                 state->stall_ms, after.heartbeats - stats.heartbeats,
                 after.consumed, after.last_sequence,
                 state->retained_hits, state->full_rebuilds,
                 after.realtime, after.result, start_us, end_us);
      rt_compositor_end_measurement (state->rt);
      state->stall_ms = 0;
      state->measured = TRUE;
    }
}
