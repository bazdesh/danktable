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

#include "common/ai/depth.h"

#include "ai/backend.h"
#include "common/ai_models.h"
#include "common/darktable.h"
#include "common/math.h"

#include <float.h>
#include <math.h>
#include <string.h>

#define DEPTH_TASK "depth"
#define DEPTH_INPUT_SIZE 1036
#define DEPTH_MULTIPLE 14
// a panorama is not given more than this many times its short side
#define DEPTH_MAX_ASPECT 2.2f
// neighbors further apart than this are an edge between two things
#define DEPTH_EDGE 0.04f
// how much two colors can differ and still be alike, of 255
#define DEPTH_ALIKE 12.0f

gboolean dt_depth_available(void)
{
  if(!dt_ai_registry_is_enabled()) return FALSE;
  char *id = dt_ai_models_get_active_for_task(DEPTH_TASK);
  dt_ai_model_t *model = id ? dt_ai_models_get_by_id(id) : NULL;
  g_free(id);
  const gboolean available = model
    && (model->status == DT_AI_MODEL_DOWNLOADED
        || model->status == DT_AI_MODEL_UPDATE_AVAILABLE);
  dt_ai_model_free(model);
  return available;
}

static int _round_to(const float v, const int multiple)
{
  return MAX(1, (int)roundf(v / multiple)) * multiple;
}

// which source pixels the i-th of `to` pixels covers when `from` are shrunk to
// them, and how much of the first and the last
static inline void _cover(const int i,
                          const int from,
                          const int to,
                          int *first,
                          int *last,
                          float *head,
                          float *tail)
{
  const float a = (float)i * from / to, b = (float)(i + 1) * from / to;
  *first = CLAMP((int)a, 0, from - 1);
  *last = CLAMP((int)ceilf(b) - 1, *first, from - 1);
  *head = *first + 1 - a;
  *tail = b - *last;
}

// the picture at the size the model takes, as planes of floats. Averaged, so
// that shrinking a large picture leaves no false detail
static float *_prepare(const uint8_t *const restrict rgb,
                       const int width,
                       const int height,
                       const int w,
                       const int h,
                       const gboolean plain)
{
  static const float mean[3] = { 0.485f, 0.456f, 0.406f };
  static const float std[3] = { 0.229f, 0.224f, 0.225f };
  const size_t n = (size_t)w * h;
  float *out = g_try_malloc(sizeof(float) * 3 * n);
  if(!out) return NULL;

  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
  {
    int y0, y1;
    float top, bottom;
    _cover(y, height, h, &y0, &y1, &top, &bottom);
    for(int x = 0; x < w; x++)
    {
      int x0, x1;
      float left, right;
      _cover(x, width, w, &x0, &x1, &left, &right);
      float sum[3] = { 0.0f }, total = 0.0f;
      for(int j = y0; j <= y1; j++)
      {
        const float wy = y0 == y1 ? 1.0f : j == y0 ? top : j == y1 ? bottom : 1.0f;
        for(int i = x0; i <= x1; i++)
        {
          const float wx = x0 == x1 ? 1.0f : i == x0 ? left : i == x1 ? right : 1.0f;
          const uint8_t *const p = rgb + 3 * ((size_t)j * width + i);
          for(int c = 0; c < 3; c++) sum[c] += wx * wy * p[c];
          total += wx * wy;
        }
      }
      for(int c = 0; c < 3; c++)
      {
        const float v = sum[c] / (255.0f * total);
        out[n * c + (size_t)y * w + x] = plain ? v : (v - mean[c]) / std[c];
      }
    }
  }
  return out;
}

// the weights of the four pixels around a position (Mitchell). A bit softer than
// others, or slanted edges get stairs as large as the model's pixels
static inline void _cubic(const float t, float w[4])
{
  const float s = 1.0f - t;
  w[0] = (7.0f * s - 6.0f) * s * s / 18.0f;
  w[1] = ((21.0f * t - 36.0f) * t * t + 16.0f) / 18.0f;
  w[2] = ((21.0f * s - 36.0f) * s * s + 16.0f) / 18.0f;
  w[3] = (7.0f * t - 6.0f) * t * t / 18.0f;
}

