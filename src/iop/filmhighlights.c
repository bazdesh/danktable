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

#include "bauhaus/bauhaus.h"
#include "common/iop_profile.h"
#include "common/math.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(6, dt_iop_filmhighlights_params_t)

typedef struct dt_iop_filmhighlights_params_t
{
  float white_level; // $MIN: 0.2 $MAX: 16.0 $DEFAULT: 4.0 $DESCRIPTION: "white level"
  float reach;       // $MIN: 0.2 $MAX: 6.0 $DEFAULT: 0.2 $DESCRIPTION: "reach"
  float strength;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.85 $DESCRIPTION: "strength"
  float saturation;  // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 1.0 $DESCRIPTION: "saturation"
  float feather;     // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.1 $DESCRIPTION: "feathering"
  float compress;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.3 $DESCRIPTION: "highlight compression"
  float compress_start; // $MIN: 0.1 $MAX: 1.0 $DEFAULT: 0.3 $DESCRIPTION: "compression start"
  float ceiling;     // $MIN: 0.1 $MAX: 16.0 $DEFAULT: 0.3 $DESCRIPTION: "compression ceiling"
  float feather_contrast; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "feather contrast"
  float preserve;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 1.0 $DESCRIPTION: "preserve brightness"
} dt_iop_filmhighlights_params_t;

typedef dt_iop_filmhighlights_params_t dt_iop_filmhighlights_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v2 added the feathering, v3 the highlight compression, v4 its own ceiling,
  // v5 the feather contrast and a feathering range of 0 to 1%. Edits made
  // before them keep the look they had: feathering and compression are off,
  // the ceiling of an older compression is the white level it used, and the
  // feather contrast is 0, the plain gaussian fade of before. v6 added
  // preserve brightness: older edits keep compressing by the brightest
  // channel (0).
  if(old_version < 1 || old_version > 5) return 1;
  dt_iop_filmhighlights_params_t *n = calloc(1, sizeof(dt_iop_filmhighlights_params_t));
  if(!n) return 1;
  const size_t keep = old_version == 1 ? offsetof(dt_iop_filmhighlights_params_t, feather)
                    : old_version == 2 ? offsetof(dt_iop_filmhighlights_params_t, compress)
                    : old_version == 3 ? offsetof(dt_iop_filmhighlights_params_t, ceiling)
                    : old_version == 4 ? offsetof(dt_iop_filmhighlights_params_t, feather_contrast)
                                       : offsetof(dt_iop_filmhighlights_params_t, preserve);
  memcpy(n, old_params, keep);
  if(old_version < 3)
  {
    n->compress = 0.0f;
    n->compress_start = 0.6f;
  }
  if(old_version < 4) n->ceiling = n->white_level;
  if(old_version < 5)
  {
    n->feather = fminf(n->feather, 1.0f);
    n->feather_contrast = 0.0f;
  }
  n->preserve = 0.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmhighlights_params_t);
  *new_version = 6;
  return 0;
}

typedef struct dt_iop_filmhighlights_gui_data_t
{
  GtkWidget *white_level, *reach, *strength, *saturation, *feather, *feather_contrast, *compress,
    *compress_start, *ceiling, *preserve;
} dt_iop_filmhighlights_gui_data_t;

// the color field is computed on a downscaled copy whose long edge is about
// this size: it is smooth by nature
#define FILM_WORK_SIZE 1024.f

const char *name()
{
  return _("film highlights");
}

const char *aliases()
{
  return _("highlight color|blown highlights|clipped lights|tail lights");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self,
                                _("give blown lights the color of their surroundings,\n"
                                  "so a clipped red light stays red instead of turning white"),
                                _("corrective"),
                                _("linear, RGB, scene-referred"),
                                _("linear, RGB"),
                                _("linear, RGB, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_ONE_INSTANCE;
}

int default_group()
{
  return IOP_GROUP_BASIC | IOP_GROUP_TECHNICAL;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, self->params_size);
}

// geometry at the current pipe scale, lengths in full-resolution pixels
typedef struct _film_geometry_t
{
  float diag;  // diagonal of the whole image, not of the roi
  float sigma; // how far the color of a rim is carried inwards
  float feather; // how far the effect fades out beyond the blown area
  int factor;  // downscale factor of the work buffers
} _film_geometry_t;

