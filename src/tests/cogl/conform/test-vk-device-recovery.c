/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"

#include "cogl/cogl.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include "tests/cogl-test-utils.h"
#include "rt-engine/rt_compositor.h"

#include <sys/eventfd.h>
#include <unistd.h>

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

typedef struct
{
  RtCompositor *rt;
  int bypass_signal_fd;
} M5HelperCtx;

static gpointer
m5_input_and_gpu_helper (gpointer data)
{
  M5HelperCtx *ctx = data;

  for (int i = 0; i < 6; i++)
    {
      g_usleep (5000);
      rt_compositor_add_late_latch_delta (ctx->rt, 4.0f, 2.0f);
      if (i == 3 && ctx->bypass_signal_fd >= 0)
        {
          uint64_t one = 1;
          ssize_t r = write (ctx->bypass_signal_fd, &one, sizeof (one));
          (void) r;
        }
    }
  return NULL;
}

static void
test_m5_stall_immunity (void)
{
  CoglVkSharedContext shared;
  RtCompositor *rt;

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

  /* Publish one base snapshot so RT thread holds an active geometry copy. */
  ImmutableSceneSnapshot *packet = rt_compositor_begin (rt);
  g_assert_nonnull (packet);
  packet->sequence_id = 1;
  packet->viewport_width = 1920;
  packet->viewport_height = 1080;
  packet->layer_count = 1;
  packet->layers[0].surface_id = 0x1234;
  packet->layers[0].gpu.dst_rect[0] = 100.0f;
  packet->layers[0].gpu.dst_rect[1] = 100.0f;
  packet->layers[0].gpu.dst_rect[2] = 800.0f;
  packet->layers[0].gpu.dst_rect[3] = 600.0f;
  packet->layers[0].gpu.opacity = 1.0f;
  packet->layers[0].gpu.flags = TILE_LAYER_FLAG_OPAQUE;
  rt_compositor_publish (rt, packet);

  gint64 deadline = g_get_monotonic_time () + G_USEC_PER_SEC;
  while (rt_compositor_get_stats (rt).last_sequence != 1 &&
         g_get_monotonic_time () < deadline)
    g_usleep (1000);
  g_assert_cmpuint (rt_compositor_get_stats (rt).last_sequence, ==, 1);

  /* Arm Late Latching for dragged window 0x1234. */
  rt_compositor_set_late_latch (rt, 0x1234, 0.0f, 0.0f);

  /* Start an autonomous 40ms RT-thread animation on surface 0x1234. */
  const float anim_start[4] = { 100.0f, 100.0f, 800.0f, 600.0f };
  const float anim_end[4] = { 300.0f, 200.0f, 960.0f, 720.0f };
  g_assert_true (rt_compositor_start_anim (rt, 0x1234, anim_start, anim_end,
                                           0.5f, 1.0f, 40000));

  /* Verify KMS commit arbitration guard. */
  g_assert_false (rt_present_is_kms_busy ());
  rt_present_kms_commit_begin ();
  g_assert_true (rt_present_is_kms_busy ());
  rt_present_kms_commit_end ();
  g_assert_false (rt_present_is_kms_busy ());

  /* Promote surface 0x5678 into commit bypass (3 stable commits). */
  int efd = eventfd (0, EFD_NONBLOCK | EFD_CLOEXEC);
  g_assert_cmpint (efd, >=, 0);
  for (int c = 0; c < 3; c++)
    {
      int dup_fd = dup (efd);
      g_assert_cmpint (dup_fd, >=, 0);
      bool promoted =
        rt_compositor_arm_bypass (rt, 0x5678, 1280, 720, 0, 0, 1280, 720,
                                  dup_fd, 0, -1, NULL);
      if (c == 2)
        g_assert_true (promoted);
    }

  /* Simulate a 50ms main-thread GJS GC stall while input, anims & GPU fire asynchronously. */
  M5HelperCtx helper = { .rt = rt, .bypass_signal_fd = efd };
  GThread *t = g_thread_new ("m5-helper", m5_input_and_gpu_helper, &helper);
  g_usleep (50000);
  g_thread_join (t);

  /* Allow RT worker a few ms to process the final wake. */
  g_usleep (10000);
  RtCompositorStats stats = rt_compositor_get_stats (rt);
  g_assert_cmpuint (stats.late_latch_frames, >=, 1);
  g_assert_cmpuint (stats.bypass_delivered, >=, 1);
  g_assert_cmpuint (stats.rt_anim_frames, >=, 2);

  rt_compositor_cancel_anim (rt, 0x1234);
  rt_compositor_disarm_bypass (rt, 0x5678);
  rt_compositor_set_late_latch (rt, 0, 0.0f, 0.0f);
  close (efd);
  rt_compositor_free (rt);
}

COGL_TEST_SUITE (
  g_test_add_func ("/vk/device-recovery", test_device_recovery);
  g_test_add_func ("/vk/snapshot-handoff", test_snapshot_handoff);
  g_test_add_func ("/vk/m5-stall-immunity", test_m5_stall_immunity);
)
