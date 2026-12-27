/*
    This file is part of darktable,
    Copyright (C) 2021-2026 darktable developers.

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
#include "develop/blend.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "dtgtk/drawingarea.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

// #include <fftw3.h> // one day, include FFT convolution
#include "common/gaussian.h"
#include "common/math.h"
#include "develop/tiling.h"
#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(1, dt_iop_blurs_params_t)

typedef enum dt_iop_blur_type_t
{
  DT_BLUR_LENS = 0,     // $DESCRIPTION: "lens"
  DT_BLUR_MOTION = 1,   // $DESCRIPTION: "motion"
  DT_BLUR_GAUSSIAN = 2, // $DESCRIPTION: "gaussian"
} dt_iop_blur_type_t;


typedef struct dt_iop_blurs_params_t
{
  dt_iop_blur_type_t type; // $DEFAULT: DT_BLUR_LENS $DESCRIPTION: "blur type"
  int radius;              // $MIN: 4 $MAX: 256 $DEFAULT: 8 $DESCRIPTION: "blur radius"

  // lens blur params
  int blades;              // $MIN: 3 $MAX: 11 $DEFAULT: 5 $DESCRIPTION: "diaphragm blades"
  float concavity;         // $MIN: 1. $MAX: 9.  $DEFAULT: 1. $DESCRIPTION: "concavity"
  float linearity;         // $MIN: 0. $MAX: 1.  $DEFAULT: 1. $DESCRIPTION: "linearity"
  float rotation;          // $MIN: -M_PI_2f $MAX: M_PI_2f $DEFAULT: 0.f $DESCRIPTION: "rotation"

  // motion blur params
  float angle;             // $MIN: -M_PI_F $MAX: M_PI_F $DEFAULT: 0.f $DESCRIPTION: "direction"
  float curvature;         // $MIN: -2.   $MAX: 2.   $DEFAULT: 0. $DESCRIPTION: "curvature"
  float offset;            // $MIN: -1.   $MAX: 1.   $DEFAULT: 0  $DESCRIPTION: "offset"

} dt_iop_blurs_params_t;


typedef struct dt_iop_blurs_gui_data_t
{
  GtkWidget *type, *radius, *blades, *concavity, *linearity, *rotation, *angle, *curvature, *offset;
  GtkDrawingArea *area;
  unsigned char *img;
  int img_cached;
  float img_width;
} dt_iop_blurs_gui_data_t;


typedef struct dt_iop_blurs_global_data_t
{
  int kernel_blurs_convolve;
  int kernel_blurs_convolve_sparse;
  int kernel_blurs_restore_alpha;
} dt_iop_blurs_global_data_t;


const char *name()
{
  return _("blurs");
}

const char *aliases()
{
  return _("blur|lens|motion");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self,
                                _("simulate physically-accurate lens and motion blurs"),
                                _("creative"), _("linear, RGB, scene-referred"), _("linear, RGB"),
                                _("linear, RGB, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_ALLOW_TILING
         | IOP_FLAGS_MASK_STRENGTH;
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


void commit_params(dt_iop_module_t *self, dt_iop_params_t *p1, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, self->params_size);
  // the blur that follows the mask is not there for OpenCL
  if(dt_develop_blend_mask_sets_strength(self, piece)) piece->process_cl_ready = FALSE;
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  const dt_iop_blurs_params_t *p = piece->data;
  const float scale = fmaxf(piece->iscale / roi_in->scale, 1.f);
  const int radius = MAX(roundf(p->radius / scale), 2);

  // Gaussian uses IIR which handles tiling internally (no halo needed).
  // Lens/motion need full radius overlap so the convolution neighbourhood is intact.
  tiling->factor = 2.5f;
  tiling->factor_cl = 3.5f;
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = (p->type == DT_BLUR_GAUSSIAN) ? 0 : radius;
  tiling->align = 1;
  if(dt_develop_blend_mask_sets_strength(self, piece))
  {
    tiling->factor = 5.0f;
    tiling->overlap = 2 * radius;
  }
}

// B spline filter
#define FSIZE 5

inline static void _blur_2D_Bspline(const float *const restrict in,
                                    float *const restrict out,
                                    const size_t width,
                                    const size_t height)
{
  DT_OMP_FOR(collapse(2))
  for(size_t i = 0; i < height; i++)
  {
    for(size_t j = 0; j < width; j++)
    {
      const size_t index = (i * width + j);
      float acc = 0.f;

      for(size_t ii = 0; ii < FSIZE; ++ii)
        for(size_t jj = 0; jj < FSIZE; ++jj)
        {
          const size_t row = CLAMP((int)i + (int)(ii - (FSIZE - 1) / 2), (int)0, (int)height - 1);
          const size_t col = CLAMP((int)j + (int)(jj - (FSIZE - 1) / 2), (int)0, (int)width - 1);
          const size_t k_index = (row * width + col);

          static const float DT_ALIGNED_ARRAY filter[FSIZE]
              = { 1.0f / 16.0f, 4.0f / 16.0f, 6.0f / 16.0f, 4.0f / 16.0f, 1.0f / 16.0f };

          acc += filter[ii] * filter[jj] * in[k_index];
        }

      out[index] = acc;
    }
  }
}


static inline void _init_kernel(float *const restrict buffer,
                                const size_t width,
                                const size_t height)
{
  // init an empty kernel with zeros
  DT_OMP_FOR_SIMD(aligned(buffer:64))
  for(size_t k = 0; k < height * width; k++) buffer[k] = 0.f;
}


static inline void _create_lens_kernel(float *const restrict buffer,
                                      const size_t width,
                                      const size_t height,
                                      const float n,
                                      const float m,
                                      const float k,
                                      const float rotation)
{
  // n is number of diaphragm blades
  // m is the concavity, aka the number of vertices on straight lines (?)
  // k is the roundness vs. linearity factor
  //   see https://math.stackexchange.com/a/4160104/498090
  // buffer sizes need to be odd

  // Spatial coordinates rounding error
  const float eps = 1.f / (float)width;
  const float radius = (float)(width - 1) / 2.f - 1;

  DT_OMP_FOR(collapse(2))
  for(size_t i = 0; i < height; i++)
    for(size_t j = 0; j < width; j++)
    {
      // get normalized kernel coordinates in [-1 ; 1]
      const float x = (float)(i - 1) / radius - 1;
      const float y = (float)(j - 1) / radius - 1;

      // get current radial distance from kernel center
      const float r = dt_fast_hypotf(x, y);

      // get the radial distance at current angle of the shape envelope
      const float M = cosf((2.f * asinf(k) + M_PI_F * m) / (2.f * n))
                      / cosf((2.f * asinf(k * cosf(n * (atan2f(y, x) + rotation))) + M_PI_F * m) / (2.f * n));

      // write 1 if we are inside the envelope of the shape, else 0
      buffer[i * width + j] = (M >= r + eps);
    }
}

static inline void _create_motion_kernel(float *const restrict buffer,
                                         const size_t width,
                                         const size_t height,
                                         const float angle,
                                         const float curvature,
                                         const float offset)
{
  // Compute the polynomial params from user params
  const float A = curvature / 2.f;
  const float B = 1.f;
  const float C = -A * offset * offset + B * offset;
  // Note : C ensures the polynomial arc always goes through the central pixel
  // so we don't shift pixels. This is meant to allow seamless connection
  // with unmasked areas when using masked blur.

  // Spatial coordinates rounding error
  const float eps = 1.f / (float)width;

  const float radius = (float)(width - 1) / 2.f - 1;
  const float corr_angle = -M_PI_4f - angle;

  // Matrix of rotation
  const float M[2][2] = { { cosf(corr_angle), -sinf(corr_angle) },
                          { sinf(corr_angle), cosf(corr_angle) } };

  DT_OMP_FOR_SIMD(aligned(buffer:64))
  for(size_t i = 0; i < 8 * width; i++)
  {
    // Note : for better smoothness of the polynomial discretization,
    // we oversample 8 times, meaning we evaluate the polynomial
    // every eighth of pixel

    // get normalized kernel coordinates in [-1 ; 1]
    const float x = (float)(i / 8.f - 1) / radius - 1;
    //const float y = (j - 1) / radius - 1; // not used here

    // build the motion path : 2nd order polynomial
    const float X = x - offset;
    const float y = X * X * A + X * B + C;

    // rotate the motion path around the kernel center
    const float rot_x = x * M[0][0] + y * M[0][1];
    const float rot_y = x * M[1][0] + y * M[1][1];

    // convert back to kernel absolute coordinates ± eps
    const int y_f[2] = { roundf((rot_y + 1) * radius - eps),
                         roundf((rot_y + 1) * radius + eps) };
    const int x_f[2] = { roundf((rot_x + 1) * radius - eps),
                         roundf((rot_x + 1) * radius + eps) };

    // write 1 if we are inside the envelope of the shape, else 0
    // leave 1px padding on each border of the kernel for the anti-aliasing
    for(int l = 0; l < 2; l++)
      for(int m = 0; m < 2; m++)
      {
        if(x_f[l] > 0 && x_f[l] < width - 1 && y_f[m] > 0 && y_f[m] < width - 1)
          buffer[y_f[m] * width + x_f[l]] = 1.f;
      }
  }
}


static inline void _create_gauss_kernel(float *const restrict buffer,
                                        const size_t width, 
                                        const size_t height)
{
  // This is not optimized. Gauss kernel is separable and can be turned into
  // 2 × 1D convolutions.
  const float radius = (width - 1) / 2.f - 1;

  DT_OMP_FOR(collapse(2))
  for(size_t i = 0; i < height; i++)
    for(size_t j = 0; j < width; j++)
    {
      // get normalized kernel coordinates in [-1 ; 1]
      const float x = (float)(i - 1) / radius - 1;
      const float y = (float)(j - 1) / radius - 1;

      // get current square radial distance from kernel center
      const float r_2 = x * x + y * y;
      buffer[i * width + j] = expf(-4.f * r_2);
    }
}

static inline void _build_gui_kernel(unsigned char *const buffer,
                                    const size_t width,
                                    const size_t height,
                                    const dt_iop_blurs_params_t *p)
{
  float *const restrict kernel_1 = dt_alloc_align_float(width * height);
  float *const restrict kernel_2 = dt_alloc_align_float(width * height);
  if(!kernel_1 || !kernel_2)
  {
    dt_print(DT_DEBUG_ALWAYS,"[blurs] out of memory, skipping build_gui_kernel");
    goto cleanup;
  }

  if(p->type == DT_BLUR_LENS)
  {
    _create_lens_kernel(kernel_1, width, height, p->blades, p->concavity, p->linearity, p->rotation);

    // anti-aliasing step
    _blur_2D_Bspline(kernel_1, kernel_2, width, height);
  }
  else if(p->type == DT_BLUR_MOTION)
  {
    _init_kernel(kernel_1, width, height);
    _create_motion_kernel(kernel_1, width, height, p->angle, p->curvature, p->offset);

    // anti-aliasing step
    _blur_2D_Bspline(kernel_1, kernel_2, width, height);
  }
  else if(p->type == DT_BLUR_GAUSSIAN)
  {
    _create_gauss_kernel(kernel_2, width, height);
  }

  // Convert to Gtk/Cairo RGBA 8×4 bits
  DT_OMP_FOR()
  for(size_t k = 0; k < height * width; k++)
  {
    buffer[k * 4] = buffer[k * 4 + 1] = buffer[k * 4 + 2] = buffer[k * 4 + 3] = roundf(255.f * kernel_2[k]);
  }
cleanup:
  dt_free_align(kernel_1);
  dt_free_align(kernel_2);
}


static inline float _compute_norm(const float *const buffer, const size_t width, const size_t height)
{
  float norm = 0.f;

  DT_OMP_FOR_SIMD(aligned(buffer:64) reduction(+:norm))
  for(size_t i = 0; i < width * height; i++)
  {
    norm += buffer[i];
  }

  return norm;
}


static inline void _normalize(float *const buffer, const size_t width, const size_t height, const float norm)
{
  DT_OMP_FOR_SIMD(aligned(buffer:64))
  for(size_t i = 0; i < width * height; i++)
  {
    buffer[i] /= norm;
  }
}


static inline void _build_pixel_kernel(float *const buffer,
                                       const size_t width,
                                       const size_t height,
                                       const dt_iop_blurs_params_t *p)
{
  float *const restrict kernel_1 = dt_alloc_align_float(width * height);
  if(!kernel_1)
  {
    dt_print(DT_DEBUG_ALWAYS,"[blurs] out of memory, skippping build_pixel_kernel");
    return;
  }

  if(p->type == DT_BLUR_LENS)
  {
    _create_lens_kernel(kernel_1, width, height, p->blades, p->concavity, p->linearity, p->rotation + M_PI_F);

    // anti-aliasing step
    _blur_2D_Bspline(kernel_1, buffer, width, height);
  }
  else if(p->type == DT_BLUR_MOTION)
  {
    _init_kernel(kernel_1, width, height);
    _create_motion_kernel(kernel_1, width, height, p->angle + M_PI_F, p->curvature, p->offset);

    // anti-aliasing step
    _blur_2D_Bspline(kernel_1, buffer, width, height);
  }
  else if(p->type == DT_BLUR_GAUSSIAN)
  {
    _create_gauss_kernel(buffer, width, height);
  }

  // normalize to respect the conservation of energy law
  const float norm = _compute_norm(buffer, width, height);
  _normalize(buffer, width, height, norm);

  dt_free_align(kernel_1);
}

// ---- a blur that follows the mask ----
//
// the mask comes in the alpha channel. The picture is cut into layers by it,
// from the most blurred one to the sharp one. Each is blurred with its own
// radius and laid over those before it. A pixel's own layer never mixes with
// what is sharper, so that things in front leave no halo, and the gap they
// leave in a layer is made up from what is around it

#define MASK_LAYERS 13     // at most
#define MASK_LENS_RADIUS 8 // larger ones are worked out on a smaller picture
#define MASK_GAUSS_SIGMA 3.0f

typedef struct _layer_t
{
  int width, height, shrink;
  float *color; // three colors times the coverage, and the coverage
  float *solid; // coverage of this layer and all behind it
  int *first, *last; // columns of a row with something in the layer
} _layer_t;

static void _free_layer(_layer_t *l)
{
  dt_free_align(l->color);
  dt_free_align(l->solid);
  g_free(l->first);
  g_free(l->last);
  memset(l, 0, sizeof(*l));
}

static gboolean _alloc_layer(_layer_t *l, const int width, const int height, const int shrink)
{
  l->shrink = shrink;
  l->width = (width + shrink - 1) / shrink;
  l->height = (height + shrink - 1) / shrink;
  const size_t n = (size_t)l->width * l->height;
  l->color = dt_alloc_align_float(4 * n);
  l->solid = dt_alloc_align_float(n);
  l->first = g_malloc(sizeof(int) * l->height);
  l->last = g_malloc(sizeof(int) * l->height);
  return l->color && l->solid;
}

// cut layer k out of the picture. FALSE if nothing is in it
static gboolean _cut_layer(_layer_t *l,
                           const float *const restrict in,
                           const int width,
                           const int height,
                           const int k,
                           const int layers)
{
  const int f = l->shrink;
  gboolean found = FALSE;
  DT_OMP_FOR(reduction(|| : found))
  for(int y = 0; y < l->height; y++)
  {
    l->first[y] = l->width;
    l->last[y] = -1;
    for(int x = 0; x < l->width; x++)
    {
      dt_aligned_pixel_t sum = { 0.0f };
      float solid = 0.0f;
      int count = 0;
      for(int j = y * f; j < MIN((y + 1) * f, height); j++)
        for(int i = x * f; i < MIN((x + 1) * f, width); i++)
        {
          const float *const px = in + 4 * ((size_t)j * width + i);
          const float q = CLIP(px[3]) * (layers - 1) + 0.5f;
          const float s = CLIP(q - (k - 1.5f));
          const float a = k == layers - 1 ? s : s * CLIP(k + 1.5f - q);
          for_three_channels(c) sum[c] += a * px[c];
          sum[3] += a;
          solid += s;
          count++;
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

// the columns of row y that something of the layer reaches
static inline void _reach(const _layer_t *l, const int y, const int radius, int *x0, int *x1)
{
  int first = l->width, last = -1;
  for(int j = MAX(0, y - radius); j <= MIN(l->height - 1, y + radius); j++)
  {
    first = MIN(first, l->first[j]);
    last = MAX(last, l->last[j]);
  }
  *x0 = MAX(0, first - radius);
  *x1 = last < 0 ? -1 : MIN(l->width - 1, last + radius);
}

static gboolean _blur_layer_gauss(_layer_t *l, const float sigma)
{
  // what shrinking and enlarging blur already
  const float f2 = l->shrink * l->shrink;
  const float s2 = sigma * sigma - (f2 - 1.0f) / 4.0f;
  const float s = sqrtf(MAX(s2, 0.01f)) / l->shrink;
  const int r = MAX(1, (int)ceilf(3.5f * s));
  const int w = l->width, h = l->height;
  float *const color = dt_alloc_align_float((size_t)4 * w * h);
  float *const solid = dt_alloc_align_float((size_t)w * h);
  float *const kernel = g_malloc(sizeof(float) * (2 * r + 1));
  const gboolean ok = color && solid;
  if(ok)
  {
    float norm = 0.0f;
    for(int i = -r; i <= r; i++) norm += kernel[i + r] = expf(-0.5f * i * i / (s * s));
    for(int i = 0; i <= 2 * r; i++) kernel[i] /= norm;
    DT_OMP_FOR()
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++)
      {
        dt_aligned_pixel_t sum = { 0.0f };
        float full = 0.0f;
        for(int i = -r; i <= r; i++)
        {
          const size_t q = (size_t)y * w + CLAMP(x + i, 0, w - 1);
          for_each_channel(c) sum[c] += kernel[i + r] * l->color[4 * q + c];
          full += kernel[i + r] * l->solid[q];
        }
        const size_t k = (size_t)y * w + x;
        for_each_channel(c) color[4 * k + c] = sum[c];
        solid[k] = full;
      }
    DT_OMP_FOR()
    for(int y = 0; y < h; y++)
    {
      float *const out = l->color + (size_t)4 * y * w;
      float *const full = l->solid + (size_t)y * w;
      memset(out, 0, sizeof(float) * 4 * w);
      memset(full, 0, sizeof(float) * w);
      for(int i = -r; i <= r; i++)
      {
        const size_t row = (size_t)CLAMP(y + i, 0, h - 1) * w;
        const float *const from = color + 4 * row;
        const float *const from_solid = solid + row;
        const float t = kernel[i + r];
        for(int x = 0; x < 4 * w; x++) out[x] += t * from[x];
        for(int x = 0; x < w; x++) full[x] += t * from_solid[x];
      }
    }
  }
  dt_free_align(color);
  dt_free_align(solid);
  g_free(kernel);
  return ok;
}

static gboolean _blur_layer_shape(_layer_t *l, const dt_iop_blurs_params_t *p, const float radius)
{
  // the shapes are drawn a pixel smaller than their radius
  const int r = MAX(2, (int)roundf((radius - 1.0f) / l->shrink + 1.0f));
  const int side = 2 * r + 1;
  const int w = l->width, h = l->height;
  float *color = dt_calloc_align_float((size_t)4 * w * h);
  float *solid = dt_calloc_align_float((size_t)w * h);
  float *const kernel = dt_alloc_align_float((size_t)side * side);
  int *const dx = g_malloc(sizeof(int) * side * side);
  int *const dy = g_malloc(sizeof(int) * side * side);
  float *const value = g_malloc(sizeof(float) * side * side);
  const gboolean ok = color && solid && kernel;
  if(ok)
  {
    _build_pixel_kernel(kernel, side, side, p);
    int n = 0;
    for(int j = -r; j <= r; j++)
      for(int i = -r; i <= r; i++)
      {
        const float t = kernel[(j + r) * side + i + r];
        if(t <= 1e-6f) continue;
        dx[n] = i;
        dy[n] = j;
        value[n++] = t;
      }
    const float *const from = l->color;
    const float *const from_solid = l->solid;
    DT_OMP_PRAGMA(parallel for default(firstprivate) schedule(dynamic, 8))
    for(int y = 0; y < h; y++)
    {
      int x0, x1;
      _reach(l, y, r, &x0, &x1);
      for(int x = x0; x <= x1; x++)
      {
        dt_aligned_pixel_t sum = { 0.0f };
        float full = 0.0f;
        const gboolean inside = x >= r && y >= r && x < w - r && y < h - r;
        for(int i = 0; i < n; i++)
        {
          const int sx = inside ? x + dx[i] : CLAMP(x + dx[i], 0, w - 1);
          const int sy = inside ? y + dy[i] : CLAMP(y + dy[i], 0, h - 1);
          const size_t q = (size_t)sy * w + sx;
          for_each_channel(c) sum[c] += value[i] * from[4 * q + c];
          full += value[i] * from_solid[q];
        }
        const size_t k = (size_t)y * w + x;
        copy_pixel(color + 4 * k, sum);
        solid[k] = full;
      }
    }
    float *swap = l->color;
    l->color = color;
    color = swap;
    swap = l->solid;
    l->solid = solid;
    solid = swap;
  }
  dt_free_align(color);
  dt_free_align(solid);
  dt_free_align(kernel);
  g_free(dx);
  g_free(dy);
  g_free(value);
  return ok;
}

// lay the blurred layer over the ones behind it
static void _add_layer(const _layer_t *l,
                       float *const restrict out,
                       const dt_iop_roi_t *const roi_out,
                       const int ox,
                       const int oy)
{
  const int f = l->shrink, w = l->width, h = l->height;
  DT_OMP_FOR()
  for(int y = 0; y < roi_out->height; y++)
  {
    const float v = CLAMP((y + oy + 0.5f) / f - 0.5f, 0.0f, h - 1.0f);
    const int y0 = (int)v, y1 = MIN(y0 + 1, h - 1);
    const float fy = v - y0;
    for(int x = 0; x < roi_out->width; x++)
    {
      const float u = CLAMP((x + ox + 0.5f) / f - 0.5f, 0.0f, w - 1.0f);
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

static gboolean _blur_by_mask(const dt_iop_blurs_params_t *p,
                              const float *const restrict in,
                              float *const restrict out,
                              const dt_iop_roi_t *const roi_in,
                              const dt_iop_roi_t *const roi_out,
                              const int radius)
{
  const int width = roi_in->width, height = roi_in->height;
  const int ox = roi_out->x - roi_in->x, oy = roi_out->y - roi_in->y;
  const int layers = CLAMP(radius / 2 + 2, 3, MASK_LAYERS);
  const gboolean gauss = p->type == DT_BLUR_GAUSSIAN;

  dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
  for(int k = layers - 1; k > 0; k--)
  {
    const float r = (float)radius * k / (layers - 1);
    // as wide as the plain gaussian blur at the full radius
    const float sigma = (radius - 1) / (2.0f * sqrtf(2.0f)) * k / (layers - 1);
    const int shrink = gauss ? MAX(1, (int)(sigma / MASK_GAUSS_SIGMA))
                             : MAX(1, (int)ceilf(r / MASK_LENS_RADIUS));
    _layer_t l = { 0 };
    gboolean ok = _alloc_layer(&l, width, height, shrink);
    if(ok && _cut_layer(&l, in, width, height, k, layers))
    {
      ok = gauss ? _blur_layer_gauss(&l, sigma) : _blur_layer_shape(&l, p, r);
      if(ok) _add_layer(&l, out, roi_out, ox, oy);
    }
    _free_layer(&l);
    if(!ok) return FALSE;
  }

  // the sharp part
  DT_OMP_FOR()
  for(int y = 0; y < roi_out->height; y++)
    for(int x = 0; x < roi_out->width; x++)
    {
      const float *const px = in + 4 * ((size_t)(y + oy) * width + x + ox);
      float *const o = out + 4 * ((size_t)y * roi_out->width + x);
      const float a = CLIP(1.0f - CLIP(px[3]) * (layers - 1));
      for_three_channels(c) o[c] = o[c] * (1.0f - a) + px[c] * a;
    }
  return TRUE;
}

#if 0

// This crashes on the FFT step - not sure why and no time to investigate opaque libs now
// FFT convolution should be faster for large blurs because it is o(N log2(N))
// where N is the width of the kernel
// TODO

static void process_fft(struct dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece,
                        const void *const restrict ivoid, void *const restrict ovoid,
                        const dt_iop_roi_t *const roi_in, const dt_iop_roi_t *const roi_out)
{
  dt_iop_blurs_params_t *p = piece->data;
  const float scale = piece->iscale / roi_in->scale;

  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;

  const float *const restrict in = __builtin_assume_aligned(ivoid, 64);
  //float *const restrict out = __builtin_assume_aligned(ovoid, 64);

  // FFT needs odd buffer sizes, so fix that here
  const int is_width_even = (roi_in->width % 2 == 0);
  const int is_height_even = (roi_in->height % 2 == 0);
  const size_t padded_width = roi_in->width + 1 * is_width_even;
  const size_t padded_height = roi_in->height + 1 * is_height_even;

  float *const restrict padded_in = dt_alloc_align_float(padded_width * padded_height * 4);
  float *const restrict padded_out = dt_alloc_align_float(padded_width * padded_height * 4);
  if(!padded_in || !padded_out)
  {
    dt_print(DT_DEBUG_ALWAYS,"[blurs] out of memory, skipping process_fft");
    goto cleanup;
  }

  // Write the image in the padded buffer
  DT_OMP_FOR_SIMD(aligned(in, padded_in:64))
  for(size_t i = 0; i < roi_in->height; i++)
    for(size_t j = 0; j < roi_in->width; j++)
    {
      const size_t index_in = (i * roi_in->width + j) * 4;
      const size_t index_out = (i * padded_width + j) * 4;
      for_four_channels(c, aligned(in, padded_in : 64)) padded_in[index_out + c] = in[index_in + c];
    }

  // Write the padding if needed
  if(padded_width > roi_in->width)
  {
  DT_OMP_FOR_SIMD(aligned(in, padded_in:64))
  for(size_t i = 0; i < roi_in->height; i++)
    {
      const size_t index_in = (i * (roi_in->width - 1)) * 4;
      const size_t index_out = (i * (padded_width - 1)) * 4;
      for_four_channels(c, aligned(in, padded_in : 64)) padded_in[index_out + c] = in[index_in + c];
    }
  }

  if(padded_height > roi_in->height)
  {
  DT_OMP_FOR_SIMD(aligned(in, padded_in:64))
  for(size_t j = 0; j < roi_in->width; j++)
    {
      const size_t index_in = ((roi_in->height - 1) * roi_in->width + j) * 4;
      const size_t index_out = ((padded_height - 1) * padded_width + j) * 4;
      for_four_channels(c, aligned(in, padded_in : 64)) padded_in[index_out + c] = in[index_in + c];
    }
  }

  // Init the blur kernel
  const size_t radius = MAX(roundf(p->radius / scale), 1);
  const size_t kernel_width = 2 * radius + 1;

  float *const restrict kernel = dt_alloc_align_float(kernel_width * kernel_width);
  build_pixel_kernel(kernel, kernel_width, kernel_width, p);

  // Convert to padded kernel - copy kernel in the center
  float *const restrict padded_kernel = dt_alloc_align_float(padded_width * padded_height);
  const size_t offset_i = (padded_height - 1) / 2 - (kernel_width - 1) / 2;
  const size_t offset_j = (padded_width - 1) / 2 - (kernel_width - 1) / 2;
  const size_t i_reach = offset_i + kernel_width;
  const size_t j_reach = offset_j + kernel_width;

  DT_OMP_FOR_SIMD(aligned(kernel, padded_kernel:64))
  for(size_t i = 0; i < padded_width; i++)
    for(size_t j = 0; j < padded_width; j++)
    {
      const size_t padded_idx = (i * padded_width) + j;

      if(i >= offset_i && i < i_reach && j >= offset_j && j < j_reach)
      {
        const size_t i_kern = i - offset_i;
        const size_t j_kern = j - offset_j;
        const size_t kern_idx = i_kern * kernel_width + j_kern;
        padded_kernel[padded_idx] = kernel[kern_idx];
      }
      else
        padded_kernel[padded_idx] = 0.f;
    }

  // Init the FFT transforms
  int threads = fftw_init_threads();
  fftw_plan_with_nthreads(threads);

  // TODO: things go well until this point

  // Plan the dimensions of the FFT
  // notice we use fftwf prefix to use the float 32 variant of fftw
  int rank = 2;     /* 2D FFT */
  int n[2] = { padded_width, padded_height };
  int howmany = 4; /* 4 channels : RGBa */
  int idist = 1;   /* channels are distanced by one float in memory */
  int odist = 1;   /* channels are distanced by one float in memory */
  int istride = 4; /* array is not contiguous in memory */
  int ostride = 4; /* array is not contiguous in memory */
  int *inembed = n;
  int *onembed = n;

  fftwf_complex *const restrict kernel_fft = fftwf_alloc_complex(padded_height * padded_height * 4);
  fftwf_complex *const restrict image_fft = fftwf_alloc_complex(padded_height * padded_height * 4);

  // FFT convert the kernel
  fftwf_plan kernel_plan = fftwf_plan_many_dft_r2c(rank, n, howmany,
                                 padded_kernel, inembed,
                                 istride, idist,
                                 kernel_fft, onembed,
                                 ostride, odist,
                                 FFTW_ESTIMATE);
  fftwf_execute(kernel_plan);

  // Clean FFT
  fftwf_destroy_plan(kernel_plan);
  fftwf_free(kernel_fft);
  fftwf_free(image_fft);
  fftw_cleanup_threads();

  dt_free_align(kernel);
  dt_free_align(padded_kernel);
