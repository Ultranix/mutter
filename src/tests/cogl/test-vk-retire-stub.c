/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The isolated pass/fence tests have no image cache, one-shot uploader
 * or profiler. Image retirement itself is exercised by the low-level suite. */
#include "config.h"
#include "cogl/driver/vk/cogl-image-vk-private.h"

void
cogl_vk_image_destroy_now (CoglVkImage *image)
{
  g_assert_null (image);
}

void
cogl_vk_image_pool_schedule (CoglVkDevice *device)
{
  g_assert_null (device->image_gc_source);
}

gboolean
cogl_vk_device_reap_oneshots (CoglVkDevice *device)
{
  g_assert_null (device->oneshot_pending);
  return FALSE;
}

void
cogl_vk_device_gpu_trace_note_submit (CoglVkDevice *device, int begin,
                                      int end, VkSemaphore timeline,
                                      uint64_t point)
{
  g_assert_null (device->gpu_trace);
}