// the model's map at the size of the picture, still with its soft edges
static float *_enlarge(const float *const restrict in,
                       const int iw,
                       const int ih,
                       const int w,
                       const int h)
{
  float *out = g_try_malloc(sizeof(float) * w * h);
  if(!out) return NULL;
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
  {
    const float v = (y + 0.5f) * ih / h - 0.5f;
    const int y0 = (int)floorf(v);
    float wy[4];
    _cubic(v - y0, wy);
    for(int x = 0; x < w; x++)
    {
      const float u = (x + 0.5f) * iw / w - 0.5f;
      const int x0 = (int)floorf(u);
      float wx[4];
      _cubic(u - x0, wx);
      float sum = 0.0f, lo = FLT_MAX, hi = -FLT_MAX;
      for(int j = 0; j < 4; j++)
      {
        const float *const row = in + (size_t)CLAMP(y0 + j - 1, 0, ih - 1) * iw;
        for(int i = 0; i < 4; i++)
        {
          const float d = row[CLAMP(x0 + i - 1, 0, iw - 1)];
          sum += wy[j] * wx[i] * d;
          if((j == 1 || j == 2) && (i == 1 || i == 2))
          {
            lo = fminf(lo, d);
            hi = fmaxf(hi, d);
          }
        }
      }
      // never beyond the pixels in between which it lies, or edges get a rim
      out[(size_t)y * w + x] = CLAMP(sum, lo, hi);
    }
  }
  return out;
}

// the model fades a little from one thing to the next. A range in the middle
// would catch those fades as an outline around everything near, so each pixel
// of an edge goes to whichever side it is closer to
static gboolean _harden_edges(float *const restrict d,
                              const int w,
                              const int h,
                              const int passes)
{
  const size_t n = (size_t)w * h;
  float *const restrict tmp = g_try_malloc(sizeof(float) * n);
  if(!tmp) return FALSE;
  for(int pass = 0; pass < passes; pass++)
  {
    memcpy(tmp, d, sizeof(float) * n);
    DT_OMP_FOR()
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++)
      {
        const float v = tmp[(size_t)y * w + x];
        float lo = v, hi = v;
        for(int j = MAX(y - 1, 0); j <= MIN(y + 1, h - 1); j++)
          for(int i = MAX(x - 1, 0); i <= MIN(x + 1, w - 1); i++)
          {
            const float t = tmp[(size_t)j * w + i];
            lo = fminf(lo, t);
            hi = fmaxf(hi, t);
          }
        // enlarged, a fade is spread over more pixels, each step smaller
        if(hi - lo > 0.5f * DEPTH_EDGE)
          d[(size_t)y * w + x] = v - lo < hi - v ? lo : hi;
      }
  }
  g_free(tmp);
  return TRUE;
}

// how much more alike the other side has to look before a pixel goes there. A
// pixel in the middle of a fade between near and far can go easily. One that the
// model clearly put on a side stays, or thin things like wires would go
static void _certainty(const float *const restrict d,
                       float *const restrict sure,
                       const int w,
                       const int h,
                       const int radius)
{
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      const float v = d[(size_t)y * w + x];
      float lo = v, hi = v;
      for(int j = MAX(y - radius, 0); j <= MIN(y + radius, h - 1); j++)
        for(int i = MAX(x - radius, 0); i <= MIN(x + radius, w - 1); i++)
        {
          const float t = d[(size_t)j * w + i];
          lo = fminf(lo, t);
          hi = fmaxf(hi, t);
        }
      // 0 in the middle, 1 at either side
      const float t = hi - lo > 1e-6f ? 2.0f * (v - lo) / (hi - lo) - 1.0f : 1.0f;
      sure[(size_t)y * w + x] = expf(4.0f * t * t);
    }
}

