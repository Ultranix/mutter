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

/* Vulkan instance, device and graphics queue used by the Cogl driver.
 * Mutter native backend manages KMS presentation.
 *
 * Submissions use timeline semaphores when available. Normal rendering does
 * not wait for the graphics queue to become idle.
 */

#pragma once

#include "cogl/cogl-driver.h"

#include <glib.h>
#include <stdio.h>
#include <vulkan/vulkan.h>

G_BEGIN_DECLS

typedef struct _CoglVkDevice CoglVkDevice;
typedef struct _CoglVkFenceTicket CoglVkFenceTicket;
typedef struct _CoglDriverVk CoglDriverVk;

typedef enum
{
  COGL_VK_RETIRED_FRAMEBUFFER,
  COGL_VK_RETIRED_IMAGE_VIEW,
  COGL_VK_RETIRED_BUFFER,
  COGL_VK_RETIRED_MEMORY,
} CoglVkRetiredKind;

typedef struct
{
  CoglVkRetiredKind kind;
  uint64_t handle; /* VkFramebuffer / VkImageView / VkBuffer / VkDeviceMemory */
} CoglVkRetiredHandle;

/* Objects freed while a submit may still use them (cogl-fence-vk-private.h). */
typedef struct
{
  GPtrArray *images; /* CoglVkImage *, owned */
  GArray *handles; /* CoglVkRetiredHandle */
} CoglVkRetireList;

#define COGL_VK_TIMESTAMP_QUERY_COUNT 64
#define COGL_VK_GPU_TRACE_ENTRIES 24

typedef struct
{
  int begin;
  int end;
  int64_t submit_us;
  VkSemaphore timeline;
  uint64_t point;
} CoglVkGpuTraceEntry;

/* Function signature usable with headers lacking VK_EXT_device_fault. */
typedef VkResult (VKAPI_PTR *CoglVkGetDeviceFaultInfoEXT) (VkDevice device,
                                                           void     *pFaultCounts,
                                                           void     *pFaultInfo);

typedef struct
{
  VkBuffer buffer;
  VkDeviceMemory memory;
  VkDeviceSize size;
  gboolean busy;
} CoglVkUploadSlot;

struct _CoglVkDevice
{
  CoglVkUploadSlot upload_slots[3];
  uint64_t tile_draws;
  gboolean dual_source_blend;
  gboolean integrated_gpu;
  gpointer tile_renderer;
  GDestroyNotify tile_renderer_destroy;
  GObject *image_memory_monitor;
  gint *image_memory_pressure;
  GQueue image_memory_pool;
  VkDeviceSize image_memory_pool_bytes;
  GSource *image_gc_source;
  gboolean image_pool_shutdown;
  VkInstance instance;
  VkPhysicalDevice physical_device;
  VkPhysicalDeviceLimits limits;
  VkDevice device;
  /* Instance/device API version in use, at most Vulkan 1.3. */
  uint32_t api_version;
  /* Only the thread running the Cogl context may submit to graphics_queue. */
  uint32_t graphics_queue_family;
  VkQueue graphics_queue;
  gboolean graphics_supports_compute;
  /* A compute-only family when the GPU has one, else a second queue of the
   * graphics family, else graphics_queue itself.
   */
  uint32_t compute_queue_family;
  VkQueue compute_queue;
  gboolean has_dedicated_async_compute;
  /* A transfer-only family when the GPU has one, else graphics_queue. */
  uint32_t transfer_queue_family;
  VkQueue transfer_queue;
  gboolean has_dedicated_transfer;

  /* Borrowed driver pointer used to finish the current pass before destroying
   * images or views referenced by its command buffer.
   */
  CoglDriverVk *owner;

  /* Optional DRM render/primary node fd used to pick the same GPU as KMS
   * (-1 = unset; first graphics device wins).
   */
  int drm_fd;

