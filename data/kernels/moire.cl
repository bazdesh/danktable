/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.
    IGV: Copyright (C) 2007-2013 Luis Sanz Rodriguez, adapted to
    RawTherapee by Jacques Desmis and Ingo Weyrich.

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

// moire removal (src/iop/moire.c). The floor has to match that file.

#include "common.h"

#define MOIRE_FLOOR 5e-4f

static inline float _luma(const float4 px)
{
  return 0.25f * px.x + 0.5f * px.y + 0.25f * px.z;
}

// brightness and color of a pixel, in a way that differences can be compared
static inline float4 _describe(const float4 px)
{
  const float4 l = log(fmax(0.0f, px) + MOIRE_FLOOR);
  return (float4)(log(fmax(0.0f, _luma(px)) + MOIRE_FLOOR), l.x - l.y, l.z - l.y, 0.0f);
}

// mean color of each cell
kernel void moire_shrink(read_only image2d_t in, global float4 *cells,
                         const int width, const int height, const int w, const int h,
                         const int cell, const int ox, const int oy)
{
  const int cx = get_global_id(0);
  const int cy = get_global_id(1);
  if(cx >= w || cy >= h) return;
  const int y0 = max(0, cy * cell - oy);
  const int y1 = min(height, (cy + 1) * cell - oy);
  const int x0 = max(0, cx * cell - ox);
  const int x1 = min(width, (cx + 1) * cell - ox);
  float4 sum = 0.0f;
  for(int y = y0; y < y1; y++)
    for(int x = x0; x < x1; x++)
      sum += fmax(0.0f, Areadpixel(in, x, y));
  sum /= (float)((y1 - y0) * (x1 - x0));
  sum.w = 0.0f;
  cells[cy * w + cx] = sum;
}

kernel void moire_blur(global const float4 *in, global float4 *out,
                       const int w, const int h,
                       constant float *weight, const int radius, const int vertical)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  float4 sum = 0.0f;
  for(int k = -radius; k <= radius; k++)
  {
    const int i = vertical ? x : clamp(x + k, 0, w - 1);
    const int j = vertical ? clamp(y + k, 0, h - 1) : y;
    sum += weight[abs(k)] * in[j * w + i];
  }
  out[y * w + x] = sum;
}

kernel void moire_guide(global const float4 *slight, global const float4 *color, global float4 *guide,
                        const int w, const int h, const int round)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const int k = y * w + x;
  // same brightness as the cell, for the same floor
  const float norm = round ? _luma(slight[k]) : 1.0f;
  float4 here = _describe(norm * color[k]);
  here.x = _describe(slight[k]).x;
  guide[k] = here;
}

// mean color of the surroundings, for a brightness of 1
kernel void moire_average(global const float4 *cells, global const float4 *guide, global float4 *out,
                          const int w, const int h, const int reach,
                          const float far, const float edge_color, const float edge_light)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const float4 here = guide[y * w + x];
  float4 sum = 0.0f;
  for(int dy = max(-reach, -y); dy <= min(reach, h - 1 - y); dy++)
  {
    for(int dx = max(-reach, -x); dx <= min(reach, w - 1 - x); dx++)
    {
      const int dist = dx * dx + dy * dy;
      if(dist > reach * reach) continue;
      const int n = (y + dy) * w + x + dx;
      const float4 d = guide[n] - here;
      sum += dt_fast_expf(fmax(-80.0f, far * dist + edge_light * d.x * d.x
                                       + edge_color * (d.y * d.y + d.z * d.z))) * cells[n];
    }
  }
  const float luma = _luma(sum);
  out[y * w + x] = luma > 0.0f ? sum / luma : 1.0f;
}

kernel void moire_blur_image(read_only image2d_t in, write_only image2d_t out,
                             const int width, const int height,
                             constant float *weight, const int radius, const int vertical)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  float4 sum = 0.0f;
  for(int k = -radius; k <= radius; k++)
  {
    const int i = vertical ? x : clamp(x + k, 0, width - 1);
    const int j = vertical ? clamp(y + k, 0, height - 1) : y;
    sum += weight[abs(k)] * Areadpixel(in, i, j);
  }
  write_imagef(out, (int2)(x, y), sum);
}

// the cells at one pixel, going smoothly from one to the next
static inline float4 _read_cells(global const float4 *cells, const int row, const int col,
                                 const int w, const int h, const int cell, const int ox, const int oy)
{
  const float fy = (row + oy + 0.5f) / cell - 0.5f;
  const float fx = (col + ox + 0.5f) / cell - 0.5f;
  const int y0 = clamp((int)floor(fy), 0, h - 1);
  const int x0 = clamp((int)floor(fx), 0, w - 1);
  const int y1 = min(y0 + 1, h - 1);
  const int x1 = min(x0 + 1, w - 1);
  const float ty = clipf(fy - y0);
  const float tx = clipf(fx - x0);
  return (1.0f - ty) * ((1.0f - tx) * cells[y0 * w + x0] + tx * cells[y0 * w + x1])
         + ty * ((1.0f - tx) * cells[y1 * w + x0] + tx * cells[y1 * w + x1]);
}

kernel void moire_apply(read_only image2d_t in, read_only image2d_t fine, global const float4 *color,
                        write_only image2d_t out, const int width, const int height,
                        const int rx, const int ry, const int w, const int h, const int cell,
                        const int ox, const int oy, const float allowed)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  if(col >= width || row >= height) return;
  float4 px = Areadpixel(in, col + rx, row + ry);
  const float4 near = Areadpixel(fine, col + rx, row + ry);
  const float4 mean = _read_cells(color, row + ry, col + rx, w, h, cell, ox, oy);
  const float4 diff = _describe(near) - _describe(fmax(0.0f, _luma(near)) * mean);
  const float off = sqrt(diff.y * diff.y + diff.z * diff.z);
  const float t = clipf(off / allowed - 1.0f);
  const float amount = 1.0f - t * t * (3.0f - 2.0f * t);
  const float alpha = px.w;
  px += amount * (_luma(px) * mean - px);
  px.w = alpha;
  write_imagef(out, (int2)(col, row), px);
}


// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
