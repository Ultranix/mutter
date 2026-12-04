/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include "cogl/cogl-context-private.h"
#include "cogl/driver/vk/cogl-driver-vk-private.h"
#include "cogl/driver/vk/cogl-framebuffer-vk-private.h"
#include "cogl/driver/vk/cogl-texture-driver-vk-private.h"

bool
cogl_vk_get_shared_context (CoglContext *context, CoglVkSharedContext *shared)
{
  CoglDriver *driver = cogl_context_get_driver (context);
  CoglVkDevice *dev;

  *shared = (CoglVkSharedContext) { 0 };
  if (!COGL_IS_DRIVER_VK (driver))
    return false;
  dev = cogl_driver_vk_peek_device (COGL_DRIVER_VK (driver));
  if (!dev || dev->device_lost)
    return false;
  *shared = (CoglVkSharedContext) {
    .instance = dev->instance,
    .physical_device = dev->physical_device,
    .device = dev->device,
    .graphics_queue = dev->graphics_queue,
    .compute_queue = dev->compute_queue,
    .transfer_queue = dev->transfer_queue,
    .graphics_queue_family = dev->graphics_queue_family,
    .compute_queue_family = dev->compute_queue_family,
    .transfer_queue_family = dev->transfer_queue_family,
    .has_dedicated_async_compute = dev->has_dedicated_async_compute,
    .has_global_priority = dev->has_global_priority,
    .has_indexing = dev->has_descriptor_indexing,
    .has_update_after_bind = dev->has_descriptor_update_after_bind,
    .has_timeline = dev->has_timeline_semaphore,
    .has_dynamic_rendering = dev->has_dynamic_rendering,
    .has_sync2 = dev->has_synchronization2,
    .begin_rendering = dev->vkCmdBeginRendering,
    .end_rendering = dev->vkCmdEndRendering,
    .submit2 = dev->vkQueueSubmit2,
    .barrier2 = dev->vkCmdPipelineBarrier2,
    .has_dmabuf = dev->has_dma_buf,
    .has_modifiers = dev->has_drm_modifiers,
  };
  return true;
}

VkImageView
cogl_vk_texture_get_image_view (CoglTexture *texture, VkImage *image,
                                VkImageLayout *layout)
{
  CoglVkImage *storage;

  /* Atlas and subtexture views require a UV remapping contract. */
  if (!COGL_IS_TEXTURE_2D_VK (texture))
    return VK_NULL_HANDLE;
  storage = cogl_texture_2d_vk_peek_image (COGL_TEXTURE_2D_VK (texture));
  if (!storage || !storage->view)
    return VK_NULL_HANDLE;
  if (image)
    *image = storage->image;
  if (layout)
    *layout = storage->layout;
  return storage->view;
}

VkImageView
cogl_vk_onscreen_get_current_target (CoglOnscreen *onscreen, VkImage *image,
                                     uint32_t *width, uint32_t *height)
{
  CoglFramebuffer *fb = COGL_FRAMEBUFFER (onscreen);
  CoglDriver *driver = cogl_context_get_driver (cogl_framebuffer_get_context (fb));
  CoglFramebufferDriver *target;
  CoglVkImage *storage;

  if (!COGL_IS_DRIVER_VK (driver) || !cogl_framebuffer_allocate (fb, NULL))
    return VK_NULL_HANDLE;
  /* Native onscreens rotate GBM buffers. Ask the same bind hook as Cogl
   * before borrowing the image so it belongs to this frame's back buffer. */
  fb = COGL_FRAMEBUFFER_GET_CLASS (fb)->get_bind_buffer (fb);
  target = fb ? cogl_framebuffer_get_driver (fb) : NULL;
  if (!COGL_IS_FRAMEBUFFER_DRIVER_VK (target))
    return VK_NULL_HANDLE;
  storage = cogl_framebuffer_vk_peek_color_image (COGL_FRAMEBUFFER_DRIVER_VK (target));
  if (!storage || !cogl_vk_image_ensure_attachment_view (storage, NULL))
    return VK_NULL_HANDLE;
  if (image)
    *image = storage->image;
  if (width)
    *width = storage->width;
  if (height)
    *height = storage->height;
  return storage->attachment_view;
}

void
cogl_vk_report_device_loss (CoglContext *context)
{
  CoglDriverVk *driver = COGL_DRIVER_VK (cogl_context_get_driver (context));
  cogl_vk_device_note_vk_result (driver->vk_device, VK_ERROR_DEVICE_LOST);
}