  /* Command pool shared by rendering submissions on this device. */
  VkCommandPool command_pool;
  /* Separate pool for out-of-band oneshot clear/copy submits. Never allocate
   * oneshot CBs from command_pool while a frame CB is recording — ANV can
   * SIGSEGV in vkCmdEndRenderPass (meson MALLOC_PERTURB).
   */
  VkCommandPool oneshot_command_pool;
  /* Oneshot submits (image initialization clears) not yet observed complete,
   * in submission order; reaped by cogl_vk_device_reap_oneshots. */
  GPtrArray *oneshot_pending; /* CoglVkOneshotPending * */
  /* Counts queue submits that complete asynchronously (passes, oneshots), so
   * the newest one can be found: its completion covers all earlier work. */
  uint64_t submit_serial;

  /* VBO pipelines and vertex snapshots belong to this VkDevice. */
  GHashTable *vbo_pipes;
  VkBuffer vbo_dummy_buf;
  VkDeviceMemory vbo_dummy_mem;
  VkBuffer vbo_float_shadow_buf;
  VkDeviceMemory vbo_float_shadow_mem;
  void *vbo_float_shadow_map;
  size_t vbo_float_shadow_cap;
  size_t vbo_float_shadow_used;
  GHashTable *vbo_snapshots;
  size_t vbo_snapshot_source_bytes;

  gboolean has_dma_buf;
  gboolean has_drm_modifiers;
  gboolean has_external_semaphore_fd;
  gboolean has_timeline_semaphore;
  gboolean has_queue_family_foreign;
  gboolean has_sampler_ycbcr;
  /* timestampPeriod > 0 and queue timestampValidBits > 0. */
  gboolean has_timestamp_query;
  /* Whether device-loss diagnostics can query VK_EXT_device_fault. */
  gboolean has_device_fault;
  /* VK_KHR_push_descriptor: bind the hot texture sampler straight into the
   * command buffer, skipping per-draw vkAllocateDescriptorSets/Update.
   */
  gboolean has_push_descriptor;
  gboolean has_global_priority;
  /* Vulkan 1.3 core or the corresponding device extensions. */
  gboolean has_synchronization2;
  gboolean has_dynamic_rendering;
  /* runtimeDescriptorArray, partiallyBound, non-uniform sampled image index. */
  gboolean has_descriptor_indexing;
  /* Sampled images may be updated after bind and while pending. */
  gboolean has_descriptor_update_after_bind;
  /* Largest update-after-bind sampled image array a stage can see. */
  uint32_t max_bindless_sampled_images;
  VkPipelineCache pipeline_cache;
  gboolean has_calibrated_timestamps;

  /* COGL_VK_GPU_TRACE=<path>: per-pass submit/GPU begin/GPU end, in us. */
  FILE *gpu_trace;
  PFN_vkGetCalibratedTimestampsEXT vkGetCalibratedTimestampsEXT;
  uint64_t gpu_trace_cal_ticks;
  uint64_t gpu_trace_cal_mono_ns;
  unsigned int gpu_trace_head;
  unsigned int gpu_trace_tail;
  CoglVkGpuTraceEntry gpu_trace_entries[COGL_VK_GPU_TRACE_ENTRIES];

  /* Nanoseconds per timestamp tick (VkPhysicalDeviceLimits::timestampPeriod).
   */
  float timestamp_period;
  uint32_t timestamp_valid_bits;
  VkQueryPool timestamp_pool;
  uint32_t timestamp_next; /* ring index into timestamp_pool */
  /* Last submitted pass begin/end query indices (-1 = none). Debug only. */
  int last_timestamp_begin;
  int last_timestamp_end;

  /* Sticky: set on VK_ERROR_DEVICE_LOST (submit / fence / export). */
  gboolean device_lost;
  CoglGraphicsResetStatus reset_status;

  /* Available tickets and submissions awaiting completion. */
  GPtrArray *fence_free;     /* CoglVkFenceTicket * */
  GPtrArray *fence_inflight; /* CoglVkFenceTicket * */

