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

DT_MODULE_INTROSPECTION(7, dt_iop_glow_params_t)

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
  float boost;     // $MIN: 0.0 $MAX: 8.0 $DEFAULT: 0.0 $DESCRIPTION: "boost"
} dt_iop_glow_params_t;

typedef dt_iop_glow_params_t dt_iop_glow_data_t;

typedef struct dt_iop_glow_gui_data_t
{
  GtkWidget *style, *amount, *threshold, *spread, *warmth, *direction, *softness, *rays, *color;
  GtkWidget *replace_color, *center, *falloff, *tip_spread, *boost;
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
// a sharp star needs a finer copy, as no ray comes out thinner than one of
// its pixels. Up to this size: twice as fine costs four times the memory.
#define GLOW_STAR_WORK_SIZE 2048.f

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
// how wide a ray turns at its tip at 100% tip spread, as a share of its reach
#define GLOW_TIP_WIDEN 0.03f
// the widths a widening ray is blended through, beyond its own at the light
#define GLOW_TIP_NODES 3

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
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_MASK_STRENGTH;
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
  // v5 the star's center glow, v6 the shape of the star's rays, v7 the boost.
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
  else if(old_version == 6)
  {
    memcpy(n, old_params, offsetof(dt_iop_glow_params_t, boost));
  }
  else
  {
    free(n);
    return 1;
  }
  if(old_version < 4) n->replace_color = FALSE;
  if(old_version < 5) n->center = 0.0f;
  if(old_version < 6)
  {
    n->falloff = 0.0f;
    n->tip_spread = 0.0f;
  }
  n->boost = 0.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_glow_params_t);
  *new_version = 7;
  return 0;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, self->params_size);
  // the glow that follows the mask is not there for OpenCL
  if(dt_develop_blend_mask_sets_strength(self, piece)) piece->process_cl_ready = FALSE;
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

// width of a ray as a share of the image diagonal. The star's softness goes
// from far sharper than the other styles allow (0.02%) to where its rays
// still keep their shape (0.5%), in equal ratios along the slider.
static float _glow_ray_width(const dt_iop_glow_data_t *d)
{
  return d->style == DT_GLOW_STAR ? 0.0002f * powf(25.f, d->softness)
                                  : 0.001f + 0.02f * d->softness;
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
  g.sigma_perp = _glow_ray_width(d) * g.diag;
  g.sigma_iso = (d->style == DT_GLOW_HALATION ? 0.05f : 0.15f) * spread * g.diag;
  g.factor = MAX(1, (int)ceilf(fmaxf(full_w, full_h) / GLOW_WORK_SIZE));
  if(d->style == DT_GLOW_STAR)
  {
    // fine enough that a ray is at least a pixel wide, within the size limit
    const int finest = MAX(1, (int)ceilf(fmaxf(full_w, full_h) / GLOW_STAR_WORK_SIZE));
    g.factor = CLAMP((int)floorf(g.sigma_perp), finest, g.factor);
  }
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
  {
    // the center glow's widest gaussian has a sigma of one ray length; the
    // rays end at their R or after 3 of their decay lengths, whichever
    // comes first (see _glow_ray_setup())
    const float f = CLAMPF(d->falloff, 0.f, 1.f);
    const float keep = (1.f - f) * (1.f - f);
    const float rays = f > 0.f ? GLOW_RAY_REACH / sqrtf(f) : INFINITY;
    const float decay = keep > 0.f ? 3.f / keep : INFINITY;
    extent = fmaxf(d->center > 0.f ? 4.25f : 3.f, fminf(rays, decay)) * g->length
             + 3.f * (g->sigma_perp + d->tip_spread * GLOW_TIP_WIDEN * GLOW_RAY_REACH * g->length);
  }
  else
    // the widest of the three gaussians, for halation the one of its red
    extent = 4.25f * 2.f * g->sigma_iso;
  return (int)ceilf(extent);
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
  // one more work buffer for each size of the glow
  if(dt_develop_blend_mask_sets_strength(self, piece)) tiling->factor = 3.5f;
}