cleanup:
  dt_free_align(padded_in);
  dt_free_align(padded_out);
}
#endif

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const restrict ivoid,
             void *const restrict ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  dt_iop_blurs_params_t *p = piece->data;
  const float scale = fmaxf(piece->iscale / roi_in->scale, 1.f);

  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;

  const float *const restrict in = DT_IS_ALIGNED(ivoid);
  float *const restrict out = DT_IS_ALIGNED(ovoid);

  const int radius = MAX(roundf(p->radius / scale), 2);

  if(piece->input_mask && dt_develop_blend_mask_sets_strength(self, piece))
  {
    if(!_blur_by_mask(p, in, out, roi_in, roi_out, radius))
      dt_iop_copy_image_roi(ovoid, ivoid, 4, roi_in, roi_out);
    return;
  }

  // ── Gaussian fast path: IIR separable filter, O(n) regardless of radius ──
  if(p->type == DT_BLUR_GAUSSIAN)
  {
    // sigma matched to the original expf(-4*(d/radius)²) kernel shape
    const float sigma = (float)(radius - 1) / (2.0f * sqrtf(2.0f));
    const float range = 1.0e9f;
    const dt_aligned_pixel_t maxv = { range, range, range, range };
    const dt_aligned_pixel_t minv = { -range, -range, -range, -range };

    dt_gaussian_t *g =
      dt_gaussian_init(roi_in->width, roi_in->height, 4, maxv, minv, sigma, DT_IOP_GAUSSIAN_ZERO);
    if(g)
    {
      dt_gaussian_blur_4c(g, in, out);
      dt_gaussian_free(g);
    }
    else
    {
      dt_iop_copy_image_roi(ovoid, ivoid, 4, roi_in, roi_out);
    }

    // dt_gaussian_blur_4c also blurs alpha; restore original pipeline mask
    const size_t npix = (size_t)roi_out->width * roi_out->height;
    DT_OMP_FOR_SIMD(aligned(in, out : 64))
    for(size_t k = 0; k < npix; k++)
      out[k * 4 + 3] = in[k * 4 + 3];
  }
  else
  {

    // ── Lens / motion: sparse spatial convolution ──
    //
    // With tiling_callback declaring overlap = radius, the pipeline provides
    // roi_in with a halo of (at least) radius pixels on each side.
    // ox/oy are the position of roi_out's origin within the roi_in buffer.
    const int in_width = roi_in->width;
    const int in_height = roi_in->height;
    const int ox = roi_out->x - roi_in->x; // >= 0
    const int oy = roi_out->y - roi_in->y; // >= 0

    const size_t kernel_width = 2 * radius + 1;
    const size_t max_entries = kernel_width * kernel_width;

    float *const restrict kernel = dt_alloc_align_float(max_entries);
    ptrdiff_t *const restrict offsets = dt_alloc_aligned(max_entries * sizeof(ptrdiff_t));
    float *const restrict values = dt_alloc_align_float(max_entries);

    if(!kernel || !offsets || !values)
    {
      dt_free_align(kernel);
      dt_free_align(offsets);
      dt_free_align(values);
      dt_iop_copy_image_roi(ovoid, ivoid, 4, roi_in, roi_out);
    }
    else
    {

      _build_pixel_kernel(kernel, kernel_width, kernel_width, p);

      // Build sparse list: pixel-offset (in floats) from center, for the interior
      // fast path where no clamping is needed.
      int n_nonzero = 0;
      for(int l = -radius; l <= radius; l++)
        for(int m = -radius; m <= radius; m++)
        {
          const float k = kernel[(l + radius) * kernel_width + (m + radius)];
          if(k > 1e-6f)
          {
            offsets[n_nonzero] = ((ptrdiff_t)l * in_width + m) * 4;
            values[n_nonzero] = k;
            n_nonzero++;
          }
        }

      DT_OMP_FOR(collapse(2))
      for(int i = 0; i < roi_out->height; i++)
        for(int j = 0; j < roi_out->width; j++)
        {
          const size_t idx_out = ((size_t)i * roi_out->width + j) * 4;
          float DT_ALIGNED_PIXEL acc[4] = { 0.f };

          // Position of this output pixel inside the roi_in buffer
          const int ci = i + oy;
          const int cj = j + ox;

          if(ci >= radius && cj >= radius && ci < in_height - radius && cj < in_width - radius)
          {
            // Interior: all neighbours are within roi_in — no clamping needed
            const float *in_center = in + ((size_t)ci * in_width + cj) * 4;
            for(int s = 0; s < n_nonzero; s++)
            {
              const float *p_src = in_center + offsets[s];
              const float w = values[s];
              acc[0] += w * p_src[0];
              acc[1] += w * p_src[1];
              acc[2] += w * p_src[2];
              acc[3] += w * p_src[3];
            }
          }
          else
          {
            // Edge: clamp neighbours to roi_in bounds
            for(int l = -radius; l <= radius; l++)
              for(int m = -radius; m <= radius; m++)
              {
                const float k = kernel[(l + radius) * kernel_width + (m + radius)];
                if(k > 1e-6f)
                {
                  const int ii = CLAMP(ci + l, 0, in_height - 1);
                  const int jj = CLAMP(cj + m, 0, in_width - 1);
                  const float *p_src = in + ((size_t)ii * in_width + jj) * 4;
                  acc[0] += k * p_src[0];
                  acc[1] += k * p_src[1];
                  acc[2] += k * p_src[2];
                  acc[3] += k * p_src[3];
                }
              }
          }

          out[idx_out + 0] = acc[0];
          out[idx_out + 1] = acc[1];
          out[idx_out + 2] = acc[2];
          // preserve original alpha (pipeline mask)
          out[idx_out + 3] = in[((size_t)ci * in_width + cj) * 4 + 3];
        }

      dt_free_align(kernel);
      dt_free_align(offsets);
      dt_free_align(values);
    }
  }
}


