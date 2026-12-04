/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"

#include "cogl/cogl.h"
#include "cogl/driver/vk/cogl-driver-vk-private.h"
#include "tests/cogl-test-utils.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include <math.h>

static void
test_tile_composite (void)
{
  CoglDriverVk *driver = (CoglDriverVk *) cogl_context_get_driver (test_ctx);
  CoglVkDevice *dev = driver->vk_device;
  const uint8_t pixels[] = { 20, 40, 60, 255, 36, 72, 96, 255 };
  g_autoptr (CoglTexture) texture = cogl_texture_2d_new_from_data (
    test_ctx, 2, 1, COGL_PIXEL_FORMAT_RGBA_8888_PRE, 8, pixels, NULL);
  g_autoptr (CoglPipeline) image = cogl_pipeline_new (test_ctx);
  g_autoptr (CoglPipeline) red = cogl_pipeline_new (test_ctx);

  if (!dev->has_descriptor_indexing || !dev->has_dynamic_rendering)
    {
      g_test_skip ("No dynamic rendering or sampled image indexing");
      return;
    }
  cogl_pipeline_set_layer_texture (image, 0, texture);
  cogl_pipeline_set_layer_filters (image, 0, COGL_PIPELINE_FILTER_NEAREST, COGL_PIPELINE_FILTER_NEAREST);
  CoglColor color;
  cogl_color_init_from_4f (&color, 128.0f/255, 0, 0, 128.0f/255);
  cogl_pipeline_set_color (red, &color);
  cogl_framebuffer_orthographic (test_fb, 0, 0, cogl_framebuffer_get_width (test_fb),
                                 cogl_framebuffer_get_height (test_fb), -1, 1);
  cogl_framebuffer_clear4f (test_fb, COGL_BUFFER_BIT_COLOR, 0, 0, 1, 1);
  uint64_t before = dev->tile_draws;
  cogl_framebuffer_draw_rectangle (test_fb, image, 0, 0, 96, 64);
  cogl_framebuffer_draw_rectangle (test_fb, red, 32, 16, 96, 64);
  cogl_framebuffer_finish (test_fb);
  g_assert_cmpuint (dev->tile_draws, ==, before + 1);
  test_utils_check_pixel (test_fb, 1, 1, 0x14283cff);
  test_utils_check_pixel (test_fb, 56, 4, 0x244860ff);
  test_utils_check_pixel (test_fb, 63, 32, 0x922430ff);
  test_utils_check_pixel (test_fb, 98, 32, 0x0000ffff);
}

static void
test_tile_linear_float (void)
{
  CoglDriverVk *driver = (CoglDriverVk *) cogl_context_get_driver (test_ctx);
  CoglVkDevice *dev = driver->vk_device;
  g_autoptr (CoglTexture) target = cogl_texture_2d_new_with_format (
    test_ctx, 64, 32, COGL_PIXEL_FORMAT_RGBA_FP_16161616_PRE);
  g_autoptr (CoglOffscreen) offscreen = cogl_offscreen_new_with_texture (target);
  CoglFramebuffer *fb = COGL_FRAMEBUFFER (offscreen);
  g_autoptr (CoglPipeline) pipeline = cogl_pipeline_new (test_ctx);
  CoglColor color;
  float pixel[4];

  if (!dev->has_descriptor_indexing || !dev->has_dynamic_rendering ||
      !cogl_framebuffer_allocate (fb, NULL))
    {
      g_test_skip ("Requires floating point attachment and tile rendering");
      return;
    }
  cogl_framebuffer_orthographic (fb, 0, 0, 64, 32, -1, 1);
  cogl_framebuffer_clear4f (fb, COGL_BUFFER_BIT_COLOR, 6.f, 0, 0, 1);
  cogl_color_init_from_4f (&color, 0, 0.25f, 0, 0.25f);
  cogl_pipeline_set_color (pipeline, &color);

  uint64_t before = dev->tile_draws;
  cogl_framebuffer_draw_rectangle (fb, pipeline, 0, 0, 48, 32);
  cogl_framebuffer_draw_rectangle (fb, pipeline, 16, 0, 64, 32);
  cogl_framebuffer_finish (fb);
  g_assert_cmpuint (dev->tile_draws, ==, before + 1);
  g_assert_true (cogl_framebuffer_read_pixels (fb, 24, 8, 1, 1,
                                               COGL_PIXEL_FORMAT_RGBA_FP_32323232_PRE,
                                               (uint8_t *) pixel));
  g_assert_cmpfloat_with_epsilon (pixel[0], 6.f * 0.75f * 0.75f, 0.03f);
  g_assert_cmpfloat_with_epsilon (pixel[1], 1.f - 0.75f * 0.75f, 0.01f);
  g_assert_cmpfloat_with_epsilon (pixel[3], 1.f, 0.001f);
}