static _film_geometry_t _film_geometry(const dt_iop_filmhighlights_data_t *d,
                                       const dt_dev_pixelpipe_iop_t *piece,
                                       const float scale)
{
  // sizes are relative to the whole image, so preview, zoomed darkroom
  // and export render the same
  const float full_w = fmaxf((float)piece->buf_in.width * scale, 1.f);
  const float full_h = fmaxf((float)piece->buf_in.height * scale, 1.f);
  _film_geometry_t g;
  g.diag = sqrtf(full_w * full_w + full_h * full_h);
  g.sigma = 0.01f * d->reach * g.diag;
  g.feather = 0.01f * d->feather * g.diag;
  g.factor = MAX(1, (int)ceilf(fmaxf(full_w, full_h) / FILM_WORK_SIZE));
  return g;
}

// modify_roi_in() reaches past the requested area, so masks made before this
// module (the details threshold, raster masks) are cut back to it here, as
// in highlights.c. Without this they keep the larger size and come out
// shifted or are refused for later modules and this module's own blending
void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  dt_iop_copy_image_roi(out, in, 1, roi_in, roi_out);
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;
  const dt_iop_filmhighlights_data_t *d = piece->data;
  if(!d) return;

  // rims outside the visible area still give their color to lights inside it
  const _film_geometry_t g = _film_geometry(d, piece, roi_out->scale);
  const int pad = (int)ceilf(fmaxf(3.f * g.sigma, 3.5f * g.feather + 2.f));
  const int img_w = (int)roundf((float)piece->buf_in.width * roi_out->scale);
  const int img_h = (int)roundf((float)piece->buf_in.height * roi_out->scale);
  const int x0 = MAX(roi_out->x - pad, 0);
  const int y0 = MAX(roi_out->y - pad, 0);
  const int x1 = MAX(MIN(roi_out->x + roi_out->width + pad, img_w), roi_out->x + roi_out->width);
  const int y1 = MAX(MIN(roi_out->y + roi_out->height + pad, img_h), roi_out->y + roi_out->height);
  roi_in->x = x0;
  roi_in->y = y0;
  roi_in->width = x1 - x0;
  roi_in->height = y1 - y0;
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  // input, output, the full-resolution feather mask and the small work buffers
  tiling->factor = 2.5f;
  tiling->factor_cl = 2.5f;
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 0;
  tiling->align = 1;
}

static void _luminance_coeffs(const dt_iop_module_t *self, const dt_dev_pixelpipe_iop_t *piece,
                              dt_aligned_pixel_t lum)
{
  // the luminance row of the profile the pixels are in at this point: the
  // input profile in the raw orders, where the module sits before colorin
  // in camera RGB, the working profile in the jpg orders, where it sits after
  const dt_iop_order_iccprofile_info_t *const ip = dt_ioppr_get_pipe_current_profile_info(self, piece->pipe);
  if(ip)
  {
    lum[0] = ip->matrix_in[1][0];
    lum[1] = ip->matrix_in[1][1];
    lum[2] = ip->matrix_in[1][2];
  }
  else
  {
    lum[0] = 0.2126f;
    lum[1] = 0.7152f;
    lum[2] = 0.0722f;
  }
  lum[3] = 0.f;
}

// How much a pixel is a blown light, 0 to 1. A pixel with two or three
// channels at the clipping level has lost its color: the clipped channels
// are all too low, and the ratio between them is no longer the lamp's. With
// only one channel clipped the color is still mostly right, so it is left.
static inline float _blown(const float r, const float g, const float b, const float white)
{
  const float mid = fmaxf(fminf(r, g), fminf(fmaxf(r, g), b));
  return CLAMPF((mid - 0.8f * white) / (0.2f * white), 0.f, 1.f);
}

// Evidence of the color of a light: bright, saturated pixels that are not
// themselves blown. The purest colors count most.
static inline float _evidence(const float r,
                              const float g,
                              const float b,
                              const float lum,
                              const float white)
{
  const float mx = fmaxf(r, fmaxf(g, b));
  const float mn = fminf(r, fminf(g, b));
  const float sat = mx > 1e-6f ? (mx - mn) / mx : 0.f;
  const float gate = CLAMPF((lum - 0.15f * white) / (0.35f * white), 0.f, 1.f);
  return sat * sat * sat * gate * (1.f - _blown(r, g, b, white));
}

