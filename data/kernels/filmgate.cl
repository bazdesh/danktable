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

// kernels of film gate and film holder. the functions are the same as in
// src/iop/film_edge.h and the two modules, so both paths draw the same edge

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

static inline float _gate_in_focus(const float blur)
{
  return blur > 0.0f ? exp(-0.63f * blur * blur) : 1.0f;
}

static inline float _gate_wobble(const float t, const int layers, float blur, uint seed)
{
  float sum = 0.0f, norm = 0.0f, amp = 1.0f, x = t;
  for(int k = 0; k < layers; k++)
  {
    const float f = floor(x);
    const float r = x - f;
    const float w = r * r * (3.0f - 2.0f * r);
    const int i = (int)f;
    const float a = _gate_cell(i, seed);
    const float v = a + (_gate_cell(i + 1, seed) - a) * w;
    sum += amp * (blur > 0.0f ? 0.5f + (v - 0.5f) * _gate_in_focus(blur) : v);
    norm += amp;
    amp *= 0.5f;
    blur *= 2.0f;
    x *= 2.0f;
    seed += 0x632be5abU;
  }
  return sum / norm;
}

static inline float _gate_bow(const float bow, const float h, const float t, const float end)
{
  return bow * h * (bow < 0.0f ? t * t - end * end : t * t);
}

static inline float _gate_flare(const float d, const int is_long)
{
  if(is_long)
  {
    const float n = clamp(1.0f - d / 0.022f, 0.0f, 1.0f);
    return n * n * (3.0f - 2.0f * n);
  }
  const float n = clamp(1.0f - (d - 0.012f) / 0.02f, 0.0f, 1.0f);
  return 0.75f * n * n + 0.25f * clamp((0.015f - d) / 0.003f, 0.0f, 1.0f);
}

// notch is its place, half width, depth and the gap of a pair. flare is how
// far left and right, and top and bottom, go out, and where they end
static inline float _gate_marks(const int e, const float t,
                                const int notch_edge, const float4 notch,
                                const int long_edge, const float4 flare)
{
  float out = 0.0f;
  const float2 f = e < 2 ? flare.xz : flare.yw;
  if(f.x > 0.0f) out += f.x * _gate_flare(f.y - fabs(t), (e & 2) == long_edge);
  if(e == notch_edge)
  {
    const float d = fabs(fabs(t - notch.x) - 0.5f * notch.w);
    const float n = fmax(1.0f - d / notch.y, 0.0f);
    out += notch.z * (notch.w > 0.0f ? n : n * n * (3.0f - 2.0f * n));
  }
  return out;
}

static inline float _gate_edge(const int e, const float t, const uint seed,
                               const float over, const float wav, const float rough,
                               const float blur)
{
  const uint s = seed + 0x1000193U * (uint)(e + 1);
  return over
    + wav * _gate_wobble(t / GATE_WAVE_LENGTH, 2, 0.0f, s)
    + rough * _gate_wobble(t / GATE_ROUGH_LENGTH, 3, blur, s ^ 0x5bd1e995U);
}

static inline float _gate_distance(const float x, const float y,
                                  const float cs, const float sn,
                                  const float ax, const float ay,
                                  const float4 over, const float wav, const float rough,
                                  const float blur,
                                  const float bow, const float corner, const float soft,
                                  const float clear, const uint seed,
                                  const int notch_edge, const float4 notch,
                                  const int long_edge, const float4 flare)
{
  const float u = cs * x + sn * y;
  const float v = -sn * x + cs * y;
  if(fabs(u) < ax - clear && fabs(v) < ay - clear) return -1.0f;

  const float bx = _gate_bow(bow, ax, v, ay);
  const float by = _gate_bow(bow, ay, u, ax);
  const float left = -ax + _gate_edge(0, v, seed, over.x - _gate_marks(0, v, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) + bx;
  const float right = ax - _gate_edge(1, v, seed, over.y - _gate_marks(1, v, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) - bx;
  const float top = -ay + _gate_edge(2, u, seed, over.z - _gate_marks(2, u, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) + by;
  const float bottom = ay - _gate_edge(3, u, seed, over.w - _gate_marks(3, u, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) - by;

  const float qx = fmax(left - u, u - right) + corner;
  const float qy = fmax(top - v, v - bottom) + corner;
  const float ox = fmax(qx, 0.0f), oy = fmax(qy, 0.0f);
  return sqrt(ox * ox + oy * oy) + fmin(fmax(qx, qy), 0.0f) - corner;
}

static inline float _gate_fade(const float dist, const float soft)
{
  const float t = clamp(0.5f - dist / (2.0f * soft), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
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
         const float to_l,
         const float cx,
         const float cy,
         const float cs,
         const float sn,
         const float ax,
         const float ay,
         const float4 over,
         const float wav,
         const float rough,
         const float bow,
         const float corner,
         const float soft,
         const float clear,
         const uint seed,
         const int notch_edge,
         const float notch_at,
         const float notch_half,
         const float notch_depth,
         const float notch_gap,
         const int long_edge,
         const float2 flare,
         const float2 flare_end,
         const float fog)
{
  const int i = get_global_id(0);
  const int j = get_global_id(1);
  if(i >= width || j >= height) return;

  const int px = i + dx;
  const int py = j + dy;
  const int ix = px - ix0;
  const int iy = py - iy0;

  if(ix < 0 || ix >= iwidth || iy < 0 || iy >= iheight)
  {
    write_imagef(out, (int2)(i, j), (float4)(fog, fog, fog, 0.0f));
    return;
  }

  const float4 pix = read_imagef(in, sampleri, (int2)(ix, iy));
  const float x = (px + 0.5f - cx) * to_l;
  const float y = (py + 0.5f - cy) * to_l;
  const float a = _gate_fade(_gate_distance(x, y, cs, sn, ax, ay, over, wav, rough, 0.0f, bow, corner, soft, clear, seed,
                                          notch_edge, (float4)(notch_at, notch_half, notch_depth, notch_gap),
                                          long_edge, (float4)(flare, flare_end)), soft);
  write_imagef(out, (int2)(i, j), (float4)(_gate_floor(pix.x * a, fog), _gate_floor(pix.y * a, fog),
                                           _gate_floor(pix.z * a, fog), pix.w));
}
