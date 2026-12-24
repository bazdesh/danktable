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

#include "develop/imageop_math.h"

// ---- layers for a blur that follows a mask ----
//
// the mask comes in the alpha channel. The picture is cut into layers by it,
// from the most blurred one to the sharp one. Each is blurred with its own
// radius and laid over those before it. A pixel's own layer never mixes with
// what is sharper, so that things in front leave no halo, and the gap they
// leave in a layer is made up from what is around it. Used by blurs and bokeh
//
// where the mask is negative, a pixel is in front of the sharp part. These get
// layers of their own on top, the most blurred one last, and spread over what
// is behind them. What they hide is made up first, see dt_blur_layers_behind()

#define BLUR_LAYERS 13 // at most

typedef struct dt_blur_layer_t
{
  int width, height;
  int shrink;           // so many pixels of the picture make one of the layer
  int phase_x, phase_y; // where in its first pixel the picture starts
  float *color; // three colors times the coverage, and the coverage
  float *solid; // coverage of this layer and all behind it
  int *first, *last; // columns of a row with something in the layer
} dt_blur_layer_t;

// how many layers for a radius in pixels
static inline int dt_blur_layers(const int radius)
{
  return CLAMP(radius / 2 + 2, 3, BLUR_LAYERS);
}

static inline void dt_blur_layer_free(dt_blur_layer_t *l)
{
  dt_free_align(l->color);
  dt_free_align(l->solid);
  g_free(l->first);
  g_free(l->last);
  memset(l, 0, sizeof(*l));
}

static inline gboolean dt_blur_layer_alloc(dt_blur_layer_t *l,
                                           const int width,
                                           const int height,
                                           const int shrink,
                                           const int phase_x,
                                           const int phase_y)
{
  l->shrink = shrink;
  l->phase_x = phase_x;
  l->phase_y = phase_y;
  l->width = (width + phase_x + shrink - 1) / shrink;
  l->height = (height + phase_y + shrink - 1) / shrink;
  const size_t n = (size_t)l->width * l->height;
  l->color = dt_alloc_align_float(4 * n);
  l->solid = dt_alloc_align_float(n);
  l->first = g_malloc(sizeof(int) * l->height);
  l->last = g_malloc(sizeof(int) * l->height);
  return l->color && l->solid;
}

// more light for the brightest parts, which the camera could not record. In EV
static inline float dt_blur_layer_boost(const float *const px,
                                        const float boost,
                                        const float threshold)
{
  const float light = fmaxf(px[0], fmaxf(px[1], px[2]));
  if(boost <= 0.0f || light <= 0.0f) return 1.0f;
  const float t = CLIP(log2f(light) - threshold + 0.5f);
  return t > 0.0f ? exp2f(boost * t * t * (3.0f - 2.0f * t)) : 1.0f;
}

// cut layer k out of the picture. FALSE if nothing is in it. With one layer
// the mask is not looked at and all is in it. `front` takes the layer from what
// is in front of the sharp part
static inline gboolean dt_blur_layer_cut(dt_blur_layer_t *l,
                                         const float *const restrict in,
                                         const int width,
                                         const int height,
                                         const int k,
                                         const int layers,
                                         const gboolean front,
                                         const float boost,
                                         const float threshold)
{
  const int f = l->shrink;
  gboolean found = FALSE;
  DT_OMP_FOR(reduction(|| : found))
  for(int y = 0; y < l->height; y++)
  {
    l->first[y] = l->width;
    l->last[y] = -1;
    const int j0 = MAX(y * f - l->phase_y, 0), j1 = MIN((y + 1) * f - l->phase_y, height);
    for(int x = 0; x < l->width; x++)
    {
      const int i0 = MAX(x * f - l->phase_x, 0), i1 = MIN((x + 1) * f - l->phase_x, width);
      dt_aligned_pixel_t sum = { 0.0f };
      float solid = 0.0f;
      const int count = (j1 - j0) * (i1 - i0);
      for(int j = j0; j < j1; j++)
        for(int i = i0; i < i1; i++)
        {
          const float *const px = in + 4 * ((size_t)j * width + i);
          float a = 1.0f, s = 1.0f;
          if(front)
          {
            // all in one layer, and fading in the next one over it. solid
            // stays 1: nothing is cut off here but by the border
            const float t = CLIP(-px[3]) * (layers - 1) - (k - 1);
            a = t <= 0.0f || t >= 2.0f ? 0.0f : MIN(t, 1.0f);
          }
          else if(layers > 1)
          {
            const float q = CLIP(px[3]) * (layers - 1) + 0.5f;
            s = CLIP(q - (k - 1.5f));
            a = k == layers - 1 ? s : s * CLIP(k + 1.5f - q);
          }
          const float w = a * dt_blur_layer_boost(px, boost, threshold);
          for_three_channels(c) sum[c] += w * px[c];
          sum[3] += a;
          solid += s;
        }
      const size_t idx = (size_t)y * l->width + x;
      for_each_channel(c) l->color[4 * idx + c] = sum[c] / count;
      l->solid[idx] = solid / count;
      if(sum[3] > 0.0f)
      {
        l->first[y] = MIN(l->first[y], x);
        l->last[y] = x;
        found = TRUE;
      }
    }
  }
  return found;
}