// box-downscale the evidence by factor: rgb is the color, normalized to a
// luminance of 1 and weighted by the evidence; w is the evidence itself.
// share is the blown part of each work pixel.
static void _collect(const float *const restrict in,
                     float *const restrict rim,
                     float *const restrict share,
                     const int width,
                     const int height,
                     const int ww,
                     const int wh,
                     const int factor,
                     const float white,
                     const dt_aligned_pixel_t lum)
{
  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < wh; j++)
    for(int i = 0; i < ww; i++)
    {
      dt_aligned_pixel_t acc = { 0.f, 0.f, 0.f, 0.f };
      float blown = 0.f;
      int count = 0;
      for(int y = j * factor; y < MIN((j + 1) * factor, height); y++)
        for(int x = i * factor; x < MIN((i + 1) * factor, width); x++)
        {
          const float *const px = in + 4 * ((size_t)y * width + x);
          const float r = fmaxf(px[0], 0.f), g = fmaxf(px[1], 0.f), b = fmaxf(px[2], 0.f);
          const float l = lum[0] * r + lum[1] * g + lum[2] * b;
          blown += _blown(r, g, b, white);
          const float e = _evidence(r, g, b, l, white);
          if(e <= 0.f)
          {
            count++;
            continue;
          }
          const float inv = 1.f / fmaxf(l, 1e-6f);
          acc[0] += e * r * inv;
          acc[1] += e * g * inv;
          acc[2] += e * b * inv;
          acc[3] += e;
          count++;
        }
      float *const o = rim + 4 * ((size_t)j * ww + i);
      const float norm = count ? 1.f / count : 0.f;
      for(int c = 0; c < 4; c++) o[c] = acc[c] * norm;
      share[(size_t)j * ww + i] = blown * norm;
    }
}

#define FILM_FAR 1e20f
#define FILM_STRIP 16

// One dimensional lower envelope of parabolas (Felzenszwalb and Huttenlocher):
// d[p] = min over q of (p - q)^2 + f[q]. Exact and linear in n, whatever the
// distances. f and d may not overlap; v and z are scratch space of n and n + 1.
static void _distance_1d(const float *const restrict f,
                         float *const restrict d,
                         int *const restrict v,
                         double *const restrict z,
                         const int n)
{
  int k = -1;
  for(int q = 0; q < n; q++)
  {
    if(f[q] >= FILM_FAR) continue;
    const double fq = (double)f[q] + (double)q * q;
    double s = 0.0;
    while(k >= 0)
    {
      const int vk = v[k];
      s = (fq - ((double)f[vk] + (double)vk * vk)) / (2.0 * (q - vk));
      if(s > z[k]) break;
      k--;
    }
    k++;
    v[k] = q;
    z[k] = k ? s : -1e30;
    z[k + 1] = 1e30;
  }
  if(k < 0)
  {
    for(int p = 0; p < n; p++) d[p] = FILM_FAR;
    return;
  }
  int j = 0;
  for(int p = 0; p < n; p++)
  {
    while(z[j + 1] < p) j++;
    const double dp = (double)(p - v[j]);
    d[p] = (float)(dp * dp + f[v[j]]);
  }
}

// The feather mask at full resolution. Every pixel gets the smallest
// (distance^2 + cost) to a blown pixel, where the cost of a pixel that is
// only partly blown (m below 1) is -2 soft^2 ln(m): with exp(-dist / 2 soft^2)
// this is exactly the gray-scale dilation of the blown mask with a gaussian
// footprint. Two separable passes; returns FALSE when nothing is blown.
static gboolean _blown_distance(const float *const restrict in,
                                float *const restrict dist,
                                const int width,
                                const int height,
                                const float white,
                                const float soft)
{
  const float k = 2.f * soft * soft;
  gboolean any = FALSE;
  DT_OMP_FOR(reduction(|:any))
  for(size_t i = 0; i < (size_t)width * height; i++)
  {
    const float *const px = in + 4 * i;
    const float m = _blown(fmaxf(px[0], 0.f), fmaxf(px[1], 0.f), fmaxf(px[2], 0.f), white);
    dist[i] = m >= 1.f ? 0.f : m > 1e-6f ? -k * logf(m) : FILM_FAR;
    any |= m > 1e-6f;
  }
  if(!any) return FALSE;

  // both passes work on strips of FILM_STRIP lines, so the scratch space is
  // allocated once per strip and the column pass reads whole cache lines
  const int n = MAX(width, height);
  DT_OMP_FOR()
  for(int j0 = 0; j0 < height; j0 += FILM_STRIP)
  {
    float *const restrict f = dt_alloc_align_float(n);
    int *const restrict v = malloc(sizeof(int) * n);
    double *const restrict z = malloc(sizeof(double) * (n + 1));
    if(f && v && z)
      for(int j = j0; j < MIN(j0 + FILM_STRIP, height); j++)
      {
        float *const row = dist + (size_t)j * width;
        memcpy(f, row, sizeof(float) * width);
        _distance_1d(f, row, v, z, width);
      }
    dt_free_align(f);
    free(v);
    free(z);
  }
  DT_OMP_FOR()
  for(int i0 = 0; i0 < width; i0 += FILM_STRIP)
  {
    const int cols = MIN(FILM_STRIP, width - i0);
    float *const restrict strip = dt_alloc_align_float((size_t)FILM_STRIP * height);
    float *const restrict d = dt_alloc_align_float(n);
    int *const restrict v = malloc(sizeof(int) * n);
    double *const restrict z = malloc(sizeof(double) * (n + 1));
    if(strip && d && v && z)
    {
      for(int j = 0; j < height; j++)
        for(int c = 0; c < cols; c++) strip[(size_t)c * height + j] = dist[(size_t)j * width + i0 + c];
      for(int c = 0; c < cols; c++)
      {
        float *const col = strip + (size_t)c * height;
        _distance_1d(col, d, v, z, height);
        memcpy(col, d, sizeof(float) * height);
      }
      for(int j = 0; j < height; j++)
        for(int c = 0; c < cols; c++) dist[(size_t)j * width + i0 + c] = strip[(size_t)c * height + j];
    }
    dt_free_align(strip);
    dt_free_align(d);
    free(v);
    free(z);
  }
  return TRUE;
}

