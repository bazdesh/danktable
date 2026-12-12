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

DT_MODULE_INTROSPECTION(6, dt_iop_glow_params_t)

typedef enum dt_iop_glow_style_t
{
  DT_GLOW_STREAK = 0,   // $DESCRIPTION: "streak"
  DT_GLOW_MOTION = 1,   // $DESCRIPTION: "motion"
  DT_GLOW_HALATION = 2, // $DESCRIPTION: "halation"
  DT_GLOW_BLOOM = 3,    // $DESCRIPTION: "bloom"
  DT_GLOW_STAR = 4,     // $DESCRIPTION: "star"
} dt_iop_glow_style_t;

typedef struct dt_iop_glow_params_t
{
  dt_iop_glow_style_t style; // $DEFAULT: DT_GLOW_STREAK $DESCRIPTION: "style"
  float amount;    // $MIN: 0.0 $MAX: 4.0 $DEFAULT: 1.0 $DESCRIPTION: "amount"
  float threshold; // $MIN: -4.0 $MAX: 10.0 $DEFAULT: 3.0 $DESCRIPTION: "threshold"
  float spread;    // $MIN: 0.01 $MAX: 1.0 $DEFAULT: 0.25 $DESCRIPTION: "spread"
  float warmth;    // $MIN: -4.0 $MAX: 4.0 $DEFAULT: 0.0 $DESCRIPTION: "warmth"
  float direction; // $MIN: -180.0 $MAX: 180.0 $DEFAULT: 0.0 $DESCRIPTION: "direction"
  float softness;  // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.3 $DESCRIPTION: "softness"
  int rays;        // $MIN: 2 $MAX: 24 $DEFAULT: 6 $DESCRIPTION: "rays"
  float color;     // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.7 $DESCRIPTION: "highlight color"
  gboolean replace_color; // $DEFAULT: FALSE $DESCRIPTION: "warmth replaces light color"
  float center;    // $MIN: 0.0 $MAX: 4.0 $DEFAULT: 0.0 $DESCRIPTION: "center glow"
  float falloff;   // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "falloff"
  float tip_spread; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "tip spread"
} dt_iop_glow_params_t;

typedef dt_iop_glow_params_t dt_iop_glow_data_t;

typedef struct dt_iop_glow_gui_data_t
{
  GtkWidget *style, *amount, *threshold, *spread, *warmth, *direction, *softness, *rays, *color;
  GtkWidget *replace_color, *center, *falloff, *tip_spread;
} dt_iop_glow_gui_data_t;

typedef struct dt_iop_glow_global_data_t
{
  int kernel_glow_extract;
  int kernel_glow_add;
  int kernel_glow_rim;
} dt_iop_glow_global_data_t;

// the glow is computed on a downscaled copy whose long edge is about this
// size: it is low-frequency by nature, and this keeps long streaks cheap
#define GLOW_WORK_SIZE 1024.f

// default spread and softness, used to keep the glow's brightness roughly
// independent of its size (see _glow_gain())
#define GLOW_SPREAD_REF 0.25f
#define GLOW_SOFTNESS_REF 0.3f

// how strong the star's center glow is at 100%, against its rays
#define GLOW_CENTER_WEIGHT 12.f

// how far a ray reaches, in e-folding lengths of the plain exponential ray:
// the exponential ray of a bright light still shows that far out. The faded
// ray ends there, and the tip spread widens the ray up to there.
#define GLOW_RAY_REACH 5.f
// how much a ray widens with distance at 100% tip spread: its width at the
// tip is this share of its reach
#define GLOW_TIP_WIDEN 0.06f
// number of pieces a widening ray is built of, each wider than the last
#define GLOW_TIP_PIECES 6

const char *name()
{
  return _("glow");
}

const char *aliases()
{
  return _("streak|light rays|halation|bloom|flare|star|sunstar|diffraction spikes");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self,
                                _("spread the light of bright sources into streaks,\n"
                                  "motion trails, stars, halation or bloom"),
                                _("creative"),
                                _("linear, RGB, scene-referred"),
                                _("linear, RGB"),
                                _("linear, RGB, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING;
}

int default_group()
{
  return IOP_GROUP_EFFECTS | IOP_GROUP_EFFECT;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  typedef struct dt_iop_glow_params_v1_t
  {
    dt_iop_glow_style_t style;
    float amount;
    float threshold;
    float spread;
    float warmth;
    float direction;
    float softness;
  } dt_iop_glow_params_v1_t;

  // v2 added the rays, v3 the highlight color, v4 the color replacement,
  // v5 the star's center glow, v6 the shape of the star's rays.
  // Edits made before v3 keep the look they had: the glow takes its color
  // from the lights themselves.
  dt_iop_glow_params_t *n = calloc(1, sizeof(dt_iop_glow_params_t));
  if(!n) return 1;
  if(old_version == 1)
  {
    const dt_iop_glow_params_v1_t *o = old_params;
    n->style = o->style;
    n->amount = o->amount;
    n->threshold = o->threshold;
    n->spread = o->spread;
    n->warmth = o->warmth;
    n->direction = o->direction;
    n->softness = o->softness;
    n->rays = 6;
    n->color = 0.0f;
  }
  else if(old_version == 2)
  {
    memcpy(n, old_params, offsetof(dt_iop_glow_params_t, color));
    n->color = 0.0f;
  }
  else if(old_version == 3)
  {
    memcpy(n, old_params, offsetof(dt_iop_glow_params_t, replace_color));
  }
  else if(old_version == 4)
  {
    memcpy(n, old_params, offsetof(dt_iop_glow_params_t, center));
  }
  else if(old_version == 5)
  {
    memcpy(n, old_params, offsetof(dt_iop_glow_params_t, falloff));
  }
  else
  {
    free(n);
    return 1;
  }
  if(old_version < 4) n->replace_color = FALSE;
  if(old_version < 5) n->center = 0.0f;
  n->falloff = 0.0f;
  n->tip_spread = 0.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_glow_params_t);
  *new_version = 6;
  return 0;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, self->params_size);
}

// geometry of the glow at the current pipe scale, all lengths in
// full-resolution pixels of this scale
typedef struct _glow_geometry_t
{
  float diag;       // diagonal of the whole image, not of the roi
  float length;     // e-folding length of a streak or trail
  float sigma_perp; // width of a streak across its direction
  float sigma_iso;  // radius of halation and bloom
  int factor;       // downscale factor of the work buffer
} _glow_geometry_t;

// a sunstar is a small sparkle around each light, so its rays look right far
// shorter than a streak. For the star the slider is squared and scaled down:
// small stars get most of its travel, and 100% gives rays as long as a streak
// at 25%, which already cross the whole frame.
static float _glow_spread_of(const dt_iop_glow_data_t *d)
{
  return d->style == DT_GLOW_STAR ? 0.25f * d->spread * d->spread : d->spread;
}

static _glow_geometry_t _glow_geometry(const dt_iop_glow_data_t *d,
                                       const dt_dev_pixelpipe_iop_t *piece,
                                       const float scale)
{
  // sizes are relative to the whole image, so preview, zoomed darkroom
  // and export render the same glow
  const float full_w = fmaxf((float)piece->buf_in.width * scale, 1.f);
  const float full_h = fmaxf((float)piece->buf_in.height * scale, 1.f);
  _glow_geometry_t g;
  g.diag = sqrtf(full_w * full_w + full_h * full_h);
  const float spread = _glow_spread_of(d);
  g.length = 0.5f * spread * g.diag;
  g.sigma_perp = (0.001f + 0.02f * d->softness) * g.diag;
  g.sigma_iso = (d->style == DT_GLOW_HALATION ? 0.05f : 0.15f) * spread * g.diag;
  g.factor = MAX(1, (int)ceilf(fmaxf(full_w, full_h) / GLOW_WORK_SIZE));
  return g;
}

