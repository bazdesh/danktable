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
#include "common/imagebuf.h"
#include "develop/blend.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "iop/blur_layers.h"
#include "iop/iop_api.h"

#include <float.h>
#include <gtk/gtk.h>
#include <math.h>
#include <stdlib.h>

// Out of focus light as a real lens draws it. A lens turns each point that is
// out of focus into a picture of its opening. That picture is made here by
// sending rays through a model of the opening and looking where they land, for
// every part of the frame, as it changes from the middle to the corners. Then
// each point of the photo is spread out in the shape of its part of the frame

DT_MODULE_INTROSPECTION(1, dt_iop_bokeh_params_t)

typedef struct dt_iop_bokeh_params_t
{
  float size;        // $MIN: 0.05 $MAX: 5.0 $DEFAULT: 1.0 $DESCRIPTION: "size"
  float spherical;   // $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "spherical aberration"
  float cats_eye;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.3 $DESCRIPTION: "cat's eye"
  float astigmatism; // $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "astigmatism"
  float squeeze;     // $MIN: 1.0 $MAX: 2.0 $DEFAULT: 1.0 $DESCRIPTION: "anamorphic squeeze"
  int blades;        // $MIN: 3 $MAX: 15 $DEFAULT: 7 $DESCRIPTION: "blades"
  float roundness;   // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 1.0 $DESCRIPTION: "roundness"
  float rotation;    // $MIN: 0.0 $MAX: 120.0 $DEFAULT: 0.0 $DESCRIPTION: "rotation"
  float boost;       // $MIN: 0.0 $MAX: 8.0 $DEFAULT: 0.0 $DESCRIPTION: "light boost"
  float threshold;   // $MIN: -4.0 $MAX: 6.0 $DEFAULT: 0.0 $DESCRIPTION: "threshold"
} dt_iop_bokeh_params_t;

typedef dt_iop_bokeh_params_t dt_iop_bokeh_data_t;

typedef struct dt_iop_bokeh_gui_data_t
{
  GtkWidget *size, *spherical, *cats_eye, *astigmatism, *squeeze;
  GtkWidget *blades, *roundness, *rotation;
  GtkWidget *boost, *threshold;
} dt_iop_bokeh_gui_data_t;

#define BOKEH_RADIUS 32      // larger ones are worked out on a smaller picture
#define BOKEH_RADIUS_NEAR 12 // the same for the layers in between, which show less
#define BOKEH_ASTIGMATISM 0.6f // how far it stretches the corners at 100%
#define BOKEH_CATS_EYE 1.1f    // how far the barrel cuts in there at 100%
#define BOKEH_PARTS 24       // of the frame's long side, each with its own shape

const char *name()
{
  return _("bokeh");
}

const char *aliases()
{
  return _("blur|lens|depth of field|anamorphic|swirly|soap bubble");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("blur the background like a real lens, with the look of its out of focus lights"),
     _("creative"), _("linear, RGB, scene-referred"), _("linear, RGB"),
     _("linear, RGB, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_ALLOW_TILING
         | IOP_FLAGS_MASK_STRENGTH | IOP_FLAGS_MASK_STRENGTH_ON | IOP_FLAGS_MASK_SIDES;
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

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, self->params_size);
}

// radius of the largest disc in pixels
static float _radius(const dt_iop_bokeh_data_t *d,
                     const dt_dev_pixelpipe_iop_t *piece,
                     const float scale)
{
  return MAX(1.0f, 0.005f * d->size * MAX(piece->buf_in.width, piece->buf_in.height) * scale);
}

// how much farther than its radius a disc can reach
static float _stretch(const dt_iop_bokeh_data_t *d)
{
  return sqrtf(d->squeeze) * (1.0f + BOKEH_ASTIGMATISM * fabsf(d->astigmatism));
}

