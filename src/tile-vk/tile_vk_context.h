/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "tile_vk_types.h"

typedef struct
{
  VkPhysicalDevice physical_device;
  VkDevice device;
  bool update_after_bind;
  uint32_t graphics_family;
  VkQueue graphics_queue;
  PFN_vkCmdBeginRendering begin_rendering;
  PFN_vkCmdEndRendering end_rendering;
  PFN_vkQueueSubmit2 submit2;
  PFN_vkCmdPipelineBarrier2 barrier2;
} TileVkDevice;

typedef struct
{
  TileVkDevice vk;
  VkDescriptorSetLayout layout;
  VkPipelineLayout pipeline_layout;
  VkDescriptorPool descriptors;
  VkDescriptorSet textures;
  VkCommandPool commands;
  VkFence startup_fence;
} TileVkContext;

VkResult tile_vk_context_init (TileVkContext *ctx, const TileVkDevice *vk);
VkResult tile_vk_context_submit_probe (TileVkContext *ctx);
void tile_vk_context_clear (TileVkContext *ctx);