#if HAVE_OPENCL
int process_cl(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece, cl_mem dev_in, cl_mem dev_out,
               const dt_iop_roi_t *const roi_in, const dt_iop_roi_t *const roi_out)
{
  dt_iop_blurs_params_t *p = piece->data;
  const dt_iop_blurs_global_data_t *const gd = self->global_data;

  cl_int err = DT_OPENCL_SYSMEM_ALLOCATION;
  const int devid = piece->pipe->devid;
  const int width = roi_out->width;
  const int height = roi_out->height;

  const float scale = fmaxf(piece->iscale / roi_in->scale, 1.f);
  const int radius = MAX(roundf(p->radius / scale), 2);

  // ── Gaussian fast path: IIR separable filter ──
  if(p->type == DT_BLUR_GAUSSIAN)
  {
    const float sigma = (float)(radius - 1) / (2.0f * sqrtf(2.0f));
    const float range = 1.0e9f;
    const dt_aligned_pixel_t maxv = { range, range, range, range };
    const dt_aligned_pixel_t minv = { -range, -range, -range, -range };

    cl_mem dev_blurred = dt_opencl_alloc_device(devid, width, height, sizeof(float) * 4);
    dt_gaussian_cl_t *g =
      dt_gaussian_init_cl(devid, width, height, 4, maxv, minv, sigma, DT_IOP_GAUSSIAN_ZERO);
    if(dev_blurred && g)
    {
      err = dt_gaussian_blur_cl(g, dev_in, dev_blurred);
      if(err == CL_SUCCESS)
        err = dt_opencl_enqueue_kernel_2d_args(devid,
                                               gd->kernel_blurs_restore_alpha,
                                               width,
                                               height,
                                               CLARG(dev_in),
                                               CLARG(dev_blurred),
                                               CLARG(dev_out),
                                               CLARG(width),
                                               CLARG(height));
    }
    dt_gaussian_free_cl(g);
    dt_opencl_release_mem_object(dev_blurred);
    return err;
  }

  // ── Lens / motion: sparse convolution ──
  const size_t kernel_width = 2 * radius + 1;
  const size_t max_entries = kernel_width * kernel_width;

  float *const restrict kernel = dt_alloc_align_float(max_entries);
  int *const restrict offsets_x = dt_alloc_aligned(max_entries * sizeof(int));
  int *const restrict offsets_y = dt_alloc_aligned(max_entries * sizeof(int));
  float *const restrict values = dt_alloc_align_float(max_entries);

  cl_mem dev_offsets_x = NULL;
  cl_mem dev_offsets_y = NULL;
  cl_mem dev_values = NULL;
  cl_mem dev_kernel = NULL;

  if(!kernel || !offsets_x || !offsets_y || !values)
    goto cleanup_cl;

  _build_pixel_kernel(kernel, kernel_width, kernel_width, p);

  // Build sparse list
  int n_nonzero = 0;
  for(int l = -radius; l <= radius; l++)
    for(int m = -radius; m <= radius; m++)
    {
      const float k = kernel[(l + radius) * kernel_width + (m + radius)];
      if(k > 1e-6f)
      {
        offsets_x[n_nonzero] = m;
        offsets_y[n_nonzero] = l;
        values[n_nonzero] = k;
        n_nonzero++;
      }
    }

  // Try sparse path first; fall back to dense if allocation fails
  dev_offsets_x = dt_opencl_copy_host_to_device_constant(devid, n_nonzero * sizeof(int), offsets_x);
  dev_offsets_y = dt_opencl_copy_host_to_device_constant(devid, n_nonzero * sizeof(int), offsets_y);
  dev_values = dt_opencl_copy_host_to_device_constant(devid, n_nonzero * sizeof(float), values);

  if(dev_offsets_x && dev_offsets_y && dev_values)
  {
    err = dt_opencl_enqueue_kernel_2d_args(devid,
                                           gd->kernel_blurs_convolve_sparse,
                                           width,
                                           height,
                                           CLARG(dev_in),
                                           CLARG(dev_offsets_x),
                                           CLARG(dev_offsets_y),
                                           CLARG(dev_values),
                                           CLARG(dev_out),
                                           CLARG(width),
                                           CLARG(height),
                                           CLARG(n_nonzero));
  }
  else
  {
    // Dense fallback: kernel as read-only buffer (L2-cacheable on GPU)
    dev_kernel = dt_opencl_copy_host_to_device_constant(devid, max_entries * sizeof(float), kernel);
    if(dev_kernel)
    {
      const int kw = (int)kernel_width;
      err = dt_opencl_enqueue_kernel_2d_args(devid,
                                             gd->kernel_blurs_convolve,
                                             width,
                                             height,
                                             CLARG(dev_in),
                                             CLARG(dev_kernel),
                                             CLARG(dev_out),
                                             CLARG(width),
                                             CLARG(height),
                                             CLARG(radius),
                                             CLARG(kw));
    }
  }

cleanup_cl:
  dt_free_align(kernel);
  dt_free_align(offsets_x);
  dt_free_align(offsets_y);
  dt_free_align(values);
  dt_opencl_release_mem_object(dev_offsets_x);
  dt_opencl_release_mem_object(dev_offsets_y);
  dt_opencl_release_mem_object(dev_values);
  dt_opencl_release_mem_object(dev_kernel);
  return err;
}