static void
test_tile_blur (void)
{
  enum { width = 37, height = 21 };
  uint8_t input[height][width][4], output[height][width][4];
  CoglDriverVk *driver = (CoglDriverVk *) cogl_context_get_driver (test_ctx);
  if (!driver->vk_device->has_descriptor_indexing ||
      !driver->vk_device->graphics_supports_compute)
    {
      g_test_skip ("Requires a graphics queue with compute support and tile rendering");
      return;
    }
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++)
      {
        input[y][x][0] = x > 15 && y > 8 ? 240 : 20;
        input[y][x][1] = y * 5;
        input[y][x][2] = x * 3;
        input[y][x][3] = 255;
      }
  g_autoptr (CoglTexture) source = cogl_texture_2d_new_from_data (
    test_ctx, width, height, COGL_PIXEL_FORMAT_RGBA_8888_PRE, width * 4, &input[0][0][0], NULL);
  g_autoptr (CoglTexture) destination = cogl_texture_2d_new_with_format (
    test_ctx, width, height, COGL_PIXEL_FORMAT_RGBA_8888_PRE);
  cogl_vk_texture_hint_blur_target (destination);
  g_assert_true (cogl_vk_try_blur (source, destination, 1.f));
  cogl_framebuffer_finish (test_fb);
  g_assert_cmpint (cogl_texture_get_data (destination, COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                                          width * 4, &output[0][0][0]), >, 0);
  for (int y = 0; y < height; y++)
    for (int x = 0; x < width; x++)
      {
        double total = 0, sum[3] = { 0 };
        for (int j = -4; j <= 4; j++)
          for (int i = -4; i <= 4; i++)
            {
              double w = exp (-0.5 * (i * i + j * j));
              const uint8_t *pixel = input[CLAMP (y+j, 0, height-1)][CLAMP (x+i, 0, width-1)];
              for (int k = 0; k < 3; k++)
                sum[k] += w * pixel[k];
              total += w;
            }
        for (int k = 0; k < 3; k++)
          g_assert_cmpfloat_with_epsilon (output[y][x][k], sum[k] / total, 1.1);
        g_assert_cmpint (output[y][x][3], ==, 255);
      }
}