  PFN_vkGetMemoryFdKHR vkGetMemoryFdKHR;
  PFN_vkGetMemoryFdPropertiesKHR vkGetMemoryFdPropertiesKHR;
  PFN_vkGetSemaphoreFdKHR vkGetSemaphoreFdKHR;
  PFN_vkImportSemaphoreFdKHR vkImportSemaphoreFdKHR;
  PFN_vkGetFenceFdKHR vkGetFenceFdKHR;
  /* Core 1.2 / KHR_timeline_semaphore — must not call the libvulkan stub
   * (can be NULL); always resolve via vkGetDeviceProcAddr.
   */
  PFN_vkGetSemaphoreCounterValue vkGetSemaphoreCounterValue;
  PFN_vkGetPhysicalDeviceImageFormatProperties2
    vkGetPhysicalDeviceImageFormatProperties2;
  CoglVkGetDeviceFaultInfoEXT vkGetDeviceFaultInfoEXT;
  /* VK_KHR_push_descriptor; NULL when the extension is absent. */
  PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSetKHR;
  /* NULL unless has_synchronization2 / has_dynamic_rendering. */
  PFN_vkCmdPipelineBarrier2 vkCmdPipelineBarrier2;
  PFN_vkQueueSubmit2 vkQueueSubmit2;
  PFN_vkCmdBeginRendering vkCmdBeginRendering;
  PFN_vkCmdEndRendering vkCmdEndRendering;
};

CoglVkDevice * cogl_vk_device_new (int      drm_fd,
                                   GError **error);

void cogl_vk_device_free (CoglVkDevice *device);

typedef struct
{
  VkFence fence;
  VkCommandBuffer command_buffer;
  VkCommandPool pool;
  uint64_t submit_serial;
  CoglVkRetireList retired;
  CoglVkUploadSlot *upload_slot;
} CoglVkOneshotPending;

/* Drain inflight tickets whose timeline has signaled into fence_free. */
void cogl_vk_device_drain_fence_pool (CoglVkDevice *device);

/* Hand a submitted oneshot command buffer and its fence to the device; both
 * are freed once the fence is observed signaled. Queue order alone makes the
 * work visible to later submits, so the submitter need not wait. Objects the
 * oneshot uses go on the returned entry's retire list. */
CoglVkOneshotPending * cogl_vk_device_defer_oneshot (CoglVkDevice    *device,
                                                     VkFence          fence,
                                                     VkCommandBuffer  command_buffer,
                                                     VkCommandPool    pool);

/* Free completed oneshots; returns TRUE if any are still executing. */
gboolean cogl_vk_device_reap_oneshots (CoglVkDevice *device);

/* Record DEVICE_LOST (and optional device_fault note) for reset-status. */
void cogl_vk_device_note_vk_result (CoglVkDevice *device,
                                    VkResult      res);

CoglGraphicsResetStatus
cogl_vk_device_get_graphics_reset_status (CoglVkDevice *device);

/* Write a GPU timestamp; returns query index or -1 if unsupported. */
int cogl_vk_device_cmd_write_timestamp (CoglVkDevice           *device,
                                        VkCommandBuffer         cmd,
                                        VkPipelineStageFlagBits stage);

/* Non-blocking read; FALSE if unavailable / unsupported. No CPU fence wait. */
void cogl_vk_device_gpu_trace_note_submit (CoglVkDevice *dev,
                                           int           begin,
                                           int           end,
                                           VkSemaphore   timeline,
                                           uint64_t      point);

gboolean cogl_vk_device_get_timestamp_ns (CoglVkDevice  *device,
                                          uint32_t       query_index,
                                          uint64_t      *out_ns);

/* Debug: last pass begin/end query indices; optional non-blocking ns (NULL
 * ok).
 * Returns FALSE if no timestamps recorded; never waits on GPU.
 */
gboolean cogl_vk_device_peek_last_timestamps (CoglVkDevice  *device,
                                              int           *out_begin_index,
                                              int           *out_end_index,
                                              uint64_t      *out_begin_ns,
                                              uint64_t      *out_end_ns);

G_END_DECLS
