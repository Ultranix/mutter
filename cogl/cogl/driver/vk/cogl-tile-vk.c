/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "config.h"
#include "cogl/driver/vk/cogl-tile-vk-private.h"
#include "cogl/driver/vk/cogl-driver-vk-private.h"
#include "cogl/driver/vk/cogl-framebuffer-vk-private.h"
#include "cogl/driver/vk/cogl-texture-driver-vk-private.h"
#include "cogl/driver/vk/cogl-pipeline-vk-private.h"
#include "cogl/driver/vk/cogl-vk-debug-private.h"
#include "cogl/cogl-context-private.h"
#include "cogl/cogl-debug.h"
#include "cogl/cogl-framebuffer-private.h"
#include "cogl/cogl-texture-private.h"
#include "cogl/driver/vk/cogl-vk-interop-private.h"
#include "cogl/cogl-clip-stack.h"
#include "cogl/cogl-pipeline-layer-private.h"
#include "cogl/cogl-pipeline-private.h"
#include "cogl/cogl-pipeline-state-private.h"
#include "src/tile-vk/tile_binner.h"

#include <shaderc/shaderc.h>
#include <math.h>
#include <string.h>

#define MAX_BATCH_SAMPLERS 64
#define TILE_SLOT_POOL_MAX 64
#define TILE_SLOT_INITIAL_BYTES (256u * 1024u)
#define BLUR_SET_POOL_MAX 32

typedef struct
{
  float rect[4], uv[4];
  uint32_t color, sampler_index, replace, padding;
} GpuLayer;

typedef struct _TileRenderer TileRenderer;

typedef struct
{
  TileRenderer *owner;
  VkBuffer buffer;
  VkDeviceMemory memory;
  void *mapped;
  VkDeviceSize capacity;
  VkDescriptorSet set;
} TileBatchSlot;

typedef struct
{
  TileRenderer *owner;
  VkDescriptorSet set;
} BlurSetHandle;

struct _TileRenderer
{
  VkDevice device;
  uint32_t max_samplers;
  uint32_t host_mem_type;
  gboolean have_host_mem_type;

  VkDescriptorSetLayout layout;
  VkPipelineLayout pipeline_layout;
  VkDescriptorPool descriptor_pool;
  VkShaderModule vertex, fragment, fragment_opaque;
  GHashTable *pipelines;
  GHashTable *pipelines_opaque;
  GPtrArray *all_slots;   /* owns TileBatchSlot * */
  GPtrArray *free_slots;  /* borrowed TileBatchSlot * ready for reuse */

  /* Async Compute escape-path composite pipeline (optional). */
  VkDescriptorSetLayout async_layout;
  VkPipelineLayout async_pipeline_layout;
  VkPipeline async_pipeline;
  gboolean tried_async;

  /* Persistent SLM/LDS compute blur resources. */
  VkDescriptorSetLayout blur_layout;
  VkPipelineLayout blur_pipeline_layout;
  VkDescriptorPool blur_pool;
  VkSampler blur_sampler;
  VkPipeline blur_pipeline;
  GPtrArray *all_blur_sets;   /* owns BlurSetHandle * */
  GPtrArray *free_blur_sets;  /* borrowed BlurSetHandle * */
  gboolean tried_blur;

  gboolean ready;
};

typedef struct
{
  GpuLayer gpu[TILE_MAX_LAYERS];
  TileGpuLayer bounds[TILE_MAX_LAYERS];
  int32_t damage[TILE_MAX_LAYERS][4];
  VkDescriptorImageInfo descriptors[MAX_BATCH_SAMPLERS];
  CoglTexture2DVk *textures[MAX_BATCH_SAMPLERS];
  uint32_t n_textures, n_layers;
} JournalBatch;

_Static_assert (sizeof (GpuLayer) == 48, "Shader layer stride");

static void
destroy_batch_slot (gpointer data)
{
  TileBatchSlot *slot = data;
  VkDevice device = slot->owner->device;

  if (slot->mapped && slot->memory != VK_NULL_HANDLE)
    vkUnmapMemory (device, slot->memory);
  if (slot->buffer != VK_NULL_HANDLE)
    vkDestroyBuffer (device, slot->buffer, NULL);
  if (slot->memory != VK_NULL_HANDLE)
    vkFreeMemory (device, slot->memory, NULL);
  g_free (slot);
}

static void
return_batch_slot (gpointer data)
{
  TileBatchSlot *slot = data;

  g_ptr_array_add (slot->owner->free_slots, slot);
}

static void
return_blur_set (gpointer data)
{
  BlurSetHandle *handle = data;

  g_ptr_array_add (handle->owner->free_blur_sets, handle);
}

static void
release_renderer (gpointer data)
{
  TileRenderer *r = data;
  GHashTableIter iter;
  gpointer value;

  g_clear_pointer (&r->free_slots, g_ptr_array_unref);
  g_clear_pointer (&r->all_slots, g_ptr_array_unref);
  g_clear_pointer (&r->free_blur_sets, g_ptr_array_unref);
  g_clear_pointer (&r->all_blur_sets, g_ptr_array_unref);

  g_hash_table_iter_init (&iter, r->pipelines);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    vkDestroyPipeline (r->device, (VkPipeline) (uintptr_t) value, NULL);
  g_hash_table_unref (r->pipelines);
  g_hash_table_iter_init (&iter, r->pipelines_opaque);
  while (g_hash_table_iter_next (&iter, NULL, &value))
    vkDestroyPipeline (r->device, (VkPipeline) (uintptr_t) value, NULL);
  g_hash_table_unref (r->pipelines_opaque);

  if (r->async_pipeline != VK_NULL_HANDLE)
    vkDestroyPipeline (r->device, r->async_pipeline, NULL);
  if (r->async_pipeline_layout != VK_NULL_HANDLE)
    vkDestroyPipelineLayout (r->device, r->async_pipeline_layout, NULL);
  if (r->async_layout != VK_NULL_HANDLE)
    vkDestroyDescriptorSetLayout (r->device, r->async_layout, NULL);

  if (r->blur_pipeline != VK_NULL_HANDLE)
    vkDestroyPipeline (r->device, r->blur_pipeline, NULL);
  if (r->blur_sampler != VK_NULL_HANDLE)
    vkDestroySampler (r->device, r->blur_sampler, NULL);
  if (r->blur_pool != VK_NULL_HANDLE)
    vkDestroyDescriptorPool (r->device, r->blur_pool, NULL);
  if (r->blur_pipeline_layout != VK_NULL_HANDLE)
    vkDestroyPipelineLayout (r->device, r->blur_pipeline_layout, NULL);
  if (r->blur_layout != VK_NULL_HANDLE)
    vkDestroyDescriptorSetLayout (r->device, r->blur_layout, NULL);

  if (r->descriptor_pool != VK_NULL_HANDLE)
    vkDestroyDescriptorPool (r->device, r->descriptor_pool, NULL);
  if (r->fragment_opaque != VK_NULL_HANDLE)
    vkDestroyShaderModule (r->device, r->fragment_opaque, NULL);
  if (r->fragment != VK_NULL_HANDLE)
    vkDestroyShaderModule (r->device, r->fragment, NULL);
  if (r->vertex != VK_NULL_HANDLE)
    vkDestroyShaderModule (r->device, r->vertex, NULL);
  if (r->pipeline_layout != VK_NULL_HANDLE)
    vkDestroyPipelineLayout (r->device, r->pipeline_layout, NULL);
  if (r->layout != VK_NULL_HANDLE)
    vkDestroyDescriptorSetLayout (r->device, r->layout, NULL);
  g_free (r);
}