static void _luminance_coeffs(const dt_iop_module_t *self,
                              const dt_dev_pixelpipe_iop_t *piece,
                              dt_aligned_pixel_t lum)
{
  // the luminance row of the profile the pixels are in at this point: the
  // input profile in the raw orders, where the module sits right after
  // exposure in camera RGB, the working profile in the jpg orders
  const dt_iop_order_iccprofile_info_t *const wp = dt_ioppr_get_pipe_current_profile_info(self, piece->pipe);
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
// threshold, with a quadratic knee below it so sources fade in smoothly.
// boost multiplies the whole light of the pixels above the threshold by
// 2^boost (faded in over the knee), so the lights that pass it glow
// stronger without letting anything darker in
static inline float _glow_weight(const float lum,
                                 const float threshold,
                                 const float knee,
                                 const float boost)
{
  const float soft = CLAMPF(lum - threshold + knee, 0.f, 2.f * knee);
  const float above = fmaxf(soft * soft / (4.f * knee), lum - threshold);
  const float t = CLAMPF((lum - threshold) / knee, 0.f, 1.f);
  const float extra = (exp2f(boost) - 1.f) * lum * t * t * (3.f - 2.f * t);
  return lum > 1e-6f ? (fmaxf(above, 0.f) + extra) / lum : 0.f;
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
                          const float boost,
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
          const float w = _glow_weight(lum[0] * r + lum[1] * g + lum[2] * b, threshold, knee, boost);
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
  double a;      // weight a^j (1 - (j/R)^2) at distance j, times norm
  double inv_r2; // 1 / R^2, 0 without an end
  int end;       // first distance with no weight (R, at most past any row)
  int reach;     // where the tip is reached: the last node of the widening
  double norm;   // 1 / sum of the weights
} _glow_ray_t;

// one shape that morphs with the falloff, rather than a mix of two shapes,
// which left a bright core in front of a dim plateau: at 0 the plain
// exponential; as falloff rises it decays slower and gains a smooth end;
// at 1 it is even, ending at GLOW_RAY_REACH lengths
static void _glow_ray_setup(_glow_ray_t *r, const float length, const float falloff, const int n)
{
  const double l = fmax(length, 1e-3);
  const double f = CLAMPF(falloff, 0.f, 1.f);
  const double keep = (1.0 - f) * (1.0 - f);
  r->a = exp(-keep / l);
  const double R = f > 0.0 ? GLOW_RAY_REACH * l / sqrt(f) : 0.0;
  r->end = f > 0.0 && R < n ? MAX(1, (int)ceil(R)) : n + 1;
  r->inv_r2 = f > 0.0 ? 1.0 / (R * R) : 0.0;
  r->reach = MAX(1, (int)roundf(GLOW_RAY_REACH * length));
  // the exponential's tail past 40 decay lengths does not count
  const int last = keep > 0.0 ? MIN(r->end, (int)ceil(40.0 * l / keep) + 1) : r->end;
  double z = 0.0;
  for(int j = 0; j < last; j++) z += pow(r->a, j) * (1.0 - j * (double)j * r->inv_r2);
  r->norm = 1.0 / z;
}

// running sums of one row that the rays are read from, towards +u (sf)
// and towards -u (sb): s[12 u + 3 m + k] is the sum over j >= 0 of
// a^j j^m x[u -+ j] for channel k. From them any window of distances
// costs a fixed number of steps, however long the ray.
static void _glow_ray_sums(const float *const restrict x,
                           const int n,
                           const _glow_ray_t *r,
                           const gboolean two_sided,
                           double *const restrict sf,
                           double *const restrict sb)
{
  const double a = r->a;
  for(int side = 1; side >= (two_sided ? -1 : 1); side -= 2)
  {
    double *const restrict s = side > 0 ? sf : sb;
    double m0[3] = { 0.0 }, m1[3] = { 0.0 }, m2[3] = { 0.0 }, m3[3] = { 0.0 };
    for(int q = 0; q < n; q++)
    {
      const int u = side > 0 ? q : n - 1 - q;
      for(int k = 0; k < 3; k++)
      {
        // one step further: j becomes j + 1 for every source so far
        m3[k] = a * (m3[k] + 3.0 * m2[k] + 3.0 * m1[k] + m0[k]);
        m2[k] = a * (m2[k] + 2.0 * m1[k] + m0[k]);
        m1[k] = a * (m1[k] + m0[k]);
        m0[k] = x[4 * u + k] + a * m0[k];
        s[12 * u + k] = m0[k];
        s[12 * u + 3 + k] = m1[k];
        s[12 * u + 6 + k] = m2[k];
        s[12 * u + 9 + k] = m3[k];
      }
    }
  }
}

// sum of a^j j^m x over distances j < c from u on one side, m = 0..3
static inline void _glow_ray_window(const double *const restrict s,
                                    const int u,
                                    const int c,
                                    const int side,
                                    const int n,
                                    const double a,
                                    double w[4][3])
{
  for(int m = 0; m < 4; m++)
    for(int k = 0; k < 3; k++) w[m][k] = s[12 * u + 3 * m + k];
  const int far = u - side * c;
  if(far < 0 || far >= n) return;
  // past c: a^c sum over j' of a^j' (j' + c)^m x, expanded
  const double ac = pow(a, c);
  const double c1 = c, c2 = c1 * c1, c3 = c2 * c1;
  const double *const restrict p = s + 12 * far;
  for(int k = 0; k < 3; k++)
  {
    const double p0 = p[k], p1 = p[3 + k], p2 = p[6 + k], p3 = p[9 + k];
    w[0][k] -= ac * p0;
    w[1][k] -= ac * (p1 + c1 * p0);
    w[2][k] -= ac * (p2 + 2.0 * c1 * p1 + c2 * p0);
    w[3][k] -= ac * (p3 + 3.0 * c1 * p2 + 3.0 * c2 * p1 + c3 * p0);
  }
}

// one row of the rays: out[0] gets the whole ray, out[m] for m = 1..nodes
// the ray weighted by min(j, node[m]) at distance j, the sums the widening
// is blended from
static void _glow_ray_row(const float *const restrict x,
                          float *const out[],
                          const int n,
                          const _glow_ray_t *r,
                          const gboolean two_sided,
                          const float center,
                          const float norm,
                          const int nodes,
                          const int node[],
                          const double *const restrict sf,
                          const double *const restrict sb)
{
  const double ir2 = r->inv_r2;
  for(int u = 0; u < n; u++)
  {
    double acc[GLOW_TIP_NODES + 1][3] = { { 0.0 } };
    for(int side = 1; side >= (two_sided ? -1 : 1); side -= 2)
    {
      const double *const restrict s = side > 0 ? sf : sb;
      double whole[4][3];
      _glow_ray_window(s, u, r->end, side, n, r->a, whole);
      for(int k = 0; k < 3; k++) acc[0][k] += whole[0][k] - ir2 * whole[2][k];
      for(int m = 1; m <= nodes; m++)
      {
        const int c = node[m];
        if(c >= r->end)
        {
          for(int k = 0; k < 3; k++) acc[m][k] += whole[1][k] - ir2 * whole[3][k];
          continue;
        }
        double near[4][3];
        _glow_ray_window(s, u, c, side, n, r->a, near);
        // j below c, then c for all the rest
        for(int k = 0; k < 3; k++)
          acc[m][k] += near[1][k] - ir2 * near[3][k]
                       + c * ((whole[0][k] - near[0][k]) - ir2 * (whole[2][k] - near[2][k]));
      }
    }
    // a streak counts its center twice, once for each side; min(0, c) = 0
    const double scale = r->norm * norm;
    for(int m = 0; m <= nodes; m++)
    {
      for(int k = 0; k < 3; k++)
        out[m][4 * u + k] = (float)(acc[m][k] * scale) - (m == 0 && two_sided ? center * norm * x[4 * u + k] : 0.f);
      out[m][4 * u + 3] = 0.f;
    }
  }
}

// the rays of a star with a chosen falloff and tip spread, in the rotated
// buffer: rot holds the lights and gets the rays. With tip spread a ray
// widens steadily from its own width at the light to its widest at the
// reach: it is blended from rays of growing width, each taking over from
// the one before between two nodes along the ray.
static void _glow_shaped_rays(float *const restrict rot,
                              const int rw,
                              const int rh,
                              const float length,
                              const float sigma_perp,
                              const gboolean two_sided,
                              const float falloff,
                              const float tip_spread)
{
  const size_t npix = (size_t)rw * rh;
  _glow_ray_t r;
  _glow_ray_setup(&r, length, falloff, rw);
  const float center = (float)r.norm;
  const float norm = two_sided ? 1.f / (2.f - center) : 1.f;

  // nodes evenly along the reach; node 0 is the light
  const int nodes = tip_spread > 0.f ? MIN(GLOW_TIP_NODES, r.reach) : 0;
  int node[GLOW_TIP_NODES + 1] = { 0 };
  for(int m = 1; m <= nodes; m++) node[m] = MAX(node[m - 1] + 1, (r.reach * m + nodes / 2) / nodes);

  float *buf[GLOW_TIP_NODES + 1] = { NULL };
  gboolean ok = TRUE;
  for(int m = 0; m <= nodes; m++)
    ok = ok && (buf[m] = dt_alloc_align_float(4 * npix)) != NULL;
  if(!ok)
  {
    for(int m = 0; m <= nodes; m++) dt_free_align(buf[m]);
    return;
  }

  DT_OMP_PRAGMA(parallel)
  {
    // scratch for one row, allocated once per thread
    double *const restrict sf = dt_alloc_aligned(sizeof(double) * 12 * rw);
    double *const restrict sb = dt_alloc_aligned(sizeof(double) * 12 * rw);
    if(sf && sb)
    {
      DT_OMP_PRAGMA(for schedule(static))
      for(int v = 0; v < rh; v++)
      {
        const float *const restrict x = rot + (size_t)4 * v * rw;
        float *row[GLOW_TIP_NODES + 1];
        for(int m = 0; m <= nodes; m++) row[m] = buf[m] + (size_t)4 * v * rw;
        _glow_ray_sums(x, rw, &r, two_sided, sf, sb);
        _glow_ray_row(x, row, rw, &r, two_sided, center, norm, nodes, node, sf, sb);
        // ramp m rises from 0 at node m-1 to 1 at node m: from the sums
        // weighted by min(j, node) it is their difference over the gap.
        // Then the ray of width m is ramp m less ramp m+1, the first one
        // the whole ray less ramp 1, the last one ramp m itself.
        for(int i = 0; i < 4 * rw; i++)
        {
          float prev_sum = 0.f, ramp_prev = 1.f;
          const float whole = row[0][i];
          for(int m = 1; m <= nodes; m++)
          {
            const float ramp = (row[m][i] - prev_sum) / (node[m] - node[m - 1]);
            prev_sum = row[m][i];
            row[m - 1][i] = m == 1 ? whole - ramp : ramp_prev - ramp;
            ramp_prev = ramp;
          }
          if(nodes > 0) row[nodes][i] = ramp_prev;
        }
      }
    }
    dt_free_align(sf);
    dt_free_align(sb);
  }

  // a widened ray keeps the brightness of the sharp one rather than its
  // light: spread at equal light it would fade away long before its tip.
  // Widths count at least a pixel, as no ray here is thinner.
  const float base = sqrtf(sigma_perp * sigma_perp + 1.f);
  for(int m = 0; m <= nodes; m++)
  {
    const float sigma = sigma_perp + tip_spread * GLOW_TIP_WIDEN * node[m];
    _blur_axis(buf[m], rw, rh, sigma, TRUE, FALSE, TRUE);
    if(m > 0)
    {
      const float keep = sqrtf(sigma * sigma + 1.f) / base;
      float *const restrict sum = buf[0];
      const float *const restrict add = buf[m];
      DT_OMP_FOR_SIMD(aligned(sum, add : 64))
      for(size_t i = 0; i < 4 * npix; i++) sum[i] += keep * add[i];
    }
  }

  memcpy(rot, buf[0], sizeof(float) * 4 * npix);
  for(int m = 0; m <= nodes; m++) dt_free_align(buf[m]);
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
             * sqrtf(_glow_ray_width(d) / (0.001f + 0.02f * GLOW_SOFTNESS_REF));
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

// ---- a glow that follows the mask ----
//
// the mask comes in the alpha channel and says how much haze there is up to
// each pixel, as a depth mask does. Haze does two things. It spreads a light
// more the more of it there is on the way, so the glow of each light grows
// with the mask at the light. And only the haze in front of a thing can cover
// it, so the glow of a far light hardly reaches over what is near.
//
// the lights are split over a few sizes, and one between two of them goes to
// both. For each of these steps of the mask there is also a picture of the
// glow as it looks over things at that step

#define GLOW_STEPS 6
static const float _glow_step[GLOW_STEPS + 1] = { 0.f, 0.15f, 0.3f, 0.45f, 0.6f, 0.8f, 1.f };

// the step below a mask value, and how far it is to the next one
static inline int _glow_step_of(const float mask, float *const restrict part)
{
  const float m = CLAMPF(mask, 0.f, 1.f);
  int k = 0;
  while(k < GLOW_STEPS - 1 && m >= _glow_step[k + 1]) k++;
  *part = (m - _glow_step[k]) / (_glow_step[k + 1] - _glow_step[k]);
  return k;
}

// how the light of each pixel of the work buffer is split over the steps
static void _glow_shares(const float *const restrict in,
                         float *const restrict shares,
                         const int width,
                         const int height,
                         const int ww,
                         const int wh,
                         const int factor,
                         const float threshold,
                         const float boost,
                         const dt_aligned_pixel_t lum)
{
  const float knee = 0.5f * threshold;
  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < wh; j++)
    for(int i = 0; i < ww; i++)
    {
      float acc[GLOW_STEPS + 1] = { 0.f };
      float sum = 0.f;
      for(int y = j * factor; y < MIN((j + 1) * factor, height); y++)
        for(int x = i * factor; x < MIN((i + 1) * factor, width); x++)
        {
          const float *const px = in + 4 * ((size_t)y * width + x);
          const float l = lum[0] * fmaxf(px[0], 0.f) + lum[1] * fmaxf(px[1], 0.f)
                          + lum[2] * fmaxf(px[2], 0.f);
          const float light = l * _glow_weight(l, threshold, knee, boost);
          if(light <= 0.f) continue;
          float part;
          const int k = _glow_step_of(px[3], &part);
          acc[k] += light * (1.f - part);
          acc[k + 1] += light * part;
          sum += light;
        }
      float *const o = shares + GLOW_STEPS * ((size_t)j * ww + i);
      // the first step is an empty mask, which has no glow
      for(int k = 0; k < GLOW_STEPS; k++) o[k] = sum > 0.f ? acc[k + 1] / sum : 0.f;
    }
}

// turns the lights in work into the glow over things at each step, one
// picture after the other in over
static gboolean _glow_spread_by_mask(float *const restrict work,
                                     const float *const restrict shares,
                                     float *const restrict over,
                                     const int ww,
                                     const int wh,
                                     const dt_iop_glow_data_t *d,
                                     const _glow_geometry_t *g)
{
  const size_t npix = (size_t)ww * wh;
  float *const restrict lights = dt_alloc_align_float(4 * npix);
  if(!lights) return FALSE;
  memcpy(lights, work, sizeof(float) * 4 * npix);
  memset(over, 0, sizeof(float) * 4 * npix * GLOW_STEPS);

  const gboolean round = d->style == DT_GLOW_HALATION || d->style == DT_GLOW_BLOOM;
  for(int k = 0; k < GLOW_STEPS; k++)
  {
    float most = 0.f;
    DT_OMP_FOR(reduction(max : most))
    for(size_t i = 0; i < npix; i++)
    {
      const float share = shares[GLOW_STEPS * i + k];
      for(int c = 0; c < 4; c++) work[4 * i + c] = lights[4 * i + c] * share;
      most = fmaxf(most, share);
    }
    if(most <= 0.f) continue; // no light that far away

    const float size = _glow_step[k + 1];
    _glow_geometry_t gk = *g;
    gk.length *= size;
    gk.sigma_iso *= size;
    _glow_spread(work, ww, wh, d, &gk);

    // as _glow_gain() has it for the smaller spread, and dimmer on top of
    // that, or a small glow would be brighter than a big one
    const float gain = size * (round ? size : sqrtf(size));
    for(int o = 0; o < GLOW_STEPS; o++)
    {
      const float w = gain * fminf(1.f, _glow_step[o + 1] / size);
      float *const restrict to = over + 4 * npix * o;
      DT_OMP_FOR_SIMD()
      for(size_t i = 0; i < 4 * npix; i++) to[i] += w * work[i];
    }
  }
  dt_free_align(lights);
  return TRUE;
}

// gain and warmth combined into one color matrix for the glow. Warmth
// tilts red against blue in the working profile and keeps the luminance of
// the glow there. Where the module runs before the input profile, the
// pixels are in camera RGB, whose luminance can weigh blue negatively: a
// strong blue tilt measured there divides by nearly zero. So the tilt is
// made in the working profile and carried into the pixels' own profile.
static void _glow_tint(const dt_iop_module_t *self,
                       const dt_dev_pixelpipe_iop_t *piece,
                       const dt_iop_glow_data_t *d,
                       dt_colormatrix_t tint)
{
  const dt_iop_order_iccprofile_info_t *const wp = dt_ioppr_get_pipe_work_profile_info(piece->pipe);
  const dt_iop_order_iccprofile_info_t *const cp = dt_ioppr_get_pipe_current_profile_info(self, piece->pipe);
  // linear Rec2020, darktable's default work profile, if none is known
  const dt_aligned_pixel_t lum = { wp ? wp->matrix_in[1][0] : 0.2627f,
                                   wp ? wp->matrix_in[1][1] : 0.6780f,
                                   wp ? wp->matrix_in[1][2] : 0.0593f, 0.f };
  const float r = exp2f(0.6f * d->warmth);
  const float b = exp2f(-0.6f * d->warmth);
  const float y = lum[0] * r + lum[1] + lum[2] * b;
  const float gain = _glow_gain(d) / fmaxf(y, 1e-6f);
  const dt_colormatrix_t diag = { { r * gain, 0.f, 0.f, 0.f },
                                  { 0.f, gain, 0.f, 0.f },
                                  { 0.f, 0.f, b * gain, 0.f } };
  if(wp && cp && wp != cp)
  {
    // current -> XYZ -> working, tilt, and back
    dt_colormatrix_t to_work, from_work, tmp;
    dt_colormatrix_mul(to_work, wp->matrix_out, cp->matrix_in);
    dt_colormatrix_mul(from_work, cp->matrix_out, wp->matrix_in);
    dt_colormatrix_mul(tmp, diag, to_work);
    dt_colormatrix_mul(tint, from_work, tmp);
  }
  else
    memcpy(tint, diag, sizeof(dt_colormatrix_t));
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

  dt_aligned_pixel_t lum;
  dt_colormatrix_t tint;
  _luminance_coeffs(self, piece, lum);
  _glow_tint(self, piece, d, tint);
  const float threshold = 0.18f * exp2f(d->threshold);
  _glow_extract(in, work, roi_in->width, roi_in->height, ww, wh, g.factor, threshold, d->boost, lum);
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

  // with the mask in the alpha channel, a glow for each step of it
  float *restrict over = NULL;
  if(piece->input_mask && dt_develop_blend_mask_sets_strength(self, piece))
  {
    float *const restrict shares = dt_alloc_align_float((size_t)GLOW_STEPS * ww * wh);
    over = dt_alloc_align_float((size_t)4 * GLOW_STEPS * ww * wh);
    gboolean ok = shares && over;
    if(ok)
    {
      _glow_shares(in, shares, roi_in->width, roi_in->height, ww, wh, g.factor, threshold, d->boost, lum);
      ok = _glow_spread_by_mask(work, shares, over, ww, wh, d, &g);
    }
    dt_free_align(shares);
    if(!ok)
    {
      dt_print(DT_DEBUG_ALWAYS, "[glow] out of memory");
      dt_free_align(over);
      dt_free_align(work);
      dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
      return;
    }
  }
  else
    _glow_spread(work, ww, wh, d, &g);

  // bilinear upscale, clamped to the edge as the OpenCL sampler does
  const float inv = 1.f / g.factor;
  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < roi_out->height; j++)
    for(int i = 0; i < roi_out->width; i++)
    {
      const float wx = CLAMPF((i + ox + 0.5f) * inv - 0.5f, 0.f, ww - 1.f);
      const float wy = CLAMPF((j + oy + 0.5f) * inv - 0.5f, 0.f, wh - 1.f);
      const float *const px = in + 4 * ((size_t)(j + oy) * roi_in->width + i + ox);
      dt_aligned_pixel_t glow = { 0.f, 0.f, 0.f, 0.f };
      if(over)
      {
        const size_t step = (size_t)4 * ww * wh;
        float part;
        const int k = _glow_step_of(px[3], &part);
        dt_aligned_pixel_t below = { 0.f, 0.f, 0.f, 0.f };
        if(k > 0) _bilinear_zero(over + step * (k - 1), ww, wh, wx, wy, below);
        _bilinear_zero(over + step * k, ww, wh, wx, wy, glow);
        for_three_channels(c) glow[c] = below[c] + part * (glow[c] - below[c]);
      }
      else
        _bilinear_zero(work, ww, wh, wx, wy, glow);
      float *const o = out + 4 * ((size_t)j * roi_out->width + i);
      for_three_channels(c)
        o[c] = px[c] + tint[c][0] * glow[0] + tint[c][1] * glow[1] + tint[c][2] * glow[2];
      o[3] = px[3];
    }

  dt_free_align(over);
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

  dt_aligned_pixel_t lum;
  dt_colormatrix_t tint;
  _luminance_coeffs(self, piece, lum);
  _glow_tint(self, piece, d, tint);

  float *work = dt_alloc_align_float((size_t)4 * ww * wh);
  float *rim = NULL;
  cl_mem dev_work = dt_opencl_alloc_device(devid, ww, wh, sizeof(float) * 4);
  cl_mem dev_rim = NULL;
  if(!work || !dev_work) goto cleanup;

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_glow_extract, ww, wh,
                                         CLARG(dev_in), CLARG(dev_work),
                                         CLARG(width), CLARG(height), CLARG(ww), CLARG(wh),
                                         CLARG(factor), CLARG(threshold), CLARG(knee), CLARG(d->boost),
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
                                         CLARRAY(4, tint[0]), CLARRAY(4, tint[1]), CLARRAY(4, tint[2]));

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

  g->boost = dt_bauhaus_slider_from_params(self, "boost");
  dt_bauhaus_slider_set_format(g->boost, _(" EV"));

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
  gtk_widget_set_tooltip_text(g->boost, _("make the lights that pass the threshold glow stronger,\n"
                                          "without letting in anything darker.\n"
                                          "at 0 only the part of a light above the threshold feeds the glow;\n"
                                          "each EV doubles the light that feeds it"));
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
  gtk_widget_set_tooltip_text(g->softness, _("streaks and trails: width of the rays.\n"
                                             "star: width of the rays, from very sharp at 0% to soft at 100%.\n"
                                             "halation and bloom: how much light goes to the soft outer glow\n"
                                             "rather than the bright core; at 0% it all stays in the core"));
  gtk_widget_set_tooltip_text(g->rays, _("number of rays of the star"));
  gtk_widget_set_tooltip_text(g->falloff, _("how the rays fade along their length.\n"
                                            "0% fades fast from a bright base, 100% keeps the rays\n"
                                            "even for most of their length, then fades them out"));
  gtk_widget_set_tooltip_text(g->tip_spread, _("how much the rays soften and widen towards their tips,\n"
                                               "while they stay sharp at the light"));
  gtk_widget_set_tooltip_text(g->center, _("soft glow around each light at the center of the star,\n"
                                           "growing with the size of the star. the rays stay crisp"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
