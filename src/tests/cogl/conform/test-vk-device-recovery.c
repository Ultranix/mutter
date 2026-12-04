/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"

#include "cogl/cogl.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include "tests/cogl-test-utils.h"
#include "rt-engine/rt_compositor.h"

typedef struct
{
  GThread *owner;
  unsigned int destroyed;
} RecycleCounter;

static void
count_release (void *data)
{
  RecycleCounter *counter = data;

  g_assert_true (g_thread_self () == counter->owner);
  counter->destroyed++;
}

static void
test_snapshot_handoff (void)
{
  CoglVkSharedContext shared;
  RtCompositor *rt;
  RecycleCounter counter = { .owner = g_thread_self () };
  const unsigned int publications = 250;

  g_assert_true (cogl_vk_get_shared_context (test_ctx, &shared));
  if (!shared.has_indexing || !shared.has_sync2 || !shared.has_dynamic_rendering)
    {
      g_test_skip ("Tile Vulkan capabilities unavailable");
      return;
    }
  TileVkDevice device = {
    .physical_device = shared.physical_device,
    .update_after_bind = shared.has_update_after_bind,
    .device = shared.device,
    .graphics_family = shared.graphics_queue_family,
    .graphics_queue = shared.graphics_queue,
    .begin_rendering = shared.begin_rendering,
    .end_rendering = shared.end_rendering,
    .submit2 = shared.submit2,
    .barrier2 = shared.barrier2,
  };
  g_assert_cmpint (rt_compositor_new (&device, false, false, &rt), ==, VK_SUCCESS);
  for (unsigned int i = 0; i < publications; i++)
    {
      ImmutableSceneSnapshot *packet = rt_compositor_begin (rt);
      TileBufferRef *ref = calloc (1, sizeof *ref);

      g_assert_nonnull (packet);
      g_assert_nonnull (ref);
      atomic_init (&ref->ref_count, TILE_MAX_LAYERS);
      ref->owner_userdata = &counter;
      ref->main_thread_destroy_cb = count_release;
      packet->sequence_id = i + 1;
      packet->layer_count = TILE_MAX_LAYERS;
      for (unsigned int j = 0; j < TILE_MAX_LAYERS; j++)
        packet->layers[j].buf_ref = ref;
      rt_compositor_publish (rt, packet);
    }

  gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (rt_compositor_get_stats (rt).last_sequence != publications &&
         g_get_monotonic_time () < deadline)
    g_usleep (1000);
  g_assert_cmpuint (rt_compositor_get_stats (rt).last_sequence, ==, publications);
  rt_compositor_free (rt);
  g_assert_cmpuint (counter.destroyed, ==, publications);
}

static void
test_device_recovery (void)
{
  const uint8_t pixels[] = { 17, 33, 201, 255, 8, 30, 67, 255 };
  const uint8_t replacement[] = { 92, 180, 29, 255 };
  uint8_t expected[sizeof pixels], result[sizeof pixels];
  g_autoptr (CoglTexture) texture = NULL;
  g_autoptr (CoglAttributeBuffer) buffer = NULL;
  g_autoptr (CoglPipeline) pipeline = cogl_pipeline_new (test_ctx);
  g_autoptr (GError) error = NULL;

  texture = cogl_texture_2d_new_from_data (test_ctx, 2, 1,
                                            COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                                            sizeof pixels, pixels, &error);
  g_assert_no_error (error);
  g_assert_nonnull (texture);
  g_assert_true (cogl_texture_set_region (texture, 0, 0, 1, 0, 1, 1, 1, 1,
                                          COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                                          sizeof replacement, replacement));
  memcpy (expected, pixels, sizeof pixels);
  memcpy (expected + 4, replacement, sizeof replacement);

  buffer = cogl_attribute_buffer_new (test_ctx, sizeof pixels, pixels);
  g_assert_true (cogl_buffer_set_data (COGL_BUFFER (buffer), 4,
                                       replacement, sizeof replacement));
  cogl_pipeline_set_layer_texture (pipeline, 0, texture);
  cogl_pipeline_set_layer_filters (pipeline, 0, COGL_PIPELINE_FILTER_NEAREST,
                                   COGL_PIPELINE_FILTER_NEAREST);
  cogl_framebuffer_orthographic (test_fb, 0, 0, cogl_framebuffer_get_width (test_fb),
                                 cogl_framebuffer_get_height (test_fb), -1, 1);

  for (int iteration = 0; iteration < 3; iteration++)
    {
      CoglVkSharedContext before, after;
      uint8_t *mapped;

      g_assert_true (cogl_vk_get_shared_context (test_ctx, &before));
      cogl_framebuffer_draw_rectangle (test_fb, pipeline, 0, 0, 32, 16);
      test_utils_check_pixel (test_fb, 4, 4, 0x1121c9ff);
      test_utils_check_pixel (test_fb, 24, 4, 0x5cb41dff);
      cogl_texture_get_data (texture, COGL_PIXEL_FORMAT_RGBA_8888_PRE, 0, result);
      g_assert_cmpmem (result, sizeof result, expected, sizeof expected);
      mapped = cogl_buffer_map_range (COGL_BUFFER (buffer), 0, sizeof pixels,
                                      COGL_BUFFER_ACCESS_READ, 0, &error);
      g_assert_no_error (error);
      g_assert_cmpmem (mapped, sizeof pixels, expected, sizeof expected);
      if (iteration != 1)
        cogl_buffer_unmap (COGL_BUFFER (buffer));

      if (iteration == 2)
        break;
      cogl_vk_report_device_loss (test_ctx);
      cogl_vk_report_device_loss (test_ctx);
      g_assert_false (cogl_vk_get_shared_context (test_ctx, &after));
      if (iteration == 1)
        {
          /* The owner must keep the mapped address valid until unmap. */
          g_main_context_iteration (NULL, FALSE);
          g_assert_false (cogl_vk_get_shared_context (test_ctx, &after));
          g_assert_cmpmem (mapped, sizeof pixels, expected, sizeof expected);
          cogl_buffer_unmap (COGL_BUFFER (buffer));
        }
      gint64 deadline = g_get_monotonic_time () + 5 * G_USEC_PER_SEC;
      while (!cogl_vk_get_shared_context (test_ctx, &after) &&
             g_get_monotonic_time () < deadline)
        {
          g_main_context_iteration (NULL, FALSE);
          g_usleep (1000);
        }
      g_assert_nonnull (after.device);
      g_assert_true (before.device != after.device);
    }
}

COGL_TEST_SUITE (
  g_test_add_func ("/vk/device-recovery", test_device_recovery);
  g_test_add_func ("/vk/snapshot-handoff", test_snapshot_handoff);
)
