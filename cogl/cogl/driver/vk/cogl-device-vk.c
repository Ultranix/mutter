/*
 * Copyright (C) 2026 Ultranix
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "config.h"
#include "cogl/driver/vk/cogl-vk-recovery-private.h"

#include "cogl/driver/vk/cogl-pipeline-vk-vbo-private.h"

#include "cogl/driver/vk/cogl-device-vk-private.h"
#include "cogl/driver/vk/cogl-fence-vk-private.h"
#include "cogl/driver/vk/cogl-image-vk-private.h"

#include "cogl/cogl-debug.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#ifndef VK_EXT_DEVICE_FAULT_EXTENSION_NAME
#define VK_EXT_DEVICE_FAULT_EXTENSION_NAME "VK_EXT_device_fault"
#endif
#ifndef VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT \
  ((VkStructureType) 1000341000)
#endif
#ifndef VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT
#define VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT ((VkStructureType) 1000341001)
#endif

/* Soft stubs when headers predate VK_EXT_device_fault. */
#if !defined (VK_EXT_device_fault)
typedef struct VkPhysicalDeviceFaultFeaturesEXT
{
  VkStructureType sType;
  void *pNext;
  VkBool32 deviceFault;
  VkBool32 deviceFaultVendorBinary;
} VkPhysicalDeviceFaultFeaturesEXT;

typedef struct VkDeviceFaultCountsEXT
{
  VkStructureType sType;
  void *pNext;
  uint32_t addressInfoCount;
  uint32_t vendorInfoCount;
  VkDeviceSize vendorBinarySize;
} VkDeviceFaultCountsEXT;

typedef VkResult (VKAPI_PTR *PFN_vkGetDeviceFaultInfoEXT) (
  VkDevice device,
  VkDeviceFaultCountsEXT *pFaultCounts,
  void *pFaultInfo);
#endif

static gboolean
extension_in_list (const char                    *name,
                   const VkExtensionProperties   *props,
                   uint32_t                       count)
{
  uint32_t i;

  for (i = 0; i < count; i++)
    {
      if (strcmp (props[i].extensionName, name) == 0)
        return TRUE;
    }

  return FALSE;
}

static gboolean
get_drm_dev_ids (int       drm_fd,
                 uint64_t *out_major,
                 uint64_t *out_minor)
{
  struct stat st;

  if (drm_fd < 0)
    return FALSE;

  if (fstat (drm_fd, &st) != 0)
    return FALSE;

  *out_major = (uint64_t) major (st.st_rdev);
  *out_minor = (uint64_t) minor (st.st_rdev);
  return TRUE;
}

static gboolean
physical_device_matches_drm (VkPhysicalDevice phys,
                             uint64_t         want_major,
                             uint64_t         want_minor)
{
  VkPhysicalDeviceProperties2 props2 = {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
  };
  VkPhysicalDeviceDrmPropertiesEXT drm_props = {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT,
  };

  props2.pNext = &drm_props;
  vkGetPhysicalDeviceProperties2 (phys, &props2);

  if (drm_props.hasPrimary &&
      drm_props.primaryMajor == want_major &&
      drm_props.primaryMinor == want_minor)
    return TRUE;

  if (drm_props.hasRender &&
      drm_props.renderMajor == want_major &&
      drm_props.renderMinor == want_minor)
    return TRUE;

  return FALSE;
}

static gboolean
pick_physical_device (VkInstance         instance,
                      int                drm_fd,
                      gboolean           have_device_drm_ext,
                      VkPhysicalDevice  *out_phys,
                      uint32_t          *out_queue_family,
                      GError           **error)
{
  uint32_t count = 0;
  g_autofree VkPhysicalDevice *devs = NULL;
  uint32_t i;
  uint64_t drm_major = 0, drm_minor = 0;
  gboolean have_drm_ids;
  int fallback = -1;
  uint32_t fallback_q = 0;

  vkEnumeratePhysicalDevices (instance, &count, NULL);
  if (count == 0)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "No Vulkan physical devices");
      return FALSE;
    }

  devs = g_new0 (VkPhysicalDevice, count);
  vkEnumeratePhysicalDevices (instance, &count, devs);

  have_drm_ids = have_device_drm_ext &&
                 get_drm_dev_ids (drm_fd, &drm_major, &drm_minor);

  for (i = 0; i < count; i++)
    {
      uint32_t qcount = 0;
      g_autofree VkQueueFamilyProperties *qprops = NULL;
      uint32_t q;
      gboolean matched = FALSE;

      vkGetPhysicalDeviceQueueFamilyProperties (devs[i], &qcount, NULL);
      qprops = g_new0 (VkQueueFamilyProperties, qcount);
      vkGetPhysicalDeviceQueueFamilyProperties (devs[i], &qcount, qprops);

      for (q = 0; q < qcount; q++)
        {
          if (!(qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            continue;

          if (fallback < 0)
            {
              fallback = (int) i;
              fallback_q = q;
            }

          if (have_drm_ids)
            matched = physical_device_matches_drm (devs[i],
                                                   drm_major, drm_minor);

          if (!have_drm_ids || matched)
            {
              *out_phys = devs[i];
              *out_queue_family = q;
              if (have_drm_ids && matched)
                {
                  COGL_NOTE (WINSYS,
                             "Cogl Vulkan: matched DRM %llu:%llu (phys %u)",
                             (unsigned long long) drm_major,
                             (unsigned long long) drm_minor,
                             i);
                }
              return TRUE;
            }
          break;
        }
    }

  if (fallback >= 0)
    {
      *out_phys = devs[fallback];
      *out_queue_family = fallback_q;
      COGL_NOTE (WINSYS,
                 "Cogl Vulkan: DRM match unavailable; using first graphics GPU");
      return TRUE;
    }

  g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
               "No Vulkan graphics queue family");
  return FALSE;
}