static int _glow_extent(const dt_iop_glow_data_t *d, const _glow_geometry_t *g)
{
  // distance from a source beyond which its glow is negligible: 3 e-folding
  // lengths leave 5% of a streak. Round glows use the smooth blur, which
  // ends at about 4.25 sigmas of its widest gaussian.
  float extent;
  if(d->style == DT_GLOW_STREAK || d->style == DT_GLOW_MOTION)
    extent = 3.f * g->length + 3.f * g->sigma_perp;
  else if(d->style == DT_GLOW_STAR)
    // the center glow's widest gaussian has a sigma of one ray length
    extent = fmaxf(d->center > 0.f ? 4.25f : 3.f, d->falloff > 0.f ? GLOW_RAY_REACH : 0.f)
             * g->length
             + 3.f * (g->sigma_perp + d->tip_spread * GLOW_TIP_WIDEN * GLOW_RAY_REACH * g->length);
  else
    // the widest of the three gaussians, for halation the one of its red
    extent = 4.25f * 2.f * g->sigma_iso;
  return (int)ceilf(extent);
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;
  const dt_iop_glow_data_t *d = piece->data;
  if(!d) return;

  // lights outside the visible area still throw their glow into it
  const _glow_geometry_t g = _glow_geometry(d, piece, roi_out->scale);
  const int pad = _glow_extent(d, &g);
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
  // input, output and the small work buffers
  tiling->factor = 2.25f;
  tiling->factor_cl = 2.25f;
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 0;
  tiling->align = 1;
}

static void _luminance_coeffs(const dt_dev_pixelpipe_iop_t *piece, dt_aligned_pixel_t lum)
{
  const dt_iop_order_iccprofile_info_t *const wp = dt_ioppr_get_pipe_work_profile_info(piece->pipe);
  if(wp)
  {
    lum[0] = wp->matrix_in[1][0];
    lum[1] = wp->matrix_in[1][1];
    lum[2] = wp->matrix_in[1][2];
  }
  else
  {
    // linear Rec2020, darktable's default work profile
    lum[0] = 0.2627f;
    lum[1] = 0.6780f;
    lum[2] = 0.0593f;
  }
  lum[3] = 0.f;
}

// fraction of a pixel's light that feeds the glow: everything above the
// threshold, with a quadratic knee below it so sources fade in smoothly
static inline float _glow_weight(const float lum, const float threshold, const float knee)
{
  const float soft = CLAMPF(lum - threshold + knee, 0.f, 2.f * knee);
  const float above = fmaxf(soft * soft / (4.f * knee), lum - threshold);
  return lum > 1e-6f ? fmaxf(above, 0.f) / lum : 0.f;
}

// the brightest part of the image, box-downscaled by factor into work.
// Thresholding at full resolution keeps a small light from being averaged
// below the threshold by its dark surroundings.
static void _glow_extract(const float *const restrict in,
                          float *const restrict work,
                          const int width,
                          const int height,
                          const int ww,
                          const int wh,
                          const int factor,
                          const float threshold,
                          const dt_aligned_pixel_t lum)
{
  const float knee = 0.5f * threshold;
  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < wh; j++)
    for(int i = 0; i < ww; i++)
    {
      dt_aligned_pixel_t acc = { 0.f, 0.f, 0.f, 0.f };
      int count = 0;
      for(int y = j * factor; y < MIN((j + 1) * factor, height); y++)
        for(int x = i * factor; x < MIN((i + 1) * factor, width); x++)
        {
          const float *const px = in + 4 * ((size_t)y * width + x);
          const float r = fmaxf(px[0], 0.f), g = fmaxf(px[1], 0.f), b = fmaxf(px[2], 0.f);
          const float w = _glow_weight(lum[0] * r + lum[1] * g + lum[2] * b, threshold, knee);
          acc[0] += w * r;
          acc[1] += w * g;
          acc[2] += w * b;
          count++;
        }
      float *const o = work + 4 * ((size_t)j * ww + i);
      const float norm = count ? 1.f / count : 0.f;
      o[0] = acc[0] * norm;
      o[1] = acc[1] * norm;
      o[2] = acc[2] * norm;
      o[3] = 0.f;
    }
}