// lay the blurred layer over the ones behind it
static inline void dt_blur_layer_add(const dt_blur_layer_t *l,
                                     float *const restrict out,
                                     const dt_iop_roi_t *const roi_out,
                                     const int ox,
                                     const int oy)
{
  const int f = l->shrink, w = l->width, h = l->height;
  DT_OMP_FOR()
  for(int y = 0; y < roi_out->height; y++)
  {
    const float v = CLAMP((y + oy + l->phase_y + 0.5f) / f - 0.5f, 0.0f, h - 1.0f);
    const int y0 = (int)v, y1 = MIN(y0 + 1, h - 1);
    const float fy = v - y0;
    for(int x = 0; x < roi_out->width; x++)
    {
      const float u = CLAMP((x + ox + l->phase_x + 0.5f) / f - 0.5f, 0.0f, w - 1.0f);
      const int x0 = (int)u, x1 = MIN(x0 + 1, w - 1);
      const float fx = u - x0;
      const size_t k[4] = { (size_t)y0 * w + x0, (size_t)y0 * w + x1,
                            (size_t)y1 * w + x0, (size_t)y1 * w + x1 };
      const float t[4] = { (1.0f - fx) * (1.0f - fy), fx * (1.0f - fy),
                           (1.0f - fx) * fy, fx * fy };
      dt_aligned_pixel_t px = { 0.0f };
      float solid = 0.0f;
      for(int i = 0; i < 4; i++)
      {
        for_each_channel(c) px[c] += t[i] * l->color[4 * k[i] + c];
        solid += t[i] * l->solid[k[i]];
      }
      // nothing of the layer around, or only what is in front of it
      if(px[3] < 1e-5f || solid < 1e-4f) continue;
      const float alpha = MIN(1.0f, px[3] / solid);
      float *const o = out + 4 * ((size_t)y * roi_out->width + x);
      for_three_channels(c) o[c] = o[c] * (1.0f - alpha) + px[c] / px[3] * alpha;
    }
  }
}