// The blur carries the color of a rim only about 2 sigma into a blown
// light, with a trust that fades inwards; a light much larger than the reach
// would keep its clipped color in the middle. This carries the rim's color
// the rest of the way, one ring of work pixels at a time: a mostly blown cell
// takes the strongest evidence among its neighbours, if that is stronger
// than its own, together with the color of the neighbours that have most of
// it. It only travels through blown cells, so a light gets the color of its
// own rim and never that of another light further away.
static void _fill_cores(float *const restrict col,
                        float *const restrict evi,
                        const float *const restrict share,
                        const int w,
                        const int h)
{
  const size_t npix = (size_t)w * h;
  float *const restrict e = dt_alloc_align_float(npix);
  float *const restrict c = dt_alloc_align_float(3 * npix);
  float *const restrict en = dt_alloc_align_float(npix);
  float *const restrict cn = dt_alloc_align_float(3 * npix);
  if(!e || !c || !en || !cn) goto done;

  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    e[k] = evi[4 * k];
    const float inv = e[k] > 1e-9f ? 1.f / e[k] : 0.f;
    for(int ch = 0; ch < 3; ch++) c[3 * k + ch] = col[4 * k + ch] * inv;
  }
  memcpy(en, e, sizeof(float) * npix);
  memcpy(cn, c, sizeof(float) * 3 * npix);

  // at most the half width of the work grid: further than that the light
  // covers most of the frame
  for(int ring = 0; ring < MAX(w, h) / 2; ring++)
  {
    size_t changed = 0;
    DT_OMP_FOR(reduction(+:changed))
    for(int j = 0; j < h; j++)
      for(int i = 0; i < w; i++)
      {
        const size_t k = (size_t)j * w + i;
        if(share[k] < 0.5f) continue;
        float best = 0.f;
        for(int dy = -1; dy <= 1; dy++)
          for(int dx = -1; dx <= 1; dx++)
          {
            const int x = i + dx, y = j + dy;
            if(x < 0 || y < 0 || x >= w || y >= h) continue;
            best = fmaxf(best, e[(size_t)y * w + x]);
          }
        if(best <= 1.01f * e[k] + 1e-6f) continue;
        float acc[3] = { 0.f, 0.f, 0.f }, wsum = 0.f;
        for(int dy = -1; dy <= 1; dy++)
          for(int dx = -1; dx <= 1; dx++)
          {
            const int x = i + dx, y = j + dy;
            if(x < 0 || y < 0 || x >= w || y >= h) continue;
            const size_t q = (size_t)y * w + x;
            if(e[q] < 0.5f * best) continue;
            for(int ch = 0; ch < 3; ch++) acc[ch] += e[q] * c[3 * q + ch];
            wsum += e[q];
          }
        en[k] = best;
        for(int ch = 0; ch < 3; ch++) cn[3 * k + ch] = acc[ch] / wsum;
        changed++;
      }
    if(!changed) break;
    memcpy(e, en, sizeof(float) * npix);
    memcpy(c, cn, sizeof(float) * 3 * npix);
  }

  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    for(int ch = 0; ch < 3; ch++)
    {
      col[4 * k + ch] = c[3 * k + ch] * e[k];
      evi[4 * k + ch] = e[k];
    }
  }