static inline void _bilinear_zero(const float *const restrict buf,
                                  const int w,
                                  const int h,
                                  const float x,
                                  const float y,
                                  float *const restrict out)
{
  out[0] = out[1] = out[2] = 0.f;
  const int x0 = (int)floorf(x);
  const int y0 = (int)floorf(y);
  const float fx = x - x0;
  const float fy = y - y0;
  for(int dy = 0; dy < 2; dy++)
    for(int dx = 0; dx < 2; dx++)
    {
      const int xx = x0 + dx;
      const int yy = y0 + dy;
      if(xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
      const float wgt = (dx ? fx : 1.f - fx) * (dy ? fy : 1.f - fy);
      const float *const p = buf + 4 * ((size_t)yy * w + xx);
      out[0] += wgt * p[0];
      out[1] += wgt * p[1];
      out[2] += wgt * p[2];
    }
}

// three box blurs along one axis approximate a gaussian of sigma. Used
// instead of dt_gaussian, whose recursive filter has tails heavy enough at
// these radii to give a round light a diamond-shaped halo. Three boxes end
// sharply at about 3 sigma, which a strong glow shows as a square edge;
// "smooth" takes six narrower boxes, reaching past 4 sigma. Whole-pixel
// boxes fall short of sigma when it is small (1.4 pixels for 2.4); "exact"
// mixes two box sizes over the passes so the blur has the right width.
static void _blur_axis(float *const restrict buf,
                       const int w,
                       const int h,
                       const float sigma,
                       const gboolean vertical,
                       const gboolean smooth,
                       const gboolean exact)
{
  const int passes = smooth ? 6 : 3;
  int radii[6];
  if(exact)
  {
    // the boxes of widths wl and wl + 2 whose variances add up to sigma^2
    const float var = 12.f * sigma * sigma;
    int wl = (int)floorf(sqrtf(var / passes + 1.f));
    if(wl % 2 == 0) wl--;
    const int m = (int)roundf((var - passes * wl * wl - 4.f * passes * wl - 3.f * passes)
                              / (-4.f * wl - 4.f));
    for(int i = 0; i < passes; i++) radii[i] = i < m ? (wl - 1) / 2 : (wl + 1) / 2;
  }
  else
  {
    const float k = smooth ? 2.f : 4.f;
    const int r = (int)floorf(0.5f * sqrtf(k * sigma * sigma + 1.f) - 0.5f);
    for(int i = 0; i < passes; i++) radii[i] = r;
  }
  int largest = 0;
  for(int i = 0; i < passes; i++) largest = MAX(largest, radii[i]);
  if(largest < 1) return;
  const int lines = vertical ? w : h;
  const int n = vertical ? h : w;
  const size_t step = vertical ? (size_t)4 * w : 4;

  DT_OMP_FOR()
  for(int l = 0; l < lines; l++)
  {
    float *const restrict line = dt_alloc_align_float((size_t)4 * n);
    if(!line) continue;
    float *const restrict base = buf + (vertical ? (size_t)4 * l : (size_t)4 * l * w);
    for(int pass = 0; pass < passes; pass++)
    {
      const int radius = radii[pass];
      if(radius < 1) continue;
      const float norm = 1.f / (2 * radius + 1);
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

typedef struct _glow_ray_t
{
  float a, b;      // the exponential: weight b * a^j at distance j
  float fade;      // share of the faded profile, the rest is exponential
  float fade_len;  // length of the faded profile, where it reaches 0
  float fade_norm; // 1 / sum of the faded profile's weights
} _glow_ray_t;

// weight of the ray at distance j from its light
static inline float _glow_ray_weight(const _glow_ray_t *r, const int j)
{
  const float t = j / r->fade_len;
  const float q = t < 1.f ? 1.f - t * t : 0.f;
  return (1.f - r->fade) * r->b * powf(r->a, j) + r->fade * r->fade_norm * q;
}

// running sums of one row that every piece of its rays is read from: the
// exponential trail in both directions (ef towards +u, eb towards -u) and,
// for the faded profile, sums of x, i x and i^2 x up to each pixel
static void _glow_ray_sums(const float *const restrict x,
                           const int n,
                           const _glow_ray_t *r,
                           const gboolean two_sided,
                           float *const restrict ef,
                           float *const restrict eb,
                           double *const restrict p)
{
  if(r->fade < 1.f)
  {
    float acc[3] = { 0.f, 0.f, 0.f };
    for(int u = 0; u < n; u++)
      for(int k = 0; k < 3; k++)
      {
        acc[k] = r->b * x[4 * u + k] + r->a * acc[k];
        ef[3 * u + k] = acc[k];
      }
    if(two_sided)
    {
      acc[0] = acc[1] = acc[2] = 0.f;
      for(int u = n - 1; u >= 0; u--)
        for(int k = 0; k < 3; k++)
        {
          acc[k] = r->b * x[4 * u + k] + r->a * acc[k];
          eb[3 * u + k] = acc[k];
        }
    }
  }
  if(r->fade > 0.f)
  {
    // p[9 i + 3 m + k]: sum over i' < i of i'^m x[i'] for channel k
    for(int q = 0; q < 9; q++) p[q] = 0.0;
    for(int i = 0; i < n; i++)
    {
      const double *const restrict prev = p + (size_t)9 * i;
      double *const restrict next = p + (size_t)9 * (i + 1);
      for(int k = 0; k < 3; k++)
      {
        const double v = x[4 * i + k];
        next[k] = prev[k] + v;
        next[3 + k] = prev[3 + k] + v * i;
        next[6 + k] = prev[6 + k] + v * i * (double)i;
      }
    }
  }
}

// the faded profile over the sources lo..hi (included), seen from pixel u:
// the sum of (1 - ((u - i) / length)^2) x[i], the same for either side
static inline void _glow_fade_window(const double *const restrict p,
                                     const int u,
                                     const int lo,
                                     const int hi,
                                     const double inv_len2,
                                     const float weight,
                                     float out[3])
{
  const double *const restrict ph = p + (size_t)9 * (hi + 1);
  const double *const restrict pl = p + (size_t)9 * lo;
  for(int k = 0; k < 3; k++)
  {
    const double s0 = ph[k] - pl[k];
    const double s1 = ph[3 + k] - pl[3 + k];
    const double s2 = ph[6 + k] - pl[6 + k];
    const double v = s0 - ((double)u * u * s0 - 2.0 * u * s1 + s2) * inv_len2;
    out[k] += weight * (float)v;
  }
}

// one piece of the rays along a row: the part of the trail between the
// distances j0 (included) and j1 (excluded; j1 < 0 for no end), towards +u
// and, for a streak, towards -u too. Read from the row's running sums in a
// fixed number of steps per pixel, however long the ray.
static void _glow_ray_piece(const float *const restrict x,
                            float *const restrict y,
                            const int n,
                            const _glow_ray_t *r,
                            const gboolean two_sided,
                            const float center,
                            const float norm,
                            const int j0,
                            const int j1,
                            const float *const restrict ef,
                            const float *const restrict eb,
                            const double *const restrict p)
{
  const float exp_w = 1.f - r->fade;
  const float exp_a = exp_w * powf(r->a, j0);
  const int m = j1 < 0 ? -1 : j1 - j0;
  const float a_m = m < 0 ? 0.f : powf(r->a, m);
  // the faded profile has nothing past its length
  const int fade_end = (int)ceilf(r->fade_len);
  const int f1 = j1 < 0 ? fade_end : MIN(j1, fade_end);
  const gboolean fade = r->fade > 0.f && f1 > j0;
  const float fade_w = r->fade * r->fade_norm;
  const double inv_len2 = 1.0 / ((double)r->fade_len * r->fade_len);

  for(int u = 0; u < n; u++)
  {
    float out[3] = { 0.f, 0.f, 0.f };
    if(exp_w > 0.f)
    {
      // e at u - j0 holds distances j0 and up; take away j1 and beyond
      if(u - j0 >= 0)
        for(int k = 0; k < 3; k++)
        {
          float v = ef[3 * (u - j0) + k];
          if(m >= 0 && u - j1 >= 0) v -= a_m * ef[3 * (u - j1) + k];
          out[k] += exp_a * v;
        }
      if(two_sided && u + j0 < n)
        for(int k = 0; k < 3; k++)
        {
          float v = eb[3 * (u + j0) + k];
          if(m >= 0 && u + j1 < n) v -= a_m * eb[3 * (u + j1) + k];
          out[k] += exp_a * v;
        }
    }
    if(fade)
    {
      // sources u - j for j in [j0, f1), and u + j on the other side
      const int hi = u - j0;
      const int lo = MAX(u - f1 + 1, 0);
      if(hi >= lo) _glow_fade_window(p, u, lo, hi, inv_len2, fade_w, out);
      if(two_sided)
      {
        const int lo2 = u + j0;
        const int hi2 = MIN(u + f1 - 1, n - 1);
        if(hi2 >= lo2) _glow_fade_window(p, u, lo2, hi2, inv_len2, fade_w, out);
      }
    }
    // a streak counts its center twice, once for each side
    if(two_sided && j0 == 0)
      for(int k = 0; k < 3; k++) out[k] -= center * x[4 * u + k];
    for(int k = 0; k < 3; k++) y[4 * u + k] = out[k] * norm;
  }
}

static void _glow_ray_setup(_glow_ray_t *r, const float length, const float falloff)
{
  r->a = expf(-1.f / fmaxf(length, 1e-3f));
  r->b = 1.f - r->a;
  r->fade = CLAMP(falloff, 0.f, 1.f);
  r->fade_len = fmaxf(GLOW_RAY_REACH * length, 1.f);
  double z = 0.0;
  for(int j = 0; j < (int)ceilf(r->fade_len); j++)
  {
    const double t = j / (double)r->fade_len;
    z += t < 1.0 ? 1.0 - t * t : 0.0;
  }
  r->fade_norm = (float)(1.0 / fmax(z, 1e-6));
}

// the lights at 1/q of the size, each pixel the average of a q x q block
static void _glow_shrink(const float *const restrict in,
                         const int w,
                         const int h,
                         float *const restrict out,
                         const int ow,
                         const int oh,
                         const int q)
{
  const float norm = 1.f / (q * q);
  DT_OMP_FOR()
  for(int y = 0; y < oh; y++)
    for(int x = 0; x < ow; x++)
    {
      float acc[3] = { 0.f, 0.f, 0.f };
      for(int dy = 0; dy < q; dy++)
        for(int dx = 0; dx < q; dx++)
        {
          const int xx = q * x + dx;
          const int yy = q * y + dy;
          if(xx >= w || yy >= h) continue;
          const float *const restrict pix = in + 4 * ((size_t)yy * w + xx);
          for(int k = 0; k < 3; k++) acc[k] += pix[k];
        }
      float *const restrict o = out + 4 * ((size_t)y * ow + x);
      for(int k = 0; k < 3; k++) o[k] = acc[k] * norm;
      o[3] = 0.f;
    }
}

// the rays of a star with a chosen falloff and tip spread, in the rotated
// buffer: rot holds the lights and gets the rays. A widening ray is the sum
// of pieces along it, each blurred across a little wider than the last.
// Rays blurred wide enough are built at half or quarter size, where they
// lose no visible detail, and scaled back up: most of the work otherwise.
// All pieces of a ray take the same size, set by the narrowest one: pieces
// of different sizes would not meet exactly and leave bright knots.
static void _glow_shaped_rays(float *const restrict rot,
                              const int rw,
                              const int rh,
                              const float length,
                              const float sigma_perp,
                              const gboolean two_sided,
                              const float falloff,
                              const float tip_spread)
{
  const float reach = GLOW_RAY_REACH * length;
  const int pieces = tip_spread > 0.f ? GLOW_TIP_PIECES : 1;
  const float narrowest = sigma_perp + tip_spread * GLOW_TIP_WIDEN * 0.5f * reach / pieces;
  // a blur of 2 pixels hides the steps of a half-size build
  const int q = narrowest >= 4.f ? 4 : narrowest >= 2.f ? 2 : 1;
  const int lw = (rw + q - 1) / q;
  const int lh = (rh + q - 1) / q;
  const size_t lpix = (size_t)lw * lh;

  // the lights, the current piece and the sum of the pieces, at the build size
  float *const restrict lsrc = q > 1 ? dt_alloc_align_float(4 * lpix) : rot;
  float *const restrict piece = dt_alloc_align_float(4 * lpix);
  float *const restrict sum = dt_alloc_align_float(4 * lpix);
  if(!lsrc || !piece || !sum)
  {
    if(q > 1) dt_free_align(lsrc);
    dt_free_align(piece);
    dt_free_align(sum);
    return;
  }
  if(q > 1) _glow_shrink(rot, rw, rh, lsrc, lw, lh, q);
  memset(sum, 0, sizeof(float) * 4 * lpix);

  _glow_ray_t r;
  _glow_ray_setup(&r, length / q, falloff);
  const float center = _glow_ray_weight(&r, 0);
  const float norm = two_sided ? 1.f / (2.f - center) : 1.f;
  // shrinking (a box q wide) and scaling back up (a tent q wide on each
  // side) soften the rays a little already
  const float soften = q > 1 ? (q * q - 1) / 12.f + q * q / 6.f : 0.f;

  for(int s = 0; s < pieces; s++)
  {
    const int j0 = (int)roundf(reach / q * s / pieces);
    const int j1 = s == pieces - 1 ? -1 : (int)roundf(reach / q * (s + 1) / pieces);
    if(j1 >= 0 && j1 <= j0) continue;
    const float mid = reach * (s + 0.5f) / pieces;
    const float sigma = sigma_perp + tip_spread * GLOW_TIP_WIDEN * mid;

    DT_OMP_PRAGMA(parallel)
    {
      // scratch for one row, allocated once per thread
      float *const restrict ef = dt_alloc_align_float((size_t)3 * lw);
      float *const restrict eb = dt_alloc_align_float((size_t)3 * lw);
      double *const restrict p = dt_alloc_aligned(sizeof(double) * 9 * (lw + 1));
      if(ef && eb && p)
      {
        DT_OMP_PRAGMA(for schedule(static))
        for(int v = 0; v < lh; v++)
        {
          const float *const restrict x = lsrc + (size_t)4 * v * lw;
          _glow_ray_sums(x, lw, &r, two_sided, ef, eb, p);
          _glow_ray_piece(x, piece + (size_t)4 * v * lw, lw, &r, two_sided, center, norm,
                          j0, j1, ef, eb, p);
        }
      }
      dt_free_align(ef);
      dt_free_align(eb);
      dt_free_align(p);
    }

    _blur_axis(piece, lw, lh, sqrtf(fmaxf(sigma * sigma - soften, 0.f)) / q, TRUE, FALSE, TRUE);
    DT_OMP_FOR_SIMD(aligned(sum, piece : 64))
    for(size_t i = 0; i < 4 * lpix; i++) sum[i] += piece[i];
  }

  if(q == 1)
    memcpy(rot, sum, sizeof(float) * 4 * lpix);
  else
  {
    DT_OMP_FOR()
    for(int y = 0; y < rh; y++)
      for(int x = 0; x < rw; x++)
      {
        float *const restrict o = rot + 4 * ((size_t)y * rw + x);
        _bilinear_zero(sum, lw, lh, (x + 0.5f) / q - 0.5f, (y + 0.5f) / q - 0.5f, o);
        o[3] = 0.f;
      }
    dt_free_align(lsrc);
  }
  dt_free_align(piece);
  dt_free_align(sum);
}

// streak and motion: rotate the work buffer so the direction runs along its
// rows, smear the rows with an exponential (recursive, so the cost does not
// depend on the length), blur the columns for the width, rotate back
static void _glow_line(float *const restrict work,
                       const int ww,
                       const int wh,
                       const float angle,
                       const float length,
                       const float sigma_perp,
                       const gboolean two_sided,
                       const float falloff,
                       const float tip_spread)
{
  const float c = cosf(angle);
  const float s = sinf(angle);
  const int rw = (int)ceilf(ww * fabsf(c) + wh * fabsf(s)) + 2;
  const int rh = (int)ceilf(ww * fabsf(s) + wh * fabsf(c)) + 2;
  const float cx = 0.5f * (ww - 1);
  const float cy = 0.5f * (wh - 1);
  const float rcx = 0.5f * (rw - 1);
  const float rcy = 0.5f * (rh - 1);

  float *const restrict rot = dt_alloc_align_float((size_t)4 * rw * rh);
  if(!rot) return;

  // the u axis of the rotated buffer points along (cos, -sin) in the image,
  // so the direction turns counterclockwise as the angle grows
  DT_OMP_FOR(collapse(2))
  for(int v = 0; v < rh; v++)
    for(int u = 0; u < rw; u++)
    {
      const float du = u - rcx;
      const float dv = v - rcy;
      float *const o = rot + 4 * ((size_t)v * rw + u);
      _bilinear_zero(work, ww, wh, cx + du * c + dv * s, cy - du * s + dv * c, o);
      o[3] = 0.f;
    }

  if(falloff > 0.f || tip_spread > 0.f)
    _glow_shaped_rays(rot, rw, rh, length, sigma_perp, two_sided, falloff, tip_spread);
  else
  {
    // forward pass: y[n] = (1-a) x[n] + a y[n-1], a trail towards +u whose
    // weights sum to 1. The streak adds the backward pass and removes the
    // doubly counted center, then renormalizes the 1 + a total.
    const float a = expf(-1.f / fmaxf(length, 1e-3f));
    const float b = 1.f - a;
    DT_OMP_FOR()
    for(int v = 0; v < rh; v++)
    {
      float *const restrict row = rot + (size_t)4 * v * rw;
      if(two_sided)
      {
        float *const restrict back = dt_alloc_align_float((size_t)4 * rw);
        if(!back) continue;
        float acc[3] = { 0.f, 0.f, 0.f };
        for(int u = rw - 1; u >= 0; u--)
          for(int k = 0; k < 3; k++)
          {
            acc[k] = b * row[4 * u + k] + a * acc[k];
            back[4 * u + k] = acc[k];
          }
        acc[0] = acc[1] = acc[2] = 0.f;
        const float norm = 1.f / (1.f + a);
        for(int u = 0; u < rw; u++)
          for(int k = 0; k < 3; k++)
          {
            const float x = row[4 * u + k];
            acc[k] = b * x + a * acc[k];
            row[4 * u + k] = (acc[k] + back[4 * u + k] - b * x) * norm;
          }
        dt_free_align(back);
      }
      else
      {
        float acc[3] = { 0.f, 0.f, 0.f };
        for(int u = 0; u < rw; u++)
          for(int k = 0; k < 3; k++)
          {
            acc[k] = b * row[4 * u + k] + a * acc[k];
            row[4 * u + k] = acc[k];
          }
      }
    }

    _blur_axis(rot, rw, rh, sigma_perp, TRUE, FALSE, FALSE);
  }

  DT_OMP_FOR(collapse(2))
  for(int y = 0; y < wh; y++)
    for(int x = 0; x < ww; x++)
    {
      const float dx = x - cx;
      const float dy = y - cy;
      float *const o = work + 4 * ((size_t)y * ww + x);
      _bilinear_zero(rot, rw, rh, rcx + dx * c - dy * s, rcy + dx * s + dy * c, o);
      o[3] = 0.f;
    }

  dt_free_align(rot);
}

static void _gaussian(const float *const restrict in,
                      float *const restrict out,
                      const int w,
                      const int h,
                      const float sigma,
                      const gboolean smooth)
{
  memcpy(out, in, sizeof(float) * 4 * w * h);
  _blur_axis(out, w, h, sigma, FALSE, smooth, FALSE);
  _blur_axis(out, w, h, sigma, TRUE, smooth, FALSE);
}

// how much of a round glow's light goes to its soft outer parts rather than
// its bright core: each of the three gaussians, from tight to wide, gets this
// much of the one before it. At softness 30% about half the light stays in
// the core; at 0% all of it does.
static float _glow_tail_of(const float softness)
{
  return 2.1f * softness;
}

// halation: light scattered back through the film base reaches the red
// layer most, so red spreads widest and strongest. Bloom: three gaussians,
// a tight core, a middle and a long tail; halation mixes its red, green and
// blue spreads the same way.
static void _glow_iso(float *const restrict work,
                      const int ww,
                      const int wh,
                      const float sigma,
                      const dt_iop_glow_style_t style,
                      const float tail)
{
  static const float spread[3] = { 0.25f, 0.75f, 2.f };
  const float t = fmaxf(tail, 0.f);
  const float sum = 1.f + t + t * t;
  const float mix[3] = { 1.f / sum, t / sum, t * t / sum };

  const size_t npix = (size_t)ww * wh;
  float *const restrict src = dt_alloc_align_float(4 * npix);
  float *const restrict tmp = dt_alloc_align_float(4 * npix);
  if(!src || !tmp)
  {
    dt_free_align(src);
    dt_free_align(tmp);
    return;
  }
  memcpy(src, work, sizeof(float) * 4 * npix);
  memset(work, 0, sizeof(float) * 4 * npix);

  if(style == DT_GLOW_HALATION)
  {
    static const float scale[3] = { 1.f, 0.6f, 0.35f };
    static const float weight[3] = { 1.f, 0.45f, 0.1f };
    for(int ch = 0; ch < 3; ch++)
      for(int n = 0; n < 3; n++)
      {
        if(mix[n] <= 0.f) continue;
        _gaussian(src, tmp, ww, wh, sigma * scale[ch] * spread[n], TRUE);
        const float w = weight[ch] * mix[n];
        DT_OMP_FOR_SIMD(aligned(work, tmp : 64))
        for(size_t k = 0; k < npix; k++) work[4 * k + ch] += w * tmp[4 * k + ch];
      }
  }
  else
  {
    for(int n = 0; n < 3; n++)
    {
      if(mix[n] <= 0.f) continue;
      _gaussian(src, tmp, ww, wh, sigma * spread[n], TRUE);
      DT_OMP_FOR_SIMD(aligned(work, tmp : 64))
      for(size_t k = 0; k < 4 * npix; k++) work[k] += mix[n] * tmp[k];
    }
  }

  dt_free_align(src);
  dt_free_align(tmp);
}

// where the color of a light can still be seen. A blown light is white in
// its core, but the pixels around it, bright and not yet clipped, keep the
// color of the lamp. Evidence is saturation, gated by brightness so dark
// colored objects do not count. Box-downscaled like the extraction.
static inline float _glow_rim_weight(const float r,
                                     const float g,
                                     const float b,
                                     const float lum,
                                     const float threshold)
{
  const float mx = fmaxf(r, fmaxf(g, b));
  const float mn = fminf(r, fminf(g, b));
  const float sat = mx > 1e-6f ? (mx - mn) / mx : 0.f;
  const float gate = CLAMPF((lum - 0.15f * threshold) / (0.35f * threshold), 0.f, 1.f);
  return sat * sat * sat * gate; // the purest colors count far more than the washed-out ones
}

static void _glow_rim(const float *const restrict in,
                      float *const restrict rim,
                      const int width,
                      const int height,
                      const int ww,
                      const int wh,
                      const int factor,
                      const float threshold,
                      const dt_aligned_pixel_t lum)
{
  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < wh; j++)
    for(int i = 0; i < ww; i++)
    {
      dt_aligned_pixel_t acc = { 0.f, 0.f, 0.f, 0.f };
      int count = 0;
      for(int y = j * factor; y < MIN((j + 1) * factor, height); y++)
        for(int x = i * factor; x < MIN((i + 1) * factor, width); x++)
        {
          const float *const px = in + 4 * ((size_t)y * width + x);
          const float r = fmaxf(px[0], 0.f), g = fmaxf(px[1], 0.f), b = fmaxf(px[2], 0.f);
          const float e = _glow_rim_weight(r, g, b, lum[0] * r + lum[1] * g + lum[2] * b, threshold);
          // the color, not its brightness, weighted by the evidence
          const float l = fmaxf(lum[0] * r + lum[1] * g + lum[2] * b, 1e-6f);
          acc[0] += e * r / l;
          acc[1] += e * g / l;
          acc[2] += e * b / l;
          acc[3] += e;
          count++;
        }
      float *const o = rim + 4 * ((size_t)j * ww + i);
      const float norm = count ? 1.f / count : 0.f;
      for(int c = 0; c < 4; c++) o[c] = acc[c] * norm;
    }
}

// Gives the light that feeds the glow the color of its surroundings: the
// evidence of color is spread over the size of a light with a blur, which
// carries the color of the rim over the white core (a normalized
// convolution), and the light keeps its brightness but takes that color,
// as far as there is evidence of one nearby.
static void _glow_recolor(float *const restrict work,
                          const float *const restrict rim,
                          const int ww,
                          const int wh,
                          const dt_iop_glow_data_t *d,
                          const _glow_geometry_t *g,
                          const dt_aligned_pixel_t lum)
{
  const size_t npix = (size_t)ww * wh;
  float *const restrict col = dt_alloc_align_float(4 * npix);
  float *const restrict wgt = dt_alloc_align_float(4 * npix);
  float *const restrict tmp = dt_alloc_align_float(4 * npix);
  if(!col || !wgt || !tmp)
  {
    dt_free_align(col);
    dt_free_align(wgt);
    dt_free_align(tmp);
    return;
  }

  // color and evidence into separate buffers, so one blur handles each
  for(size_t k = 0; k < npix; k++)
  {
    for(int c = 0; c < 3; c++)
    {
      tmp[4 * k + c] = rim[4 * k + c];
      wgt[4 * k + c] = rim[4 * k + 3];
    }
    tmp[4 * k + 3] = wgt[4 * k + 3] = 0.f;
  }
  const float sigma = fmaxf(2.f, 0.02f * g->diag / (float)g->factor);
  _gaussian(tmp, col, ww, wh, sigma, FALSE);
  _gaussian(wgt, tmp, ww, wh, sigma, FALSE);  // tmp now holds the blurred evidence

  const float amount = d->color;
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    float *const w = work + 4 * k;
    const float lum_src = lum[0] * w[0] + lum[1] * w[1] + lum[2] * w[2];
    const float evidence = tmp[4 * k];
    if(lum_src <= 0.f || evidence <= 1e-6f) continue;

    const float *const c = col + 4 * k;
    const float lum_col = lum[0] * c[0] + lum[1] * c[1] + lum[2] * c[2];
    if(lum_col <= 1e-9f) continue;

    // how far to trust the color found: little evidence nearby, little change
    const float mix = amount * evidence / (evidence + 0.002f);
    const float scale = lum_src / lum_col;
    for(int ch = 0; ch < 3; ch++) w[ch] += mix * (c[ch] * scale - w[ch]);
  }

  dt_free_align(col);
  dt_free_align(wgt);
  dt_free_align(tmp);
}

// with the color replaced, the lights feed the glow by their luminance
// only, so every light, whatever its color, glows in the warmth tint. It
// runs before the spreading: halation still fringes red, being the shape
// of its spread rather than the color of the light.
static void _glow_neutralize(float *const restrict work,
                             const int ww,
                             const int wh,
                             const dt_aligned_pixel_t lum)
{
  const size_t npix = (size_t)ww * wh;
  DT_OMP_FOR()
  for(size_t k = 0; k < npix; k++)
  {
    float *const w = work + 4 * k;
    const float y = lum[0] * w[0] + lum[1] * w[1] + lum[2] * w[2];
    w[0] = w[1] = w[2] = y;
  }
}

// star: the rays of a sunstar are lines through each light, so the star is
// the sum of several streaks turned evenly around the full circle. An even
// number of rays pairs up into two-sided streaks; an odd number takes one
// one-sided trail per ray. The center glow is a bloom made from the same
// lights, added to the rays, so the rays stay crisp: a second module
// instance would bloom the rays of the first one as well.
static void _glow_star(float *const restrict work,
                       const int ww,
                       const int wh,
                       const dt_iop_glow_data_t *d,
                       const _glow_geometry_t *g)
{
  const int rays = CLAMP(d->rays, 2, 24);
  const gboolean paired = (rays % 2) == 0;
  const int lines = paired ? rays / 2 : rays;
  const float f = (float)g->factor;
  const size_t n = (size_t)4 * ww * wh;
  // a one-sided trail puts all its light into one ray, a two-sided streak
  // splits it over two: halve the trails so every ray is equally strong
  const float ray_weight = paired ? 1.f : 0.5f;

  float *const restrict src = dt_alloc_align_float(n);
  float *const restrict acc = dt_alloc_align_float(n);
  if(!src || !acc)
  {
    dt_free_align(src);
    dt_free_align(acc);
    return;
  }
  memcpy(src, work, sizeof(float) * n);
  memset(acc, 0, sizeof(float) * n);

  for(int k = 0; k < lines; k++)
  {
    memcpy(work, src, sizeof(float) * n);
    const float angle = (d->direction + 360.f * k / rays) * (M_PI_F / 180.f);
    _glow_line(work, ww, wh, angle, g->length / f, g->sigma_perp / f, paired,
               d->falloff, d->tip_spread);
    DT_OMP_FOR_SIMD(aligned(acc, work : 64))
    for(size_t i = 0; i < n; i++) acc[i] += ray_weight * work[i];
  }

  if(d->center > 0.f)
  {
    memcpy(work, src, sizeof(float) * n);
    // sized by the rays, its soft tail reaching about one ray length
    // softness sets the width of the rays here, so the center glow keeps the
    // mix bloom has at its default softness
    _glow_iso(work, ww, wh, 0.5f * g->length / f, DT_GLOW_BLOOM,
              _glow_tail_of(GLOW_SOFTNESS_REF));
    const float center = GLOW_CENTER_WEIGHT * d->center;
    DT_OMP_FOR_SIMD(aligned(acc, work : 64))
    for(size_t i = 0; i < n; i++) acc[i] += center * work[i];
  }

  memcpy(work, acc, sizeof(float) * n);
  dt_free_align(src);
  dt_free_align(acc);
}

static void _glow_spread(float *const restrict work,
                         const int ww,
                         const int wh,
                         const dt_iop_glow_data_t *d,
                         const _glow_geometry_t *g)
{
  const float f = (float)g->factor;
  if(d->style == DT_GLOW_STREAK || d->style == DT_GLOW_MOTION)
    _glow_line(work, ww, wh, d->direction * (M_PI_F / 180.f), g->length / f,
               g->sigma_perp / f, d->style == DT_GLOW_STREAK, 0.f, 0.f);
  else if(d->style == DT_GLOW_STAR)
    _glow_star(work, ww, wh, d, g);
  else
    _glow_iso(work, ww, wh, g->sigma_iso / f, d->style, _glow_tail_of(d->softness));
}

// multiplier applied to the spread light. The kernels conserve energy, so a
// longer or wider glow is dimmer; the square roots give that back in part,
// keeping the glow visible across the slider ranges without letting large
// bright areas explode. The constants put the default look at amount 100%.
static float _glow_gain(const dt_iop_glow_data_t *d)
{
  const float spread = sqrtf(_glow_spread_of(d) / GLOW_SPREAD_REF);
  switch(d->style)
  {
    case DT_GLOW_STREAK:
      return d->amount * 8.f * spread
             * sqrtf((0.001f + 0.02f * d->softness) / (0.001f + 0.02f * GLOW_SOFTNESS_REF));
    case DT_GLOW_STAR:
      return d->amount * 5.f * spread
             * sqrtf((0.001f + 0.02f * d->softness) / (0.001f + 0.02f * GLOW_SOFTNESS_REF));
    case DT_GLOW_MOTION:
      return d->amount * 4.f * spread
             * sqrtf((0.001f + 0.02f * d->softness) / (0.001f + 0.02f * GLOW_SOFTNESS_REF));
    case DT_GLOW_HALATION:
      return d->amount * 1.f * spread * spread;
    case DT_GLOW_BLOOM:
    default:
      return d->amount * 2.f * spread * spread;
  }
}

// gain and warmth combined into one RGB multiplier. Warmth tilts red
// against blue and keeps the luminance of the glow.
static void _glow_tint(const dt_iop_glow_data_t *d,
                       const dt_aligned_pixel_t lum,
                       dt_aligned_pixel_t tint)
{
  const float r = exp2f(0.6f * d->warmth);
  const float b = exp2f(-0.6f * d->warmth);
  const float y = lum[0] * r + lum[1] + lum[2] * b;
  const float gain = _glow_gain(d) / fmaxf(y, 1e-6f);
  tint[0] = r * gain;
  tint[1] = gain;
  tint[2] = b * gain;
  tint[3] = 0.f;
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

  const dt_iop_glow_data_t *d = piece->data;
  const float *const restrict in = DT_IS_ALIGNED(ivoid);
  float *const restrict out = DT_IS_ALIGNED(ovoid);

  const _glow_geometry_t g = _glow_geometry(d, piece, roi_in->scale);
  const int ww = (roi_in->width + g.factor - 1) / g.factor;
  const int wh = (roi_in->height + g.factor - 1) / g.factor;
  const int ox = roi_out->x - roi_in->x;
  const int oy = roi_out->y - roi_in->y;

  float *const restrict work = dt_alloc_align_float((size_t)4 * ww * wh);
  if(!work)
  {
    dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
    return;
  }

  dt_aligned_pixel_t lum, tint;
  _luminance_coeffs(piece, lum);
  _glow_tint(d, lum, tint);
  const float threshold = 0.18f * exp2f(d->threshold);
  _glow_extract(in, work, roi_in->width, roi_in->height, ww, wh, g.factor, threshold, lum);
  if(d->replace_color)
    _glow_neutralize(work, ww, wh, lum);
  else if(d->color > 0.f)
  {
    float *const restrict rim = dt_alloc_align_float((size_t)4 * ww * wh);
    if(rim)
    {
      _glow_rim(in, rim, roi_in->width, roi_in->height, ww, wh, g.factor, threshold, lum);
      _glow_recolor(work, rim, ww, wh, d, &g, lum);
      dt_free_align(rim);
    }
  }
  _glow_spread(work, ww, wh, d, &g);

  // bilinear upscale, clamped to the edge as the OpenCL sampler does
  const float inv = 1.f / g.factor;
  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < roi_out->height; j++)
    for(int i = 0; i < roi_out->width; i++)
    {
      const float wx = CLAMPF((i + ox + 0.5f) * inv - 0.5f, 0.f, ww - 1.f);
      const float wy = CLAMPF((j + oy + 0.5f) * inv - 0.5f, 0.f, wh - 1.f);
      dt_aligned_pixel_t glow;
      _bilinear_zero(work, ww, wh, wx, wy, glow);
      const float *const px = in + 4 * ((size_t)(j + oy) * roi_in->width + i + ox);
      float *const o = out + 4 * ((size_t)j * roi_out->width + i);
      for_three_channels(c) o[c] = px[c] + tint[c] * glow[c];
      o[3] = px[3];
    }

  dt_free_align(work);
}

#ifdef HAVE_OPENCL
// the full-resolution passes run on the device; the work buffer is small,
// so it comes back to the host for the spreading, which is shared with the
// CPU path and gives the same glow
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_glow_data_t *d = piece->data;
  const dt_iop_glow_global_data_t *const gd = self->global_data;
  const int devid = piece->pipe->devid;
  cl_int err = DT_OPENCL_SYSMEM_ALLOCATION;

  const _glow_geometry_t g = _glow_geometry(d, piece, roi_in->scale);
  const int ww = (roi_in->width + g.factor - 1) / g.factor;
  const int wh = (roi_in->height + g.factor - 1) / g.factor;
  const int width = roi_in->width;
  const int height = roi_in->height;
  const int owidth = roi_out->width;
  const int oheight = roi_out->height;
  const int ox = roi_out->x - roi_in->x;
  const int oy = roi_out->y - roi_in->y;
  const int factor = g.factor;
  const float threshold = 0.18f * exp2f(d->threshold);
  const float knee = 0.5f * threshold;

  dt_aligned_pixel_t lum, tint;
  _luminance_coeffs(piece, lum);
  _glow_tint(d, lum, tint);

  float *work = dt_alloc_align_float((size_t)4 * ww * wh);
  float *rim = NULL;
  cl_mem dev_work = dt_opencl_alloc_device(devid, ww, wh, sizeof(float) * 4);
  cl_mem dev_rim = NULL;
  if(!work || !dev_work) goto cleanup;

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_glow_extract, ww, wh,
                                         CLARG(dev_in), CLARG(dev_work),
                                         CLARG(width), CLARG(height), CLARG(ww), CLARG(wh),
                                         CLARG(factor), CLARG(threshold), CLARG(knee),
                                         CLARG(lum[0]), CLARG(lum[1]), CLARG(lum[2]));
  if(err != CL_SUCCESS) goto cleanup;

  err = dt_opencl_copy_image_to_host(devid, work, dev_work, ww, wh, sizeof(float) * 4);
  if(err != CL_SUCCESS) goto cleanup;

  if(d->replace_color)
    _glow_neutralize(work, ww, wh, lum);
  else if(d->color > 0.f)
  {
    rim = dt_alloc_align_float((size_t)4 * ww * wh);
    dev_rim = dt_opencl_alloc_device(devid, ww, wh, sizeof(float) * 4);
    if(!rim || !dev_rim)
    {
      err = DT_OPENCL_SYSMEM_ALLOCATION;
      goto cleanup;
    }
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_glow_rim, ww, wh,
                                           CLARG(dev_in), CLARG(dev_rim),
                                           CLARG(width), CLARG(height), CLARG(ww), CLARG(wh),
                                           CLARG(factor), CLARG(threshold),
                                           CLARG(lum[0]), CLARG(lum[1]), CLARG(lum[2]));
    if(err != CL_SUCCESS) goto cleanup;
    err = dt_opencl_copy_image_to_host(devid, rim, dev_rim, ww, wh, sizeof(float) * 4);
    if(err != CL_SUCCESS) goto cleanup;
    _glow_recolor(work, rim, ww, wh, d, &g, lum);
  }

  _glow_spread(work, ww, wh, d, &g);

  err = dt_opencl_write_host_to_image(devid, work, dev_work, ww, wh, sizeof(float) * 4);
  if(err != CL_SUCCESS) goto cleanup;

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_glow_add, owidth, oheight,
                                         CLARG(dev_in), CLARG(dev_work), CLARG(dev_out),
                                         CLARG(owidth), CLARG(oheight), CLARG(ox), CLARG(oy),
                                         CLARG(ww), CLARG(wh), CLARG(factor),
                                         CLARG(tint[0]), CLARG(tint[1]), CLARG(tint[2]));