void init_global(dt_iop_module_so_t *self)
{
  const int program = 34; // blurs.cl
  dt_iop_blurs_global_data_t *gd = malloc(sizeof(dt_iop_blurs_global_data_t));
  self->data = gd;
  gd->kernel_blurs_convolve = dt_opencl_create_kernel(program, "convolve");
  gd->kernel_blurs_convolve_sparse = dt_opencl_create_kernel(program, "convolve_sparse");
  gd->kernel_blurs_restore_alpha = dt_opencl_create_kernel(program, "restore_alpha");
}


void cleanup_global(dt_iop_module_so_t *self)
{
  const dt_iop_blurs_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_blurs_convolve);
  dt_opencl_free_kernel(gd->kernel_blurs_convolve_sparse);
  dt_opencl_free_kernel(gd->kernel_blurs_restore_alpha);
  free(self->data);
  self->data = NULL;
}
#endif


void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  const dt_iop_blurs_params_t *p = self->params;
  const dt_iop_blurs_gui_data_t *g = self->gui_data;

  if(!w || w == g->type)
  {
    if(p->type == DT_BLUR_LENS)
    {
      gtk_widget_hide(g->angle);
      gtk_widget_hide(g->curvature);
      gtk_widget_hide(g->offset);

      gtk_widget_show(g->blades);
      gtk_widget_show(g->concavity);
      gtk_widget_show(g->rotation);
      gtk_widget_show(g->linearity);
    }
    else if(p->type == DT_BLUR_MOTION)
    {
      gtk_widget_show(g->angle);
      gtk_widget_show(g->curvature);
      gtk_widget_show(g->offset);

      gtk_widget_hide(g->blades);
      gtk_widget_hide(g->concavity);
      gtk_widget_hide(g->rotation);
      gtk_widget_hide(g->linearity);
    }
    else if(p->type == DT_BLUR_GAUSSIAN)
    {
      gtk_widget_hide(g->angle);
      gtk_widget_hide(g->curvature);
      gtk_widget_hide(g->offset);

      gtk_widget_hide(g->blades);
      gtk_widget_hide(g->concavity);
      gtk_widget_hide(g->rotation);
      gtk_widget_hide(g->linearity);
    }
  }

  // update kernel view
  if(g->img_cached)
  {
    _build_gui_kernel(g->img, g->img_width, g->img_width, p);
    gtk_widget_queue_draw(GTK_WIDGET(g->area));
  }
}

