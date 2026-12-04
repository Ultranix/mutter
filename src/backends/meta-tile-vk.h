/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "clutter/clutter.h"

void meta_tile_vk_publish_view (ClutterActor *stage, ClutterStageView *view, int64_t sequence,
                           const MtkRegion *output_damage);