static gboolean
load_shader (TileRenderer *r, shaderc_compiler_t compiler, shaderc_compile_options_t options,
             const char *path, shaderc_shader_kind kind, VkShaderModule *module)
{
  g_autoptr (GBytes) bytes = g_resources_lookup_data (path, 0, NULL);
  if (!bytes)
    return FALSE;
  shaderc_compilation_result_t spv = shaderc_compile_into_spv (
    compiler, g_bytes_get_data (bytes, NULL), g_bytes_get_size (bytes),
    kind, path, "main", options);
  if (!spv)
    return FALSE;
  gboolean compiled = shaderc_result_get_compilation_status (spv) == shaderc_compilation_status_success;
  if (compiled)
    {
      VkShaderModuleCreateInfo info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = shaderc_result_get_length (spv),
        .pCode = (const uint32_t *) shaderc_result_get_bytes (spv),
      };
      compiled = vkCreateShaderModule (r->device, &info, NULL, module) == VK_SUCCESS;
    }
  else
    g_warning ("Tile shader %s: %s", path, shaderc_result_get_error_message (spv));
  shaderc_result_release (spv);
  return compiled;
}

static TileRenderer *
get_renderer (CoglVkDevice *dev)
{
  TileRenderer *r = dev->tile_renderer;
  if (r)
    return r->ready ? r : NULL;
  r = g_new0 (TileRenderer, 1);
  dev->tile_renderer = r;
  dev->tile_renderer_destroy = release_renderer;
  r->device = dev->device;
  r->pipelines = g_hash_table_new (NULL, NULL);
  r->pipelines_opaque = g_hash_table_new (NULL, NULL);
  r->all_slots = g_ptr_array_new_with_free_func (destroy_batch_slot);
  r->free_slots = g_ptr_array_new ();
  r->all_blur_sets = g_ptr_array_new_with_free_func (g_free);
  r->free_blur_sets = g_ptr_array_new ();

  uint32_t max_stage_samplers = MIN (dev->limits.maxPerStageDescriptorSampledImages,
                                     dev->limits.maxPerStageDescriptorSamplers);
  r->max_samplers = CLAMP (max_stage_samplers, 16u, (uint32_t) MAX_BATCH_SAMPLERS);

  VkDescriptorSetLayoutBinding bindings[] = {
    { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL },
    { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    { 2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    { 3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, r->max_samplers, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
  };
  VkDescriptorBindingFlags flags[] = { 0, 0, 0, VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT };
  VkDescriptorSetLayoutBindingFlagsCreateInfo partial = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
    .bindingCount = G_N_ELEMENTS (flags), .pBindingFlags = flags,
  };
  VkDescriptorSetLayoutCreateInfo layout = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .pNext = &partial,
    .bindingCount = G_N_ELEMENTS (bindings), .pBindings = bindings,
  };
  VkPushConstantRange target = { VK_SHADER_STAGE_VERTEX_BIT, 0, 2 * sizeof (float) };
  VkPipelineLayoutCreateInfo pipeline = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    .setLayoutCount = 1, .pSetLayouts = &r->layout,
    .pushConstantRangeCount = 1, .pPushConstantRanges = &target,
  };
  VkDescriptorPoolSize pool_sizes[] = {
    { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * TILE_SLOT_POOL_MAX },
    { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, r->max_samplers * TILE_SLOT_POOL_MAX },
  };
  VkDescriptorPoolCreateInfo pool_info = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .maxSets = TILE_SLOT_POOL_MAX,
    .poolSizeCount = G_N_ELEMENTS (pool_sizes),
    .pPoolSizes = pool_sizes,
  };

  if (vkCreateDescriptorSetLayout (r->device, &layout, NULL, &r->layout) != VK_SUCCESS ||
      vkCreatePipelineLayout (r->device, &pipeline, NULL, &r->pipeline_layout) != VK_SUCCESS ||
      vkCreateDescriptorPool (r->device, &pool_info, NULL, &r->descriptor_pool) != VK_SUCCESS)
    return NULL;

  shaderc_compiler_t compiler = shaderc_compiler_initialize ();
  shaderc_compile_options_t options = shaderc_compile_options_initialize ();
  shaderc_compile_options_t opaque_options = shaderc_compile_options_initialize ();
  if (compiler && options && opaque_options)
    {
      shaderc_compile_options_set_target_env (options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
      shaderc_compile_options_set_target_env (opaque_options, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_1);
      shaderc_compile_options_add_macro_definition (opaque_options, "OPAQUE_TILE", 11, "1", 1);
      if (dev->dual_source_blend)
        shaderc_compile_options_add_macro_definition (options, "DUAL_SOURCE", 11, "1", 1);
      r->ready = load_shader (r, compiler, options, "/org/gnome/mutter/tile-vk/composite.vert",
                              shaderc_vertex_shader, &r->vertex) &&
                 load_shader (r, compiler, options, "/org/gnome/mutter/tile-vk/composite.frag",
                              shaderc_fragment_shader, &r->fragment) &&
                 load_shader (r, compiler, opaque_options, "/org/gnome/mutter/tile-vk/composite.frag",
                              shaderc_fragment_shader, &r->fragment_opaque);
    }
  if (opaque_options) shaderc_compile_options_release (opaque_options);
  if (options) shaderc_compile_options_release (options);
  if (compiler) shaderc_compiler_release (compiler);
  return r->ready ? r : NULL;
}

