/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include "cogl/cogl-journal-private.h"

gboolean cogl_vk_try_draw_tile_journal (CoglJournal *journal, unsigned int first,
                                        unsigned int *fallback_prefix);
gboolean cogl_vk_try_draw_tile_journal_range (CoglJournal *journal,
                                              unsigned int first,
                                              unsigned int count,
                                              unsigned int *fallback_prefix);