done:
  dt_free_align(e);
  dt_free_align(c);
  dt_free_align(en);
  dt_free_align(cn);
}

// three box blurs along one axis approximate a gaussian of sigma
static void _blur_axis(float *const restrict buf,
                       const int w,
                       const int h,
                       const float sigma,
                       const gboolean vertical)
{
  const int radius = (int)floorf(0.5f * sqrtf(4.f * sigma * sigma + 1.f) - 0.5f);
  if(radius < 1) return;
  const float norm = 1.f / (2 * radius + 1);
  const int lines = vertical ? w : h;
  const int n = vertical ? h : w;
  const size_t step = vertical ? (size_t)4 * w : 4;

  DT_OMP_FOR()
  for(int l = 0; l < lines; l++)
  {
    float *const restrict line = dt_alloc_align_float((size_t)4 * n);
    if(!line) continue;
    float *const restrict base = buf + (vertical ? (size_t)4 * l : (size_t)4 * l * w);
    for(int pass = 0; pass < 3; pass++)
    {
      for(int t = 0; t < n; t++)
        for(int c = 0; c < 3; c++) line[4 * t + c] = base[t * step + c];

      float sum[3] = { 0.f, 0.f, 0.f };
      for(int t = 0; t <= MIN(radius, n - 1); t++)
        for(int c = 0; c < 3; c++) sum[c] += line[4 * t + c];

      for(int t = 0; t < n; t++)
      {
        for(int c = 0; c < 3; c++) base[t * step + c] = sum[c] * norm;
        const int t_out = t - radius;
        const int t_in = t + radius + 1;
        for(int c = 0; c < 3; c++)
        {
          if(t_out >= 0) sum[c] -= line[4 * t_out + c];
          if(t_in < n) sum[c] += line[4 * t_in + c];
        }
      }
    }
    dt_free_align(line);
  }
}

static void _gaussian(float *const restrict buf, const int w, const int h, const float sigma)
{
  _blur_axis(buf, w, h, sigma, FALSE);
  _blur_axis(buf, w, h, sigma, TRUE);
}

static inline void _bilinear(const float *const restrict buf,
                             const int w,
                             const int h,
                             const float x,
                             const float y,
                             float *const restrict out)
{
  const int x0 = CLAMP((int)floorf(x), 0, w - 1);
  const int y0 = CLAMP((int)floorf(y), 0, h - 1);
  const int x1 = MIN(x0 + 1, w - 1);
  const int y1 = MIN(y0 + 1, h - 1);
  const float fx = CLAMPF(x - x0, 0.f, 1.f);
  const float fy = CLAMPF(y - y0, 0.f, 1.f);
  for(int c = 0; c < 3; c++)
  {
    const float top = (1.f - fx) * buf[4 * ((size_t)y0 * w + x0) + c] + fx * buf[4 * ((size_t)y0 * w + x1) + c];
    const float bot = (1.f - fx) * buf[4 * ((size_t)y1 * w + x0) + c] + fx * buf[4 * ((size_t)y1 * w + x1) + c];
    out[c] = (1.f - fy) * top + fy * bot;
  }
}

