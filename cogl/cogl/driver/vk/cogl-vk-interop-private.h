/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef COGL_COMPILATION
#include "cogl/cogl-types.h"
#include "cogl/cogl-macros.h"
#else
#include "cogl/cogl.h"
#endif
#include <stdbool.h>
#include <vulkan/vulkan.h>

/* All queries run on the Cogl owner thread. Handles are borrowed until the
 * corresponding device, texture storage or current framebuffer is replaced.
 * The caller must retain the owner and synchronize GPU access separately. */
typedef struct
{
  VkInstance instance;
  VkPhysicalDevice physical_device;
  VkDevice device;
  VkQueue graphics_queue, compute_queue, transfer_queue;
  uint32_t graphics_queue_family, compute_queue_family, transfer_queue_family;
  bool has_dedicated_async_compute, has_global_priority;
  bool has_indexing, has_update_after_bind, has_timeline, has_dynamic_rendering, has_sync2;
  bool has_dmabuf, has_modifiers;
  PFN_vkCmdBeginRendering begin_rendering;
  PFN_vkCmdEndRendering end_rendering;
  PFN_vkQueueSubmit2 submit2;
  PFN_vkCmdPipelineBarrier2 barrier2;
} CoglVkSharedContext;

COGL_EXPORT bool cogl_vk_get_shared_context (CoglContext *context,
                                            CoglVkSharedContext *shared);
COGL_EXPORT VkImageView cogl_vk_texture_get_image_view (CoglTexture *texture,
                                                       VkImage *image,
                                                       VkImageLayout *layout);
COGL_EXPORT VkImageView cogl_vk_onscreen_get_current_target (CoglOnscreen *onscreen,
                                                            VkImage *image,
                                                            uint32_t *width,
                                                            uint32_t *height);

COGL_EXPORT void cogl_vk_report_device_loss (CoglContext *context);

COGL_EXPORT void cogl_vk_texture_hint_streaming_upload (CoglTexture *texture);

COGL_EXPORT void cogl_vk_texture_hint_blur_target (CoglTexture *texture);
COGL_EXPORT gboolean cogl_vk_try_blur (CoglTexture *source, CoglTexture *destination,
                                       float sigma);