static int _extent(const dt_iop_bokeh_data_t *d,
                   const dt_dev_pixelpipe_iop_t *piece,
                   const float scale)
{
  const float r = _radius(d, piece, scale);
  return (int)ceilf(r * _stretch(d) + 4.0f * MAX(1.0f, ceilf(r / BOKEH_RADIUS_NEAR)));
}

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
  const dt_iop_bokeh_data_t *d = piece->data;
  if(!d) return;

  // lights outside of the view reach into it
  const int pad = _extent(d, piece, roi_out->scale);
  const int width = (int)roundf(piece->buf_in.width * roi_out->scale);
  const int height = (int)roundf(piece->buf_in.height * roi_out->scale);
  const int x0 = MAX(roi_out->x - pad, 0);
  const int y0 = MAX(roi_out->y - pad, 0);
  const int x1 = MAX(MIN(roi_out->x + roi_out->width + pad, width), roi_out->x + roi_out->width);
  const int y1 =
    MAX(MIN(roi_out->y + roi_out->height + pad, height), roi_out->y + roi_out->height);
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
  // the last three only if something is in front of the sharp part
  tiling->factor = 8.0f;
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 2 * _extent(piece->data, piece, roi_in->scale);
  tiling->align = 1;
}

// ---- the shape of a point ----

// send rays through the opening and see where they land. x and y tell the
// place in the frame: 0 in the middle, a length of 1 in the corners. The
// shape is written into the middle of a square of 2 * reach + 1 pixels
static void _trace_shape(const dt_iop_bokeh_data_t *d,
                         const float radius,
                         const float x,
                         const float y,
                         const int reach,
                         float *const restrict shape)
{
  const int side = 2 * reach + 1;
  memset(shape, 0, sizeof(float) * side * side);

  const int rays = MAX(24, (int)ceilf(6.0f * radius));
  const float away = hypotf(x, y);
  const float ex = away > 1e-6f ? x / away : 1.0f, ey = away > 1e-6f ? y / away : 0.0f;
  // outer rays meet nearer or farther away than inner ones. Below zero they
  // pile up at the rim, at -1/3 all of the outermost ones on a thin line
  const float s = d->spherical < 0.0f ? d->spherical / 3.0f : 1.5f * d->spherical;
  const float norm = 1.0f / (1.0f + s);
  // out of the middle, the barrel hides part of the opening
  const float cut = BOKEH_CATS_EYE * d->cats_eye;
  const float along = radius * norm * (1.0f - BOKEH_ASTIGMATISM * d->astigmatism * away);
  const float across = radius * norm * (1.0f + BOKEH_ASTIGMATISM * d->astigmatism * away);
  const float wide = 1.0f / sqrtf(d->squeeze), tall = sqrtf(d->squeeze);
  const float turn = d->rotation * M_PI_F / 180.0f;
  const float wedge = 2.0f * M_PI_F / d->blades;

  float sum = 0.0f;
  for(int j = 0; j < rays; j++)
    for(int i = 0; i < rays; i++)
    {
      const float u = (2.0f * i + 1.0f) / rays - 1.0f;
      const float v = (2.0f * j + 1.0f) / rays - 1.0f;
      const float r = hypotf(u, v);
      float edge = 1.0f;
      if(d->roundness < 1.0f)
      {
        float a = fmodf(atan2f(v, u) + turn + 4.0f * M_PI_F, wedge) - 0.5f * wedge;
        a = cosf(0.5f * wedge) / cosf(a);
        edge = a + (1.0f - a) * d->roundness;
      }
      float w = CLIP((edge - r) * 0.5f * rays + 0.5f);
      if(cut > 0.0f)
        w *= CLIP((1.0f - hypotf(u + x * cut, v + y * cut)) * 0.5f * rays + 0.5f);
      if(w <= 0.0f) continue;

      const float g = 1.0f + s * r * r;
      const float ra = (u * ex + v * ey) * g * along;
      const float ta = (v * ex - u * ey) * g * across;
      const float px = CLAMP((ra * ex - ta * ey) * wide + reach, 0.0f, side - 1.001f);
      const float py = CLAMP((ra * ey + ta * ex) * tall + reach, 0.0f, side - 1.001f);
      const int ix = (int)px, iy = (int)py;
      const float fx = px - ix, fy = py - iy;
      float *const to = shape + (size_t)iy * side + ix;
      to[0] += w * (1.0f - fx) * (1.0f - fy);
      to[1] += w * fx * (1.0f - fy);
      to[side] += w * (1.0f - fx) * fy;
      to[side + 1] += w * fx * fy;
      sum += w;
    }
  if(sum > 0.0f)
    for(int k = 0; k < side * side; k++) shape[k] /= sum;
  else
    shape[(size_t)reach * side + reach] = 1.0f;
}

// ---- Fourier transform of a square of n x n numbers, n a power of two ----
//
// spreading thousands of points in the same shape is a multiplication there.
// Forward leaves the rows and columns swapped and out of order, and backward
// takes them so, which is all a multiplication needs