static VkPipeline
get_pipeline_variant (TileRenderer *r, CoglVkDevice *dev, VkFormat format, gboolean opaque)
{
  GHashTable *table = opaque ? r->pipelines_opaque : r->pipelines;
  gpointer key = GUINT_TO_POINTER (format);
  gpointer cached;
  if (g_hash_table_lookup_extended (table, key, NULL, &cached))
    return (VkPipeline) (uintptr_t) cached;
  VkFormatProperties properties;
  vkGetPhysicalDeviceFormatProperties (dev->physical_device, format, &properties);
  VkFormatFeatureFlags req_feat = opaque
    ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT
    : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
  if (!(properties.optimalTilingFeatures & req_feat))
    return VK_NULL_HANDLE;
  VkPipeline pipe = VK_NULL_HANDLE;
  VkPipelineRenderingCreateInfo rendering = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
    .colorAttachmentCount = 1, .pColorAttachmentFormats = &format,
  };
  VkPipelineShaderStageCreateInfo stages[] = {
    { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = r->vertex, .pName = "main" },
    { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
      .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
      .module = opaque ? r->fragment_opaque : r->fragment, .pName = "main" },
  };
  VkPipelineVertexInputStateCreateInfo vertex = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
  VkPipelineInputAssemblyStateCreateInfo assembly = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
    .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
  };
  VkPipelineViewportStateCreateInfo viewport = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1,
  };
  VkPipelineRasterizationStateCreateInfo raster = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
    .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1,
  };
  VkPipelineMultisampleStateCreateInfo samples = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
  };
  VkPipelineColorBlendAttachmentState att = {
    .blendEnable = opaque ? VK_FALSE : VK_TRUE,
    .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstColorBlendFactor = dev->dual_source_blend ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
    .dstAlphaBlendFactor = dev->dual_source_blend ? VK_BLEND_FACTOR_SRC1_ALPHA : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
  };
  VkPipelineColorBlendStateCreateInfo blend = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att,
  };
  VkDynamicState dynamic[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
  VkPipelineDynamicStateCreateInfo dyn = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
    .dynamicStateCount = G_N_ELEMENTS (dynamic), .pDynamicStates = dynamic,
  };
  VkGraphicsPipelineCreateInfo info = {
    .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering,
    .layout = r->pipeline_layout, .stageCount = 2, .pStages = stages,
    .pVertexInputState = &vertex, .pInputAssemblyState = &assembly,
    .pViewportState = &viewport, .pRasterizationState = &raster,
    .pMultisampleState = &samples, .pColorBlendState = &blend, .pDynamicState = &dyn,
  };
  VkResult result = vkCreateGraphicsPipelines (r->device, dev->pipeline_cache, 1, &info, NULL, &pipe);
  cogl_vk_device_note_vk_result (dev, result);
  if (result != VK_SUCCESS)
    pipe = VK_NULL_HANDLE;
  g_hash_table_insert (table, key, (gpointer) (uintptr_t) pipe);
  return pipe;
}

static CoglPipeline *
get_replace_pipeline (CoglContext *ctx)
{
  static CoglPipelineKey key = "cogl-tile-replace";
  CoglPipeline *pipeline = cogl_context_get_named_pipeline (ctx, &key);
  if (!pipeline)
    {
      CoglPipeline *created = cogl_pipeline_new (ctx);
      cogl_pipeline_set_layer_combine (created, 0, "RGBA = REPLACE (TEXTURE)", NULL);
      cogl_pipeline_set_blend (created, "RGBA = ADD (SRC_COLOR, 0)", NULL);
      cogl_context_set_named_pipeline (ctx, &key, created);
      pipeline = cogl_context_get_named_pipeline (ctx, &key);
    }
  return pipeline;
}

static gboolean
skip_tile_layer (const char *reason)
{
  cogl_vk_debug_log ("tile", "ineligible: %s", reason);
  return FALSE;
}

