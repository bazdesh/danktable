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

// makes dust on the camera's sensor visible, for the darkroom view of the
// retouch module only. it flattens the picture and gives the contrast to what is
// as small as the dust. dust takes away the same share of light everywhere, so
// the picture is looked at in stops. its shadow is as big as the aperture makes
// it, about the same for all the dust in one picture

#pragma once

#include "common/darktable.h"
#include "common/gaussian.h"
#include "common/math.h"

// how bright the surroundings of every pixel are. only what is about as bright
// as the pixel counts, so a sky stays flat right up to the hills. done in a
// smaller copy, for one brightness after the other, and a pixel mixes the two
// next to its own
static gboolean _fuzz_surroundings(const float *const stops,
                                   float *const around,
                                   const int width,
                                   const int height,
                                   const float radius)
{
  const float step = .5f;
  const int f = MAX(1, (int)(radius / 2.f));
  const int w = (width + f - 1) / f;
  const int h = (height + f - 1) / f;
  const size_t n = (size_t)w * h;

  float *const small = dt_alloc_align_float(n);
  float *const level = dt_alloc_align_float(2 * n); // brightness and its share
  const gboolean ok = small && level;
  if(!ok) goto cleanup;

  float low = FLT_MAX, high = -FLT_MAX;
  DT_OMP_FOR(reduction(min : low) reduction(max : high))
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      const int y1 = MIN(height, (y + 1) * f), x1 = MIN(width, (x + 1) * f);
      float sum = 0.f;
      for(int j = y * f; j < y1; j++)
        for(int i = x * f; i < x1; i++) sum += stops[(size_t)width * j + i];
      const float mean = sum / ((y1 - y * f) * (x1 - x * f));
      small[(size_t)w * y + x] = mean;
      low = fminf(low, mean);
      high = fmaxf(high, mean);
    }

  memset(around, 0, sizeof(float) * width * height);
  const int last = ceilf((high - low) / step);

  for(int l = 0; l <= last; l++)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < n; k++)
    {
      const float share = expf(-.5f * sqf((small[k] - low) / step - l)) + 1e-4f;
      level[2 * k] = share * small[k];
      level[2 * k + 1] = share;
    }
    dt_gaussian_mean_blur(level, w, h, 2, 1.5f * radius / f);

    DT_OMP_FOR()
    for(int y = 0; y < height; y++)
      for(int x = 0; x < width; x++)
      {
        const size_t k = (size_t)width * y + x;
        const float mix = 1.f - fabsf(CLAMP((stops[k] - low) / step, 0.f, (float)last) - l);
        if(mix <= 0.f) continue;

        const float sx = CLAMP((x + .5f) / f - .5f, 0.f, w - 1.f);
        const float sy = CLAMP((y + .5f) / f - .5f, 0.f, h - 1.f);
        const int x0 = sx, y0 = sy;
        const int x1 = MIN(x0 + 1, w - 1), y1 = MIN(y0 + 1, h - 1);
        const float fx = sx - x0, fy = sy - y0;
        float v[2];
        for(int c = 0; c < 2; c++)
          v[c] = (1.f - fy) * ((1.f - fx) * level[2 * ((size_t)w * y0 + x0) + c]
                               + fx * level[2 * ((size_t)w * y0 + x1) + c])
            + fy * ((1.f - fx) * level[2 * ((size_t)w * y1 + x0) + c]
                    + fx * level[2 * ((size_t)w * y1 + x1) + c]);
        around[k] += mix * v[0] / v[1];
      }
  }

cleanup:
  dt_free_align(small);
  dt_free_align(level);
  return ok;
}

// size is how wide the dust is in pixels, power goes from 0, the picture, to 1,
// flat. what it writes goes to the screen as it is, the modules after this one
// are skipped
static void dt_fuzz_finder(float *const image,
                           const int width,
                           const int height,
                           const float size,
                           const float power)
{
  const size_t n = (size_t)width * height;
  const float radius = fmaxf(1.f, .5f * size);
  float *const stops = dt_alloc_align_float(n);
  float *const fine = dt_alloc_align_float(n);
  float *const around = dt_alloc_align_float(n);
  gboolean ok = stops && fine && around;
  if(!ok) goto cleanup;

  double sum = 0.;
  DT_OMP_FOR(reduction(+ : sum))
  for(size_t k = 0; k < n; k++)
  {
    const float *const px = image + 4 * k;
    stops[k] = fine[k] = log2f(fmaxf(0.f, .25f * px[0] + .65f * px[1] + .1f * px[2]) + 1e-3f);
    sum += stops[k];
  }
  const float average = sum / n;

  // noise is smaller than dust
  dt_gaussian_mean_blur(fine, width, height, 1, fmaxf(.5f, .11f * radius));
  ok = _fuzz_surroundings(stops, around, width, height, radius);
  if(!ok) goto cleanup;

  const float normal = .26f, highest = 20.f;
  const float contrast = normal * powf(highest / normal, power);
  // some of the light and dark stays, to see what is what
  const float base = normal * (1.f - .7f * power);

  DT_OMP_FOR()
  for(size_t k = 0; k < n; k++)
  {
    float *const px = image + 4 * k;
    const float detail = stops[k] + power * (fine[k] - stops[k]) - around[k];
    const float v = .5f + .42f * tanhf(contrast * detail + base * (around[k] - average));
    for(int c = 0; c < 3; c++)
    {
      const float color = powf(CLAMP((px[c] + 1e-3f) / exp2f(stops[k]), 0.f, 4.f), 1.f / 2.2f);
      px[c] = v * (power + (1.f - power) * color);
    }
  }

cleanup:
  if(!ok) dt_control_log(_("not enough memory for the fuzz finder"));
  dt_free_align(stops);
  dt_free_align(fine);
  dt_free_align(around);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