static gboolean
collect_device_extensions (VkPhysicalDevice   phys,
                           CoglVkDevice      *dev,
                           const char      ***out_names,
                           uint32_t          *out_count,
                           GError           **error)
{
  uint32_t count = 0;
  g_autofree VkExtensionProperties *props = NULL;
  g_autoptr (GPtrArray) names = g_ptr_array_new ();

  vkEnumerateDeviceExtensionProperties (phys, NULL, &count, NULL);
  props = g_new0 (VkExtensionProperties, count);
  vkEnumerateDeviceExtensionProperties (phys, NULL, &count, props);

  /* Native scanout needs dma-buf and SYNC_FD. A renderer without a DRM
   * device can render into ordinary Vulkan images and read them back.
   */
  dev->has_dma_buf =
    extension_in_list (VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME, props, count) &&
    extension_in_list (VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME, props, count);
  dev->has_external_semaphore_fd =
    extension_in_list (VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, props, count);
  if (dev->has_external_semaphore_fd)
    {
      VkPhysicalDeviceExternalSemaphoreInfo info = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
      };
      VkExternalSemaphoreProperties properties = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES,
      };
      VkExternalSemaphoreFeatureFlags required =
        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT |
        VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT;

      vkGetPhysicalDeviceExternalSemaphoreProperties (phys, &info, &properties);
      dev->has_external_semaphore_fd =
        (properties.externalSemaphoreFeatures & required) == required;
    }

  if (dev->drm_fd >= 0 &&
      (!dev->has_dma_buf || !dev->has_external_semaphore_fd))
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                   "Vulkan device missing dmabuf/SYNC_FD support for DRM rendering");
      return FALSE;
    }

  if (dev->has_dma_buf)
    {
      g_ptr_array_add (names, (gpointer) VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
      g_ptr_array_add (names, (gpointer) VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    }
  if (dev->has_external_semaphore_fd)
    g_ptr_array_add (names, (gpointer) VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);

  if (dev->has_dma_buf &&
      extension_in_list (VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
                         props, count))
    {
      g_ptr_array_add (names,
                       (gpointer) VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME);
      if (extension_in_list (VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME, props, count))
        g_ptr_array_add (names, (gpointer) VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME);
      if (extension_in_list (VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
                             props, count))
        {
          g_ptr_array_add (names,
                           (gpointer) VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
          dev->has_queue_family_foreign = TRUE;
        }
      if (extension_in_list (VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
                             props, count))
        {
          g_ptr_array_add (names,
                           (gpointer) VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
        }
      dev->has_drm_modifiers = TRUE;
    }
  else if (extension_in_list (VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
                              props, count))
    {
      g_ptr_array_add (names,
                       (gpointer) VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME);
    }

  dev->has_descriptor_indexing = dev->api_version >= VK_API_VERSION_1_2;
  if (!dev->has_descriptor_indexing &&
      extension_in_list (VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names, (gpointer) VK_EXT_DESCRIPTOR_INDEXING_EXTENSION_NAME);
      dev->has_descriptor_indexing = TRUE;
    }

  dev->has_synchronization2 = dev->api_version >= VK_API_VERSION_1_3;
  if (!dev->has_synchronization2 &&
      extension_in_list (VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names, (gpointer) VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME);
      dev->has_synchronization2 = TRUE;
    }

  dev->has_dynamic_rendering = dev->api_version >= VK_API_VERSION_1_3;
  if (!dev->has_dynamic_rendering &&
      extension_in_list (VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, props, count))
    {
      if (dev->api_version >= VK_API_VERSION_1_2)
        dev->has_dynamic_rendering = TRUE;
      else if (extension_in_list (VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME, props, count) &&
               extension_in_list (VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME, props, count))
        {
          g_ptr_array_add (names, (gpointer) VK_KHR_CREATE_RENDERPASS_2_EXTENSION_NAME);
          g_ptr_array_add (names, (gpointer) VK_KHR_DEPTH_STENCIL_RESOLVE_EXTENSION_NAME);
          dev->has_dynamic_rendering = TRUE;
        }
      if (dev->has_dynamic_rendering)
        g_ptr_array_add (names, (gpointer) VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    }

  dev->has_timeline_semaphore = dev->api_version >= VK_API_VERSION_1_2;
  if (extension_in_list (VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names, (gpointer) VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME);
      dev->has_timeline_semaphore = TRUE;
    }

  /* Soft reset detail: optional; DEVICE_LOST from submit still works without
   * it.
   */
  if (extension_in_list (VK_EXT_DEVICE_FAULT_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names, (gpointer) VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
      dev->has_device_fault = TRUE;
    }

  /* EGL contexts ask for HIGH too; without this a busy client delays us. */
#ifdef VK_KHR_global_priority
  if (extension_in_list (VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names, (gpointer) VK_KHR_GLOBAL_PRIORITY_EXTENSION_NAME);
      dev->has_global_priority = TRUE;
    }
  else
#endif
  if (extension_in_list (VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names, (gpointer) VK_EXT_GLOBAL_PRIORITY_EXTENSION_NAME);
      dev->has_global_priority = TRUE;
    }

  if (g_getenv ("COGL_VK_GPU_TRACE") &&
      extension_in_list (VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names,
                       (gpointer) VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
      dev->has_calibrated_timestamps = TRUE;
    }

  /* Push the hot texture sampler into the CB, avoiding per-draw DS alloc. */
  if (extension_in_list (VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, props, count))
    {
      g_ptr_array_add (names,
                       (gpointer) VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
      dev->has_push_descriptor = TRUE;
    }

  /* NV12 sampling requires sampler YCbCr conversion, core in Vulkan 1.1. */
  {
    VkPhysicalDeviceFeatures2 features2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
    };
    VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr = {
      .sType =
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
    };
    features2.pNext = &ycbcr;
    vkGetPhysicalDeviceFeatures2 (phys, &features2);
    if (ycbcr.samplerYcbcrConversion)
      dev->has_sampler_ycbcr = TRUE;
  }

  *out_count = names->len;
  *out_names = (const char **) g_ptr_array_free (g_steal_pointer (&names), FALSE);
  return TRUE;
}

typedef struct
{
  uint32_t graphics_queue_count;
  uint32_t compute_family;
  uint32_t compute_index;
  gboolean dedicated_compute;
  uint32_t transfer_family;
  gboolean dedicated_transfer;
} CoglVkQueuePlan;

static void
plan_queues (const VkQueueFamilyProperties *families,
             uint32_t                       n_families,
             uint32_t                       graphics_family,
             CoglVkQueuePlan               *plan)
{
  uint32_t i;

  *plan = (CoglVkQueuePlan) {
    .graphics_queue_count = 1,
    .compute_family = VK_QUEUE_FAMILY_IGNORED,
    .transfer_family = graphics_family,
  };

  for (i = 0; i < n_families; i++)
    {
      VkQueueFlags flags = families[i].queueFlags;

      if (i == graphics_family || families[i].queueCount == 0)
        continue;

      if (!plan->dedicated_compute &&
          (flags & VK_QUEUE_COMPUTE_BIT) && !(flags & VK_QUEUE_GRAPHICS_BIT))
        {
          plan->compute_family = i;
          plan->dedicated_compute = TRUE;
        }
      if (plan->compute_family == VK_QUEUE_FAMILY_IGNORED && (flags & VK_QUEUE_COMPUTE_BIT))
        plan->compute_family = i;
      if (!plan->dedicated_transfer &&
          (flags & VK_QUEUE_TRANSFER_BIT) &&
          !(flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)))
        {
          plan->transfer_family = i;
          plan->dedicated_transfer = TRUE;
        }
    }

  if (!plan->dedicated_compute && graphics_family < n_families &&
      (families[graphics_family].queueFlags & VK_QUEUE_COMPUTE_BIT))
    {
      if (families[graphics_family].queueCount >= 2)
        {
          plan->compute_family = graphics_family;
          plan->compute_index = 1;
          plan->graphics_queue_count = 2;
        }
      else if (plan->compute_family == VK_QUEUE_FAMILY_IGNORED)
        plan->compute_family = graphics_family;
    }
}

typedef struct
{
  VkPhysicalDeviceDescriptorIndexingFeatures indexing;
  VkPhysicalDeviceDynamicRenderingFeatures rendering;
  VkPhysicalDeviceSynchronization2Features sync2;
  VkPhysicalDeviceTimelineSemaphoreFeatures timeline;
} CoglVkFeatures;

/* The individual feature structures are valid for both promoted core
 * features and their extensions. Query the same chain we will enable. */
static void *
select_device_features (CoglVkDevice *dev, CoglVkFeatures *features)
{
  VkPhysicalDeviceFeatures2 query = {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
  };
  VkPhysicalDeviceDescriptorIndexingFeatures *indexing = &features->indexing;

  if (dev->has_timeline_semaphore)
    {
      features->timeline.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
      features->timeline.pNext = query.pNext;
      query.pNext = &features->timeline;
    }
  if (dev->has_dynamic_rendering)
    {
      features->rendering.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
      features->rendering.pNext = query.pNext;
      query.pNext = &features->rendering;
    }
  if (dev->has_synchronization2)
    {
      features->sync2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES;
      features->sync2.pNext = query.pNext;
      query.pNext = &features->sync2;
    }
  if (dev->has_descriptor_indexing)
    {
      indexing->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES;
      indexing->pNext = query.pNext;
      query.pNext = indexing;
    }

  vkGetPhysicalDeviceFeatures2 (dev->physical_device, &query);
  dev->has_timeline_semaphore = features->timeline.timelineSemaphore;
  dev->has_dynamic_rendering = features->rendering.dynamicRendering;
  dev->has_synchronization2 = features->sync2.synchronization2;
  dev->has_descriptor_indexing = indexing->runtimeDescriptorArray &&
                                 indexing->descriptorBindingPartiallyBound &&
                                 indexing->shaderSampledImageArrayNonUniformIndexing;
  dev->has_descriptor_update_after_bind =
    dev->has_descriptor_indexing && indexing->descriptorBindingSampledImageUpdateAfterBind;

  /* Do not implicitly enable unrelated descriptor types from the query. */
  *indexing = (VkPhysicalDeviceDescriptorIndexingFeatures) {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
    .pNext = indexing->pNext,
    .runtimeDescriptorArray = dev->has_descriptor_indexing,
    .descriptorBindingPartiallyBound = dev->has_descriptor_indexing,
    .shaderSampledImageArrayNonUniformIndexing = dev->has_descriptor_indexing,
    .descriptorBindingVariableDescriptorCount =
      dev->has_descriptor_indexing && indexing->descriptorBindingVariableDescriptorCount,
    .descriptorBindingSampledImageUpdateAfterBind = dev->has_descriptor_update_after_bind,
    .descriptorBindingUpdateUnusedWhilePending =
      dev->has_descriptor_update_after_bind && indexing->descriptorBindingUpdateUnusedWhilePending,
  };
  if (dev->has_descriptor_update_after_bind)
    {
      VkPhysicalDeviceDescriptorIndexingProperties limits = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES,
      };
      VkPhysicalDeviceProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &limits,
      };
      vkGetPhysicalDeviceProperties2 (dev->physical_device, &props);
      dev->max_bindless_sampled_images = limits.maxPerStageDescriptorUpdateAfterBindSampledImages;
    }
  return query.pNext;
}

static uint32_t
loader_api_version (void)
{
  PFN_vkEnumerateInstanceVersion enumerate_version;
  uint32_t version = VK_API_VERSION_1_0;

  enumerate_version = (PFN_vkEnumerateInstanceVersion)
    vkGetInstanceProcAddr (VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
  if (enumerate_version && enumerate_version (&version) != VK_SUCCESS)
    version = VK_API_VERSION_1_0;

  return version;
}

static void gpu_trace_init (CoglVkDevice *dev);

static char *
pipeline_cache_path (void)
{
  return g_build_filename (g_get_user_cache_dir (), "mutter",
                           "vk-pipeline-cache", NULL);
}

/* Lets the first animation after login reuse driver compiles. The driver
 * validates the blob header and ignores data from another GPU or version. */
static void
pipeline_cache_load (CoglVkDevice *dev)
{
  g_autofree char *path = pipeline_cache_path ();
  g_autofree char *data = NULL;
  gsize size = 0;
  VkPipelineCacheCreateInfo info = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
  };

  if (g_file_get_contents (path, &data, &size, NULL))
    {
      info.initialDataSize = size;
      info.pInitialData = data;
    }
  if (vkCreatePipelineCache (dev->device, &info, NULL,
                             &dev->pipeline_cache) == VK_SUCCESS)
    return;

  info.initialDataSize = 0;
  info.pInitialData = NULL;
  if (vkCreatePipelineCache (dev->device, &info, NULL,
                             &dev->pipeline_cache) != VK_SUCCESS)
    dev->pipeline_cache = VK_NULL_HANDLE;
}

static void
pipeline_cache_save (CoglVkDevice *dev)
{
  g_autofree char *path = pipeline_cache_path ();
  g_autofree char *dir = g_path_get_dirname (path);
  g_autofree char *data = NULL;
  size_t size = 0;

  if (dev->pipeline_cache == VK_NULL_HANDLE)
    return;
  if (vkGetPipelineCacheData (dev->device, dev->pipeline_cache, &size,
                              NULL) == VK_SUCCESS && size > 0)
    {
      data = g_malloc (size);
      if (vkGetPipelineCacheData (dev->device, dev->pipeline_cache, &size,
                                  data) == VK_SUCCESS &&
          g_mkdir_with_parents (dir, 0700) == 0)
        g_file_set_contents (path, data, size, NULL);
    }
  vkDestroyPipelineCache (dev->device, dev->pipeline_cache, NULL);
  dev->pipeline_cache = VK_NULL_HANDLE;
}

CoglVkDevice *
cogl_vk_device_new (int      drm_fd,
                    GError **error)
{
  CoglVkDevice *dev;
  uint32_t api_version;
  VkApplicationInfo app_info = {
    .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
    .pApplicationName = "mutter-cogl",
    .applicationVersion = VK_MAKE_VERSION (1, 0, 0),
    .pEngineName = "cogl-vk",
    .engineVersion = VK_MAKE_VERSION (1, 0, 0),
  };
  const char *instance_exts[4];
  uint32_t n_instance_exts = 0;
  uint32_t inst_ext_count = 0;
  g_autofree VkExtensionProperties *inst_props = NULL;
  gboolean have_device_drm_ext = FALSE;
  VkInstanceCreateInfo inst_info;
  float queue_prios[2] = { 1.0f, 1.0f };
  VkDeviceQueueCreateInfo queue_infos[3];
  uint32_t n_queue_infos = 0;
  uint32_t compute_queue_index = 0;
  VkPhysicalDeviceSamplerYcbcrConversionFeatures ycbcr_feat = {
    .sType =
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES,
    .samplerYcbcrConversion = VK_TRUE,
  };
  VkDeviceQueueGlobalPriorityCreateInfoEXT queue_priority = {
    .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_GLOBAL_PRIORITY_CREATE_INFO_EXT,
    .globalPriority = VK_QUEUE_GLOBAL_PRIORITY_HIGH_EXT,
  };
  VkPhysicalDeviceFaultFeaturesEXT fault_feat = {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT,

  };
  VkDeviceCreateInfo device_info;
  void *feat_chain = NULL;
  VkPhysicalDeviceFeatures supported_features;
  VkPhysicalDeviceFeatures enabled_features;
  CoglVkFeatures features = { 0 };
  g_autofree const char **dev_ext_names = NULL;
  uint32_t n_dev_exts = 0;
  VkResult res;

  api_version = loader_api_version ();
  if (api_version > VK_API_VERSION_1_3)
    api_version = VK_API_VERSION_1_3;
  if (api_version < VK_API_VERSION_1_1)
    api_version = VK_API_VERSION_1_1;
  app_info.apiVersion = api_version;

  dev = g_new0 (CoglVkDevice, 1);
  dev->drm_fd = drm_fd;
  dev->api_version = api_version;
  dev->reset_status = COGL_GRAPHICS_RESET_STATUS_NO_ERROR;
  dev->last_timestamp_begin = -1;
  dev->last_timestamp_end = -1;

  vkEnumerateInstanceExtensionProperties (NULL, &inst_ext_count, NULL);
  inst_props = g_new0 (VkExtensionProperties, inst_ext_count);
  vkEnumerateInstanceExtensionProperties (NULL, &inst_ext_count, inst_props);

  if (extension_in_list (VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME,
                         inst_props, inst_ext_count))
    {
      instance_exts[n_instance_exts++] =
        VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME;
    }
  if (extension_in_list (VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME,
                         inst_props, inst_ext_count))
    {
      instance_exts[n_instance_exts++] =
        VK_KHR_EXTERNAL_MEMORY_CAPABILITIES_EXTENSION_NAME;
    }
  if (extension_in_list (VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME,
                         inst_props, inst_ext_count))
    {
      instance_exts[n_instance_exts++] =
        VK_KHR_EXTERNAL_SEMAPHORE_CAPABILITIES_EXTENSION_NAME;
    }
  if (extension_in_list (VK_EXT_DEBUG_REPORT_EXTENSION_NAME,
                         inst_props, inst_ext_count))
    {
      /* skip debug by default */
    }

  /* Device DRM props are queried via properties2; the device extension is
   * advertised on physical devices but matching uses instance props2.
   */
  have_device_drm_ext = TRUE;

  memset (&inst_info, 0, sizeof (inst_info));
  inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  inst_info.pApplicationInfo = &app_info;
  inst_info.enabledExtensionCount = n_instance_exts;
  inst_info.ppEnabledExtensionNames = instance_exts;

  /* Opt-in: VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation (conform debug). */
  {
    const char *layer_env = g_getenv ("VK_INSTANCE_LAYERS");
    static const char *validation_layer = "VK_LAYER_KHRONOS_validation";

    if (layer_env && *layer_env &&
        strstr (layer_env, "VK_LAYER_KHRONOS_validation") != NULL)
      {
        inst_info.enabledLayerCount = 1;
        inst_info.ppEnabledLayerNames = &validation_layer;
        g_message ("Cogl Vulkan: enabling %s", validation_layer);
      }
  }

  res = vkCreateInstance (&inst_info, NULL, &dev->instance);
  if (res != VK_SUCCESS)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "vkCreateInstance failed (%d)", (int) res);
      g_free (dev);
      return NULL;
    }

  if (!pick_physical_device (dev->instance, drm_fd, have_device_drm_ext,
                             &dev->physical_device,
                             &dev->graphics_queue_family,
                             error))
    {
      vkDestroyInstance (dev->instance, NULL);
      g_free (dev);
      return NULL;
    }

  {
    VkPhysicalDeviceProperties props;
    uint32_t qcount = 0;
    g_autofree VkQueueFamilyProperties *qprops = NULL;
    CoglVkQueuePlan qplan;

    vkGetPhysicalDeviceProperties (dev->physical_device, &props);
    if (props.apiVersion < dev->api_version)
      dev->api_version = props.apiVersion;
    if (dev->api_version < VK_API_VERSION_1_1)
      dev->api_version = VK_API_VERSION_1_1;

    dev->limits = props.limits;
    dev->integrated_gpu = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    COGL_NOTE (WINSYS, "Cogl Vulkan physical device: %s (api %u.%u)",
               props.deviceName,
               VK_VERSION_MAJOR (dev->api_version),
               VK_VERSION_MINOR (dev->api_version));
    if (!collect_device_extensions (dev->physical_device, dev,
                                    &dev_ext_names, &n_dev_exts, error))
      {
        vkDestroyInstance (dev->instance, NULL);
        g_free (dev);
        return NULL;
      }

    dev->timestamp_period = props.limits.timestampPeriod;

    vkGetPhysicalDeviceQueueFamilyProperties (dev->physical_device, &qcount,
                                              NULL);
    qprops = g_new0 (VkQueueFamilyProperties, qcount);
    vkGetPhysicalDeviceQueueFamilyProperties (dev->physical_device, &qcount,
                                              qprops);
    if (dev->graphics_queue_family < qcount)
      {
        dev->timestamp_valid_bits =
          qprops[dev->graphics_queue_family].timestampValidBits;
        dev->graphics_supports_compute =
          (qprops[dev->graphics_queue_family].queueFlags &
           VK_QUEUE_COMPUTE_BIT) != 0;
      }

    plan_queues (qprops, qcount, dev->graphics_queue_family, &qplan);
    dev->compute_queue_family = qplan.compute_family;
    dev->has_dedicated_async_compute = qplan.dedicated_compute;
    dev->transfer_queue_family = qplan.transfer_family;
    dev->has_dedicated_transfer = qplan.dedicated_transfer;

    memset (queue_infos, 0, sizeof (queue_infos));
    queue_infos[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue_infos[0].queueFamilyIndex = dev->graphics_queue_family;
    queue_infos[0].queueCount = qplan.graphics_queue_count;
    queue_infos[0].pQueuePriorities = queue_prios;
    if (dev->has_global_priority)
      queue_infos[0].pNext = &queue_priority;
    n_queue_infos = 1;

    if (qplan.compute_family != VK_QUEUE_FAMILY_IGNORED &&
        qplan.compute_family != dev->graphics_queue_family)
      {
        queue_infos[n_queue_infos].sType =
          VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        if (dev->has_global_priority)
          queue_infos[n_queue_infos].pNext = &queue_priority;
        queue_infos[n_queue_infos].queueFamilyIndex = qplan.compute_family;
        queue_infos[n_queue_infos].queueCount = 1;
        queue_infos[n_queue_infos].pQueuePriorities = queue_prios;
        n_queue_infos++;
      }

    if (qplan.dedicated_transfer &&
        qplan.transfer_family != qplan.compute_family)
      {
        queue_infos[n_queue_infos].sType =
          VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        queue_infos[n_queue_infos].queueFamilyIndex = qplan.transfer_family;
        queue_infos[n_queue_infos].queueCount = 1;
        queue_infos[n_queue_infos].pQueuePriorities = queue_prios;
        n_queue_infos++;
      }

    /* Stash until vkGetDeviceQueue: index 0 on a dedicated family, else 1
     * when borrowing the second graphics-family queue. */
    compute_queue_index = qplan.compute_index;
  }

  /* Core features: start from a zeroed enable mask. Query support, then
   * enable largePoints plus optional 1.2/1.3 features for bindless / sync2.
   */
  memset (&enabled_features, 0, sizeof (enabled_features));
  vkGetPhysicalDeviceFeatures (dev->physical_device, &supported_features);
  dev->dual_source_blend = supported_features.dualSrcBlend;
  enabled_features.dualSrcBlend = supported_features.dualSrcBlend;
  if (supported_features.largePoints)
    {
      enabled_features.largePoints = VK_TRUE;
    }
  else
    {
      static gboolean large_points_warned;

      if (!large_points_warned)
        {
          g_warning ("Cogl Vulkan: largePoints unsupported; "
                     "gl_PointSize > 1 may be ignored");
          large_points_warned = TRUE;
        }
    }

  feat_chain = select_device_features (dev, &features);
  if (dev->has_sampler_ycbcr)
    {
      ycbcr_feat.pNext = feat_chain;
      feat_chain = &ycbcr_feat;
    }
  if (dev->has_device_fault)
    {
      VkPhysicalDeviceFeatures2 query = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &fault_feat,
      };

      vkGetPhysicalDeviceFeatures2 (dev->physical_device, &query);
      dev->has_device_fault = fault_feat.deviceFault;
      fault_feat.deviceFaultVendorBinary = VK_FALSE;
      fault_feat.pNext = feat_chain;
      feat_chain = &fault_feat;
    }

  memset (&device_info, 0, sizeof (device_info));
  device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  device_info.queueCreateInfoCount = n_queue_infos;
  device_info.pQueueCreateInfos = queue_infos;
  device_info.enabledExtensionCount = n_dev_exts;
  device_info.ppEnabledExtensionNames = dev_ext_names;
  device_info.pEnabledFeatures = &enabled_features;
  device_info.pNext = feat_chain;

  res = vkCreateDevice (dev->physical_device, &device_info, NULL, &dev->device);
  /* HIGH needs CAP_SYS_NICE on i915; EGL also falls back silently. */
  if (dev->has_global_priority &&
      (res == VK_ERROR_NOT_PERMITTED_EXT || res == VK_ERROR_INITIALIZATION_FAILED))
    {
      COGL_NOTE (WINSYS, "High queue priority unavailable (%d), retrying at default priority", res);
      for (uint32_t i = 0; i < n_queue_infos; i++)
        queue_infos[i].pNext = NULL;
      dev->has_global_priority = FALSE;
      res = vkCreateDevice (dev->physical_device, &device_info, NULL, &dev->device);
    }
  /* Names owned by g_autofree; steal so cleanup does not double-free. */
  g_free (g_steal_pointer (&dev_ext_names));
  if (res != VK_SUCCESS)
    {
      g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                   "vkCreateDevice failed (%d)", (int) res);
      vkDestroyInstance (dev->instance, NULL);
      g_free (dev);
      return NULL;
    }

  vkGetDeviceQueue (dev->device, dev->graphics_queue_family, 0,
                    &dev->graphics_queue);
  if (dev->compute_queue_family != VK_QUEUE_FAMILY_IGNORED)
    vkGetDeviceQueue (dev->device, dev->compute_queue_family,
                      compute_queue_index, &dev->compute_queue);

  if (dev->has_dedicated_transfer)
    {
      vkGetDeviceQueue (dev->device, dev->transfer_queue_family, 0,
                        &dev->transfer_queue);
    }
  else
    {
      dev->transfer_queue = dev->graphics_queue;
      dev->transfer_queue_family = dev->graphics_queue_family;
    }

  if (dev->timestamp_period > 0.0f && dev->timestamp_valid_bits > 0)
    {
      VkQueryPoolCreateInfo qinfo = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = COGL_VK_TIMESTAMP_QUERY_COUNT,
      };

      res = vkCreateQueryPool (dev->device, &qinfo, NULL, &dev->timestamp_pool);
      if (res == VK_SUCCESS)
        {
          dev->has_timestamp_query = TRUE;
          dev->timestamp_next = 0;
        }
      else
        {
          COGL_NOTE (WINSYS,
                     "Cogl Vulkan: timestamp query pool failed (%d); "
                     "TIMESTAMP_QUERY unset",
                     (int) res);
          dev->timestamp_pool = VK_NULL_HANDLE;
        }
    }

  {
    VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = dev->graphics_queue_family,
    };

    res = vkCreateCommandPool (dev->device, &pool_info, NULL, &dev->command_pool);
    if (res != VK_SUCCESS)
      {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                     "vkCreateCommandPool failed (%d)", (int) res);
        if (dev->timestamp_pool != VK_NULL_HANDLE)
          vkDestroyQueryPool (dev->device, dev->timestamp_pool, NULL);
        vkDestroyDevice (dev->device, NULL);
        vkDestroyInstance (dev->instance, NULL);
        g_free (dev);
        return NULL;
      }

    res = vkCreateCommandPool (dev->device, &pool_info, NULL,
                               &dev->oneshot_command_pool);
    if (res != VK_SUCCESS)
      {
        g_set_error (error, G_IO_ERROR, G_IO_ERROR_FAILED,
                     "vkCreateCommandPool (oneshot) failed (%d)", (int) res);
        vkDestroyCommandPool (dev->device, dev->command_pool, NULL);
        if (dev->timestamp_pool != VK_NULL_HANDLE)
          vkDestroyQueryPool (dev->device, dev->timestamp_pool, NULL);
        vkDestroyDevice (dev->device, NULL);
        vkDestroyInstance (dev->instance, NULL);
        g_free (dev);
        return NULL;
      }
  }

  dev->vkGetMemoryFdKHR =
    (PFN_vkGetMemoryFdKHR) vkGetDeviceProcAddr (dev->device, "vkGetMemoryFdKHR");
  dev->vkGetMemoryFdPropertiesKHR =
    (PFN_vkGetMemoryFdPropertiesKHR)
    vkGetDeviceProcAddr (dev->device, "vkGetMemoryFdPropertiesKHR");
  dev->vkGetSemaphoreFdKHR =
    (PFN_vkGetSemaphoreFdKHR) vkGetDeviceProcAddr (dev->device,
                                                   "vkGetSemaphoreFdKHR");
  dev->vkImportSemaphoreFdKHR =
    (PFN_vkImportSemaphoreFdKHR) vkGetDeviceProcAddr (dev->device,
                                                      "vkImportSemaphoreFdKHR");
  dev->vkGetFenceFdKHR =
    (PFN_vkGetFenceFdKHR) vkGetDeviceProcAddr (dev->device, "vkGetFenceFdKHR");
  dev->vkGetSemaphoreCounterValue = (PFN_vkGetSemaphoreCounterValue)
    vkGetDeviceProcAddr (dev->device, dev->api_version >= VK_API_VERSION_1_2 ?
                         "vkGetSemaphoreCounterValue" : "vkGetSemaphoreCounterValueKHR");
  if (dev->has_device_fault)
    {
      dev->vkGetDeviceFaultInfoEXT =
        (CoglVkGetDeviceFaultInfoEXT)
        vkGetDeviceProcAddr (dev->device, "vkGetDeviceFaultInfoEXT");
      if (!dev->vkGetDeviceFaultInfoEXT)
        dev->has_device_fault = FALSE;
    }
  gpu_trace_init (dev);
  pipeline_cache_load (dev);
  dev->vkGetPhysicalDeviceImageFormatProperties2 =
    (PFN_vkGetPhysicalDeviceImageFormatProperties2)
    vkGetInstanceProcAddr (dev->instance,
                           "vkGetPhysicalDeviceImageFormatProperties2");

  if (dev->has_push_descriptor)
    {
      dev->vkCmdPushDescriptorSetKHR =
        (PFN_vkCmdPushDescriptorSetKHR)
        vkGetDeviceProcAddr (dev->device, "vkCmdPushDescriptorSetKHR");
      if (!dev->vkCmdPushDescriptorSetKHR)
        dev->has_push_descriptor = FALSE;
    }

  if (dev->has_synchronization2)
    {
      dev->vkCmdPipelineBarrier2 = (PFN_vkCmdPipelineBarrier2)
        vkGetDeviceProcAddr (dev->device, dev->api_version >= VK_API_VERSION_1_3 ?
                             "vkCmdPipelineBarrier2" : "vkCmdPipelineBarrier2KHR");
      dev->vkQueueSubmit2 = (PFN_vkQueueSubmit2)
        vkGetDeviceProcAddr (dev->device, dev->api_version >= VK_API_VERSION_1_3 ?
                             "vkQueueSubmit2" : "vkQueueSubmit2KHR");
      if (!dev->vkCmdPipelineBarrier2 || !dev->vkQueueSubmit2)
        {
          dev->has_synchronization2 = FALSE;
          dev->vkCmdPipelineBarrier2 = NULL;
          dev->vkQueueSubmit2 = NULL;
        }
    }

  if (dev->has_dynamic_rendering)
    {
      dev->vkCmdBeginRendering = (PFN_vkCmdBeginRendering)
        vkGetDeviceProcAddr (dev->device, dev->api_version >= VK_API_VERSION_1_3 ?
                             "vkCmdBeginRendering" : "vkCmdBeginRenderingKHR");
      dev->vkCmdEndRendering = (PFN_vkCmdEndRendering)
        vkGetDeviceProcAddr (dev->device, dev->api_version >= VK_API_VERSION_1_3 ?
                             "vkCmdEndRendering" : "vkCmdEndRenderingKHR");
      if (!dev->vkCmdBeginRendering || !dev->vkCmdEndRendering)
        {
          dev->has_dynamic_rendering = FALSE;
          dev->vkCmdBeginRendering = NULL;
          dev->vkCmdEndRendering = NULL;
        }
    }

  /* Keep available fence tickets separate from incomplete submissions. */
  dev->fence_free = g_ptr_array_new_with_free_func (
    (GDestroyNotify) cogl_vk_fence_ticket_free);
  dev->fence_inflight = g_ptr_array_new_with_free_func (
    (GDestroyNotify) cogl_vk_fence_ticket_free);

  COGL_NOTE (WINSYS,
             "Cogl Vulkan device ready (gfx queue %u, compute %u%s, "
             "transfer %u%s, dmabuf=%d modifiers=%d timeline=%d foreign=%d "
             "ycbcr=%d timestamp=%d fault=%d high-priority=%d "
             "indexing=%d sync2=%d dynamic=%d)",
             dev->graphics_queue_family,
             dev->compute_queue_family,
             dev->has_dedicated_async_compute ? " dedicated" : "",
             dev->transfer_queue_family,
             dev->has_dedicated_transfer ? " dedicated" : "",
             dev->has_dma_buf,
             dev->has_drm_modifiers,
             dev->has_timeline_semaphore,
             dev->has_queue_family_foreign,
             dev->has_sampler_ycbcr,
             dev->has_timestamp_query,
             dev->has_device_fault,
             dev->has_global_priority,
             dev->has_descriptor_indexing,
             dev->has_synchronization2,
             dev->has_dynamic_rendering);

  return dev;
}