static gboolean
add_clipped_layer (JournalBatch *batch, CoglJournal *journal, CoglJournalEntry *entry,
                   CoglDriverVk *driver, CoglVkImage *target, MtkRectangle clip,
                   uint32_t max_samplers)
{
  CoglFramebuffer *fb = journal->framebuffer;
  CoglContext *ctx = cogl_framebuffer_get_context (fb);
  CoglPipeline *pipeline = entry->pipeline;
  unsigned long state = COGL_PIPELINE_STATE_ALL &
    ~(COGL_PIPELINE_STATE_COLOR | COGL_PIPELINE_STATE_LAYERS | COGL_PIPELINE_STATE_REAL_BLEND_ENABLE);
  CoglPipeline *base = cogl_context_get_default_pipeline (ctx);
  CoglPipeline *blend = _cogl_pipeline_get_authority (pipeline, COGL_PIPELINE_STATE_BLEND);
  gboolean replace = !_cogl_pipeline_blend_state_equal (
    blend, _cogl_pipeline_get_authority (base, COGL_PIPELINE_STATE_BLEND));
  if (replace && (!driver->vk_device->dual_source_blend || !_cogl_pipeline_blend_state_equal (
      blend, _cogl_pipeline_get_authority (get_replace_pipeline (ctx), COGL_PIPELINE_STATE_BLEND))))
    return skip_tile_layer ("blend equation");
  if (entry->n_layers > 1 ||
      !_cogl_pipeline_equal (pipeline, base, state & ~COGL_PIPELINE_STATE_BLEND, 0))
    return skip_tile_layer ("layers or custom pipeline state");
  if (entry->viewport[0] != 0 || entry->viewport[1] != 0 ||
      entry->viewport[2] != target->width || entry->viewport[3] != target->height)
    return skip_tile_layer ("viewport");

  int cx = clip.x, cy = clip.y, cr = clip.x + clip.width, cb = clip.y + clip.height;
  float *data = &g_array_index (journal->vertices, float, entry->array_offset);
  float *v = data + 1;
  float p[16];
  _cogl_journal_entry_to_screen_polygon (fb, entry, v, p);
  for (int i = 0; i < 4; i++)
    if (!isfinite (p[i*4]) || !isfinite (p[i*4+1]) ||
        !isfinite (p[i*4+2]) || !isfinite (p[i*4+3]) ||
        p[i*4+3] <= 0 || p[i*4+3] != p[3] || fabsf (p[i*4+2]) > p[3])
      return skip_tile_layer ("projection");
  if (p[0] != p[4] || p[1] != p[13] || p[8] != p[12] || p[5] != p[9])
    return skip_tile_layer ("rotated rectangle");
  float x = p[0], y = p[1], w = p[8] - x, h = p[9] - y;
  if (!w || !h)
    return TRUE;
  float left = fmaxf (cx, fminf (x, x+w)), right = fminf (cr, fmaxf (x, x+w));
  float top = fmaxf (cy, fminf (y, y+h)), bottom = fminf (cb, fmaxf (y, y+h));
  if (right <= left || bottom <= top)
    return TRUE;
  /* Snap near-integer edges while supporting fractional-scaled subpixel quads. */
  if (fabsf (left - roundf (left)) <= 0.001f)
    left = roundf (left);
  if (fabsf (right - roundf (right)) <= 0.001f)
    right = roundf (right);
  if (fabsf (top - roundf (top)) <= 0.001f)
    top = roundf (top);
  if (fabsf (bottom - roundf (bottom)) <= 0.001f)
    bottom = roundf (bottom);
  if (right <= left || bottom <= top)
    return TRUE;

  if (batch->n_layers == TILE_MAX_LAYERS)
    return skip_tile_layer ("layer capacity");
  uint32_t i = batch->n_layers;
  GpuLayer *gpu = &batch->gpu[i];
  TileGpuLayer *b = &batch->bounds[i];
  uint8_t *rgba = (uint8_t *) data;
  if (rgba[0] > rgba[3] || rgba[1] > rgba[3] || rgba[2] > rgba[3])
    return skip_tile_layer ("unpremultiplied color");
  gpu->color = rgba[0] | ((uint32_t) rgba[1] << 8) |
               ((uint32_t) rgba[2] << 16) | ((uint32_t) rgba[3] << 24);
  gpu->replace = replace;
  gpu->sampler_index = UINT32_MAX;
  gboolean opaque = rgba[3] == 255;
  if (entry->n_layers)
    {
      CoglPipelineLayer *layer = _cogl_pipeline_get_layer (pipeline, 0);
      unsigned long mask = COGL_PIPELINE_LAYER_STATE_ALL &
        ~(COGL_PIPELINE_LAYER_STATE_TEXTURE_DATA | COGL_PIPELINE_LAYER_STATE_SAMPLER);
      if (!_cogl_pipeline_layer_equal (layer, cogl_context_get_default_layer_0 (ctx), mask))
        {
          if (!_cogl_pipeline_layer_equal (layer, _cogl_pipeline_get_layer (get_replace_pipeline (ctx), 0), mask))
            return skip_tile_layer ("texture layer state");
          gpu->color = UINT32_MAX;
          opaque = TRUE;
        }
      CoglTexture *texture = _cogl_pipeline_layer_get_texture (layer);
      if (!COGL_IS_TEXTURE_2D_VK (texture))
        return skip_tile_layer ("texture type");
      CoglTexture2DVk *tex = COGL_TEXTURE_2D_VK (texture);
      CoglVkImage *img = cogl_texture_2d_vk_peek_image (tex);
      if (!img || img == target || img->is_ycbcr || !img->view)
        return skip_tile_layer ("texture image");
      VkSampler sampler = cogl_driver_vk_peek_sampler (driver, _cogl_pipeline_layer_get_sampler_state (layer));
      if (!sampler)
        return skip_tile_layer ("sampler");
      uint32_t slot = 0;
      while (slot < batch->n_textures &&
             (batch->textures[slot] != tex || batch->descriptors[slot].sampler != sampler))
        slot++;
      if (slot == max_samplers)
        return skip_tile_layer ("descriptor capacity");
      batch->textures[slot] = tex;
      batch->descriptors[slot] = (VkDescriptorImageInfo) {
        sampler, img->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
      };
      batch->n_textures = MAX (batch->n_textures, slot+1);
      gpu->sampler_index = slot;
      gpu->uv[0] = v[2] + ((left-x)/w) * (v[6]-v[2]);
      gpu->uv[2] = v[2] + ((right-x)/w) * (v[6]-v[2]);
      gpu->uv[1] = v[3] + ((top-y)/h) * (v[7]-v[3]);
      gpu->uv[3] = v[3] + ((bottom-y)/h) * (v[7]-v[3]);
      opaque = opaque && !(cogl_texture_get_format (texture) & COGL_A_BIT);
    }
  if (!cogl_framebuffer_is_y_flipped (fb))
    {
      float a = top, uv = gpu->uv[1];
      top = target->height-bottom; bottom = target->height-a;
      gpu->uv[1] = gpu->uv[3]; gpu->uv[3] = uv;
    }
  gpu->rect[0] = left; gpu->rect[1] = top;
  gpu->rect[2] = right-left; gpu->rect[3] = bottom-top;
  memcpy (b->dst_rect, gpu->rect, sizeof b->dst_rect);
  b->opacity = replace ? 1.f : ((gpu->color >> 24) / 255.f);
  b->flags = (opaque || replace) ? TILE_LAYER_FLAG_OPAQUE : 0;

  int32_t dx1 = (int32_t) floorf (gpu->rect[0]);
  int32_t dy1 = (int32_t) floorf (gpu->rect[1]);
  int32_t dx2 = (int32_t) ceilf (gpu->rect[0] + gpu->rect[2]);
  int32_t dy2 = (int32_t) ceilf (gpu->rect[1] + gpu->rect[3]);
  batch->damage[i][0] = dx1;
  batch->damage[i][1] = dy1;
  batch->damage[i][2] = dx2 - dx1;
  batch->damage[i][3] = dy2 - dy1;
  batch->n_layers++;
  return TRUE;
}