// the picture without what is blurred in front: the gaps are filled from what is
// around them, so that something shows through the soft edges there. NULL if
// nothing is in front, or if there is no memory, then *failed is set. left and top
// are the place of the picture in the whole one, so that tiles fit together
static inline float *dt_blur_layers_behind(const float *const restrict in,
                                           const int width,
                                           const int height,
                                           const int left,
                                           const int top,
                                           const int layers,
                                           gboolean *failed)
{
  *failed = FALSE;
  const size_t n = (size_t)width * height;
  int any = 0;
  DT_OMP_FOR(reduction(| : any))
  for(size_t k = 0; k < n; k++) any |= in[4 * k + 3] < 0.0f;
  if(!any) return NULL;

  // smaller and smaller copies: colors and mask times the weight, the weight
  float *level[24] = { NULL };
  int w[24], h[24], levels = 0;
  for(; levels < 24; levels++)
  {
    w[levels] = ((left + width - 1) >> levels) - (left >> levels) + 1;
    h[levels] = ((top + height - 1) >> levels) - (top >> levels) + 1;
    level[levels] = dt_alloc_align_float((size_t)5 * w[levels] * h[levels]);
    if(!level[levels])
    {
      *failed = TRUE;
      break;
    }
    if(w[levels] == 1 && h[levels] == 1)
    {
      levels++;
      break;
    }
  }
  float *out = *failed ? NULL : dt_alloc_align_float(4 * n);
  if(!out)
  {
    *failed = TRUE;
    for(int l = 0; l < 24; l++) dt_free_align(level[l]);
    return NULL;
  }

  // what is only a little out of focus stays, and what is next to something in
  // front has some of its color and goes too
  const float steps = layers - 1;
  DT_OMP_FOR()
  for(int y = 0; y < height; y++)
    for(int x = 0; x < width; x++)
    {
      const size_t k = (size_t)y * width + x;
      const float *const px = in + 4 * k;
      float most = 0.0f;
      for(int j = MAX(y - 2, 0); j <= MIN(y + 2, height - 1); j++)
        for(int i = MAX(x - 2, 0); i <= MIN(x + 2, width - 1); i++)
          most = MAX(most, -in[4 * ((size_t)j * width + i) + 3]);
      const float keep = CLIP(2.0f - most * steps);
      float *const o = level[0] + 5 * k;
      for_three_channels(c) o[c] = px[c] * keep;
      o[3] = MAX(px[3], 0.0f) * keep;
      o[4] = keep;
    }
  for(int l = 1; l < levels; l++)
  {
    const int dx = 2 * (left >> l) - (left >> (l - 1)), dy = 2 * (top >> l) - (top >> (l - 1));
    DT_OMP_FOR()
    for(int y = 0; y < h[l]; y++)
      for(int x = 0; x < w[l]; x++)
      {
        float sum[5] = { 0.0f };
        for(int j = MAX(2 * y + dy, 0); j < MIN(2 * y + dy + 2, h[l - 1]); j++)
          for(int i = MAX(2 * x + dx, 0); i < MIN(2 * x + dx + 2, w[l - 1]); i++)
            for(int c = 0; c < 5; c++)
              sum[c] += level[l - 1][5 * ((size_t)j * w[l - 1] + i) + c];
        const float scale = sum[4] > 1.0f ? 1.0f / sum[4] : 1.0f;
        for(int c = 0; c < 5; c++)
          level[l][5 * ((size_t)y * w[l] + x) + c] = sum[c] * scale;
      }
  }
  // and back: each copy fills the gaps of the next larger one
  for(int l = levels - 2; l >= 0; l--)
  {
    const float dx = 0.5f * ((left >> l) & 1) - 0.25f, dy = 0.5f * ((top >> l) & 1) - 0.25f;
    DT_OMP_FOR()
    for(int y = 0; y < h[l]; y++)
    {
      const float v = CLAMP(0.5f * y + dy, 0.0f, h[l + 1] - 1.0f);
      const int y0 = (int)v, y1 = MIN(y0 + 1, h[l + 1] - 1);
      const float fy = v - y0;
      for(int x = 0; x < w[l]; x++)
      {
        float *const o = level[l] + 5 * ((size_t)y * w[l] + x);
        if(o[4] >= 1.0f) continue;
        const float u = CLAMP(0.5f * x + dx, 0.0f, w[l + 1] - 1.0f);
        const int x0 = (int)u, x1 = MIN(x0 + 1, w[l + 1] - 1);
        const float fx = u - x0, gap = 1.0f - o[4];
        const float *const row0 = level[l + 1] + 5 * (size_t)y0 * w[l + 1];
        const float *const row1 = level[l + 1] + 5 * (size_t)y1 * w[l + 1];
        for(int c = 0; c < 5; c++)
          o[c] += gap * ((1.0f - fy) * ((1.0f - fx) * row0[5 * x0 + c] + fx * row0[5 * x1 + c])
                         + fy * ((1.0f - fx) * row1[5 * x0 + c] + fx * row1[5 * x1 + c]));
      }
    }
  }
  DT_OMP_FOR()
  for(size_t k = 0; k < n; k++)
  {
    const float *const o = level[0] + 5 * k;
    // nothing but what is in front anywhere: it has to do
    const float scale = o[4] > 1e-6f ? 1.0f / o[4] : 0.0f;
    for(int c = 0; c < 4; c++)
      out[4 * k + c] = scale > 0.0f ? o[c] * scale : c < 3 ? in[4 * k + c] : 0.0f;
  }
  for(int l = 0; l < levels; l++) dt_free_align(level[l]);
  return out;
}

// the sharp part comes last, but for what is in front of it
static inline void dt_blur_layer_add_sharp(const float *const restrict in,
                                           float *const restrict out,
                                           const dt_iop_roi_t *const roi_in,
                                           const dt_iop_roi_t *const roi_out,
                                           const int layers)
{
  const int width = roi_in->width;
  const int ox = roi_out->x - roi_in->x, oy = roi_out->y - roi_in->y;
  DT_OMP_FOR()
  for(int y = 0; y < roi_out->height; y++)
    for(int x = 0; x < roi_out->width; x++)
    {
      const float *const px = in + 4 * ((size_t)(y + oy) * width + x + ox);
      float *const o = out + 4 * ((size_t)y * roi_out->width + x);
      const float a = CLIP(1.0f - CLIP(px[3]) * (layers - 1));
      for_three_channels(c) o[c] = o[c] * (1.0f - a) + px[c] * a;
    }
}