static gboolean _dt_iop_tonecurve_draw(GtkWidget *widget, cairo_t *crf, const dt_iop_module_t *self)
{
  dt_iop_blurs_gui_data_t *g = self->gui_data;
  const dt_iop_blurs_params_t *p = self->params;

  GtkAllocation allocation;
  GtkStyleContext *context = gtk_widget_get_style_context(widget);
  gtk_widget_get_allocation(widget, &allocation);
  gtk_render_background(context, crf, 0, 0, allocation.width, allocation.height);

  if(allocation.width != g->img_width)
  {
    // Widget size changed, flush the cache buffer and restart
    g->img_cached = FALSE;
    if(g->img) dt_free_align(g->img);
  }

  if(!g->img_cached)
  {
    g->img = dt_alloc_align_type(unsigned char, 4 * allocation.width * allocation.width);
    g->img_width = allocation.width;
    g->img_cached = TRUE;
    _build_gui_kernel(g->img, g->img_width, g->img_width, p);

    // Note: if params change, we silently recompute the img in the buffer
    // no need to flush the cache. Flush only if buffer size changes,
    // aka GUI widget gets resized.
  }

  // Paint the kernel
  const int stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, g->img_width);
  cairo_surface_t *cst = cairo_image_surface_create_for_data(g->img, CAIRO_FORMAT_ARGB32,
                            g->img_width, g->img_width, stride);

  cairo_set_source_surface(crf, cst, 0, 0);
  cairo_paint(crf);
  cairo_surface_destroy(cst);
  return TRUE;
}