static void
test_tile_replace (void)
{
  CoglDriverVk *driver = (CoglDriverVk *) cogl_context_get_driver (test_ctx);
  CoglVkDevice *dev = driver->vk_device;
  if (!dev->dual_source_blend || !dev->has_descriptor_indexing || !dev->has_dynamic_rendering)
    {
      g_test_skip ("Requires dual source blend and tile rendering");
      return;
    }
  uint8_t pixel[4] = { 16, 64, 32, 128 };
  g_autoptr (CoglTexture) source = cogl_texture_2d_new_from_data (
    test_ctx, 1, 1, COGL_PIXEL_FORMAT_RGBA_8888_PRE, 4, pixel, NULL);
  g_autoptr (CoglPipeline) replace = cogl_pipeline_new (test_ctx);
  g_autoptr (CoglPipeline) over = cogl_pipeline_new (test_ctx);
  CoglColor color;
  cogl_pipeline_set_layer_texture (replace, 0, source);
  cogl_pipeline_set_layer_combine (replace, 0, "RGBA = REPLACE (TEXTURE)", NULL);
  cogl_pipeline_set_blend (replace, "RGBA = ADD (SRC_COLOR, 0)", NULL);
  cogl_color_init_from_4f (&color, 0.5, 0, 0, 0.5);
  cogl_pipeline_set_color (over, &color);
  cogl_framebuffer_orthographic (test_fb, 0, 0, cogl_framebuffer_get_width (test_fb),
                                 cogl_framebuffer_get_height (test_fb), -1, 1);
  cogl_framebuffer_clear4f (test_fb, COGL_BUFFER_BIT_COLOR, 0, 0, 1, 1);
  uint64_t before = dev->tile_draws;
  cogl_framebuffer_draw_rectangle (test_fb, replace, 0, 0, 64, 32);
  cogl_framebuffer_draw_rectangle (test_fb, over, 32, 0, 96, 32);
  cogl_framebuffer_finish (test_fb);
  g_assert_cmpuint (dev->tile_draws, ==, before + 1);
  uint8_t readback[4];
  g_assert_true (cogl_framebuffer_read_pixels (test_fb, 16, 16, 1, 1,
                                               COGL_PIXEL_FORMAT_RGBA_8888_PRE, readback));
  g_assert_cmpmem (pixel, sizeof pixel, readback, sizeof readback);
  test_utils_check_pixel (test_fb, 16, 16, 0x10402080);
  test_utils_check_pixel (test_fb, 48, 16, 0x882010c0);
  test_utils_check_pixel (test_fb, 80, 16, 0x80007fff);
}

static void
test_tile_shm_upload (void)
{
  enum { width = 13, height = 9 };
  uint8_t pixels[height][width][4] = { 0 };
  uint8_t output[height][width][4];
  g_autoptr (CoglBitmap) bitmap = cogl_bitmap_new_for_data (
    test_ctx, width, height, COGL_PIXEL_FORMAT_RGBA_8888_PRE, width * 4, &pixels[0][0][0]);
  g_autoptr (CoglTexture) texture = cogl_texture_2d_new_from_bitmap (bitmap);

  cogl_vk_texture_hint_streaming_upload (texture);
  g_assert_true (cogl_texture_allocate (texture, NULL));
  for (int row = 0; row < height; row++)
    {
      memset (pixels[row], 10*(row+1), sizeof (pixels[row]));
      g_assert_true (cogl_texture_set_region (texture, 0, row, 0, row, width, 1,
                                              width, height, COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                                              width * 4, &pixels[0][0][0]));
    }
  g_assert_cmpint (cogl_texture_get_data (texture, COGL_PIXEL_FORMAT_RGBA_8888_PRE,
                                          width * 4, &output[0][0][0]), >, 0);
  g_assert_cmpmem (output, sizeof output, pixels, sizeof pixels);
}