cleanup:
  dt_free_align(work);
  dt_free_align(rim);
  dt_opencl_release_mem_object(dev_work);
  dt_opencl_release_mem_object(dev_rim);
  return err;
}

void init_global(dt_iop_module_so_t *self)
{
  const int program = 201; // glow.cl, fork-local id
  dt_iop_glow_global_data_t *gd = malloc(sizeof(dt_iop_glow_global_data_t));
  self->data = gd;
  gd->kernel_glow_extract = dt_opencl_create_kernel(program, "glow_extract");
  gd->kernel_glow_add = dt_opencl_create_kernel(program, "glow_add");
  gd->kernel_glow_rim = dt_opencl_create_kernel(program, "glow_rim");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  const dt_iop_glow_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_glow_extract);
  dt_opencl_free_kernel(gd->kernel_glow_add);
  dt_opencl_free_kernel(gd->kernel_glow_rim);
  free(self->data);
  self->data = NULL;
}
#endif

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  const dt_iop_glow_params_t *p = self->params;
  const dt_iop_glow_gui_data_t *g = self->gui_data;

  if(!w || w == g->style)
  {
    const gboolean line = p->style == DT_GLOW_STREAK || p->style == DT_GLOW_MOTION
                          || p->style == DT_GLOW_STAR;
    gtk_widget_set_visible(g->direction, line);
    gtk_widget_set_visible(g->rays, p->style == DT_GLOW_STAR);
    gtk_widget_set_visible(g->center, p->style == DT_GLOW_STAR);
    gtk_widget_set_visible(g->falloff, p->style == DT_GLOW_STAR);
    gtk_widget_set_visible(g->tip_spread, p->style == DT_GLOW_STAR);
  }

  // the highlight color has nothing to act on once the color is replaced
  if(!w || w == g->replace_color)
    gtk_widget_set_sensitive(g->color, !p->replace_color);
}