static gboolean reap_oneshots (CoglVkDevice *device,
                               gboolean      force);

void
cogl_vk_device_free (CoglVkDevice *device)
{
  if (!device)
    return;

  /* Fence tickets may hold a binary semaphore whose destruction was deferred
   * past a SYNC_FD export (see cogl_vk_fence_ticket_export_sync_fd). Idle the
   * device before tearing the pools down so those, and the timelines, are
   * destroyed with no submit still referencing them. Teardown only.
   */
  if (device->device != VK_NULL_HANDLE)
    {
      VkResult res = vkDeviceWaitIdle (device->device);

      cogl_vk_device_note_vk_result (device, res);
      if (res != VK_SUCCESS && res != VK_ERROR_DEVICE_LOST)
        g_error ("Cogl Vulkan: device teardown wait failed (%d)", (int) res);
    }

  device->image_pool_shutdown = TRUE;
  cogl_vk_image_pool_clear (device);
  cogl_vk_vbo_device_clear (device);
  reap_oneshots (device, TRUE);
  for (size_t i = 0; i < G_N_ELEMENTS (device->upload_slots); i++)
    {
      CoglVkUploadSlot *slot = &device->upload_slots[i];
      if (slot->buffer)
        vkDestroyBuffer (device->device, slot->buffer, NULL);
      if (slot->memory)
        vkFreeMemory (device->device, slot->memory, NULL);
    }
  g_clear_pointer (&device->oneshot_pending, g_ptr_array_unref);
  g_clear_pointer (&device->fence_inflight, g_ptr_array_unref);
  g_clear_pointer (&device->fence_free, g_ptr_array_unref);

  g_clear_pointer (&device->gpu_trace, fclose);
  if (device->tile_renderer)
    device->tile_renderer_destroy (device->tile_renderer);
  pipeline_cache_save (device);
  if (device->timestamp_pool != VK_NULL_HANDLE)
    vkDestroyQueryPool (device->device, device->timestamp_pool, NULL);
  if (device->oneshot_command_pool != VK_NULL_HANDLE)
    vkDestroyCommandPool (device->device, device->oneshot_command_pool, NULL);
  if (device->command_pool != VK_NULL_HANDLE)
    vkDestroyCommandPool (device->device, device->command_pool, NULL);
  if (device->device != VK_NULL_HANDLE)
    vkDestroyDevice (device->device, NULL);
  if (device->instance != VK_NULL_HANDLE)
    vkDestroyInstance (device->instance, NULL);
  g_free (device);
}