typedef struct _fft_t
{
  int n;
  float *cosine, *sine;
} _fft_t;

static inline void _transpose(float *const restrict a, const int n)
{
  const int b = 16;
  for(int jj = 0; jj < n; jj += b)
    for(int ii = jj; ii < n; ii += b)
      for(int j = jj; j < jj + b; j++)
        for(int i = MAX(ii, j + 1); i < ii + b; i++)
        {
          const float t = a[j * n + i];
          a[j * n + i] = a[i * n + j];
          a[i * n + j] = t;
        }
}

static void _columns_forward(const _fft_t *f, float *const restrict re, float *const restrict im)
{
  const int n = f->n;
  for(int len = n; len >= 2; len /= 2)
    for(int start = 0; start < n; start += len)
      for(int j = 0; j < len / 2; j++)
      {
        const float c = f->cosine[j * (n / len)], s = -f->sine[j * (n / len)];
        float *const restrict ar = re + (size_t)(start + j) * n;
        float *const restrict ai = im + (size_t)(start + j) * n;
        float *const restrict br = ar + (size_t)len / 2 * n;
        float *const restrict bi = ai + (size_t)len / 2 * n;
        DT_OMP_SIMD()
        for(int i = 0; i < n; i++)
        {
          const float xr = ar[i] - br[i], xi = ai[i] - bi[i];
          ar[i] += br[i];
          ai[i] += bi[i];
          br[i] = xr * c - xi * s;
          bi[i] = xr * s + xi * c;
        }
      }
}

static void _columns_backward(const _fft_t *f, float *const restrict re, float *const restrict im)
{
  const int n = f->n;
  for(int len = 2; len <= n; len *= 2)
    for(int start = 0; start < n; start += len)
      for(int j = 0; j < len / 2; j++)
      {
        const float c = f->cosine[j * (n / len)], s = f->sine[j * (n / len)];
        float *const restrict ar = re + (size_t)(start + j) * n;
        float *const restrict ai = im + (size_t)(start + j) * n;
        float *const restrict br = ar + (size_t)len / 2 * n;
        float *const restrict bi = ai + (size_t)len / 2 * n;
        DT_OMP_SIMD()
        for(int i = 0; i < n; i++)
        {
          const float xr = br[i] * c - bi[i] * s, xi = br[i] * s + bi[i] * c;
          br[i] = ar[i] - xr;
          bi[i] = ai[i] - xi;
          ar[i] += xr;
          ai[i] += xi;
        }
      }
}

static void _forward(const _fft_t *f, float *const restrict re, float *const restrict im)
{
  _columns_forward(f, re, im);
  _transpose(re, f->n);
  _transpose(im, f->n);
  _columns_forward(f, re, im);
}

static void _backward(const _fft_t *f, float *const restrict re, float *const restrict im)
{
  _columns_backward(f, re, im);
  _transpose(re, f->n);
  _transpose(im, f->n);
  _columns_backward(f, re, im);
}

// ---- spread a layer ----

typedef struct _place_t
{
  float x0, y0; // the layer's first pixel in the frame, 0 in the middle
  float step;   // to the next one
  int column, row; // the first pixel, counted from the frame's corner
} _place_t;