// put the edges of the map where the picture has them: a pixel close to one
// goes to the side whose pixels nearby look more like it. Where both look the
// same it stays where the model put it
static gboolean _fit_edges(float *const restrict d,
                           const float *const restrict sure,
                           const uint8_t *const restrict rgb,
                           const int w,
                           const int h,
                           const int radius)
{
  const size_t n = (size_t)w * h;
  float *const restrict tmp = g_try_malloc(sizeof(float) * n);
  if(!tmp) return FALSE;
  const int step = MAX(1, radius / 4);
  const float alike = 1.0f / (2.0f * DEPTH_ALIKE * DEPTH_ALIKE);
  const float close = 2.0f / (radius * radius);
  for(int pass = 0; pass < 3; pass++)
  {
    memcpy(tmp, d, sizeof(float) * n);
    DT_OMP_FOR()
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++)
      {
        const size_t k = (size_t)y * w + x;
        const int j0 = -MIN(radius, y / step * step), j1 = MIN(radius, h - 1 - y);
        const int i0 = -MIN(radius, x / step * step), i1 = MIN(radius, w - 1 - x);
        float lo = tmp[k], hi = tmp[k];
        for(int j = j0; j <= j1; j += step)
          for(int i = i0; i <= i1; i += step)
          {
            const float v = tmp[(size_t)(y + j) * w + x + i];
            lo = fminf(lo, v);
            hi = fmaxf(hi, v);
          }
        if(hi - lo <= DEPTH_EDGE) continue;

        // everything around, split into the farther and the nearer side
        const float mid = 0.5f * (lo + hi);
        float weight[2] = { 0.0f }, sum[2] = { 0.0f };
        for(int j = j0; j <= j1; j += step)
          for(int i = i0; i <= i1; i += step)
          {
            const size_t q = (size_t)(y + j) * w + x + i;
            float diff = 0.0f;
            for(int c = 0; c < 3; c++)
              diff += sqf((float)rgb[3 * k + c] - (float)rgb[3 * q + c]);
            const float dist = (i * i + j * j) * close;
            // the small second part decides where no color is alike
            const float t = expf(-diff * alike - dist) + 1e-4f * expf(-3.0f * dist);
            const int side = tmp[q] > mid;
            weight[side] += t;
            sum[side] += t * tmp[q];
          }
        const int side = tmp[k] > mid;
        if(weight[1 - side] > 1.15f * sure[k] * weight[side]) d[k] = sum[1 - side] / weight[1 - side];
      }
  }

  // most of the pixels right around decide in the end, which takes away the
  // small teeth left along an edge
  const int near = CLAMP(step + 1, 1, 3);
  memcpy(tmp, d, sizeof(float) * n);
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      const size_t k = (size_t)y * w + x;
      const int j0 = MAX(y - near, 0), j1 = MIN(y + near, h - 1);
      const int i0 = MAX(x - near, 0), i1 = MIN(x + near, w - 1);
      float lo = tmp[k], hi = tmp[k];
      for(int j = j0; j <= j1; j++)
        for(int i = i0; i <= i1; i++)
        {
          const float v = tmp[(size_t)j * w + i];
          lo = fminf(lo, v);
          hi = fmaxf(hi, v);
        }
      if(hi - lo <= DEPTH_EDGE) continue;
      const float mid = 0.5f * (lo + hi);
      int count[2] = { 0 };
      float sum[2] = { 0.0f };
      for(int j = j0; j <= j1; j++)
        for(int i = i0; i <= i1; i++)
        {
          const float v = tmp[(size_t)j * w + i];
          count[v > mid]++;
          sum[v > mid] += v;
        }
      const int side = tmp[k] > mid;
      if(count[1 - side] > sure[k] * count[side]) d[k] = sum[1 - side] / count[1 - side];
    }
  g_free(tmp);
  return TRUE;
}

// from what the model returns to 0 (farthest) .. 1 (nearest). The square root
// gives the distance more room: without it, mountains are almost as black as
// the sky behind them
static gboolean _normalize(float *const d, const size_t n)
{
  float lo = FLT_MAX, hi = -FLT_MAX;
  for(size_t k = 0; k < n; k++)
  {
    if(!dt_isfinite(d[k])) return FALSE;
    lo = fminf(lo, d[k]);
    hi = fmaxf(hi, d[k]);
  }
  // a perfectly flat picture is all far away
  const float scale = hi - lo > 1e-6f ? 1.0f / (hi - lo) : 0.0f;
  DT_OMP_FOR()
  for(size_t k = 0; k < n; k++)
    d[k] = sqrtf(CLIP((d[k] - lo) * scale));
  return TRUE;
}

