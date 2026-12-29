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

/* measured color response of real cameras, see spektra_cameras.c */
typedef struct sf_camera_t
{
  const char *maker, *model; /* as darktable names them */
  float response[81][3];     /* red, green, blue at 380 to 780 nm, every 5 nm */
} sf_camera_t;

int sf_camera_count(void);
const sf_camera_t *sf_camera_get(int i); /* sorted by name */

/* stands for the camera in an edit, never 0 or 1 */
uint32_t sf_camera_hash(const sf_camera_t *camera);
const sf_camera_t *sf_camera_by_hash(uint32_t hash);

/* the average of all of them, for when it does not matter which */
const sf_camera_t *sf_camera_typical(void);

/* the data for a photo's camera or NULL. stand_in is set when it belongs to a
   similar camera */
const sf_camera_t *sf_camera_find(const char *maker, const char *model, gboolean *stand_in);