void gui_update(dt_iop_module_t *self)
{
  gui_changed(self, NULL, NULL);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_glow_gui_data_t *g = IOP_GUI_ALLOC(glow);

  self->widget = dt_gui_vbox();
  g->style = dt_bauhaus_combobox_from_params(self, "style");

  g->amount = dt_bauhaus_slider_from_params(self, "amount");
  dt_bauhaus_slider_set_factor(g->amount, 100.f);
  dt_bauhaus_slider_set_format(g->amount, "%");
  dt_bauhaus_slider_set_digits(g->amount, 0);

  g->threshold = dt_bauhaus_slider_from_params(self, "threshold");
  dt_bauhaus_slider_set_format(g->threshold, _(" EV"));

  g->spread = dt_bauhaus_slider_from_params(self, "spread");
  dt_bauhaus_slider_set_factor(g->spread, 100.f);
  dt_bauhaus_slider_set_format(g->spread, "%");
  dt_bauhaus_slider_set_digits(g->spread, 0);

  g->color = dt_bauhaus_slider_from_params(self, "color");
  dt_bauhaus_slider_set_factor(g->color, 100.f);
  dt_bauhaus_slider_set_format(g->color, "%");
  dt_bauhaus_slider_set_digits(g->color, 0);

  g->warmth = dt_bauhaus_slider_from_params(self, "warmth");
  dt_bauhaus_slider_set_factor(g->warmth, 100.f);
  dt_bauhaus_slider_set_format(g->warmth, "%");
  dt_bauhaus_slider_set_digits(g->warmth, 0);
  dt_bauhaus_slider_set_stop(g->warmth, 0.f, 0.3f, 0.5f, 0.9f);
  dt_bauhaus_slider_set_stop(g->warmth, 0.5f, 0.8f, 0.8f, 0.8f);
  dt_bauhaus_slider_set_stop(g->warmth, 1.f, 0.9f, 0.7f, 0.3f);

  g->replace_color = dt_bauhaus_toggle_from_params(self, "replace_color");

  g->direction = dt_bauhaus_slider_from_params(self, "direction");
  dt_bauhaus_slider_set_format(g->direction, "°");
  dt_bauhaus_slider_set_digits(g->direction, 0);

  g->softness = dt_bauhaus_slider_from_params(self, "softness");
  dt_bauhaus_slider_set_factor(g->softness, 100.f);
  dt_bauhaus_slider_set_format(g->softness, "%");
  dt_bauhaus_slider_set_digits(g->softness, 0);

  g->rays = dt_bauhaus_slider_from_params(self, "rays");

  g->falloff = dt_bauhaus_slider_from_params(self, "falloff");
  dt_bauhaus_slider_set_factor(g->falloff, 100.f);
  dt_bauhaus_slider_set_format(g->falloff, "%");
  dt_bauhaus_slider_set_digits(g->falloff, 0);

  g->tip_spread = dt_bauhaus_slider_from_params(self, "tip_spread");
  dt_bauhaus_slider_set_factor(g->tip_spread, 100.f);
  dt_bauhaus_slider_set_format(g->tip_spread, "%");
  dt_bauhaus_slider_set_digits(g->tip_spread, 0);

  g->center = dt_bauhaus_slider_from_params(self, "center");
  dt_bauhaus_slider_set_factor(g->center, 100.f);
  dt_bauhaus_slider_set_format(g->center, "%");
  dt_bauhaus_slider_set_digits(g->center, 0);

  gtk_widget_set_tooltip_text(g->style, _("shape of the glow:\n"
                                          "streak: rays through each light in both directions\n"
                                          "motion: trails leaving each light in one direction\n"
                                          "star: several rays through each light, like a sunstar\n"
                                          "halation: red-orange halo, as from light scattered in film\n"
                                          "bloom: soft round glow around the lights"));
  gtk_widget_set_tooltip_text(g->amount, _("strength of the glow added to the image"));
  gtk_widget_set_tooltip_text(g->threshold, _("brightness above which light feeds the glow,\n"
                                              "in EV above middle gray"));
  gtk_widget_set_tooltip_text(g->spread, _("size of the glow, relative to the image diagonal"));
  gtk_widget_set_tooltip_text(g->color, _("color the glow after the colored pixels around each light,\n"
                                          "instead of the light itself. a blown light is white in its core,\n"
                                          "but its surroundings keep the color of the lamp: a red tail light\n"
                                          "then glows red. 0 takes the color of the light's own pixels"));
  gtk_widget_set_tooltip_text(g->warmth, _("tint the glow towards amber (positive) or blue (negative).\n"
                                           "far negative values give the deep blue of an anamorphic flare"));
  gtk_widget_set_tooltip_text(g->replace_color, _("give every light's glow the warmth color alone, whatever the color\n"
                                                  "of the light, as the coatings of an anamorphic lens do.\n"
                                                  "at 0% warmth the glow is neutral white"));
  gtk_widget_set_tooltip_text(g->direction, _("angle of the streaks, trails or star, counterclockwise from horizontal"));
  gtk_widget_set_tooltip_text(g->softness, _("streaks, trails and star: width of the rays.\n"
                                             "halation and bloom: how much light goes to the soft outer glow\n"
                                             "rather than the bright core; at 0% it all stays in the core"));
  gtk_widget_set_tooltip_text(g->rays, _("number of rays of the star"));
  gtk_widget_set_tooltip_text(g->falloff, _("how the rays fade along their length.\n"
                                            "0% fades fast from a bright base, 100% keeps the rays\n"
                                            "even for most of their length, then fades them out"));
  gtk_widget_set_tooltip_text(g->tip_spread, _("how much the rays widen and soften towards their tips"));
  gtk_widget_set_tooltip_text(g->center, _("soft glow around each light at the center of the star,\n"
                                           "growing with the size of the star. the rays stay crisp"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