static gboolean _spread_layer(dt_blur_layer_t *l,
                              const dt_iop_bokeh_data_t *d,
                              const float radius,
                              const _place_t *place,
                              const gboolean single)
{
  const int w = l->width, h = l->height;
  const float r = radius / l->shrink;
  const int reach = (int)ceilf(r * _stretch(d)) + 2;
  const gboolean varies = d->cats_eye > 0.0f || d->astigmatism != 0.0f;

  // parts of the frame, small enough for the shape to change little from one
  // to the next. A point is always spread as a whole, with the shape of its
  // part, so that no seams show
  const int long_side = (int)(2.0f / place->step); // about the frame in layer pixels
  const int most = varies ? MAX(16, long_side / BOKEH_PARTS) : INT_MAX;
  // the size of the squares with the least work for each pixel
  int n = 0, part = 0;
  float least = FLT_MAX;
  for(int size = 32; size <= 2048; size *= 2)
  {
    const int inner = MIN(most, size - 2 * reach);
    if(inner < 8) continue;
    // large ones do not fit into the processor's cache
    const float work = (float)size * size * log2f(size) * (size > 256 ? 1.5f : 1.0f)
                       / ((float)inner * inner);
    if(work < least)
    {
      least = work;
      n = size;
      part = inner;
    }
  }
  if(n == 0) return FALSE;

  // counted from the frame's corner, so that they are the same in any view
  const int off_x = place->column % part, off_y = place->row % part;
  const int cols = (w + off_x + part - 1) / part, rows = (h + off_y + part - 1) / part;
  const size_t nn = (size_t)n * n;
  const int side = 2 * reach + 1;

  float *color = dt_calloc_align_float((size_t)4 * w * h);
  float *solid = single ? NULL : dt_calloc_align_float((size_t)w * h);
  size_t padded, shape_padded;
  float *const buffers = dt_alloc_perthread_float(8 * nn, &padded);
  float *const shapes = dt_alloc_perthread_float((size_t)side * side, &shape_padded);
  float *const common = dt_alloc_align_float(2 * nn);
  _fft_t f = { .n = n, .cosine = g_malloc(sizeof(float) * n), .sine = g_malloc(sizeof(float) * n) };
  uint8_t *const used = g_malloc0((size_t)cols * rows);
  const gboolean ok = color && (single || solid) && buffers && shapes && common;
  if(!ok) goto done;

  for(int i = 0; i < n; i++)
  {
    f.cosine[i] = cosf(2.0f * M_PI_F * i / n);
    f.sine[i] = sinf(2.0f * M_PI_F * i / n);
  }

#define PUT_SHAPE(re, im, shape)                                                         \
  {                                                                                      \
    memset(re, 0, sizeof(float) * nn);                                                   \
    memset(im, 0, sizeof(float) * nn);                                                   \
    for(int j = 0; j < side; j++) memcpy(re + (size_t)j * n, shape + (size_t)j * side,   \
                                         sizeof(float) * side);                          \
    _forward(&f, re, im);                                                                \
  }

  if(!varies)
  {
    _trace_shape(d, r, 0.0f, 0.0f, reach, shapes);
    PUT_SHAPE(common, (common + nn), shapes);
  }

  // a part with nothing of the layer only counts where the layer reaches
  const int around = (2 * reach + part - 1) / part;
  DT_OMP_FOR(collapse(2))
  for(int row = 0; row < rows; row++)
    for(int col = 0; col < cols; col++)
    {
      const int y1 = MIN(h, (row + 1 + around) * part - off_y);
      const int x1 = MIN(w, (col + 1 + around) * part - off_x);
      gboolean any = FALSE;
      for(int y = MAX(0, (row - around) * part - off_y); y < y1 && !any; y++)
        any = l->first[y] < x1 && l->last[y] >= (col - around) * part - off_x;
      used[(size_t)row * cols + col] = any;
    }

  // parts that write to the same place are never worked on at once
  const int apart = (part + 2 * reach + part - 1) / part;
  const float scale = 1.0f / nn;
  for(int pass = 0; pass < apart * apart; pass++)
  {
    DT_OMP_PRAGMA(parallel for default(firstprivate) shared(f) collapse(2) schedule(dynamic, 1))
    for(int row = pass / apart; row < rows; row += apart)
      for(int col = pass % apart; col < cols; col += apart)
      {
        if(!used[(size_t)row * cols + col]) continue;
        const int x0 = col * part - off_x, y0 = row * part - off_y;
        const int x1 = MIN(w, x0 + part), y1 = MIN(h, y0 + part);
        float *const buf = dt_get_perthread(buffers, padded);
        const float *kr = common, *ki = common + nn;
        if(varies)
        {
          float *const shape = dt_get_perthread(shapes, shape_padded);
          const float cx = place->x0 + (x0 + 0.5f * part) * place->step;
          const float cy = place->y0 + (y0 + 0.5f * part) * place->step;
          _trace_shape(d, r, cx, cy, reach, shape);
          float *const re = buf + 6 * nn, *const im = buf + 7 * nn;
          PUT_SHAPE(re, im, shape);
          kr = re;
          ki = im;
        }
        // two channels at a time, as the two halves of complex numbers
        for(int pair = 0; pair < (single ? 2 : 3); pair++)
        {
          float *const restrict re = buf, *const restrict im = buf + nn;
          memset(re, 0, sizeof(float) * nn);
          memset(im, 0, sizeof(float) * nn);
          for(int y = MAX(0, y0); y < y1; y++)
            for(int x = MAX(0, x0); x < x1; x++)
            {
              const size_t from = (size_t)y * w + x;
              const size_t to = (size_t)(y - y0) * n + x - x0;
              if(pair < 2)
              {
                re[to] = l->color[4 * from + 2 * pair];
                im[to] = l->color[4 * from + 2 * pair + 1];
              }
              else
                re[to] = l->solid[from];
            }
          _forward(&f, re, im);
          DT_OMP_SIMD()
          for(size_t k = 0; k < nn; k++)
          {
            const float a = re[k], b = im[k];
            re[k] = (a * kr[k] - b * ki[k]) * scale;
            im[k] = (a * ki[k] + b * kr[k]) * scale;
          }
          _backward(&f, re, im);
          for(int y = MAX(0, y0 - reach); y < MIN(h, y1 + reach); y++)
            for(int x = MAX(0, x0 - reach); x < MIN(w, x1 + reach); x++)
            {
              const size_t to = (size_t)y * w + x;
              const size_t from = (size_t)(y - y0 + reach) * n + x - x0 + reach;
              if(pair < 2)
              {
                color[4 * to + 2 * pair] += re[from];
                color[4 * to + 2 * pair + 1] += im[from];
              }
              else
                solid[to] += re[from];
            }
        }
      }
  }
#undef PUT_SHAPE

  float *swap = l->color;
  l->color = color;
  color = swap;
  if(single)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < (size_t)w * h; k++) l->solid[k] = l->color[4 * k + 3];
  }
  else
  {
    swap = l->solid;
    l->solid = solid;
    solid = swap;
  }

