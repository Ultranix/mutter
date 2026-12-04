/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "tile_vk_context.h"

VkResult
tile_vk_context_init (TileVkContext *ctx, const TileVkDevice *vk)
{
  VkDescriptorSetLayoutBinding textures = {
    .binding = 0, .descriptorCount = TILE_BINDLESS_POOL_SIZE,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT,
  };
  VkDescriptorBindingFlags binding_flags = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
  VkDescriptorSetLayoutBindingFlagsCreateInfo flags = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
    .bindingCount = 1, .pBindingFlags = &binding_flags,
  };
  VkDescriptorSetLayoutCreateInfo layout = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .pNext = &flags, .bindingCount = 1, .pBindings = &textures,
  };
  VkDescriptorSetLayoutSupport support = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT,
  };
  VkPipelineLayoutCreateInfo pipeline = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1, .pSetLayouts = &ctx->layout,
  };
  VkDescriptorPoolSize size = { textures.descriptorType, textures.descriptorCount };
  VkDescriptorPoolCreateInfo pool = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &size,
  };
  VkDescriptorSetAllocateInfo allocate = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
    .descriptorSetCount = 1, .pSetLayouts = &ctx->layout,
  };
  VkCommandPoolCreateInfo commands = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
    .queueFamilyIndex = vk->graphics_family,
  };
  VkFenceCreateInfo fence = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
  VkResult result;

  *ctx = (TileVkContext) { .vk = *vk };
  /* Set-layout support alone does not check the per-stage limits used
   * when this set is actually bound through a pipeline layout. */
  VkPhysicalDeviceDescriptorIndexingProperties indexed = {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES,
  };
  VkPhysicalDeviceProperties2 properties = {
    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
    .pNext = &indexed,
  };
  vkGetPhysicalDeviceProperties2 (vk->physical_device, &properties);
  const VkPhysicalDeviceLimits *limits = &properties.properties.limits;
  if (limits->maxPerStageDescriptorSampledImages < textures.descriptorCount ||
      limits->maxDescriptorSetSampledImages < textures.descriptorCount ||
      limits->maxPerStageDescriptorSamplers < textures.descriptorCount ||
      limits->maxDescriptorSetSamplers < textures.descriptorCount ||
      limits->maxPerStageResources < textures.descriptorCount)
    {
      if (!vk->update_after_bind ||
          indexed.maxDescriptorSetUpdateAfterBindSampledImages < textures.descriptorCount ||
          indexed.maxPerStageDescriptorUpdateAfterBindSampledImages < textures.descriptorCount ||
          indexed.maxPerStageDescriptorUpdateAfterBindSamplers < textures.descriptorCount ||
          indexed.maxDescriptorSetUpdateAfterBindSamplers < textures.descriptorCount ||
          indexed.maxPerStageUpdateAfterBindResources < textures.descriptorCount ||
          indexed.maxUpdateAfterBindDescriptorsInAllPools < textures.descriptorCount)
        return VK_ERROR_FEATURE_NOT_PRESENT;
      binding_flags |= VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT;
      layout.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
      pool.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    }
  vkGetDescriptorSetLayoutSupport (vk->device, &layout, &support);
  if (!support.supported)
    return VK_ERROR_FEATURE_NOT_PRESENT;
  result = vkCreateDescriptorSetLayout (vk->device, &layout, NULL, &ctx->layout);
  if (result != VK_SUCCESS)
    return result;
  result = vkCreatePipelineLayout (vk->device, &pipeline, NULL, &ctx->pipeline_layout);
  if (result != VK_SUCCESS)
    return result;
  result = vkCreateDescriptorPool (vk->device, &pool, NULL, &ctx->descriptors);
  if (result != VK_SUCCESS)
    return result;
  allocate.descriptorPool = ctx->descriptors;
  result = vkAllocateDescriptorSets (vk->device, &allocate, &ctx->textures);
  if (result != VK_SUCCESS)
    return result;
  result = vkCreateCommandPool (vk->device, &commands, NULL, &ctx->commands);
  if (result != VK_SUCCESS)
    return result;
  return vkCreateFence (vk->device, &fence, NULL, &ctx->startup_fence);
}

/* Submit once during exclusive queue handoff at startup. No window or KMS
 * buffer is touched. The fence proves the driver executed these commands. */
VkResult
tile_vk_context_submit_probe (TileVkContext *ctx)
{
  VkCommandBufferAllocateInfo alloc = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
    .commandPool = ctx->commands, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
    .commandBufferCount = 1,
  };
  VkCommandBufferBeginInfo begin = {
    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
  };
  VkDependencyInfo dependency = { .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
  VkRenderingInfo rendering = {
    .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
    .renderArea.extent = { 1, 1 }, .layerCount = 1,
  };
  VkCommandBufferSubmitInfo command = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
  VkSubmitInfo2 submit = {
    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
    .commandBufferInfoCount = 1, .pCommandBufferInfos = &command,
  };
  VkResult result = vkAllocateCommandBuffers (ctx->vk.device, &alloc, &command.commandBuffer);
  if (result != VK_SUCCESS)
    return result;
  result = vkBeginCommandBuffer (command.commandBuffer, &begin);
  if (result != VK_SUCCESS)
    return result;
  vkCmdBindDescriptorSets (command.commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                           ctx->pipeline_layout, 0, 1, &ctx->textures, 0, NULL);
  ctx->vk.barrier2 (command.commandBuffer, &dependency);
  ctx->vk.begin_rendering (command.commandBuffer, &rendering);
  ctx->vk.end_rendering (command.commandBuffer);
  result = vkEndCommandBuffer (command.commandBuffer);
  if (result != VK_SUCCESS)
    return result;
  return ctx->vk.submit2 (ctx->vk.graphics_queue, 1, &submit, ctx->startup_fence);
}

void
tile_vk_context_clear (TileVkContext *ctx)
{
  VkDevice device = ctx->vk.device;

  vkDestroyFence (device, ctx->startup_fence, NULL);
  vkDestroyCommandPool (device, ctx->commands, NULL);
  vkDestroyDescriptorPool (device, ctx->descriptors, NULL);
  vkDestroyPipelineLayout (device, ctx->pipeline_layout, NULL);
  vkDestroyDescriptorSetLayout (device, ctx->layout, NULL);
}
