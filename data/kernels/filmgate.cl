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

static inline float _gate_round_notch(const float d, const float half_width, const float depth)
{
  const float radius = 0.5f * (half_width * half_width + depth * depth) / depth;
  const float arc = sqrt(fmax(radius * radius - d * d, 0.0f)) - radius + depth;
  const float ends = 0.67f * depth;
  const float n = fmax(arc + ends, 0.0f);
  return arc > ends ? arc : 0.25f * n * n / ends;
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
    out += notch.w > 0.0f ? notch.z * fmax(1.0f - d / notch.y, 0.0f) : _gate_round_notch(d, notch.y, notch.z);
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

static inline float _gate_lean(const float slope, const float t, const float end)
{
  return slope * t + fabs(slope) * end;
}

static inline float _gate_nicks(const uint seed, const int e, const float t, const float end)
{
  float out = 0.0f, shelf = 0.0f;
  for(int k = 0; k < 4; k++)
  {
    const uint s = _gate_hash(seed + 0x2c1b3c6dU * (uint)(4 * e + k + 1));
    if(_gate_cell(0, s) > (k < 2 ? 0.8f : 0.6f)) continue;
    const float way = k == 0 ? -1.0f : 1.0f;
    const float at = k < 2 ? way * (end - 0.03f - 0.06f * _gate_cell(1, s))
                           : (1.4f * _gate_cell(1, s) - 0.7f) * end;
    const float wide = 0.008f + 0.016f * _gate_cell(2, s) * _gate_cell(3, s);
    const float deep = (k < 2 ? 1.0f : 0.5f) * (0.0012f + 0.0048f * _gate_cell(4, s) * _gate_cell(5, s));
    const float steep = 0.9f * _gate_cell(6, s) - 0.45f;
    const float d = (t - at) / wide;
    const float n = clamp(1.25f * (1.0f - fabs(d) / (d > 0.0f ? 1.0f + steep : 1.0f - steep)), 0.0f, 1.0f);
    out = fmax(out, deep * n * n * (3.0f - 2.0f * n));
    if(k < 2)
    {
      const float c = clamp((way * (t - at)) / 0.014f, 0.0f, 1.0f);
      shelf = fmax(shelf, 0.0025f * _gate_cell(7, s) * c * c * (3.0f - 2.0f * c));
    }
  }
  return out - shelf;
}

static inline float _gate_distance(const float x, const float y,
                                  const float cs, const float sn,
                                  const float ax, const float ay,
                                  const float4 over, const float wav, const float rough,
                                  const float blur,
                                  const float bow, const float4 lean, const float4 corners,
                                  const float clear, const uint seed,
                                  const int notch_edge, const float4 notch,
                                  const int long_edge, const float4 flare, const float2 nicks)
{
  const float u = cs * x + sn * y;
  const float v = -sn * x + cs * y;
  if(fabs(u) < ax - clear && fabs(v) < ay - clear) return -1.0f;

  const float bx = _gate_bow(bow, ax, v, ay);
  const float by = _gate_bow(bow, ay, u, ax);
  const float left = -ax + _gate_edge(0, v, seed, over.x - _gate_marks(0, v, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) + bx + _gate_lean(lean.x, v, ay);
  const float right = ax - _gate_edge(1, v, seed, over.y - _gate_marks(1, v, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) - bx - _gate_lean(lean.y, v, ay);
  const float top = -ay + _gate_edge(2, u, seed, over.z - _gate_marks(2, u, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) + by + _gate_lean(lean.z, u, ax);
  const float bottom = ay - _gate_edge(3, u, seed, over.w - _gate_marks(3, u, notch_edge, notch, long_edge, flare),
                                             wav, rough, blur) - by - _gate_lean(lean.w, u, ax);

  float4 out_by = (float4)(left - u, u - right, top - v, v - bottom);
  if(nicks.x > 0.0f)
  {
    if(out_by.x >= -0.07f) out_by.x -= fmin(nicks.x * _gate_nicks(seed, 0, v, ay), nicks.y);
    if(out_by.y >= -0.07f) out_by.y -= fmin(nicks.x * _gate_nicks(seed, 1, v, ay), nicks.y);
    if(out_by.z >= -0.07f) out_by.z -= fmin(nicks.x * _gate_nicks(seed, 2, u, ax), nicks.y);
    if(out_by.w >= -0.07f) out_by.w -= fmin(nicks.x * _gate_nicks(seed, 3, u, ax), nicks.y);
  }

  const float corner = v > 0.0f ? (u > 0.0f ? corners.w : corners.z)
                                : (u > 0.0f ? corners.y : corners.x);
  const float qx = fmax(out_by.x, out_by.y) + corner;
  const float qy = fmax(out_by.z, out_by.w) + corner;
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
         const float4 corners,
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
  const float a = _gate_fade(_gate_distance(x, y, cs, sn, ax, ay, over, wav, rough, 0.0f, bow, (float4)(0.0f), corners, clear, seed,
                                          notch_edge, (float4)(notch_at, notch_half, notch_depth, notch_gap),
                                          long_edge, (float4)(flare, flare_end), (float2)(0.0f)), soft);
  write_imagef(out, (int2)(i, j), (float4)(_gate_floor(pix.x * a, fog), _gate_floor(pix.y * a, fog),
                                           _gate_floor(pix.z * a, fog), pix.w));
}

#define LEAST_LIGHT 0.0001845f

static inline float _holder_patches(float x, float y, float blur, uint seed)
{
  float sum = 0.0f, amp = 0.65f;
  for(int k = 0; k < 2; k++)
  {
    const float fx = floor(x), fy = floor(y);
    const float rx = x - fx, ry = y - fy;
    const float wx = rx * rx * (3.0f - 2.0f * rx), wy = ry * ry * (3.0f - 2.0f * ry);
    const int i = (int)fx, j = (int)fy;
    const uint s0 = _gate_hash((uint)j * 0x85ebca6bU ^ seed);
    const uint s1 = _gate_hash((uint)(j + 1) * 0x85ebca6bU ^ seed);
    const float a = _gate_cell(i, s0) + (_gate_cell(i + 1, s0) - _gate_cell(i, s0)) * wx;
    const float b = _gate_cell(i, s1) + (_gate_cell(i + 1, s1) - _gate_cell(i, s1)) * wx;
    sum += amp * (0.5f + (a + (b - a) * wy - 0.5f) * _gate_in_focus(blur));
    amp = 0.35f;
    blur *= 2.0f;
    const float tx = 1.6f * x - 1.2f * y;
    y = 1.2f * x + 1.6f * y;
    x = tx;
    seed += 0x632be5abU;
  }
  return sum;
}

static inline int _holder_facing(const float cs, const float sn, const float ax, const float ay,
                                 const float4 over, const float4 lean, const float4 corners,
                                 const float x, const float y,
                                 float *const u, float *const v, float *const fx, float *const fy)
{
  *u = cs * x + sn * y;
  *v = -sn * x + cs * y;
  const int k = (*v > 0.0f ? 2 : 0) + (*u > 0.0f ? 1 : 0);
  const float corner = *v > 0.0f ? (*u > 0.0f ? corners.w : corners.z) : (*u > 0.0f ? corners.y : corners.x);
  const float qx = fabs(*u) - ax + (*u > 0.0f ? over.y : over.x) + corner
                   + _gate_lean(*u > 0.0f ? lean.y : lean.x, *v, ay);
  const float qy = fabs(*v) - ay + (*v > 0.0f ? over.w : over.z) + corner
                   + _gate_lean(*v > 0.0f ? lean.w : lean.z, *u, ax);
  *fx = fmax(qx, 0.0f);
  *fy = fmax(qy, 0.0f);
  if(*fx + *fy <= 0.0f)
  {
    if(qx > qy) *fx = 1.0f; else *fy = 1.0f;
  }
  const float len = sqrt(*fx * *fx + *fy * *fy);
  *fx *= (*u > 0.0f ? 1.0f : -1.0f) / len;
  *fy *= (*v > 0.0f ? 1.0f : -1.0f) / len;
  return k;
}

typedef struct dt_holder_shine_t
{
  int type;
  float light, width, gap, wear, pixel, soft, depth;
  float second, second_gap;
  float own, lines, off;
  float ax, ay;
  uint seed;
} dt_holder_shine_t;

static inline void _holder_look_at(dt_holder_shine_t *const here,
                                   const float cs, const float sn, const float ax, const float ay,
                                   const float4 over, const float4 tilt, const float4 corners,
                                   const float x, const float y)
{
  if(here->depth <= 0.0f && here->second <= 0.0f && here->lines <= 0.0f) return;

  float u, v, fx, fy;
  const int k = _holder_facing(cs, sn, ax, ay, over, tilt, corners, x, y, &u, &v, &fx, &fy);
  const float round = 4.0f * fx * fx * fy * fy;

  const uint seed = here->seed + 0x6a09e667U;
  float lean[8];
  for(int i = 0; i < 8; i++)
  {
    const float c = 2.0f * _gate_cell(i < 6 ? i : i + 10, seed) - 1.0f;
    lean[i] = c < 0.0f ? 0.5f * c - 0.5f : 0.5f * c + 0.5f;
  }
  here->second_gap *= 1.0f + 0.7f * (lean[6] * fx + lean[7] * fy);
  here->off = 0.35f * (lean[6] * fx + lean[7] * fy);
  const float depth = here->depth;
  if(depth <= 0.0f) return;

  const float turn = (2.0f * _gate_cell(6, seed) - 1.0f) * (u * fy - v * fx) / ax;
  const float own = 2.0f * _gate_cell(8 + k, seed) - 1.0f;
  const float own2 = 2.0f * _gate_cell(12 + k, seed) - 1.0f;

  here->gap *= fmax(1.0f + depth * (1.2f * (lean[0] * fx + lean[1] * fy) + 0.6f * turn + 1.0f * round * own), 0.0f);
  here->width *= fmax(1.0f + depth * (0.5f * (fx * fx - fy * fy) + 0.7f * (lean[2] * fx + lean[3] * fy)
                                      + 0.4f * round * own2), 0.25f);
  here->light *= exp2(depth * 1.2f * (lean[4] * fx + lean[5] * fy));
}

static inline float _holder_nick_at(const float nicks, const uint seed,
                                    const float cs, const float sn, const float ax, const float ay,
                                    const float4 over, const float4 tilt, const float4 corners,
                                    const float x, const float y)
{
  if(nicks <= 0.0f) return 0.0f;
  float u, v, fx, fy;
  _holder_facing(cs, sn, ax, ay, over, tilt, corners, x, y, &u, &v, &fx, &fy);
  return nicks * ((fx == 0.0f ? 0.0f : fx * fx * _gate_nicks(seed, u > 0.0f ? 1 : 0, v, ay))
                  + (fy == 0.0f ? 0.0f : fy * fy * _gate_nicks(seed, v > 0.0f ? 3 : 2, u, ax)));
}

#define BLUR_POINTS 12
__constant float _blur_point[BLUR_POINTS] =
  { -0.7540f, -0.5579f, -0.4122f, -0.2855f, -0.1683f, -0.0556f,
     0.0556f,  0.1683f,  0.2855f,  0.4122f,  0.5579f,  0.7540f };

static inline float _holder_shine(const float own, const float full_light, const float width, const float depth,
                                  const float wear, const float pixel, const float soft,
                                  const uint light_seed, const float x, const float y,
                                  const float dist, const float hole)
{
  if(dist < -soft) return 0.0f;
  const float spread = soft * (1.0f + 1.6f * depth * clamp(dist / fmax(width, 1e-6f), 0.0f, 1.5f));
  if(width <= 0.0f || dist > 2.0f * width + spread + 2.0f * pixel)
    return LEAST_LIGHT;

  const float blur = sqrt(spread * spread + 2.25f * pixel * pixel);

  const float crumb = 0.45f * fmin(width, 0.006f);
  const float worn = wear * crumb
    * (2.0f * _holder_patches(x / crumb, y / crumb, blur / crumb, light_seed) - 1.1f);
  const float end = width + worn;
  const float end_soft = fmax(0.4f * width, 1.5f * pixel);

  const float gone = _holder_patches(x / 0.02f, y / 0.02f, blur / 0.02f, light_seed + 2U);
  const float slow = _holder_patches(x / 0.09f, y / 0.09f, blur / 0.09f, light_seed + 3U) - 0.5f;
  const float gaps = sqrt(0.0625f * spread * spread + 2.25f * pixel * pixel);
  const float lines = 5.0f * own * wear * gone;
  const float light = full_light * exp2(3.0f * wear * slow) * (1.0f + 2.5f * hole);

  float sum = 0.0f;
  for(int k = 0; k < BLUR_POINTS; k++)
  {
    const float at = dist + spread * _blur_point[k];
    const float holder = clamp(0.5f + at / (0.15f * soft), 0.0f, 1.0f);
    if(holder <= 0.0f) continue;
    const float line = _gate_wobble(at / 0.0018f, 2, gaps / 0.0018f, light_seed + 1U) - 0.5f;
    const float away = 1.0f - 0.7f * clamp(at / width, 0.0f, 1.0f);
    const float l = light * exp2(lines * line) * away;
    sum += holder * (l > LEAST_LIGHT
                     ? LEAST_LIGHT * pow(l / LEAST_LIGHT, _gate_fade(at - end, end_soft))
                     : LEAST_LIGHT);
  }
  return sum / BLUR_POINTS;
}

#define FILM_LINES 5
__constant float _holder_line_at[FILM_LINES] = { -0.45f, 0.07f, 0.35f, 0.85f, 1.45f };
__constant float _holder_line_much[FILM_LINES] = { 0.10f, 0.28f, 0.26f, 0.20f, 0.14f };

static inline float _holder_edge_lines(const dt_holder_shine_t *const s, const float x, const float y, const float dist)
{
  const float strip = 0.0045f * (1.0f + s->off);
  if(s->lines <= 0.0f || dist <= -s->soft || dist > 4.0f * strip) return 0.0f;
  const float blur = sqrt(0.25f * s->soft * s->soft + 1.5f * s->pixel * s->pixel + 0.0002f * 0.0002f);
  const float along = _holder_patches(x / 0.06f, y / 0.06f, 0.0f, s->seed + 21U) - 0.5f;
  const float over = dist / strip + 0.12f * along - 1.0f;
  float light = 0.16f * _gate_fade(over, 2.0f * blur / strip)
    + 0.05f * exp(-1.3f * fmax(over, 0.0f)) * (1.0f - _gate_fade(over, 2.0f * blur / strip));
  const float line = 0.00035f, wide = sqrt(line * line + blur * blur);
  for(int k = 0; k < FILM_LINES; k++)
  {
    const float own = _gate_cell(k, s->seed + 23U) - 0.5f;
    const float d = strip * (over - _holder_line_at[k] - 0.12f * own) / wide;
    light += (1.0f + own) * _holder_line_much[k] * line / wide * exp(-d * d);
  }
  return 0.1845f * s->lines * light * exp2(1.2f * along) * _gate_fade(over - 2.2f, 1.2f);
}

static inline float _holder_grain(const float x, const float y, const uint seed)
{
  const float fx = floor(x), fy = floor(y);
  const float rx = x - fx, ry = y - fy;
  const float wx = rx * rx * (3.0f - 2.0f * rx), wy = ry * ry * (3.0f - 2.0f * ry);
  const int i = (int)fx, j = (int)fy;
  const uint s0 = _gate_hash((uint)j * 0x85ebca6bU ^ seed);
  const uint s1 = _gate_hash((uint)(j + 1) * 0x85ebca6bU ^ seed);
  const float a = _gate_cell(i, s0) + (_gate_cell(i + 1, s0) - _gate_cell(i, s0)) * wx;
  const float b = _gate_cell(i, s1) + (_gate_cell(i + 1, s1) - _gate_cell(i, s1)) * wx;
  return a + (b - a) * wy;
}

static inline float _holder_strokes(const float along, const float across, const float angle,
                             const float thick, const float length, const uint seed)
{
  const float ca = cos(angle), sa = sin(angle);
  const float p = (along * ca + across * sa) / length;
  const float q = (across * ca - along * sa) / thick;
  return 0.65f * _holder_grain(p, q, seed) + 0.35f * _holder_grain(2.3f * p, 2.1f * q, seed + 1U);
}

#define ROUND_POINTS 24
__constant float _round_point[ROUND_POINTS][2] =
  { { 0.1049f, 0.0330f }, { -0.1301f, 0.1543f }, { 0.0228f, -0.2007f },
    { 0.1731f, 0.2558f }, { -0.3150f, -0.0232f }, { 0.3067f, -0.1607f },
    { -0.1008f, 0.4167f }, { -0.1972f, -0.3511f }, { 0.4415f, 0.1934f },
    { -0.4617f, 0.2245f }, { 0.2297f, -0.4528f }, { 0.1732f, 0.5779f },
    { -0.5224f, -0.2711f }, { 0.6302f, -0.1051f }, { -0.3892f, 0.5898f },
    { -0.0903f, -0.6815f }, { 0.5854f, 0.5244f }, { -0.8052f, 0.0664f },
    { 0.6107f, -0.5724f }, { -0.0399f, 0.9469f }, { -0.6263f, -0.7203f },
    { 1.0562f, 0.1748f }, { -0.9642f, 0.7054f }, { 0.3077f, -1.3244f } };

static inline float _holder_file_marks(const float along, const float across, const float slant, const float turn,
                                const float thick, const float length, const uint seed)
{
  const float part = (along + 0.4f * across) / 0.16f;
  const float start = floor(part);
  const float in = clamp((part - start) / 0.06f, 0.0f, 1.0f);
  float sum = 0.0f;
  for(int k = in < 1.0f ? 1 : 0; k >= 0; k--)
  {
    const int grip = (int)start - k;
    const float held = _gate_cell(grip, seed + 9U);
    const float angle = (_gate_cell(grip, seed + 8U) < 0.25f ? -1.0f : 1.0f)
      * (_gate_cell(grip, seed + 7U) < 0.15f ? 1.1f + 0.3f * held : slant + turn * held);
    sum += (k ? 1.0f - in : in) * _holder_strokes(along, across, angle, thick, length, seed + 10U + 7U * (uint)grip);
  }
  return sum;
}
typedef enum dt_holder_look_t
{
  DT_HOLDER_WALL_LOWER,
  DT_HOLDER_WALL_UPPER,
  DT_HOLDER_WALL_MATTE,
} dt_holder_look_t;

typedef struct dt_holder_wall_t
{
  dt_holder_look_t look;
  float start, width;
  float light;
  float ledge;
  int gloss;
  float specks;
  uint seed;
} dt_holder_wall_t;
static inline float _holder_wall_width(const dt_holder_shine_t *const s, const dt_holder_wall_t *const w,
                                const float x, const float y, const float nick, const float blur)
{
  float width = 1.0f;
  if(w->look == DT_HOLDER_WALL_MATTE)
    width += s->wear * (0.4f * (_holder_patches(x / 0.015f, y / 0.015f, blur / 0.015f, w->seed) - 0.5f)
                        + 1.0f * (_holder_patches(x / 0.10f, y / 0.10f, blur / 0.10f, w->seed + 6U) - 0.5f));
  else
  {
    const int lower = w->look == DT_HOLDER_WALL_LOWER;
    const float tooth = lower ? 0.0022f : 0.0045f;
    width += (lower ? 0.5f : 0.2f) * nick
      + s->wear * (1.6f * (_holder_patches(x / 0.08f, y / 0.08f, blur / 0.08f, w->seed + 6U) - 0.5f)
                   + 0.7f * (_holder_patches(x / 0.014f, y / 0.014f, blur / 0.014f, w->seed) - 0.5f)
                   + (lower ? 0.5f : 0.25f) * (_holder_patches(x / tooth, y / tooth, blur / tooth, w->seed + 7U) - 0.5f));
  }
  return w->width * fmax(width, 0.15f);
}
static inline float _holder_wall(const dt_holder_shine_t *const s, const dt_holder_wall_t *const w,
                          const float x, const float y, const float dist,
                          const float nick, const float spill, const float until)
{
  const int lower = w->look == DT_HOLDER_WALL_LOWER;
  const float base = lower ? 0.30f * s->soft : s->soft;
  const float deep = lower ? 0.40f * s->soft
    : (w->look == DT_HOLDER_WALL_MATTE ? 3.6f : w->gloss ? 1.4f : 2.2f) * sqrt(0.0015f * s->soft) + 0.6f * s->soft;
  const float high = 2.0f * s->depth * deep;
  if(w->width <= 0.0f || dist > 1.1f * w->start + 5.0f * w->width + 2.0f * (s->soft + high) + 2.0f * s->pixel)
    return LEAST_LIGHT;

  const float px = 1.5f * s->pixel;
  const float spread = base + high * clamp((dist - w->start) / w->width, 0.0f, 1.3f);
  const float blur = sqrt(spread * spread + px * px);
  const float end = fmin(w->start + _holder_wall_width(s, w, x, y, nick, blur), until);
  if(dist > end + 1.5f * spread + fmax(fmax(0.5f * spread, px), 0.2f * w->width)) return LEAST_LIGHT;
  const float apart = clamp(w->start / (s->soft + fmax(0.5f * spread, px)), 0.0f, 1.0f);
  if(apart >= 1.0f && w->ledge <= 0.0f
     && dist < w->start - 1.4f * spread - fmax(0.5f * spread, px)) return LEAST_LIGHT;

  const uint seed = w->seed;
  const float slow = _holder_patches(x / 0.04f, y / 0.04f, 0.0f, seed + 3U) - 0.5f;
  const float pale = clamp(5.0f * (_holder_patches(x / 0.05f, y / 0.05f, 0.0f, seed + 19U) - 0.52f), 0.0f, 1.0f);
  const float steps = s->wear * (w->look == DT_HOLDER_WALL_UPPER ? 1.0f - 0.6f * fmin(spill, 1.0f) : 1.0f);
  const float fine = sqrt(0.3f * spread * spread + px * px);
  const float edge = fmax(0.5f * spread, px);
  const float last = w->look == DT_HOLDER_WALL_UPPER ? fmax(edge, (w->gloss ? 0.05f : 0.15f) * w->width) : edge;
  const float rim_width = sqrt(0.0144f * w->width * w->width + edge * edge);
  const float side = _gate_fade(fabs(x) - s->ax - fabs(y) + s->ay, 0.008f);
  float sum = 0.0f;
  for(int k = 0; k < 2; k++)
  {
    const float part = k ? 1.0f - side : side;
    if(part <= 0.0f) continue;
    const float along = k ? y : x;
    const float rub = (_holder_strokes(along, dist, 0.9f, 0.0030f, 0.020f, seed + 13U) - 0.5f) * _gate_in_focus(blur / 0.0030f);
    const float lip = w->ledge * exp2(2.0f * s->wear * rub);
    for(int n = 0; n < ROUND_POINTS; n++)
    {
      const float t = along + spread * _round_point[n][0];
      const float at = dist + spread * _round_point[n][1];
      const float across = at - w->start;
      const float covered = apart * _gate_fade(across, edge);
      const float under = LEAST_LIGHT + lip * covered;
      const float lit = (1.0f - covered) * _gate_fade(at - end, last);
      if(lit <= 0.0f)
      {
        sum += part * under;
        continue;
      }
      const float up = clamp(across / fmax(end - w->start, 1e-6f), 0.0f, 1.0f);
      float stops;
      if(lower)
      {
        const float marks = _holder_file_marks(t, across, 0.10f, 0.50f, 0.0008f, 0.012f, seed);
        const float thin = 0.14f + (1.0f - _gate_fade(marks - 0.64f, 0.12f) - 0.14f) * _gate_in_focus(fine / 0.0008f);
        const float faint = (_holder_strokes(t, across, 0.25f, 0.0006f, 0.008f, seed + 14U) - 0.5f) * _gate_in_focus(fine / 0.0006f);
        const float grit = _holder_patches(t / 0.0013f, across / 0.0010f, fine / 0.0010f, seed + 16U) - 0.5f;
        stops = steps * (1.6f + 3.0f * slow - 4.5f * thin * (1.0f - nick) + 3.5f * faint + 2.5f * grit - 2.0f * up * up);
        if(nick > 0.0f)
        {
          const float fold = _holder_patches(t / 0.0026f, across / 0.0019f, 0.0f, seed + 12U) - 0.5f;
          stops -= steps * nick * (1.0f + pale) * 4.0f
            * (0.45f + (_gate_fade(fabs(fold) - 0.03f * pale, 0.06f) - 0.45f) * _gate_in_focus(fine / 0.0010f))
            + steps * nick * 1.5f * pale;
        }
      }
      else if(w->look == DT_HOLDER_WALL_UPPER)
      {
        const float marks = _holder_file_marks(t, across, 0.35f, 0.45f, w->gloss ? 0.0011f : 0.0015f,
                                        w->gloss ? 0.0090f : 0.0065f, seed) - 0.5f;
        const float clump = _holder_patches(t / 0.013f, across / 0.006f, fine / 0.006f, seed + 12U) - 0.5f;
        const float burr = _holder_patches(t / 0.0019f, across / 0.0024f, fine / 0.0019f, seed + 15U) - 0.5f;
        if(w->gloss)
        {
          const float chips = 1.0f - _gate_fade(marks + 0.9f * w->specks * clump - 0.24f, 0.09f);
          stops = steps * (1.6f + 3.0f * slow + nick + 3.0f * burr - 1.5f * up
                           - 7.0f * (0.10f + (chips - 0.10f) * _gate_in_focus(fine / 0.0015f)));
        }
        else
          stops = steps * (0.3f + 10.0f * (1.0f - 0.4f * up) * marks * _gate_in_focus(fine / 0.0015f) + 4.0f * slow + 1.2f * nick
                           + (3.0f + 6.0f * fmax(1.0f - 4.0f * up, 0.0f)) * burr
                           + 5.0f * w->specks * (0.3f + 0.7f * up) * clump - 2.2f * up);
      }
      else
        stops = steps * (0.8f * (_holder_strokes(t, across, 1.25f, 0.0050f, 0.015f, seed + 10U) - 0.5f) * _gate_in_focus(fine / 0.0050f)
                         + 1.5f * slow
                         + 1.2f * (_holder_patches(t / 0.012f, across / 0.012f, fine / 0.012f, seed + 12U) - 0.5f));
      const float rim = across / rim_width;
      stops += s->depth * 1.2f * (0.12f * w->width / rim_width * exp(-rim * rim) - (lower ? 0.0f : up));
      sum += part * (under + fmax(w->light * exp2(stops) - under, 0.0f) * lit);
    }
  }
  return sum / ROUND_POINTS;
}
static inline float _holder_shine_filed(const dt_holder_shine_t *const s,
                                 const float x, const float y, const float dist, const float out,
                                 const float hole, const float spill)
{
  const float share = 1.0f - _gate_fade(dist, s->soft);
  if(share <= 0.0f) return 0.0f;

  const int crisp = s->type == 1;
  const int rough = s->type == 2;
  const uint seed = s->seed + 0x51ed27U * (uint)s->type;
  const float nick = clamp(out / 0.0020f, 0.0f, 1.0f);
  const float near = _holder_patches(x / 0.05f, y / 0.05f, 0.0f, seed + 5U);
  dt_holder_wall_t own = { .look = crisp ? DT_HOLDER_WALL_LOWER : rough ? DT_HOLDER_WALL_UPPER : DT_HOLDER_WALL_MATTE,
                         .start = s->gap * (0.75f + 0.5f * near), .width = s->width,
                         .light = s->light * (rough ? 0.8f + 5.0f * spill * spill : 1.0f + 2.5f * spill),
                         .ledge = s->light * (crisp ? 0.18f * hole : rough ? 0.07f + 0.44f * hole : 0.11f * hole),
                         .gloss = rough, .specks = s->own, .seed = seed };
  if(s->second <= 0.0f) return share * _holder_wall(s, &own, x, y, dist, nick, spill, 10.0f);

  dt_holder_wall_t other = { .look = crisp ? DT_HOLDER_WALL_UPPER : DT_HOLDER_WALL_LOWER,
                           .width = s->second, .light = s->light * (crisp ? 0.4f : 1.0f) * (1.0f + 2.5f * spill),
                           .specks = 0.5f, .seed = seed + 0x35a7bdU };
  if(crisp)
    other.start = own.start + s->width + s->second_gap * (0.85f + 0.3f * near);
  else
    own.start += s->second;
  const float a = _holder_wall(s, &own, x, y, dist, nick, spill, crisp ? other.start : 10.0f);
  const float b = _holder_wall(s, &other, x, y, dist, nick, spill, crisp ? 10.0f : own.start);
  return share * (a + b - LEAST_LIGHT);
}

static inline float _holder_wall_start(const dt_holder_shine_t *const s)
{
  return s->gap + (s->type == 1 ? 0.0f : s->second);
}

// the same as in filmholder.c
#define SHADOW_REACH 0.045f
#define SHADE_REACH 0.038f
#define SHADE_RED 1.05f
#define SHADE_BLUE 1.13f

static inline float _holder_shade(const float dist, const float reach, const float in)
{
  if(reach <= 0.0f || dist <= -reach - in) return 1.0f;
  const float t = clamp(-(dist + in) / reach, -1.0f, 1.0f);
  const float lamp = 0.5f + (asin(t) + t * sqrt(1.0f - t * t)) / M_PI_F;
  return 1.0f - (1.0f - lamp) * fmin(10.0f * reach / SHADE_REACH, 1.0f);
}

static inline float _holder_shade_side(const float dist, const float reach, const float in, const float away)
{
  if(dist <= -reach - in) return 1.0f;
  const float close = fmax(1.0f - 2.0f * away / (away + fmax(-dist, 0.0f)), 0.0f);
  return 1.0f - (1.0f - _holder_shade(dist, reach, in)) * (1.0f - close * close);
}

static inline float _holder_shadow(const float own, const float wear, const float pixel,
                                   const float soft, const uint light_seed,
                                   const float ax, const float ay, const float wide,
                                   const float strong, const float x, const float y,
                                   const float dist, float *const cover)
{
  *cover = 0.0f;
  const uint seed = light_seed + 0x9e3779b9U;
  const float even = 1.8f * (_holder_patches(x / 0.05f, y / 0.05f, 0.0f, seed) - 0.5f)
    + 2.4f * (_holder_patches(x / 0.16f, y / 0.16f, 0.0f, seed + 7U) - 0.5f);
  const float reach = fmin(0.0055f * wide * own * exp2(even) * pow(clamp(strong, 0.15f, 5.0f), 0.7f),
                            0.7f * SHADOW_REACH);
  const float in = -dist / fmax(reach, 1e-6f);
  const float melt = 0.45f + soft / fmax(reach, 1e-6f);
  if(own <= 0.0f || in >= 0.9f + melt) return 1.0f;
  const float blur = sqrt(0.25f * soft * soft + 2.25f * pixel * pixel);
  const float u = (0.8f * x - 0.6f * y) / 0.0010f, w = (0.6f * x + 0.8f * y) / 0.0010f;
  const float speck = 0.75f * (_holder_patches(u, w, blur / 0.0010f, seed + 2U)
                               + _holder_patches(0.93f * w - 0.52f * u, 0.93f * u + 0.52f * w, blur / 0.0010f, seed + 17U) - 1.0f);
  const int lies = ax >= ay;
  const float v = _holder_strokes(lies ? x : y, lies ? y : x, 0.05f, 0.0005f, 0.013f, seed + 5U);
  const float scratch = (_gate_fade(0.80f - v, 0.06f) - _gate_fade(v - 0.18f, 0.06f)) * _gate_in_focus(blur / 0.0005f);
  const float dull = _holder_patches(x / 0.02f, y / 0.02f, 0.0f, seed + 9U) - 0.5f;
  const float some = clamp(4.0f * (_holder_patches(x / 0.035f, y / 0.035f, 0.0f, seed + 13U) - 0.42f), 0.0f, 1.0f);
  const float scuff = 0.009f * wear * some
    * fmax(_holder_patches(x / 0.007f, y / 0.004f, blur / 0.004f, seed + 11U) - 0.50f, 0.0f);
  const float hair = _holder_strokes(lies ? x : y, lies ? y : x, 0.35f, 0.0006f, 0.005f, seed + 15U) - 0.5f;
  const float dim = _gate_fade(-dist - scuff, 0.0008f + 0.5f * soft) * fmin(scuff / 0.0006f, 1.0f)
    * fmax(1.4f + 5.0f * hair * _gate_in_focus(blur / 0.0006f), 0.0f);

  const float all = fmin(2.5f * own, 1.0f);
  *cover = _gate_fade(in - 0.9f, melt) * all;
  const float seen = 2.0f * wear * clamp(strong, 0.5f, 1.5f);
  return exp2(-*cover * (0.95f + 0.8f * dull + seen * (1.6f * speck + 0.5f * scratch)) - dim * all);
}

static inline float4 _holder_tint(const float shine, const float share, const float hole,
                                  const float4 gain, const float4 bend, const float base)
{
  if(gain.x == 1.0f || shine <= 0.0f) return (float4)(shine, shine, shine, 0.0f);
  const float level = shine / (fmax(share, 1e-3f) * base);
  return shine * (float4)(pow(gain.xyz * pow((float3)(level), bend.xyz), (float3)(1.0f - 0.5f * hole)), 0.0f);
}

#define VIEW_POINTS 32
__constant float _view_point[VIEW_POINTS][3] =
  { { 0.305f, 0.000f, 0.217f }, { 0.296f, -0.350f, 0.286f }, { 0.496f, 0.266f, 0.333f },
    { 0.621f, -0.190f, 0.372f }, { 0.240f, 0.687f, 0.408f }, { 0.788f, 0.144f, 0.440f },
    { 0.708f, -0.509f, 0.472f }, { 0.713f, 0.614f, 0.503f }, { 1.002f, -0.112f, 0.534f },
    { 0.521f, -0.943f, 0.565f }, { 1.069f, 0.413f, 0.596f }, { 1.113f, -0.490f, 0.627f },
    { 0.713f, 1.072f, 0.659f }, { 1.358f, 0.094f, 0.693f }, { 1.033f, -0.999f, 0.727f },
    { 1.275f, 0.820f, 0.762f }, { 1.559f, -0.356f, 0.799f }, { 0.272f, -1.663f, 0.838f },
    { 1.720f, 0.443f, 0.879f }, { 1.605f, -0.963f, 0.922f }, { 1.367f, 1.424f, 0.968f },
    { 2.080f, -0.089f, 1.017f }, { 1.299f, -1.772f, 1.069f }, { 2.097f, 0.997f, 1.125f },
    { 2.315f, -0.821f, 1.185f }, { 1.125f, 2.346f, 1.251f }, { 2.735f, 0.380f, 1.322f },
    { 2.289f, -1.838f, 1.401f }, { 2.479f, 1.908f, 1.487f }, { 3.302f, -0.515f, 1.584f },
    { 1.420f, -3.287f, 1.691f }, { 3.651f, 1.225f, 1.813f } };

static inline float3 _holder_view_at(__global const float4 *view, const int width, const int height,
                                     const int levels, const float first_cell,
                                     const float x0, const float y0,
                                     const float px, const float py, const float size)
{
  const float level = clamp(log2(fmax(size / first_cell, 1.0f)), 0.0f, levels - 1.0f);
  float3 sum = (float3)(0.0f);
  int at = 0, iw = width, ih = height;
  float cell = first_cell;
  for(int l = 0; l < levels && l < level + 1.0f; l++)
  {
    const float share = 1.0f - fabs(level - l);
    if(share > 0.0f)
    {
      const float fx = clamp((px - x0) / cell - 0.5f, 0.0f, iw - 1.0f);
      const float fy = clamp((py - y0) / cell - 0.5f, 0.0f, ih - 1.0f);
      const int i0 = (int)fx, j0 = (int)fy;
      const int i1 = min(i0 + 1, iw - 1), j1 = min(j0 + 1, ih - 1);
      const float rx = fx - i0, ry = fy - j0;
      sum += share * ((1.0f - ry) * ((1.0f - rx) * view[at + j0 * iw + i0].xyz + rx * view[at + j0 * iw + i1].xyz)
                      + ry * ((1.0f - rx) * view[at + j1 * iw + i0].xyz + rx * view[at + j1 * iw + i1].xyz));
    }
    at += iw * ih;
    iw = (iw + 1) / 2;
    ih = (ih + 1) / 2;
    cell *= 2.0f;
  }
  return sum;
}

static inline float3 _holder_flawed(const float amount, const float pixel, const uint seed,
                                    const float x, const float y, const float film)
{
  float3 left = (float3)(1.0f);
  const float holder = amount * (1.0f - film);
  if(holder > 0.0f)
  {
    const float uneven = 0.9f * (_holder_patches(x / 0.20f, y / 0.20f, 0.0f, seed) - 0.5f)
      + 0.5f * (_holder_patches(x / 0.04f, y / 0.04f, 0.0f, seed + 3U) - 0.5f);
    const float hue = 0.35f * (_holder_patches(x / 0.15f, y / 0.15f, 0.0f, seed + 5U) - 0.5f);
    const float size = 0.0006f, blur = 1.2f * pixel / size;
    const float u = (0.8f * x - 0.6f * y) / size, w = (0.6f * x + 0.8f * y) / size;
    const float fine = _holder_patches(u, w, blur, seed + 7U)
      + _holder_patches(0.93f * w - 0.52f * u, 0.93f * u + 0.52f * w, blur, seed + 9U) - 1.0f;
    const float all = holder * (uneven + 0.38f * fine);
    left = exp2((float3)(all + holder * hue, all, all - holder * hue));
  }
  return left;
}

typedef struct dt_film_at_hole_t
{
  float dist;
  float p, across;
  int number, row;
  float nx, ny;
} dt_film_at_hole_t;

static inline dt_film_at_hole_t _holder_at_hole(const int along_x, const float half_side, const float half_end,
                                                const float reach, const float hole_width, const float hole_depth,
                                                const float pitch, const float radius, const float arc,
                                                const float offset, const float hole_shift,
                                                const float hole_cs, const float hole_sn, const float bow,
                                                const float hole_soft, const float hole_mm, const float hole_rough,
                                                const uint hole_seed, const float pixel,
                                                const float x, const float y)
{
  dt_film_at_hole_t a;
  const float along = along_x ? x : y;
  const float over_film = along_x ? y : x;
  const float t = hole_cs * along + hole_sn * over_film;
  const float v = hole_cs * over_film - hole_sn * along - hole_shift;
  a.number = (int)floor((t - offset) / pitch + 0.5f);
  a.row = v > 0.0f;
  a.p = t - offset - pitch * a.number;
  a.across = fabs(v) - (half_side - reach - _gate_bow(bow, half_side, t, half_end) + hole_depth);
  const float side = fabs(a.p);
  const float qt = side - hole_width + radius;
  const float qn = fabs(a.across) - hole_depth + radius;
  if(arc > 0.0f)
    a.dist = fmax(side - hole_width, sqrt(side * side + a.across * a.across) - arc);
  else
  {
    const float ot = fmax(qt, 0.0f), on = fmax(qn, 0.0f);
    a.dist = sqrt(ot * ot + on * on) + fmin(fmax(qt, qn), 0.0f) - radius;
  }

  const float nx = fmax(qt, 0.0f) + (qt > qn ? 1e-6f : 0.0f), ny = fmax(qn, 0.0f) + (qt > qn ? 0.0f : 1e-6f);
  const float len = sqrt(nx * nx + ny * ny);
  a.nx = (a.p > 0.0f ? nx : -nx) / len;
  a.ny = ((a.across > 0.0f) == a.row ? ny : -ny) / len;

  if(hole_rough > 0.0f && fabs(a.dist) < 0.15f * hole_mm)
  {
    const float size = 0.026f * hole_mm, blur = (pixel + 0.5f * hole_soft) / size;
    const float some = hole_rough * (qt > qn ? 1.0f : 0.6f) * hole_mm;
    const float n = _holder_patches(x / size, y / size, blur, hole_seed + 21U);
    const float bits = _holder_patches(0.7f * x / size - 0.5f * y / size, 0.5f * x / size + 0.7f * y / size,
                                       blur, hole_seed + 25U);
    a.dist += some * (0.014f * (n - 0.5f) + 0.17f * fmax(bits - 0.64f, 0.0f));
  }
  return a;
}

static inline float _holder_edge_line(const float rim, const float hole_soft, const float hole_mm,
                                      const float hole_rough, const float2 look,
                                      const uint hole_seed, const float pixel,
                                      const float x, const float y, const dt_film_at_hole_t a, float *const cut)
{
  const float dist = a.dist;
  if(rim <= 0.0f || dist > 0.3f * hole_mm + 3.0f * pixel + hole_soft) return 0.0f;
  const float uneven = _holder_patches(x / (0.13f * hole_mm), y / (0.13f * hole_mm), 0.0f, hole_seed + 23U) - 0.5f;
  const float seen = 0.5f + 0.5f * (a.nx * look.x + a.ny * look.y);
  const float n = _holder_patches(x / (0.05f * hole_mm), y / (0.05f * hole_mm), pixel / (0.05f * hole_mm), hole_seed + 27U) - 0.5f;
  *cut *= exp2(0.35f - 1.1f * seen - 1.6f * fmin(hole_rough, 2.0f) * n);
  const float wide = fmax(rim, 1.0f) * fmax(1.0f + 0.6f * fmin(hole_rough, 1.5f) * uneven, 0.2f) * hole_mm;
  const float line = 0.032f * wide;
  const float blur = sqrt(0.25f * hole_soft * hole_soft + 0.5f * pixel * pixel);
  const float shown = sqrt(line * line + blur * blur);
  return (0.6f + 0.36f * seen) * fmin(rim, 1.0f) * line / shown * _gate_fade(dist - shown, 0.55f * shown);
}

static inline float3 _holder_tooth_marks(const float2 marks, const float hole_width, const float hole_depth,
                                         const float hole_soft, const float hole_mm, const uint hole_seed,
                                         const float pixel, const dt_film_at_hole_t a)
{
  const float row = a.row ? marks.y : marks.x;
  if(row == 0.0f || a.dist < -hole_soft - pixel || a.dist > 0.25f * hole_mm || a.across > 0.0f)
    return (float3)(0.0f);
  const float end = row < 0.0f ? -1.0f : 1.0f;
  const uint own = _gate_hash((uint)a.number * 0x9e3779b1U ^ (hole_seed + 31U + 7U * (uint)a.row));
  const float much = fabs(row) * (0.35f + 0.9f * _gate_cell(0, own));
  const float size = (0.75f + 0.5f * _gate_cell(1, own)) * fmin(0.7f + 0.3f * fabs(row), 1.2f);
  const float from_side = (hole_width - a.p * end) / hole_mm;
  const float down = (-a.across - hole_depth + 0.37f * hole_mm) / hole_mm / size;
  const float middle = 0.035f + 0.05f * (_gate_cell(2, own) - 0.5f) + 0.10f * down * (_gate_cell(3, own) - 0.2f);
  const float off = (from_side - middle) / size;
  const float blur = sqrt(0.010f * 0.010f + (pixel * pixel + 0.25f * hole_soft * hole_soft) / (hole_mm * hole_mm));
  const float half_wide = 0.33f * clamp(down, 0.0f, 0.22f) + 0.004f;
  const float low = 0.23f - 1.1f * off * off / 0.07f - 0.25f * off;
  const float in = _gate_fade(fabs(off) - half_wide, 1.6f * blur) * _gate_fade(-down, 0.05f + blur)
                   * _gate_fade(down - low, 2.2f * blur);
  if(in <= 0.0f) return (float3)(0.0f);
  const float fold = exp(-off * off / (0.0004f + blur * blur));
  const float hue = clamp(off / fmax(half_wide, 0.01f), -1.0f, 1.0f);
  return much * in * (0.95f + 0.9f * fold) * (float3)(0.40f - 0.14f * hue, 0.70f, 0.64f + 0.26f * hue);
}

// the holes for _holder_hole_fan()
#define FAN along_x, half_side, half_end, reach, hole_width, pitch, offset, hole_shift, hole_cs, hole_sn, \
            hole_soft, bow

static inline float _holder_hole_fan(const int along_x, const float half_side, const float half_end,
                                     const float reach, const float hole_width, const float pitch,
                                     const float offset, const float hole_shift,
                                     const float hole_cs, const float hole_sn,
                                     const float hole_soft, const float bow,
                                     const float x, const float y, const float up)
{
  const float along = along_x ? x : y;
  const float over = along_x ? y : x;
  const float t = hole_cs * along + hole_sn * over;
  const float n = fabs(hole_cs * over - hole_sn * along - hole_shift);
  const float p = t - offset;
  const float side = fabs(p - pitch * floor(p / pitch + 0.5f));
  const float blur = 0.5f * (0.0015f + hole_soft);
  const float up2 = up * up + blur * blur;
  float sum = 0.0f;
  for(int k = -1; k <= 1; k++)
  {
    const float a = hole_width - side + k * pitch, b = hole_width + side - k * pitch;
    sum += 0.5f * (a / sqrt(a * a + up2) + b / sqrt(b * b + up2));
  }
  const float before = half_side - reach - _gate_bow(bow, half_side, t, half_end) - n;
  return fmin(sum, 1.0f) * exp(-fmax(before, 0.0f) / 0.009f);
}

// everything the light from the picture needs besides the place
#define FROM_PICTURE type, cs, sn, ax, ay, over, lean, corners, to_l, cx, cy, &here, film_bend.xyz, \
                     view, amount, plate, view_cell, view_x0, view_y0, \
                     view_width, view_height, view_levels, view_clear

static inline float3 _holder_from_picture(const int type, const float cs, const float sn,
                                          const float ax, const float ay,
                                          const float4 over, const float4 lean, const float4 corners,
                                          const float to_l, const float cx, const float cy,
                                          const dt_holder_shine_t *const s, const float3 film_bend,
                                          __global const float4 *view,
                                          const float amount, const float plate,
                                          const float view_cell, const float view_x0, const float view_y0,
                                          const int view_width, const int view_height,
                                          const int view_levels, const float4 view_clear,
                                          const float x, const float y, const float dist,
                                          const float through, const float spill)
{
  float u, v, fx, fy;
  _holder_facing(cs, sn, ax, ay, over, lean, corners, x, y, &u, &v, &fx, &fy);
  const float nx = cs * fx - sn * fy, ny = sn * fx + cs * fy;
  const float start = _holder_wall_start(s);
  const float up = clamp((dist - start) / fmax(s->width, 1e-6f), 0.0f, 1.2f);
  const float high = plate * (0.1f + 0.9f * up);
  const float out_by = fmax(dist, 0.0f);
  float3 seen = (float3)(0.0f);
  for(int n = 0; n < VIEW_POINTS; n++)
  {
    const float away = out_by + high * _view_point[n][0], along = high * _view_point[n][1];
    seen += _holder_view_at(view, view_width, view_height, view_levels, view_cell, view_x0, view_y0,
                            (x - nx * away - ny * along) / to_l + cx,
                            (y - ny * away + nx * along) / to_l + cy,
                            high * _view_point[n][2] / to_l);
  }
  seen /= VIEW_POINTS * (1.0f - 0.4f * fmin(up, 1.0f)) * view_clear.xyz;

  const float wall = clamp((dist - start) / fmax(0.2f * s->width, 1e-6f) + 0.5f, 0.0f, 1.0f);
  const float film = type == 2 ? 0.07f + (0.8f - 0.07f) * wall : type == 0 ? 1.0f : 0.02f + 0.98f * wall;
  const float open = type == 2 ? 0.44f * through * (1.0f - wall) + 5.0f * spill * spill * wall
                               : 2.5f * (through * (1.0f - wall) + spill * wall);
  const float3 change = pow(clamp((film * seen + open) / (film + open), 0.02f, 4.0f), (float3)(amount));
  if(type == 0) return change;

  const int crisp = type == 1;
  const int lower = crisp ? s->second <= 0.0f || dist < s->gap + s->width + 0.5f * s->second_gap
                          : s->second > 0.0f && dist < s->second + 0.5f * s->gap;
  const float gray = 0.25f * change.x + 0.6f * change.y + 0.15f * change.z;
  const float bright = pow(gray, lower ? 0.35f : 0.6f);
  const float3 dense = pow((float3)(gray), film_bend);
  return bright * pow((float3)(bright), film_bend) * pow(change / (gray * dense), (float3)(lower ? 0.12f : 0.22f));
}

__kernel void
filmholder_view(read_only image2d_t in,
                __global float4 *view,
                const int width,
                const int height,
                const int iwidth,
                const int iheight,
                const int cell,
                const int fx,
                const int fy)
{
  const int i = get_global_id(0);
  const int j = get_global_id(1);
  if(i >= width || j >= height) return;

  const int i0 = max(0, fx + i * cell), i1 = min(iwidth, fx + (i + 1) * cell);
  const int j0 = max(0, fy + j * cell), j1 = min(iheight, fy + (j + 1) * cell);
  float4 sum = (float4)(0.0f);
  for(int q = j0; q < j1; q++)
    for(int p = i0; p < i1; p++)
      sum += fmax(read_imagef(in, sampleri, (int2)(p, q)), 0.0f);
  sum.w = 0.0f;
  view[j * width + i] = sum / (float)((i1 - i0) * (j1 - j0));
}

__kernel void
filmholder(read_only image2d_t in,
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
           const float4 lean,
           const float4 corners,
           const float soft,
           const float clear,
           const uint seed,
           const int type,
           const float light,
           const float light_width,
           const float gap,
           const float depth,
           const float fan,
           const float wear,
           const float own,
           const float second,
           const float second_gap,
           const float lines,
           const float2 nicks,
           const float4 film_color,
           const float4 film_bend,
           const uint light_seed,
           const float gain_r, const float gain_g, const float gain_b,
           const float bend_r, const float bend_g, const float bend_b,
           const int holes,
           const int along_x,
           const float half_side,
           const float half_end,
           const float reach,
           const float hole_width,
           const float hole_depth,
           const float pitch,
           const float radius,
           const float arc,
           const float offset,
           const float hole_shift,
           const float hole_cs,
           const float hole_sn,
           const float hole_soft,
           const float hole_mm,
           const float hole_light,
           const float rim,
           const float hole_rough,
           const float2 hole_marks,
           const float2 look,
           const uint hole_seed,
           const float edge_light,
           const float shade_reach,
           const float shade_in,
           __global const float4 *view,
           const float amount,
           const float plate,
           const float view_cell,
           const float view_x0,
           const float view_y0,
           const int view_width,
           const int view_height,
           const int view_levels,
           const float4 view_clear,
           const float flaws,
           const uint flaws_seed,
           const int framed,
           const float gate_scale,
           const float gate_dx,
           const float gate_dy,
           const float gate_cs,
           const float gate_sn,
           const float gate_ax,
           const float gate_ay,
           const float4 gate_over,
           const float gate_wav,
           const float gate_rough,
           const float gate_bow,
           const float4 gate_corners,
           const float gate_soft,
           const float gate_clear,
           const uint gate_seed,
           const int notch_edge,
           const float notch_at,
           const float notch_half,
           const float notch_depth,
           const float notch_gap,
           const int long_edge,
           const float2 flare,
           const float2 flare_end)
{
  const int i = get_global_id(0);
  const int j = get_global_id(1);
  if(i >= width || j >= height) return;

  const int px = i + dx;
  const int py = j + dy;
  int ix = px - ix0;
  int iy = py - iy0;
  const float x = (px + 0.5f - cx) * to_l;
  const float y = (py + 0.5f - cy) * to_l;

  float hole = 0.0f, glow = 0.0f, line = 0.0f, cut = edge_light;
  float3 marks = (float3)(0.0f);
  if(holes)
  {
    const dt_film_at_hole_t at = _holder_at_hole(along_x, half_side, half_end, reach, hole_width, hole_depth,
                                                 pitch, radius, arc, offset, hole_shift, hole_cs, hole_sn, bow,
                                                 hole_soft, hole_mm, hole_rough, hole_seed, to_l, x, y);
    hole = _gate_fade(at.dist, hole_soft);
    glow = _gate_fade(at.dist, 0.0015f + hole_soft + soft);
    line = _holder_edge_line(rim, hole_soft, hole_mm, hole_rough, look, hole_seed, to_l, x, y, at, &cut);
    marks = _holder_tooth_marks(hole_marks, hole_width, hole_depth, hole_soft, hole_mm, hole_seed, to_l, at);
  }

  const float4 gain = (float4)(gain_r, gain_g, gain_b, 0.0f);
  const float4 bend = (float4)(bend_r, bend_g, bend_b, 0.0f);
  const float dist = _gate_distance(x, y, cs, sn, ax, ay, over, wav, rough,
                                    soft / GATE_ROUGH_LENGTH, bow, lean, corners, clear, seed,
                                    -1, (float4)(0.0f), 0, (float4)(0.0f), nicks);
  dt_holder_shine_t here = { .type = type, .light = light, .width = light_width, .gap = gap, .wear = wear,
                             .pixel = to_l, .soft = soft, .depth = depth, .second = second,
                             .second_gap = second_gap, .own = own, .lines = lines, .off = 0.0f,
                             .ax = ax - _gate_lean(x > 0.0f ? lean.y : lean.x, y, ay),
                             .ay = ay - _gate_lean(y > 0.0f ? lean.w : lean.z, x, ax), .seed = light_seed };
  if(dist > -0.05f) _holder_look_at(&here, cs, sn, ax, ay, over, lean, corners, x, y);
  const float high_up = (dist - _holder_wall_start(&here)) / fmax(light_width, 1e-6f);
  glow = hole + (glow - hole) * clamp(10.0f * high_up + 1.0f, 0.0f, 1.0f);
  const float through = hole_light * glow;
  float bare = glow, spill = type == 2 ? 0.3f : 0.0f;
  if(holes)
  {
    spill = through;
    if(fan > 0.0f && dist > -soft)
    {
      const float wide = hole_light * _holder_hole_fan(FAN, x, y, plate * clamp(high_up, 0.0f, 1.3f));
      const float white = fmin(3.5f * wide / (1.0f + 2.5f * wide), 1.0f);
      bare += fan * (white - bare) * clamp(5.0f * high_up + 0.5f, 0.0f, 1.0f);
      spill += fan * (wide - spill);
    }
  }
  int inside = ix >= 0 && ix < iwidth && iy >= 0 && iy < iheight;
  if(!inside && dist < soft && nicks.x > 0.0f)
  {
    ix = clamp(ix < 0 ? -1 - ix : ix >= iwidth ? 2 * iwidth - 1 - ix : ix, 0, iwidth - 1);
    iy = clamp(iy < 0 ? -1 - iy : iy >= iheight ? 2 * iheight - 1 - iy : iy, 0, iheight - 1);
    inside = 1;
  }
  const float a = inside ? _gate_fade(dist, soft) : 0.0f;
  const float all = type
    ? _holder_shine_filed(&here, x, y, dist, _holder_nick_at(nicks.x, seed, cs, sn, ax, ay, over, lean, corners, x, y),
                          through, spill)
    : _holder_shine(own, here.light, here.width, depth, wear, to_l, soft, light_seed, x, y, dist, spill);
  float4 shine = _holder_tint(all, 1.0f - a, bare, gain, bend, view_clear.y);
  const float least = LEAST_LIGHT * (1.0f - a);
  if(amount > 0.0f && all > 1.001f * least && a < 1.0f)
  {
    const float3 change = _holder_from_picture(FROM_PICTURE, x, y, dist, through, holes ? spill : 0.0f);
    shine.xyz *= 1.0f + (change - 1.0f) * (1.0f - least / all);
  }
  if(lines > 0.0f)
  {
    const float strip = (1.0f - a) * _holder_edge_lines(&here, x, y, dist);
    shine.xyz *= pow(film_color.xyz / gain.xyz, (float3)(fmin(lines, 1.0f)));
    if(strip > 0.0f) shine.xyz += strip * film_color.xyz * pow((float3)(strip / view_clear.y), film_bend.xyz);
  }
  float away = inside ? 0.0f : 1.0f;
  if(inside && framed)
  {
    const float gx = x * gate_scale + gate_dx, gy = y * gate_scale + gate_dy;
    const float to_gate = _gate_distance(gx, gy,
                                         gate_cs, gate_sn, gate_ax, gate_ay, gate_over, gate_wav, gate_rough,
                                         0.0f, gate_bow, (float4)(0.0f), gate_corners, gate_clear, gate_seed,
                                         notch_edge, (float4)(notch_at, notch_half, notch_depth, notch_gap),
                                         long_edge, (float4)(flare, flare_end), (float2)(0.0f));
    away = to_gate - gate_soft;
  }
  const float off = clamp(away / 0.0025f, 0.0f, 1.0f);
  const float3 left = flaws > 0.0f
    ? _holder_flawed(flaws, to_l, flaws_seed, x, y, a) : (float3)(1.0f);
  if(!inside)
  {
    shine.xyz *= left;
    write_imagef(out, (int2)(i, j), shine);
    return;
  }

  const float4 pix = read_imagef(in, sampleri, (int2)(ix, iy));
  float4 film = (float4)(1.0f);
  if(type == 3 && a > 0.0f && hole < 1.0f && dist > -SHADOW_REACH - soft && (off > 0.0f || !framed))
  {
    float3 back = (float3)(1.0f);
    if(amount > 0.0f)
    {
      float u, v, fx, fy;
      _holder_facing(cs, sn, ax, ay, over, lean, corners, x, y, &u, &v, &fx, &fy);
      const float to = _holder_wall_start(&here) + 0.6f * here.width;
      back = _holder_from_picture(FROM_PICTURE, x + (cs * fx - sn * fy) * (to - dist),
                                  y + (sn * fx + cs * fy) * (to - dist), to, 0.0f,
                                  holes ? hole_light * _holder_hole_fan(FAN, x, y, 0.5f * plate) : 0.0f);
    }
    const float light_back = 0.25f * back.x + 0.6f * back.y + 0.15f * back.z;
    float cover;
    const float dark = _holder_shadow(own, wear, to_l, soft, light_seed, ax, ay,
                                      here.width / fmax(light_width, 1e-6f),
                                      light_back * here.light / (0.7f * 0.1845f), x, y, dist, &cover);
    film.xyz = pow(pow((float3)(dark), 1.0f + bend.xyz) * pow(back / light_back, (float3)(0.6f * cover)),
                   (float3)((1.0f - hole) * (framed ? off : 1.0f)));
  }
  float shade = 1.0f;
  if(shade_reach > 0.0f && away > 0.0f)
  {
    const float u = cs * x + sn * y, v = cs * y - sn * x;
    const float uneven = 0.5f * (wav + rough);
    const float bx = uneven - ax + _gate_bow(bow, ax, v, ay), by = uneven - ay + _gate_bow(bow, ay, u, ax);
    shade = _holder_shade_side(-u + over.x + bx + _gate_lean(lean.x, v, ay), shade_reach, shade_in, away)
      * _holder_shade_side(u + over.y + bx + _gate_lean(lean.y, v, ay), shade_reach, shade_in, away)
      * _holder_shade_side(-v + over.z + by + _gate_lean(lean.z, u, ax), shade_reach, shade_in, away)
      * _holder_shade_side(v + over.w + by + _gate_lean(lean.w, u, ax), shade_reach, shade_in, away);
  }
  const float color = marks.y > 0.0f || shade < 1.0f
    ? clamp(5.0f * log10(fmax(pix.x, 1e-6f) / fmax(pix.z, 1e-6f)), 0.0f, 1.0f) : 0.0f;
  const float3 dye = marks.y + (marks - marks.y) * color;
  const float3 here_film = pix.xyz * film.xyz * exp2(-3.3219281f * dye);
  const float3 lit = shade >= 1.0f ? (float3)(shade)
    : pow((float3)(shade), 1.0f + ((float3)(SHADE_RED, 1.0f, SHADE_BLUE) - 1.0f) * color);
  const float3 edge = (here_film + (cut - here_film) * line) * lit;
  float4 o = shine;
  o.xyz += (edge + (hole_light - edge) * hole) * a;
  o.xyz *= left;
  o.w = pix.w;
  write_imagef(out, (int2)(i, j), o);
}

// how much light the dust lets through was worked out before, see filmdust.c
__kernel void
filmdust(read_only image2d_t in,
         write_only image2d_t out,
         const int width,
         const int height,
         __global const float *left,
         const int bare,
         __global const float4 *rubbed,
         const int scratched)
{
  const int i = get_global_id(0);
  const int j = get_global_id(1);
  if(i >= width || j >= height) return;

  float4 pix = read_imagef(in, sampleri, (int2)(i, j));
  const float l = left[j * width + i];
  pix.xyz = pix.xyz * l + (bare ? fmax(pix.xyz, 1.0f) * (1.0f - l) : 0.0f);
  if(scratched) pix.xyz *= rubbed[j * width + i].xyz;
  write_imagef(out, (int2)(i, j), pix);
}