done:
  dt_free_align(color);
  dt_free_align(solid);
  dt_free_align(buffers);
  dt_free_align(shapes);
  dt_free_align(common);
  g_free(f.cosine);
  g_free(f.sine);
  g_free(used);
  return ok;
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

  const dt_iop_bokeh_data_t *d = piece->data;
  const float *const restrict in = DT_IS_ALIGNED((const float *)ivoid);
  float *const restrict out = DT_IS_ALIGNED((float *)ovoid);
  const int ox = roi_out->x - roi_in->x, oy = roi_out->y - roi_in->y;
  const float radius = _radius(d, piece, roi_in->scale);
  const float half_width = 0.5f * piece->buf_in.width * roi_in->scale;
  const float half_height = 0.5f * piece->buf_in.height * roi_in->scale;
  const float corner = hypotf(half_width, half_height);

  // with the mask in the alpha channel, layers of growing size. Else just one
  const gboolean follow = piece->input_mask && dt_develop_blend_mask_sets_strength(self, piece);
  const int layers = follow ? dt_blur_layers((int)roundf(radius)) : 1;

  dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
  gboolean failed = FALSE;
  float *const behind = follow
    ? dt_blur_layers_behind(in, roi_in->width, roi_in->height, roi_in->x, roi_in->y, layers, &failed)
    : NULL;
  const float *const from = behind ? behind : in;

  // from the back to the front: what is behind the sharp part, that part, and
  // what is in front of it
  const int least = follow ? 1 : 0;
  for(int step = 0; step < (behind ? 2 : 1) && !failed; step++)
  {
    for(int n = least; n < layers && !failed; n++)
    {
      const int k = step ? n : layers - 1 - (n - least);
      const float part = follow ? (float)k / (layers - 1) : 1.0f;
      const float r = MAX(0.7f, radius * part);
      const int most = k == layers - 1 ? BOKEH_RADIUS : BOKEH_RADIUS_NEAR;
      const int shrink = MAX(1, (int)ceilf(r / most));
      // the same pixels of the photo go together in any view of it
      const int phase_x = roi_in->x % shrink, phase_y = roi_in->y % shrink;
      const _place_t place = { .x0 = (roi_in->x - phase_x - half_width) / corner,
                               .y0 = (roi_in->y - phase_y - half_height) / corner,
                               .step = shrink / corner,
                               .column = roi_in->x / shrink,
                               .row = roi_in->y / shrink };
      dt_blur_layer_t l = { 0 };
      failed = !dt_blur_layer_alloc(&l, roi_in->width, roi_in->height, shrink, phase_x, phase_y);
      if(!failed
         && dt_blur_layer_cut(&l, step ? in : from, roi_in->width, roi_in->height, k, layers,
                              step == 1, d->boost * part, d->threshold))
      {
        failed = !_spread_layer(&l, d, r, &place, !follow);
        if(!failed) dt_blur_layer_add(&l, out, roi_out, ox, oy);
      }
      dt_blur_layer_free(&l);
    }
    if(follow && step == 0 && !failed)
      dt_blur_layer_add_sharp(from, out, roi_in, roi_out, layers);
  }
  dt_free_align(behind);
  if(failed)
  {
    dt_print(DT_DEBUG_ALWAYS, "[bokeh] out of memory");
    dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
  }
}

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  const dt_iop_bokeh_params_t *p = self->params;
  dt_iop_bokeh_gui_data_t *g = self->gui_data;
  // a round opening has no blades to see, and without boost there is no limit
  gtk_widget_set_sensitive(g->blades, p->roundness < 1.0f);
  gtk_widget_set_sensitive(g->rotation, p->roundness < 1.0f);
  gtk_widget_set_sensitive(g->threshold, p->boost > 0.0f);
}