CoglVkOneshotPending *
cogl_vk_device_defer_oneshot (CoglVkDevice    *device,
                              VkFence          fence,
                              VkCommandBuffer  command_buffer,
                              VkCommandPool    pool)
{
  CoglVkOneshotPending *pending = g_new0 (CoglVkOneshotPending, 1);

  pending->fence = fence;
  pending->command_buffer = command_buffer;
  pending->pool = pool;
  pending->submit_serial = ++device->submit_serial;

  if (!device->oneshot_pending)
    device->oneshot_pending = g_ptr_array_new ();
  g_ptr_array_add (device->oneshot_pending, pending);
  cogl_vk_image_pool_schedule (device);
  return pending;
}

static gboolean
reap_oneshots (CoglVkDevice *device,
               gboolean      force)
{
  unsigned int i = 0;

  if (!device->oneshot_pending)
    return FALSE;

  while (i < device->oneshot_pending->len)
    {
      CoglVkOneshotPending *pending =
        g_ptr_array_index (device->oneshot_pending, i);

      if (!force)
        {
          VkResult res = vkGetFenceStatus (device->device, pending->fence);

          if (res != VK_SUCCESS)
            {
              /* A failed query is not proof that the submit completed. */
              cogl_vk_device_note_vk_result (device, res);
              i++;
              continue;
            }
        }

      if (pending->upload_slot)
        pending->upload_slot->busy = FALSE;
      vkDestroyFence (device->device, pending->fence, NULL);
      vkFreeCommandBuffers (device->device, pending->pool, 1,
                            &pending->command_buffer);
      cogl_vk_retire_list_release (&pending->retired, device);
      g_free (pending);
      /* Keep submission order: the newest entry is the last one. */
      g_ptr_array_remove_index (device->oneshot_pending, i);
    }

  return device->oneshot_pending->len > 0;
}

