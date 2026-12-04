/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "cogl/driver/vk/cogl-driver-vk-private.h"
#include "cogl/driver/vk/cogl-framebuffer-vk-private.h"
#include "cogl/driver/vk/cogl-texture-driver-vk-private.h"
#include "cogl/cogl-buffer-private.h"

void cogl_vk_recovery_track (CoglDriverVk *driver, GObject *resource);
void cogl_vk_recovery_queue (CoglDriverVk *driver);
void cogl_framebuffer_vk_forget_borrowed_targets (CoglFramebufferVk *fb);
void cogl_framebuffer_vk_release_targets (CoglFramebufferVk *fb);
void cogl_buffer_vk_release_store (CoglBuffer *buffer);
gboolean cogl_buffer_vk_restore_store (CoglBuffer *buffer, GError **error);
void cogl_texture_vk_release_storage (CoglTexture2DVk *tex);
gboolean cogl_texture_vk_restore_storage (CoglTexture2DVk *tex, GError **error);