void gui_update(dt_iop_module_t *self)
{
  gui_changed(self, NULL, NULL);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_bokeh_gui_data_t *g = IOP_GUI_ALLOC(bokeh);
  self->widget = dt_gui_vbox();

  g->size = dt_bauhaus_slider_from_params(self, "size");
  dt_bauhaus_slider_set_format(g->size, "%");
  // it is in percent already
  dt_bauhaus_slider_set_factor(g->size, 1.0f);
  dt_bauhaus_slider_set_digits(g->size, 2);
  gtk_widget_set_tooltip_text
    (g->size,
     _("how large a point gets where the blur is strongest, compared to the long side"
       " of the image.\nadd a depth mask with a long fade to blur only what is far away,"
       " the more the farther"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "lights")));

  g->boost = dt_bauhaus_slider_from_params(self, "boost");
  dt_bauhaus_slider_set_format(g->boost, _(" EV"));
  gtk_widget_set_tooltip_text
    (g->boost,
     _("real lights are much brighter than what the camera can record, and make bright"
       " discs. this gives the brightest parts some of it back, in the blur only"));

  g->threshold = dt_bauhaus_slider_from_params(self, "threshold");
  dt_bauhaus_slider_set_format(g->threshold, _(" EV"));
  gtk_widget_set_tooltip_text
    (g->threshold,
     _("how bright a part has to be for the boost. raise it if a bright sky gets boosted too"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "lens")));

  g->spherical = dt_bauhaus_slider_from_params(self, "spherical");
  dt_bauhaus_slider_set_format(g->spherical, "%");
  gtk_widget_set_tooltip_text
    (g->spherical,
     _("below zero (over-corrected): discs with a bright rim, like soap bubbles.\n"
       "above zero (under-corrected): a bright middle and soft edges, for a creamy blur"));

  g->cats_eye = dt_bauhaus_slider_from_params(self, "cats_eye");
  dt_bauhaus_slider_set_format(g->cats_eye, "%");
  gtk_widget_set_tooltip_text
    (g->cats_eye,
     _("the barrel of a lens cuts into the discs, the more the closer they are to the"
       " corners"));

  g->astigmatism = dt_bauhaus_slider_from_params(self, "astigmatism");
  dt_bauhaus_slider_set_format(g->astigmatism, "%");
  gtk_widget_set_tooltip_text
    (g->astigmatism,
     _("stretches the discs towards the corners. above zero around the middle of the"
       " image, which makes the background swirl together with cat's eye, below zero"
       " away from it"));

  g->squeeze = dt_bauhaus_slider_from_params(self, "squeeze");
  dt_bauhaus_slider_set_format(g->squeeze, "x");
  gtk_widget_set_tooltip_text
    (g->squeeze, _("tall oval discs, like an anamorphic lens with this squeeze makes them"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "aperture")));

  g->roundness = dt_bauhaus_slider_from_params(self, "roundness");
  dt_bauhaus_slider_set_format(g->roundness, "%");
  gtk_widget_set_tooltip_text(g->roundness, _("100% is a wide open lens with round discs,"
                                              " 0% has straight blades"));
  g->blades = dt_bauhaus_slider_from_params(self, "blades");
  gtk_widget_set_tooltip_text(g->blades, _("corners of the discs, if they are not round"));
  g->rotation = dt_bauhaus_slider_from_params(self, "rotation");
  dt_bauhaus_slider_set_format(g->rotation, "°");
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