static gboolean
add_layer (JournalBatch *batch, CoglJournal *journal, CoglJournalEntry *entry,
           CoglDriverVk *driver, CoglVkImage *target, uint32_t max_samplers)
{
  MtkRectangle bounds = { 0, 0, target->width, target->height };
  g_autoptr (MtkRegion) region = NULL;
  if (entry->clip_stack)
    {
      int x1, y1, x2, y2;

      _cogl_clip_stack_get_bounds (entry->clip_stack, &x1, &y1, &x2, &y2);
      x1 = MAX (x1, 0);
      y1 = MAX (y1, 0);
      x2 = MIN (x2, (int) target->width);
      y2 = MIN (y2, (int) target->height);
      if (x2 <= x1 || y2 <= y1)
        return TRUE;
      bounds = (MtkRectangle) { x1, y1, x2-x1, y2-y1 };
      for (CoglClipStack *s = entry->clip_stack; s; s = s->parent)
        {
          if (s->type == COGL_CLIP_STACK_RECT && !((CoglClipStackRect *) s)->can_be_scissor)
            return skip_tile_layer ("stencil clip");
          if (s->type == COGL_CLIP_STACK_REGION)
            {
              MtkRegion *r = ((CoglClipStackRegion *) s)->region;
              if (mtk_region_num_rectangles (r) <= 1)
                continue;
              if (!region)
                region = mtk_region_create_rectangle (&bounds);
              mtk_region_intersect (region, r);
            }
        }
    }
  if (!region)
    return add_clipped_layer (batch, journal, entry, driver, target, bounds, max_samplers);

  int n = mtk_region_num_rectangles (region);
  for (int i = 0; i < n; i++)
    if (!add_clipped_layer (batch, journal, entry, driver, target,
                            mtk_region_get_rectangle (region, i), max_samplers))
      return FALSE;
  return TRUE;
}

static VkResult
ensure_slot_buffer (TileRenderer *r, CoglVkDevice *dev, TileBatchSlot *slot, VkDeviceSize needed)
{
  if (slot->buffer != VK_NULL_HANDLE && slot->capacity >= needed)
    return VK_SUCCESS;

  VkDeviceSize cap = slot->capacity ? slot->capacity : TILE_SLOT_INITIAL_BYTES;
  while (cap < needed)
    cap *= 2;

  if (slot->mapped && slot->memory != VK_NULL_HANDLE)
    {
      vkUnmapMemory (dev->device, slot->memory);
      slot->mapped = NULL;
    }
  if (slot->buffer != VK_NULL_HANDLE)
    {
      vkDestroyBuffer (dev->device, slot->buffer, NULL);
      slot->buffer = VK_NULL_HANDLE;
    }
  if (slot->memory != VK_NULL_HANDLE)
    {
      vkFreeMemory (dev->device, slot->memory, NULL);
      slot->memory = VK_NULL_HANDLE;
    }
  slot->capacity = 0;

  VkBufferCreateInfo buffer = {
    .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
    .size = cap,
    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
  };
  VkResult result = vkCreateBuffer (dev->device, &buffer, NULL, &slot->buffer);
  if (result != VK_SUCCESS)
    return result;

  VkMemoryRequirements req;
  vkGetBufferMemoryRequirements (dev->device, slot->buffer, &req);

  uint32_t mem_type = r->host_mem_type;
  if (!r->have_host_mem_type || !(req.memoryTypeBits & (1u << mem_type)))
    {
      VkPhysicalDeviceMemoryProperties props;
      VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      vkGetPhysicalDeviceMemoryProperties (dev->physical_device, &props);
      for (mem_type = 0; mem_type < props.memoryTypeCount; mem_type++)
        if ((req.memoryTypeBits & (1u << mem_type)) &&
            (props.memoryTypes[mem_type].propertyFlags & flags) == flags)
          break;
      if (mem_type == props.memoryTypeCount)
        return VK_ERROR_FEATURE_NOT_PRESENT;
      r->host_mem_type = mem_type;
      r->have_host_mem_type = TRUE;
    }

  VkMemoryAllocateInfo alloc = {
    .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
    .allocationSize = req.size,
    .memoryTypeIndex = mem_type,
  };
  result = vkAllocateMemory (dev->device, &alloc, NULL, &slot->memory);
  if (result != VK_SUCCESS)
    return result;
  result = vkBindBufferMemory (dev->device, slot->buffer, slot->memory, 0);
  if (result != VK_SUCCESS)
    return result;
  result = vkMapMemory (dev->device, slot->memory, 0, cap, 0, &slot->mapped);
  if (result != VK_SUCCESS)
    return result;
  slot->capacity = cap;
  return VK_SUCCESS;
}

static VkResult
acquire_batch_slot (TileRenderer *r, CoglVkDevice *dev, VkDeviceSize needed, TileBatchSlot **out_slot)
{
  TileBatchSlot *slot = NULL;
  *out_slot = NULL;

  if (r->free_slots->len > 0)
    {
      slot = g_ptr_array_remove_index_fast (r->free_slots, r->free_slots->len - 1);
    }
  else
    {
      if (r->all_slots->len >= TILE_SLOT_POOL_MAX)
        return VK_ERROR_OUT_OF_POOL_MEMORY;
      slot = g_new0 (TileBatchSlot, 1);
      slot->owner = r;
      VkDescriptorSetAllocateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = r->descriptor_pool,
        .descriptorSetCount = 1,
        .pSetLayouts = &r->layout,
      };
      VkResult result = vkAllocateDescriptorSets (dev->device, &ds, &slot->set);
      if (result != VK_SUCCESS)
        {
          g_free (slot);
          return result;
        }
      g_ptr_array_add (r->all_slots, slot);
    }

  VkResult result = ensure_slot_buffer (r, dev, slot, needed);
  if (result != VK_SUCCESS)
    {
      g_ptr_array_add (r->free_slots, slot);
      return result;
    }

  *out_slot = slot;
  return VK_SUCCESS;
}