static gboolean _infer(dt_ai_environment_t *env,
                       const char *id,
                       const dt_ai_provider_t provider,
                       float *input,
                       float *output,
                       const int w,
                       const int h)
{
  dt_ai_context_t *ctx = dt_ai_load_model(env, id, NULL, provider);
  if(!ctx) return FALSE;

  int64_t in_shape[4] = { 1, 3, h, w };
  dt_ai_tensor_t in = { .data = input, .type = DT_AI_FLOAT, .shape = in_shape, .ndim = 4 };
  // one value per pixel, with or without a channel dimension
  int64_t shape[8] = { 0 };
  const int ndim = dt_ai_get_output_shape(ctx, 0, shape, 8);
  int64_t shape3[3] = { 1, h, w };
  int64_t shape4[4] = { 1, 1, h, w };
  dt_ai_tensor_t out = { .data = output, .type = DT_AI_FLOAT,
                         .shape = ndim == 4 ? shape4 : shape3,
                         .ndim = ndim == 4 ? 4 : 3 };
  const double start = dt_get_wtime();
  const int err = dt_ai_run(ctx, &in, 1, &out, 1);
  dt_print(DT_DEBUG_AI, "[depth] %s at %dx%d: %s, %.1fs", id, w, h,
           err ? "failed" : "done", dt_get_wtime() - start);
  dt_ai_unload_model(ctx);
  return err == 0;
}

float *dt_depth_run(const uint8_t *rgb,
                    const int width,
                    const int height,
                    char *producer,
                    const size_t producer_len)
{
  char *id = dt_ai_models_get_active_for_task(DEPTH_TASK);
  dt_ai_environment_t *env = id ? dt_ai_env_init(NULL) : NULL;
  const dt_ai_model_info_t *info = env ? dt_ai_get_model_info_by_id(env, id) : NULL;
  float *input = NULL, *output = NULL, *map = NULL;
  gboolean ok = FALSE;

  if(info && width > 0 && height > 0)
  {
    const int size =
      CLAMP(dt_ai_model_attribute_int(info, "input_size", DEPTH_INPUT_SIZE), 64, 4096);
    const int multiple =
      CLAMP(dt_ai_model_attribute_int(info, "multiple", DEPTH_MULTIPLE), 1, 256);
    const gboolean plain = dt_ai_model_attribute_bool(info, "plain_rgb");
    const float scale = fminf((float)size / MIN(width, height),
                              DEPTH_MAX_ASPECT * size / MAX(width, height));
    const int w = _round_to(width * scale, multiple);
    const int h = _round_to(height * scale, multiple);
    const size_t n = (size_t)w * h;

    input = _prepare(rgb, width, height, w, h, plain);
    output = g_try_malloc0(sizeof(float) * n);
    if(input && output)
    {
      ok = _infer(env, id, DT_AI_PROVIDER_CONFIGURED, input, output, w, h)
           && _normalize(output, n);
      if(!ok)
      {
        dt_print(DT_DEBUG_AI, "[depth] trying again on the CPU");
        ok = _infer(env, id, DT_AI_PROVIDER_CPU, input, output, w, h)
             && _normalize(output, n);
      }
    }
    if(ok)
    {
      const double start = dt_get_wtime();
      // how many pixels of the picture one of the model's covers
      const float ratio = MAX(1.0f, (float)width / w);
      const int radius = CLAMP((int)roundf(3.0f * ratio), 3, 24);
      map = _enlarge(output, w, h, width, height);
      float *sure = map ? g_try_malloc(sizeof(float) * width * height) : NULL;
      if(sure) _certainty(map, sure, width, height, (radius + 1) / 2);
      ok = sure && _harden_edges(map, width, height, (int)ceilf(2.5f * ratio))
           && _fit_edges(map, sure, rgb, width, height, radius);
      g_free(sure);
      dt_print(DT_DEBUG_AI, "[depth] edges fitted at %dx%d, %.1fs", width, height,
               dt_get_wtime() - start);
      g_snprintf(producer, producer_len, "%s %s", id, dt_ai_model_get_version(id));
    }
  }

  g_free(input);
  g_free(output);
  if(!ok)
  {
    g_free(map);
    map = NULL;
  }
  if(env) dt_ai_env_destroy(env);
  g_free(id);
  return map;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
