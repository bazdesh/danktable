/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#pragma once

#include <glib.h>
#include <stdint.h>

/* the model chosen for the "depth" task in the AI preferences. Any model
   works that takes one RGB picture of free size and returns one value per
   pixel, larger for nearer. Its config.json can say more in "attributes":

     input_size   short side of the picture it is given (default 1036)
     multiple     both sides are a multiple of this (default 14)
     plain_rgb    true when it takes plain 0-1 colors, without the usual
                  ImageNet normalization (default false) */

// is a depth model installed and AI switched on
gboolean dt_depth_available(void);

// the depth of an 8 bit RGB picture, one value per pixel from 0 (farthest) to
// 1 (nearest). The model sees it smaller; its edges are then fitted to those
// of the picture, so a larger picture gives a finer map. *producer is set to
// the name and version of the model. NULL on failure, free with g_free().
// slow, so not for the gui thread
float *dt_depth_run(const uint8_t *rgb,
                    const int width,
                    const int height,
                    char *producer,
                    const size_t producer_len);
