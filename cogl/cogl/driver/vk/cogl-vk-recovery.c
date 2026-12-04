/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"

#include "cogl/driver/vk/cogl-vk-recovery-private.h"

#include <glib-unix.h>

static void
remove_resource (gpointer data, GObject *resource)
{
  GHashTable *table = data;
  g_hash_table_remove (table, resource);
  g_hash_table_unref (table);
}

void
cogl_vk_recovery_track (CoglDriverVk *driver, GObject *resource)
{
  if (driver->recovery_resources && g_hash_table_add (driver->recovery_resources, resource))
    g_object_weak_ref (resource, remove_resource, g_hash_table_ref (driver->recovery_resources));
}

static gboolean
recover_device (gpointer data)
{
  g_autoptr (CoglDriverVk) driver = g_object_ref (data);
  CoglVkDevice *old = driver->vk_device;
  CoglVkDevice *replacement;
  CoglVkPipelineCache *cache;
  g_autoptr (GPtrArray) resources = g_ptr_array_new_with_free_func (g_object_unref);
  g_autoptr (GError) error = NULL;
  GHashTableIter iter;
  gpointer object, sampler;

  driver->recovery_source = 0;
  if (!old || !old->device_lost)
    return G_SOURCE_REMOVE;
  if (!driver->recovering)
    {
      driver->recovering = TRUE;
      /* Join all consumers before changing the shared logical device. */
      g_signal_emit_by_name (driver, "vk-device-resetting");
    }
  g_hash_table_iter_init (&iter, driver->recovery_resources);
  while (g_hash_table_iter_next (&iter, &object, NULL))
    {
      if (COGL_IS_BUFFER (object) &&
          (COGL_BUFFER (object)->flags & COGL_BUFFER_FLAG_MAPPED))
        {
          /* Application still holds a pointer into the old device memory. */
          driver->recovery_source = g_timeout_add (50, recover_device, driver);
          return G_SOURCE_REMOVE;
        }
      g_ptr_array_add (resources, g_object_ref (object));
    }

  replacement = cogl_vk_device_new (driver->pending_drm_fd, &error);
  if (!replacement)
    goto failed;
  cache = cogl_vk_pipeline_cache_new (replacement, &error);
  if (!cache)
    {
      cogl_vk_device_free (replacement);
      goto failed;
    }

  /* This also makes synthetic loss safe: old work must have completed or
   * the device must really be lost before destroying any child handles. */
  VkResult idle = vkDeviceWaitIdle (old->device);
  if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST)
    {
      cogl_vk_pipeline_cache_free (cache);
      cogl_vk_device_free (replacement);
      g_set_error (&error, G_IO_ERROR, G_IO_ERROR_FAILED, "Old device wait: %d", idle);
      goto failed;
    }
  g_clear_pointer (&driver->current_pass, cogl_vk_pass_free);
  g_clear_fd (&driver->latest_sync_fd, NULL);

  for (guint i = 0; i < resources->len; i++)
    {
      object = resources->pdata[i];
      if (COGL_IS_FRAMEBUFFER_DRIVER_VK (object))
        cogl_framebuffer_vk_forget_borrowed_targets (object);
    }
  for (guint i = 0; i < resources->len; i++)
    {
      object = resources->pdata[i];
      if (COGL_IS_FRAMEBUFFER_DRIVER_VK (object))
        cogl_framebuffer_vk_release_targets (object);
    }
  for (guint i = 0; i < resources->len; i++)
    {
      object = resources->pdata[i];
      if (COGL_IS_TEXTURE_2D_VK (object))
        cogl_texture_vk_release_storage (object);
      else if (COGL_IS_BUFFER (object))
        cogl_buffer_vk_release_store (object);
    }
  if (driver->samplers)
    {
      g_hash_table_iter_init (&iter, driver->samplers);
      while (g_hash_table_iter_next (&iter, NULL, &sampler))
        vkDestroySampler (old->device, (VkSampler) (uintptr_t) sampler, NULL);
      g_hash_table_remove_all (driver->samplers);
    }
  g_clear_pointer (&driver->pipeline_cache, cogl_vk_pipeline_cache_free);
  old->owner = NULL;
  cogl_vk_device_free (old);
  driver->vk_device = replacement;
  driver->pipeline_cache = cache;
  replacement->owner = driver;
  driver->submission_failed = FALSE;

  for (guint i = 0; i < resources->len; i++)
    {
      object = resources->pdata[i];
      if (COGL_IS_BUFFER (object) && !cogl_buffer_vk_restore_store (object, &error))
        goto incomplete;
    }
  for (guint i = 0; i < resources->len; i++)
    {
      object = resources->pdata[i];
      if (COGL_IS_TEXTURE_2D_VK (object) && !cogl_texture_vk_restore_storage (object, &error))
        goto incomplete;
    }
  driver->recovery_attempts = 0;
  driver->recovering = FALSE;
  g_signal_emit_by_name (driver, "vk-device-restored");
  g_message ("Cogl Vulkan: restored shared device and %u live resource owners", resources->len);
  return G_SOURCE_REMOVE;

incomplete:
  /* Prevent submissions with partially restored textures or buffers. */
  replacement->device_lost = TRUE;
  replacement->reset_status = COGL_GRAPHICS_RESET_STATUS_PURGED_CONTEXT_RESET;
failed:
  g_warning ("Cogl Vulkan: device recovery failed: %s", error ? error->message : "allocation failed");
  if (++driver->recovery_attempts < 4 &&
      !g_error_matches (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
    {
      unsigned int delay_ms = 250u << (driver->recovery_attempts - 1);
      driver->recovery_source = g_timeout_add (delay_ms, recover_device, driver);
    }
  else
    driver->recovering = FALSE;
  return G_SOURCE_REMOVE;
}

void
cogl_vk_recovery_queue (CoglDriverVk *driver)
{
  if (!driver->recovery_source && !driver->recovering)
    driver->recovery_source = g_idle_add_full (G_PRIORITY_HIGH, recover_device,
                                               driver, NULL);
}