gboolean
cogl_vk_device_reap_oneshots (CoglVkDevice *device)
{
  return reap_oneshots (device, FALSE);
}

void
cogl_vk_device_note_vk_result (CoglVkDevice *device,
                               VkResult      res)
{
  if (!device)
    return;

  if (res != VK_ERROR_DEVICE_LOST)
    return;

  if (device->device_lost)
    return;

  device->device_lost = TRUE;
  if (device->owner && device->owner->recovery_resources)
    cogl_vk_recovery_queue (device->owner);
  /* Report device loss through the Cogl graphics reset status. */
  device->reset_status = COGL_GRAPHICS_RESET_STATUS_PURGED_CONTEXT_RESET;

  if (device->has_device_fault && device->vkGetDeviceFaultInfoEXT)
    {
      VkDeviceFaultCountsEXT counts = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT,
      };
      VkResult fault_res;

      fault_res = device->vkGetDeviceFaultInfoEXT (device->device, &counts, NULL);
      if (fault_res == VK_SUCCESS || fault_res == VK_INCOMPLETE)
        {
          COGL_NOTE (WINSYS,
                     "Cogl Vulkan: DEVICE_LOST (device_fault counts: "
                     "addr=%u vendor=%u)",
                     counts.addressInfoCount,
                     counts.vendorInfoCount);
        }
      else
        {
          COGL_NOTE (WINSYS,
                     "Cogl Vulkan: DEVICE_LOST (vkGetDeviceFaultInfoEXT %d)",
                     (int) fault_res);
        }
    }
  else
    {
      COGL_NOTE (WINSYS,
                 "Cogl Vulkan: DEVICE_LOST observed (no VK_EXT_device_fault)");
    }
}