static void
test_tile_mixed_journal (void)
{
  CoglDriverVk *driver = (CoglDriverVk *) cogl_context_get_driver (test_ctx);
  CoglVkDevice *dev = driver->vk_device;
  if (!dev->has_descriptor_indexing || !dev->has_dynamic_rendering)
    {
      g_test_skip ("Requires tile rendering");
      return;
    }
  g_autoptr (CoglPipeline) background = cogl_pipeline_new (test_ctx);
  g_autoptr (CoglSnippet) snippet = cogl_snippet_new (COGL_SNIPPET_HOOK_FRAGMENT, NULL,
    "cogl_color_out = vec4(0.0, 0.0, 1.0, 1.0);");
  cogl_pipeline_add_snippet (background, snippet);
  g_autoptr (CoglPipeline) red = cogl_pipeline_new (test_ctx);
  CoglColor color;
  cogl_color_init_from_4f (&color, 0.5, 0, 0, 0.5);
  cogl_pipeline_set_color (red, &color);
  const MtkRectangle rects[] = { { 5, 4, 36, 24 }, { 53, 4, 36, 24 } };
  g_autoptr (MtkRegion) region = mtk_region_create_rectangles (rects, G_N_ELEMENTS (rects));
  cogl_framebuffer_orthographic (test_fb, 0, 0, cogl_framebuffer_get_width (test_fb),
                                 cogl_framebuffer_get_height (test_fb), -1, 1);
  cogl_framebuffer_clear4f (test_fb, COGL_BUFFER_BIT_COLOR, 0, 1, 0, 1);
  uint64_t before = dev->tile_draws;
  cogl_framebuffer_draw_rectangle (test_fb, background, 0, 0, 96, 32);
  cogl_framebuffer_push_region_clip (test_fb, region);
  cogl_framebuffer_draw_rectangle (test_fb, red, 0, 0, 64, 32);
  cogl_framebuffer_draw_rectangle (test_fb, red, 32, 0, 96, 32);
  cogl_framebuffer_pop_clip (test_fb);
  cogl_framebuffer_finish (test_fb);
  g_assert_cmpuint (dev->tile_draws, ==, before + 1);
  test_utils_check_pixel (test_fb, 24, 16, 0x80007fff);
  test_utils_check_pixel (test_fb, 37, 16, 0xc0003fff);
  test_utils_check_pixel (test_fb, 48, 16, 0x0000ffff);
  test_utils_check_pixel (test_fb, 75, 16, 0x80007fff);
  test_utils_check_pixel (test_fb, 100, 16, 0x00ff00ff);
}

static void
test_tile_subpixel_and_reuse (void)
{
  CoglDriverVk *driver = (CoglDriverVk *) cogl_context_get_driver (test_ctx);
  CoglVkDevice *dev = driver->vk_device;
  g_autoptr (CoglPipeline) red = cogl_pipeline_new (test_ctx);
  g_autoptr (CoglPipeline) green = cogl_pipeline_new (test_ctx);
  CoglColor color;

  if (!dev->has_descriptor_indexing || !dev->has_dynamic_rendering)
    {
      g_test_skip ("Requires tile rendering");
      return;
    }

  cogl_color_init_from_4f (&color, 1.0f, 0.0f, 0.0f, 1.0f);
  cogl_pipeline_set_color (red, &color);
  cogl_color_init_from_4f (&color, 0.0f, 0.5f, 0.0f, 0.5f);
  cogl_pipeline_set_color (green, &color);

  cogl_framebuffer_orthographic (test_fb, 0, 0, cogl_framebuffer_get_width (test_fb),
                                 cogl_framebuffer_get_height (test_fb), -1, 1);
  /* Repeated submissions exercise persistent ring slot & descriptor reuse. */
  uint64_t before = dev->tile_draws;
  for (int iter = 0; iter < 8; iter++)
    {
      cogl_framebuffer_clear4f (test_fb, COGL_BUFFER_BIT_COLOR, 0, 0, 1, 1);
      cogl_framebuffer_draw_rectangle (test_fb, red, 0.25f, 0.25f, 64.75f, 32.75f);
      cogl_framebuffer_draw_rectangle (test_fb, green, 16.5f, 4.5f, 48.5f, 28.5f);
      cogl_framebuffer_finish (test_fb);
    }
  g_assert_cmpuint (dev->tile_draws, ==, before + 8);
  test_utils_check_pixel (test_fb, 8, 8, 0xff0000ff);
  test_utils_check_pixel (test_fb, 32, 16, 0x808000ff);
}

COGL_TEST_SUITE (
  g_test_add_func ("/vk/tile-mixed-journal", test_tile_mixed_journal);
  g_test_add_func ("/vk/tile-subpixel-and-reuse", test_tile_subpixel_and_reuse);
  g_test_add_func ("/vk/tile-replace", test_tile_replace);
  g_test_add_func ("/vk/tile-shm-upload", test_tile_shm_upload);
  g_test_add_func ("/vk/tile-composite", test_tile_composite);
  g_test_add_func ("/vk/tile-blur", test_tile_blur);
  g_test_add_func ("/vk/tile-linear-float", test_tile_linear_float);
)