void gui_update(dt_iop_module_t *self)
{
// FIXME check why needed
  gui_changed(self, NULL, NULL);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_blurs_gui_data_t *g = IOP_GUI_ALLOC(blurs);

  // Image buffer to store the kernel look
  // Don't recompute it in the drawing function, only when a param is changed
  // then serve it from cache to the drawing function.
  g->img_cached = FALSE;
  g->img = NULL;
  g->img_width = 0.f;

  g->area = GTK_DRAWING_AREA(dtgtk_drawing_area_new_with_height(0));
  g_signal_connect(G_OBJECT(g->area), "draw", G_CALLBACK(_dt_iop_tonecurve_draw), self);
  self->widget = dt_gui_vbox(g->area);

  g->radius = dt_bauhaus_slider_from_params(self, "radius");
  dt_bauhaus_slider_set_format(g->radius, " px");

  // The current implementation's run time is proportional to the square of
  // the blur radius. Let's soft-limit it to protect users from unacceptably
  // long processing times for the full image (like when exporting), which
  // many users perceive as a hang.
  // NOTE: This is just quick damage control. The correct solution is to
  // replace the bad implementation with a more efficient one.
  dt_bauhaus_slider_set_soft_max(g->radius, 64);

  g->type = dt_bauhaus_combobox_from_params(self, "type");

  g->blades = dt_bauhaus_slider_from_params(self, "blades");
  g->concavity = dt_bauhaus_slider_from_params(self, "concavity");
  g->linearity = dt_bauhaus_slider_from_params(self, "linearity");

  g->rotation = dt_bauhaus_slider_from_params(self, "rotation");
  dt_bauhaus_slider_set_factor(g->rotation, RAD_2_DEG);
  dt_bauhaus_slider_set_format(g->rotation, "°");

  g->angle = dt_bauhaus_slider_from_params(self, "angle");
  dt_bauhaus_slider_set_factor(g->angle, -RAD_2_DEG);
  dt_bauhaus_slider_set_format(g->angle, "°");

  g->curvature = dt_bauhaus_slider_from_params(self, "curvature");
  g->offset = dt_bauhaus_slider_from_params(self, "offset");

  // add the tooltips
  gtk_widget_set_tooltip_markup(g->radius, _("size of the blur in pixels\n"
                                             "<b>caution</b>: doubling the radius quadruples the run-time!"));
  gtk_widget_set_tooltip_text(g->concavity, _("shifts towards a star shape as value approaches blades-1"));
  gtk_widget_set_tooltip_text(g->linearity,
                              _("adjust straightness of edges from 0=perfect circle\nto 1=completely straight"));
  gtk_widget_set_tooltip_text(g->rotation, _("set amount by which to rotate shape around its center"));

  gtk_widget_set_tooltip_text(g->angle, _("orientation of the motion's path"));
  gtk_widget_set_tooltip_text(g->curvature, _("amount to curve the motion relative\nto its overall orientation"));
  gtk_widget_set_tooltip_text(g->offset, _("select which portion of the path to use,\n"
                                           "allowing the path to become asymmetric"));
}

void gui_cleanup(dt_iop_module_t *self)
{
  const dt_iop_blurs_gui_data_t *g = self->gui_data;
  if(g->img) dt_free_align(g->img);
}


// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on

