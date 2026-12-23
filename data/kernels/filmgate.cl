/*
    This file is part of darktable,
    copyright (c) 2026 darktable developers.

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

#include "common.h"

// same as _hash(), _cell(), _wobble(), _edge(), _opening() and _fog_floor() in
// src/iop/filmgate.c, so both paths draw the same edge

#define GATE_WAVE_LENGTH 0.08f
#define GATE_ROUGH_LENGTH 0.004f

static inline uint _gate_hash(uint x)
{
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}

static inline float _gate_cell(const int i, const uint seed)
{
  return (float)(_gate_hash((uint)i * 0x9e3779b1U ^ seed) >> 8) * (1.0f / 16777216.0f);
}

static inline float _gate_wobble(const float t, const int layers, uint seed)
{
  float sum = 0.0f, norm = 0.0f, amp = 1.0f, x = t;
  for(int k = 0; k < layers; k++)
  {
    const float f = floor(x);
    const float r = x - f;
    const float w = r * r * (3.0f - 2.0f * r);
    const int i = (int)f;
    const float a = _gate_cell(i, seed);
    sum += amp * (a + (_gate_cell(i + 1, seed) - a) * w);
    norm += amp;
    amp *= 0.5f;
    x *= 2.0f;
    seed += 0x632be5abU;
  }
  return sum / norm;
}

static inline float _gate_edge(const int e, const float t, const uint seed,
                               const float overlap, const float wav, const float rough)
{
  const uint s = seed + 0x1000193U * (uint)(e + 1);
  return overlap
    + wav * _gate_wobble(t / GATE_WAVE_LENGTH, 2, s)
    + rough * _gate_wobble(t / GATE_ROUGH_LENGTH, 3, s ^ 0x5bd1e995U);
}

static inline float _gate_floor(const float x, const float fog)
{
  if(fog <= 0.0f) return x;
  const float v = fmax(x, 0.0f);
  return v + fog * exp(-v / fog);
}

__kernel void
filmgate(read_only image2d_t in,
         write_only image2d_t out,
         const int width,
         const int height,
         const int iwidth,
         const int iheight,
         const int ix0,
         const int iy0,
         const int dx,
         const int dy,
         const int pw,
         const int ph,
         const float to_l,
         const float cx,
         const float cy,
         const float cs,
         const float sn,
         const float ax,
         const float ay,
         const float overlap,
         const float wav,
         const float rough,
         const float corner,
         const float soft,
         const float clear,
         const uint seed,
         const float fog,
         const float light)
{
  const int i = get_global_id(0);
  const int j = get_global_id(1);
  if(i >= width || j >= height) return;

  const int px = i + dx;
  const int py = j + dy;
  const int ix = px - ix0;
  const int iy = py - iy0;

  if(px < 0 || px >= pw || py < 0 || py >= ph
     || ix < 0 || ix >= iwidth || iy < 0 || iy >= iheight)
  {
    const float f = _gate_floor(light, fog);
    write_imagef(out, (int2)(i, j), (float4)(f, f, f, 0.0f));
    return;
  }

  const float4 pix = read_imagef(in, sampleri, (int2)(ix, iy));

  const float x = (px + 0.5f - cx) * to_l;
  const float y = (py + 0.5f - cy) * to_l;
  const float u = cs * x + sn * y;
  const float v = -sn * x + cs * y;

  float a = 1.0f;
  if(!(fabs(u) < ax - clear && fabs(v) < ay - clear))
  {
    const float left = -ax + _gate_edge(0, v, seed, overlap, wav, rough);
    const float right = ax - _gate_edge(1, v, seed, overlap, wav, rough);
    const float top = -ay + _gate_edge(2, u, seed, overlap, wav, rough);
    const float bottom = ay - _gate_edge(3, u, seed, overlap, wav, rough);

    const float qx = fmax(left - u, u - right) + corner;
    const float qy = fmax(top - v, v - bottom) + corner;
    const float ox = fmax(qx, 0.0f), oy = fmax(qy, 0.0f);
    const float dist = sqrt(ox * ox + oy * oy) + fmin(fmax(qx, qy), 0.0f) - corner;

    const float t = clamp(0.5f - dist / (2.0f * soft), 0.0f, 1.0f);
    a = t * t * (3.0f - 2.0f * t);
  }

  const float l = light * (1.0f - a);
  write_imagef(out, (int2)(i, j), (float4)(_gate_floor(pix.x * a + l, fog), _gate_floor(pix.y * a + l, fog),
                                           _gate_floor(pix.z * a + l, fog), pix.w));
}