CoglGraphicsResetStatus
cogl_vk_device_get_graphics_reset_status (CoglVkDevice *device)
{
  if (!device)
    return COGL_GRAPHICS_RESET_STATUS_NO_ERROR;

  if (!device->device_lost)
    return COGL_GRAPHICS_RESET_STATUS_NO_ERROR;

  return device->reset_status;
}

int
cogl_vk_device_cmd_write_timestamp (CoglVkDevice           *device,
                                    VkCommandBuffer         cmd,
                                    VkPipelineStageFlagBits stage)
{
  uint32_t index;

  g_return_val_if_fail (device != NULL, -1);
  g_return_val_if_fail (cmd != VK_NULL_HANDLE, -1);

  if (!device->has_timestamp_query ||
      device->timestamp_pool == VK_NULL_HANDLE)
    return -1;

  index = device->timestamp_next % COGL_VK_TIMESTAMP_QUERY_COUNT;
  device->timestamp_next++;

  /* Queries must be reset before (re)use; cheap single-slot reset. */
  vkCmdResetQueryPool (cmd, device->timestamp_pool, index, 1);
  vkCmdWriteTimestamp (cmd, stage, device->timestamp_pool, index);
  return (int) index;
}

static void
gpu_trace_calibrate (CoglVkDevice *dev)
{
  VkCalibratedTimestampInfoEXT info[2] = {
    { .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,
      .timeDomain = VK_TIME_DOMAIN_DEVICE_EXT },
    { .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,
      .timeDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT },
  };
  uint64_t stamps[2];
  uint64_t deviation;

  if (dev->vkGetCalibratedTimestampsEXT (dev->device, 2, info, stamps,
                                         &deviation) != VK_SUCCESS)
    return;
  dev->gpu_trace_cal_ticks = stamps[0];
  dev->gpu_trace_cal_mono_ns = stamps[1];
}