// The whole correction. width x height is the input (roi_in), the output
// is the owidth x oheight part of it that starts at (ox, oy).
static void _recolor_image(const float *const restrict in,
                           float *const restrict out,
                           const int width,
                           const int height,
                           const int owidth,
                           const int oheight,
                           const int ox,
                           const int oy,
                           const dt_iop_filmhighlights_data_t *d,
                           const _film_geometry_t *g,
                           const dt_aligned_pixel_t lum)
{
  const int factor = g->factor;
  const int ww = (width + factor - 1) / factor;
  const int wh = (height + factor - 1) / factor;
  const size_t npix = (size_t)ww * wh;
  const float white = d->white_level;

  float *const restrict rim = dt_alloc_align_float(4 * npix);
  float *const restrict col = dt_alloc_align_float(4 * npix);
  float *const restrict evi = dt_alloc_align_float(4 * npix);
  float *const restrict share = dt_alloc_align_float(npix);
  const gboolean want_feather = d->feather > 0.f;
  float *const restrict dist = want_feather ? dt_alloc_align_float((size_t)width * height) : NULL;
  if(!rim || !col || !evi || !share || (want_feather && !dist))
  {
    dt_free_align(rim);
    dt_free_align(col);
    dt_free_align(evi);
    dt_free_align(share);
    dt_free_align(dist);
    // not enough memory: pass the image through
    for(int j = 0; j < oheight; j++)
      memcpy(out + 4 * (size_t)j * owidth, in + 4 * ((size_t)(j + oy) * width + ox), sizeof(float) * 4 * owidth);
    return;
  }

  _collect(in, rim, share, width, height, ww, wh, factor, white, lum);

  // color and evidence into separate buffers, so one blur handles each:
  // the blur of both carries the color of a rim over the blown core (a
  // normalized convolution)
  for(size_t k = 0; k < npix; k++)
  {
    for(int c = 0; c < 3; c++)
    {
      col[4 * k + c] = rim[4 * k + c];
      evi[4 * k + c] = rim[4 * k + 3];
    }
    col[4 * k + 3] = evi[4 * k + 3] = 0.f;
  }
  const float sigma = fmaxf(2.f, g->sigma / (float)factor);
  _gaussian(col, ww, wh, sigma);
  _gaussian(evi, ww, wh, sigma);
  _fill_cores(col, evi, share, ww, wh);

  // The feather: the blown area grown at full resolution, so the effect fades
  // out beyond it instead of stopping at the edge of the clipped pixels. The
  // contrast splits the same overall size into a solid part (full weight,
  // the blown area simply grown) and a gaussian fade after it: 0 is all
  // fade, 100% a hard edge (half a pixel of softening against aliasing).
  const float fc = want_feather ? CLAMPF(d->feather_contrast, 0.f, 1.f) : 0.f;
  const float solid = 2.5f * fc * g->feather;
  const float fade = fmaxf((1.f - fc) * g->feather, 0.5f);
  const float inv_fade = 1.f / (2.f * fade * fade);
  const float reach2 = sqf(solid + 3.5f * fade);
  const gboolean feathered = want_feather && _blown_distance(in, dist, width, height, white, fade);

  const float inv = 1.f / factor;
  const float strength = d->strength;
  const float compress = d->compress;
  const float knee = d->compress_start * d->ceiling;
  const float span = fmaxf(d->ceiling - knee, 0.02f * d->ceiling);
  const float preserve = CLAMPF(d->preserve, 0.f, 1.f);

  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < oheight; j++)
    for(int i = 0; i < owidth; i++)
    {
      const float *const px = in + 4 * ((size_t)(j + oy) * width + i + ox);
      float *const o = out + 4 * ((size_t)j * owidth + i);
      o[0] = px[0];
      o[1] = px[1];
      o[2] = px[2];
      o[3] = px[3];

      const float r = fmaxf(px[0], 0.f), gg = fmaxf(px[1], 0.f), b = fmaxf(px[2], 0.f);
      float blown = _blown(r, gg, b, white);
      const float wx = (i + ox + 0.5f) * inv - 0.5f;
      const float wy = (j + oy + 0.5f) * inv - 0.5f;
      if(feathered)
      {
        // full weight at the blown area and the solid part, then the fade
        const float d2 = dist[(size_t)(j + oy) * width + i + ox];
        if(d2 < reach2)
        {
          const float t = fmaxf(sqrtf(d2) - solid, 0.f);
          blown = fmaxf(blown, expf(-t * t * inv_fade));
        }
      }
      do
      {
      if(blown <= 0.f || strength <= 0.f) break;

      dt_aligned_pixel_t c, e;
      _bilinear(col, ww, wh, wx, wy, c);
      _bilinear(evi, ww, wh, wx, wy, e);
      const float evidence = e[0];
      const float lum_col = lum[0] * c[0] + lum[1] * c[1] + lum[2] * c[2];
      if(evidence <= 1e-6f || lum_col <= 1e-9f) break;

      // how far to trust the color found: little evidence nearby, little change
      const float mix = strength * blown * evidence / (evidence + 0.002f);
      // The color found is a lower bound: the pixels around a clipped light
      // are less saturated than the lamp. The saturation setting pushes it
      // away from gray, then it is scaled back to a luminance of 1.
      dt_aligned_pixel_t q;
      for(int ch = 0; ch < 3; ch++) q[ch] = fmaxf(1.f + d->saturation * (c[ch] / lum_col - 1.f), 0.f);
      const float lum_q = lum[0] * q[0] + lum[1] * q[1] + lum[2] * q[2];
      if(lum_q <= 1e-9f) break;

      // the pixel keeps its luminance and takes the color; nothing is clipped
      const float lum_src = lum[0] * r + lum[1] * gg + lum[2] * b;
      const float scale = lum_src / lum_q;
      for(int ch = 0; ch < 3; ch++) o[ch] = px[ch] + mix * (q[ch] * scale - px[ch]);
      } while(0);

      // Highlight compression: above the knee a measure of the pixel's
      // brightness is rolled off, all channels by the same factor, so hue and
      // saturation survive and only brightness above the knee is given up.
      // The roll-off is knee + x / (1 + compress * x / span) with x the excess
      // over the knee: slope 1 at the knee, a ceiling of knee + span / compress
      // (the compression ceiling setting at 100%).
      // The measure goes from the brightest channel (preserve brightness 0)
      // to the luminance (100%). By the brightest channel no channel ends up
      // above the ceiling, but a saturated pixel has a much higher brightest
      // channel than a pale one of the same brightness and is pulled down
      // harder: a deep colored blown core can end up darker than its paler
      // glow. By luminance brighter stays brighter, at the cost of single
      // channels above the ceiling. The luminance is kept above a tenth of
      // the brightest channel: in camera RGB its row can have a negative blue
      // weight, and a deep blue pixel would otherwise not be compressed at all.
      if(compress > 0.f)
      {
        const float m = fmaxf(o[0], fmaxf(o[1], o[2]));
        const float y = fmaxf(lum[0] * o[0] + lum[1] * o[1] + lum[2] * o[2], 0.1f * m);
        const float n = m + preserve * (y - m);
        if(n > knee)
        {
          const float x = n - knee;
          const float f = (knee + x / (1.f + compress * x / span)) / n;
          o[0] *= f;
          o[1] *= f;
          o[2] *= f;
        }
      }
    }

  dt_free_align(rim);
  dt_free_align(col);
  dt_free_align(evi);
  dt_free_align(share);
  dt_free_align(dist);
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const restrict ivoid,
             void *const restrict ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;

  const dt_iop_filmhighlights_data_t *d = piece->data;
  const float *const restrict in = DT_IS_ALIGNED(ivoid);
  float *const restrict out = DT_IS_ALIGNED(ovoid);

  const _film_geometry_t g = _film_geometry(d, piece, roi_in->scale);
  dt_aligned_pixel_t lum;
  _luminance_coeffs(self, piece, lum);

  _recolor_image(in, out, roi_in->width, roi_in->height, roi_out->width, roi_out->height,
                 roi_out->x - roi_in->x, roi_out->y - roi_in->y, d, &g, lum);
}