static VkResult
upload_batch (CoglVkDevice *dev, TileRenderer *r, JournalBatch *batch, TileDrawList *list,
              TileBatchSlot **out_slot, VkDeviceSize *indirect)
{
  VkDeviceSize align = MAX (4, dev->limits.minStorageBufferOffsetAlignment);
  VkDeviceSize offset = 0;
  VkDescriptorBufferInfo buffers[3];
  size_t sizes[] = { list->draw.instanceCount * sizeof *list->instances,
                     batch->n_layers * sizeof *batch->gpu, list->n_indices * sizeof *list->indices };
  const void *sources[] = { list->instances, batch->gpu, list->indices };
  for (unsigned i = 0; i < 3; i++)
    {
      if (sizes[i] > dev->limits.maxStorageBufferRange)
        return VK_ERROR_FEATURE_NOT_PRESENT;
      offset = (offset + align-1) & ~(align-1);
      buffers[i] = (VkDescriptorBufferInfo) { .offset = offset, .range = sizes[i] };
      offset += sizes[i];
    }
  *indirect = offset;
  VkDeviceSize total_size = offset + sizeof list->draw;

  TileBatchSlot *slot = NULL;
  VkResult result = acquire_batch_slot (r, dev, total_size, &slot);
  if (result != VK_SUCCESS)
    return result;

  for (unsigned i = 0; i < 3; i++)
    {
      buffers[i].buffer = slot->buffer;
      memcpy ((uint8_t *) slot->mapped + buffers[i].offset, sources[i], sizes[i]);
    }
  memcpy ((uint8_t *) slot->mapped + offset, &list->draw, sizeof list->draw);

  VkWriteDescriptorSet writes[4];
  for (unsigned i = 0; i < 3; i++)
    writes[i] = (VkWriteDescriptorSet) {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot->set, .dstBinding = i,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1, .pBufferInfo = &buffers[i],
    };
  writes[3] = (VkWriteDescriptorSet) {
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = slot->set, .dstBinding = 3,
    .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
    .descriptorCount = batch->n_textures, .pImageInfo = batch->descriptors,
  };
  vkUpdateDescriptorSets (dev->device, batch->n_textures ? 4 : 3, writes, 0, NULL);
  *out_slot = slot;
  return VK_SUCCESS;
}