static void
gpu_trace_init (CoglVkDevice *dev)
{
  const char *path = g_getenv ("COGL_VK_GPU_TRACE");

  if (!path || !dev->has_calibrated_timestamps || !dev->has_timestamp_query)
    return;
  dev->vkGetCalibratedTimestampsEXT =
    (PFN_vkGetCalibratedTimestampsEXT)
    vkGetDeviceProcAddr (dev->device, "vkGetCalibratedTimestampsEXT");
  if (dev->vkGetCalibratedTimestampsEXT)
    dev->gpu_trace = fopen (path, "w");
  if (dev->gpu_trace)
    gpu_trace_calibrate (dev);
}

static gboolean
gpu_trace_read_tick (CoglVkDevice *dev,
                     int           query,
                     uint64_t     *ticks)
{
  return vkGetQueryPoolResults (dev->device, dev->timestamp_pool, query, 1,
                                sizeof (*ticks), ticks, sizeof (*ticks),
                                VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
}

static int64_t
gpu_trace_mono_us (CoglVkDevice *dev,
                   uint64_t      ticks)
{
  double delta = (double) ((int64_t) (ticks - dev->gpu_trace_cal_ticks)) *
                 dev->timestamp_period;

  return (int64_t) ((dev->gpu_trace_cal_mono_ns + delta) / 1000.0);
}

/* Queue delay is begin - submit; execution is end - begin. Queries stay valid
 * for COGL_VK_TIMESTAMP_QUERY_COUNT / 2 passes, the ring below is smaller. */
void
cogl_vk_device_gpu_trace_note_submit (CoglVkDevice *dev,
                                      int           begin,
                                      int           end,
                                      VkSemaphore   timeline,
                                      uint64_t      point)
{
  CoglVkGpuTraceEntry *entry;

  if (!dev->gpu_trace || begin < 0 || end < 0 || timeline == VK_NULL_HANDLE)
    return;

  while (dev->gpu_trace_tail != dev->gpu_trace_head)
    {
      CoglVkGpuTraceEntry *oldest = &dev->gpu_trace_entries[
        dev->gpu_trace_tail % COGL_VK_GPU_TRACE_ENTRIES];
      uint64_t begin_ticks, end_ticks, completed = 0;

      /* A reused slot keeps its previous value until the reset executes. */
      if (dev->vkGetSemaphoreCounterValue (dev->device, oldest->timeline,
                                           &completed) != VK_SUCCESS ||
          completed < oldest->point)
        break;
      if (!gpu_trace_read_tick (dev, oldest->begin, &begin_ticks) ||
          !gpu_trace_read_tick (dev, oldest->end, &end_ticks))
        break;
      fprintf (dev->gpu_trace,
               "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %" G_GINT64_FORMAT "\n",
               oldest->submit_us, gpu_trace_mono_us (dev, begin_ticks),
               gpu_trace_mono_us (dev, end_ticks));
      dev->gpu_trace_tail++;
    }
  fflush (dev->gpu_trace);

  if (dev->gpu_trace_head - dev->gpu_trace_tail == COGL_VK_GPU_TRACE_ENTRIES)
    dev->gpu_trace_tail++;
  entry = &dev->gpu_trace_entries[dev->gpu_trace_head++ %
                                  COGL_VK_GPU_TRACE_ENTRIES];
  entry->begin = begin;
  entry->end = end;
  entry->timeline = timeline;
  entry->point = point;
  entry->submit_us = g_get_monotonic_time ();

  if (dev->gpu_trace_head % 256 == 0)
    gpu_trace_calibrate (dev);
}

gboolean
cogl_vk_device_get_timestamp_ns (CoglVkDevice  *device,
                                 uint32_t       query_index,
                                 uint64_t      *out_ns)
{
  uint64_t ticks = 0;
  VkResult res;

  g_return_val_if_fail (device != NULL, FALSE);
  g_return_val_if_fail (out_ns != NULL, FALSE);

  if (!device->has_timestamp_query ||
      device->timestamp_pool == VK_NULL_HANDLE ||
      query_index >= COGL_VK_TIMESTAMP_QUERY_COUNT)
    return FALSE;

  /* Non-blocking: no WAIT_BIT — matches "no hot-path fence wait" contract. */
  res = vkGetQueryPoolResults (device->device,
                               device->timestamp_pool,
                               query_index,
                               1,
                               sizeof (ticks),
                               &ticks,
                               sizeof (ticks),
                               VK_QUERY_RESULT_64_BIT);
  if (res != VK_SUCCESS)
    {
      cogl_vk_device_note_vk_result (device, res);
      return FALSE;
    }

  *out_ns = (uint64_t) ((double) ticks * (double) device->timestamp_period);
  return TRUE;
}

gboolean
cogl_vk_device_peek_last_timestamps (CoglVkDevice  *device,
                                     int           *out_begin_index,
                                     int           *out_end_index,
                                     uint64_t      *out_begin_ns,
                                     uint64_t      *out_end_ns)
{
  g_return_val_if_fail (device != NULL, FALSE);

  if (device->last_timestamp_begin < 0 || device->last_timestamp_end < 0)
    return FALSE;

  if (out_begin_index)
    *out_begin_index = device->last_timestamp_begin;
  if (out_end_index)
    *out_end_index = device->last_timestamp_end;

  /* Never WAIT_BIT — composite path must not stall on query readiness. */
  if (out_begin_ns)
    {
      if (!cogl_vk_device_get_timestamp_ns (device,
                                            (uint32_t) device->last_timestamp_begin,
                                            out_begin_ns))
        *out_begin_ns = 0;
    }
  if (out_end_ns)
    {
      if (!cogl_vk_device_get_timestamp_ns (device,
                                            (uint32_t) device->last_timestamp_end,
                                            out_end_ns))
        *out_end_ns = 0;
    }

  return TRUE;
}