// the small feathering values get most of the slider: half way is 0.25%
static float _square_curve(const float value, const dt_bauhaus_curve_t dir)
{
  return dir == DT_BAUHAUS_SET ? sqrtf(fmaxf(value, 0.f)) : value * value;
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmhighlights_gui_data_t *g = IOP_GUI_ALLOC(filmhighlights);

  self->widget = dt_gui_vbox();

  g->white_level = dt_bauhaus_slider_from_params(self, "white_level");
  dt_bauhaus_slider_set_digits(g->white_level, 2);
  // the whole range up to +4 EV on a log scale, so the usual values around 1
  // keep their resolution
  dt_bauhaus_slider_set_log_curve(g->white_level);

  // reach and feathering are stored as percentages already: undo the factor
  // of 100 that a "%" format adds to sliders whose maximum is 10 or less
  g->reach = dt_bauhaus_slider_from_params(self, "reach");
  dt_bauhaus_slider_set_format(g->reach, "%");
  dt_bauhaus_slider_set_factor(g->reach, 1.f);
  dt_bauhaus_slider_set_digits(g->reach, 1);

  g->strength = dt_bauhaus_slider_from_params(self, "strength");
  dt_bauhaus_slider_set_factor(g->strength, 100.f);
  dt_bauhaus_slider_set_format(g->strength, "%");
  dt_bauhaus_slider_set_digits(g->strength, 0);

  g->saturation = dt_bauhaus_slider_from_params(self, "saturation");
  dt_bauhaus_slider_set_factor(g->saturation, 100.f);
  dt_bauhaus_slider_set_format(g->saturation, "%");
  dt_bauhaus_slider_set_digits(g->saturation, 0);

  g->feather = dt_bauhaus_slider_from_params(self, "feather");
  dt_bauhaus_slider_set_format(g->feather, "%");
  dt_bauhaus_slider_set_factor(g->feather, 1.f);
  dt_bauhaus_slider_set_digits(g->feather, 2);
  dt_bauhaus_slider_set_curve(g->feather, _square_curve);

  g->feather_contrast = dt_bauhaus_slider_from_params(self, "feather_contrast");
  dt_bauhaus_slider_set_format(g->feather_contrast, "%");
  dt_bauhaus_slider_set_digits(g->feather_contrast, 0);

  g->compress = dt_bauhaus_slider_from_params(self, "compress");
  dt_bauhaus_slider_set_format(g->compress, "%");
  dt_bauhaus_slider_set_digits(g->compress, 0);

  g->compress_start = dt_bauhaus_slider_from_params(self, "compress_start");
  dt_bauhaus_slider_set_digits(g->compress_start, 2);

  g->ceiling = dt_bauhaus_slider_from_params(self, "ceiling");
  dt_bauhaus_slider_set_digits(g->ceiling, 2);
  dt_bauhaus_slider_set_log_curve(g->ceiling);

  g->preserve = dt_bauhaus_slider_from_params(self, "preserve");
  dt_bauhaus_slider_set_format(g->preserve, "%");
  dt_bauhaus_slider_set_digits(g->preserve, 0);

  gtk_widget_set_tooltip_text(g->white_level,
                              _("level at which a channel counts as clipped, in the scale of the\n"
                                "image at this point in the pipeline. before exposure 1.0 is\n"
                                "the clipping level of the highlights module; after exposure\n"
                                "the clipped lights sit at 2^exposure (+1 EV: 2.0, +2 EV: 4.0),\n"
                                "so set it a little below that. pixels with two or more channels\n"
                                "at or above it are treated as blown lights. too low and bright\n"
                                "but unclipped areas are recolored, too high and lights that look\n"
                                "white or yellowish are not"));
  gtk_widget_set_tooltip_text(g->reach,
                              _("how far from a light the color of its surroundings is taken\n"
                                "from, as a percentage of the image diagonal. raise it for\n"
                                "large blown lights"));
  gtk_widget_set_tooltip_text(g->saturation,
                              _("saturation of the color given to the blown lights.\n"
                                "the color is estimated from the pixels around a light,\n"
                                "which are less saturated than the lamp itself: raise it\n"
                                "for stronger reds, greens and ambers. brightness is kept"));
  gtk_widget_set_tooltip_text(g->feather,
                              _("how far the effect reaches beyond the blown area, as a\n"
                                "percentage of the image diagonal (0.01% is about one pixel on\n"
                                "a 24 MP image). 0 changes only the clipped pixels, which can\n"
                                "look abrupt at their edge"));
  gtk_widget_set_tooltip_text(g->feather_contrast,
                              _("how the feathering is shaped. 0 is a soft gaussian fade that\n"
                                "starts right at the blown area; higher values keep full\n"
                                "strength further out (the blown area grown by a few pixels)\n"
                                "and fade over a shorter distance, so the edge gets crisper\n"
                                "while the overall size stays about the same"));
  gtk_widget_set_tooltip_text(g->compress,
                              _("pull bright pixels down towards the compression ceiling, all\n"
                                "channels by the same factor, so hue and saturation are kept.\n"
                                "100% means nothing ends up brighter than the ceiling; less\n"
                                "leaves room above it. this gives up absolute\n"
                                "brightness (white gets darker too) so that a tone mapper after\n"
                                "it does not have channels far above 1 to desaturate. 0 is off"));
  gtk_widget_set_tooltip_text(g->ceiling,
                              _("the brightness bright pixels are compressed towards, in\n"
                                "the scale of the image at this point in the pipeline. it is\n"
                                "independent of the white level above, which only says where\n"
                                "the clipped lights are"));
  gtk_widget_set_tooltip_text(g->compress_start,
                              _("where the compression starts, as a fraction of the ceiling.\n"
                                "lower values start earlier, so bright lights end up darker\n"
                                "and more of the highlight range is used for them"));
  gtk_widget_set_tooltip_text(g->preserve,
                              _("what the compression measures. 100% compresses by brightness:\n"
                                "a brighter pixel always stays brighter, so a deep colored blown\n"
                                "light cannot end up darker than its paler glow, but a single\n"
                                "channel of a saturated color can go above the ceiling. 0\n"
                                "compresses by the brightest channel: no channel goes above the\n"
                                "ceiling, but saturated colors are pulled down harder than pale\n"
                                "ones of the same brightness"));
  gtk_widget_set_tooltip_text(g->strength,
                              _("how much of the color found around a blown light is applied.\n"
                                "the brightness of every pixel is kept, nothing is clipped"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-mode cstyle; indent-width 2; replace-tabs on; remove-trailing-spaces modified;
// clang-format on