gboolean
cogl_vk_try_draw_tile_journal_range (CoglJournal *journal, unsigned int first,
                                     unsigned int count, unsigned int *fallback_prefix)
{
  CoglFramebuffer *fb = journal->framebuffer;
  CoglDriver *driver = cogl_context_get_driver (cogl_framebuffer_get_context (fb));
  unsigned int end = first + count;
  if (fallback_prefix)
    *fallback_prefix = end;
  if (!COGL_IS_DRIVER_VK (driver) || COGL_DEBUG_ENABLED (COGL_DEBUG_DISABLE_TILE_BATCHING))
    return FALSE;
  cogl_vk_debug_log ("tile", "journal range [%u..%u) (%u entries)", first, end, count);
  if (count < 2 || count > TILE_MAX_LAYERS)
    return FALSE;
  CoglDriverVk *vk = COGL_DRIVER_VK (driver);
  CoglVkDevice *dev = vk->vk_device;
  if (!vk->recovery_resources || !dev || dev->device_lost || !dev->has_descriptor_indexing ||
      !dev->has_dynamic_rendering)
    return FALSE;
  CoglFramebufferVk *fb_vk = COGL_FRAMEBUFFER_DRIVER_VK (cogl_framebuffer_get_driver (fb));
  CoglVkImage *target = cogl_framebuffer_vk_prepare_draw_targets (fb_vk);
  if (!target || target->samples > VK_SAMPLE_COUNT_1_BIT)
    return FALSE;
  switch (target->format)
    {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      if (target->cogl_format & COGL_BGR_BIT)
        return FALSE;
      G_GNUC_FALLTHROUGH;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
      if (target->cogl_format & COGL_AFIRST_BIT)
        return FALSE;
      break;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      break;
    default:
      return FALSE;
    }

  TileRenderer *renderer = get_renderer (dev);
  if (!renderer)
    return FALSE;

  JournalBatch batch = { 0 };
  for (unsigned int i = end; i > first; i--)
    {
      CoglJournalEntry *entry = &g_array_index (journal->entries, CoglJournalEntry, i - 1);
      if (!add_layer (&batch, journal, entry, vk, target, renderer->max_samplers))
        {
          if (fallback_prefix && end - i >= 2)
            *fallback_prefix = i;
          cogl_vk_debug_log ("tile", "fallback at entry %u (%u layers)", i, entry->n_layers);
          return FALSE;
        }
    }
  TileDrawList list;
  if (!tile_bin_layers (target->width, target->height, batch.bounds, batch.n_layers,
                        batch.damage, batch.n_layers, &list))
    return FALSE;
  if (!list.draw.instanceCount)
    {
      tile_draw_list_clear (&list);
      return TRUE;
    }
  uint32_t opaque_count = list.opaque_count;
  uint32_t blended_count = list.draw.instanceCount - opaque_count;
  VkPipeline pipe_opaque = opaque_count ? get_pipeline_variant (renderer, dev, target->format, TRUE) : VK_NULL_HANDLE;
  VkPipeline pipe_blend = blended_count ? get_pipeline_variant (renderer, dev, target->format, FALSE) : VK_NULL_HANDLE;
  TileBatchSlot *slot = NULL;
  VkDeviceSize offset = 0;
  gboolean recorded = FALSE;
  if ((opaque_count && !pipe_opaque) || (blended_count && !pipe_blend) ||
      !cogl_vk_image_ensure_attachment_view (target, NULL))
    goto out;
  VkResult result = upload_batch (dev, renderer, &batch, &list, &slot, &offset);
  if (result != VK_SUCCESS)
    {
      cogl_vk_device_note_vk_result (dev, result);
      goto out;
    }
  CoglVkPass *pass = cogl_driver_vk_ensure_pass (vk);
  if (!pass)
    goto out;
  for (unsigned int i = 0; i < batch.n_textures; i++)
    {
      int fd = cogl_texture_2d_vk_take_acquire_sync_fd (batch.textures[i]);
      if (fd >= 0 && !cogl_vk_pass_add_wait_sync_fd (pass, fd, NULL))
        {
          cogl_texture_2d_vk_set_acquire_sync_fd (batch.textures[i], fd);
          goto out;
        }
    }
  cogl_vk_pass_end_render (pass);
  for (unsigned int i = 0; i < batch.n_textures; i++)
    {
      CoglVkImage *img = cogl_texture_2d_vk_peek_image (batch.textures[i]);
      cogl_vk_pass_note_image_state (pass, img);
      cogl_vk_pipeline_barrier_layer_textures (pass, NULL, img, FALSE);
    }
  VkCommandBuffer cmd = pass->command_buffer;
  cogl_vk_pass_note_image_state (pass, target);

  /* Minimal stage/access synchronization instead of ALL_COMMANDS_BIT stalls. */
  VkPipelineStageFlags src_stage =
    (target->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
      ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
      : (VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
         VK_PIPELINE_STAGE_TRANSFER_BIT |
         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
  VkAccessFlags src_access =
    (target->layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
      ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
      : (VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);

  cogl_vk_image_cmd_barrier (target, cmd, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                             src_stage, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             src_access,
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
  if (target->is_dmabuf)
    cogl_vk_pass_note_foreign_image (pass, target);
  uint32_t full_tiles =
    ((target->width + TILE_SIZE_PX - 1) / TILE_SIZE_PX) *
    ((target->height + TILE_SIZE_PX - 1) / TILE_SIZE_PX);
  VkAttachmentLoadOp load_op =
    (blended_count == 0 && opaque_count == full_tiles)
      ? VK_ATTACHMENT_LOAD_OP_DONT_CARE
      : VK_ATTACHMENT_LOAD_OP_LOAD;
  VkRenderingAttachmentInfo attachment = {
    .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = target->attachment_view,
    .imageLayout = target->layout, .loadOp = load_op, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
  };
  VkRenderingInfo info = {
    .sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .layerCount = 1,
    .renderArea.extent = { target->width, target->height }, .colorAttachmentCount = 1, .pColorAttachments = &attachment,
  };
  VkViewport viewport = { 0, 0, target->width, target->height, 0, 1 };
  float extent[] = { target->width, target->height };
  dev->vkCmdBeginRendering (cmd, &info);
  vkCmdBindDescriptorSets (cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer->pipeline_layout,
                           0, 1, &slot->set, 0, NULL);
  vkCmdSetViewport (cmd, 0, 1, &viewport);
  vkCmdSetScissor (cmd, 0, 1, &info.renderArea);
  vkCmdPushConstants (cmd, renderer->pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof extent, extent);
  if (opaque_count > 0)
    {
      vkCmdBindPipeline (cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_opaque);
      vkCmdDraw (cmd, 4, opaque_count, 0, 0);
    }
  if (blended_count > 0)
    {
      vkCmdBindPipeline (cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_blend);
      vkCmdDraw (cmd, 4, blended_count, 0, opaque_count);
    }
  dev->vkCmdEndRendering (cmd);
  if (!pass->fence->tile_batches)
    pass->fence->tile_batches = g_ptr_array_new_with_free_func (return_batch_slot);
  g_ptr_array_add (pass->fence->tile_batches, slot);
  slot = NULL;
  dev->tile_draws++;
  recorded = TRUE;
  cogl_vk_debug_log ("tile", "tile indirect: %u layers %u instances", batch.n_layers, list.draw.instanceCount);
out:
  if (slot)
    return_batch_slot (slot);
  tile_draw_list_clear (&list);
  return recorded;
}

gboolean
cogl_vk_try_draw_tile_journal (CoglJournal *journal, unsigned int first,
                               unsigned int *fallback_prefix)
{
  if (first >= journal->entries->len)
    return FALSE;
  return cogl_vk_try_draw_tile_journal_range (journal, first,
                                              journal->entries->len - first,
                                              fallback_prefix);
}

static gboolean
ensure_blur_pipeline (TileRenderer *r, CoglVkDevice *device)
{
  if (r->tried_blur)
    return r->blur_pipeline != VK_NULL_HANDLE;
  r->tried_blur = TRUE;
  VkPhysicalDeviceProperties properties;
  vkGetPhysicalDeviceProperties (device->physical_device, &properties);
  if (properties.limits.maxComputeWorkGroupInvocations < 256 ||
      properties.limits.maxComputeSharedMemorySize < 24576)
    return FALSE;
  VkDescriptorSetLayoutBinding bindings[] = {
    { 0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
    { 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
  };
  VkDescriptorSetLayoutCreateInfo layout = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
    .bindingCount = G_N_ELEMENTS (bindings), .pBindings = bindings,
  };
  VkPushConstantRange range = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 16 };
  VkPipelineLayoutCreateInfo pipeline_layout = {
    .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
    .pSetLayouts = &r->blur_layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range,
  };
  VkDescriptorPoolSize pool_sizes[] = {
    { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, BLUR_SET_POOL_MAX },
    { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, BLUR_SET_POOL_MAX },
  };
  VkDescriptorPoolCreateInfo pool_info = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .maxSets = BLUR_SET_POOL_MAX,
    .poolSizeCount = G_N_ELEMENTS (pool_sizes),
    .pPoolSizes = pool_sizes,
  };
  VkSamplerCreateInfo sampler_info = {
    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
    .magFilter = VK_FILTER_LINEAR,
    .minFilter = VK_FILTER_LINEAR,
    .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
    .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  };

  if (vkCreateDescriptorSetLayout (r->device, &layout, NULL, &r->blur_layout) != VK_SUCCESS ||
      vkCreatePipelineLayout (r->device, &pipeline_layout, NULL, &r->blur_pipeline_layout) != VK_SUCCESS ||
      vkCreateDescriptorPool (r->device, &pool_info, NULL, &r->blur_pool) != VK_SUCCESS ||
      vkCreateSampler (r->device, &sampler_info, NULL, &r->blur_sampler) != VK_SUCCESS)
    return FALSE;

  shaderc_compiler_t compiler = shaderc_compiler_initialize ();
  VkShaderModule module = VK_NULL_HANDLE;
  if (!compiler)
    return FALSE;
  gboolean ok = load_shader (r, compiler, NULL, "/org/gnome/mutter/tile-vk/blur.comp",
                             shaderc_compute_shader, &module);
  shaderc_compiler_release (compiler);
  if (!ok)
    return FALSE;
  VkComputePipelineCreateInfo info = {
    .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = r->blur_pipeline_layout,
    .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
               .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main" },
  };
  ok = vkCreateComputePipelines (r->device, device->pipeline_cache, 1, &info, NULL,
                                 &r->blur_pipeline) == VK_SUCCESS;
  vkDestroyShaderModule (r->device, module, NULL);
  return ok;
}

static BlurSetHandle *
acquire_blur_set (TileRenderer *r, CoglVkDevice *dev)
{
  if (r->free_blur_sets->len > 0)
    return g_ptr_array_remove_index_fast (r->free_blur_sets, r->free_blur_sets->len - 1);

  if (r->all_blur_sets->len >= BLUR_SET_POOL_MAX)
    return NULL;

  BlurSetHandle *handle = g_new0 (BlurSetHandle, 1);
  handle->owner = r;
  VkDescriptorSetAllocateInfo alloc = {
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
    .descriptorPool = r->blur_pool,
    .descriptorSetCount = 1,
    .pSetLayouts = &r->blur_layout,
  };
  VkResult result = vkAllocateDescriptorSets (dev->device, &alloc, &handle->set);
  if (result != VK_SUCCESS)
    {
      cogl_vk_device_note_vk_result (dev, result);
      g_free (handle);
      return NULL;
    }
  g_ptr_array_add (r->all_blur_sets, handle);
  return handle;
}

gboolean
cogl_vk_try_blur (CoglTexture *source, CoglTexture *destination, float sigma)
{
  if (!COGL_IS_TEXTURE_2D_VK (source) || !COGL_IS_TEXTURE_2D_VK (destination) ||
      !isfinite (sigma) || sigma < 0.01f || sigma > 8.f / 3.f)
    return FALSE;
  CoglContext *ctx = cogl_texture_get_context (source);
  CoglDriverVk *driver = COGL_DRIVER_VK (cogl_context_get_driver (ctx));
  CoglVkDevice *dev = driver->vk_device;
  if (!driver->recovery_resources || !dev || dev->device_lost || !dev->has_descriptor_indexing ||
      !dev->has_dynamic_rendering || !dev->graphics_supports_compute ||
      cogl_texture_get_context (destination) != ctx || !cogl_texture_allocate (destination, NULL))
    return FALSE;
  _cogl_texture_flush_journal_rendering (source);
  _cogl_texture_flush_journal_rendering (destination);
  CoglVkImage *src = cogl_texture_2d_vk_peek_image (COGL_TEXTURE_2D_VK (source));
  CoglVkImage *dst = cogl_texture_2d_vk_peek_image (COGL_TEXTURE_2D_VK (destination));
  if (!src || !dst || src == dst || src->is_dmabuf || src->is_ycbcr || !src->view ||
      (src->format != VK_FORMAT_R8G8B8A8_UNORM && src->format != VK_FORMAT_B8G8R8A8_UNORM) ||
      !dst->blur_storage || src->samples > VK_SAMPLE_COUNT_1_BIT ||
      !cogl_vk_image_ensure_attachment_view (dst, NULL))
    return FALSE;
  TileRenderer *r = get_renderer (dev);
  if (!r || !ensure_blur_pipeline (r, dev))
    return FALSE;
  CoglVkPass *pass = cogl_driver_vk_ensure_pass (driver);
  if (!pass)
    return FALSE;

  BlurSetHandle *handle = acquire_blur_set (r, dev);
  if (!handle)
    return FALSE;

  VkDescriptorImageInfo images[] = {
    { r->blur_sampler, src->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL },
    { VK_NULL_HANDLE, dst->attachment_view, VK_IMAGE_LAYOUT_GENERAL },
  };
  VkWriteDescriptorSet writes[2] = {
    {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = handle->set,
      .dstBinding = 0,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &images[0],
    },
    {
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = handle->set,
      .dstBinding = 1,
      .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
      .pImageInfo = &images[1],
    },
  };
  vkUpdateDescriptorSets (dev->device, 2, writes, 0, NULL);
  cogl_vk_pass_end_render (pass);
  VkCommandBuffer cmd = pass->command_buffer;
  cogl_vk_pass_note_image_state (pass, src);
  cogl_vk_pass_note_image_state (pass, dst);
  cogl_vk_image_cmd_barrier (src, cmd, images[0].imageLayout,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT |
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT |
                             VK_ACCESS_SHADER_WRITE_BIT,
                             VK_ACCESS_SHADER_READ_BIT);
  cogl_vk_image_cmd_barrier (dst, cmd, images[1].imageLayout,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                             VK_ACCESS_SHADER_WRITE_BIT);
  vkCmdBindPipeline (cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->blur_pipeline);
  vkCmdBindDescriptorSets (cmd, VK_PIPELINE_BIND_POINT_COMPUTE, r->blur_pipeline_layout,
                           0, 1, &handle->set, 0, NULL);
  struct {
    int32_t radius;
    float inverse_variance;
    int32_t dst_width;
    int32_t dst_height;
  } filter = {
    CLAMP ((int32_t) ceilf (1.5f * sigma) * 2, 1, 8),
    0.5f / (sigma * sigma),
    (int32_t) dst->width,
    (int32_t) dst->height,
  };
  vkCmdPushConstants (cmd, r->blur_pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                      0, sizeof (filter), &filter);
  vkCmdDispatch (cmd, (dst->width + 15) / 16, (dst->height + 15) / 16, 1);
  cogl_vk_image_cmd_barrier (dst, cmd, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_ACCESS_SHADER_WRITE_BIT,
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
  if (!pass->fence->tile_blur_sets)
    pass->fence->tile_blur_sets = g_ptr_array_new_with_free_func (return_blur_set);
  g_ptr_array_add (pass->fence->tile_blur_sets, handle);
  return TRUE;
}
