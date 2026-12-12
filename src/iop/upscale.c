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

// based on the "resize" module patch shared on the darktable forum,
// cut down to fixed upscale factors and given its own OpenCL kernel file

#include "bauhaus/bauhaus.h"
#include "common/imagebuf.h"
#include "common/math.h"
#include "common/opencl.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <math.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(1, dt_iop_upscale_params_t)

typedef enum dt_iop_upscale_factor_t
{
  DT_IOP_UPSCALE_1_5 = 0, // $DESCRIPTION: "1.5×"
  DT_IOP_UPSCALE_2 = 1,   // $DESCRIPTION: "2×"
  DT_IOP_UPSCALE_3 = 2,   // $DESCRIPTION: "3×"
  DT_IOP_UPSCALE_4 = 3,   // $DESCRIPTION: "4×"
} dt_iop_upscale_factor_t;

// the numbers must stay in step with upscale.cl
typedef enum dt_iop_upscale_method_t
{
  DT_IOP_UPSCALE_BILINEAR = 0, // $DESCRIPTION: "bilinear"
  DT_IOP_UPSCALE_BICUBIC = 1,  // $DESCRIPTION: "bicubic"
  DT_IOP_UPSCALE_LANCZOS2 = 2, // $DESCRIPTION: "lanczos2"
  DT_IOP_UPSCALE_LANCZOS3 = 3, // $DESCRIPTION: "lanczos3"
} dt_iop_upscale_method_t;

typedef struct dt_iop_upscale_params_t
{
  dt_iop_upscale_factor_t factor; // $DEFAULT: DT_IOP_UPSCALE_2 $DESCRIPTION: "factor"
  dt_iop_upscale_method_t method; // $DEFAULT: DT_IOP_UPSCALE_LANCZOS3 $DESCRIPTION: "interpolation"
} dt_iop_upscale_params_t;

typedef dt_iop_upscale_params_t dt_iop_upscale_data_t;

typedef struct dt_iop_upscale_global_data_t
{
  int kernel_upscale;
} dt_iop_upscale_global_data_t;

typedef struct dt_iop_upscale_gui_data_t
{
  GtkWidget *factor;
  GtkWidget *method;
} dt_iop_upscale_gui_data_t;

const char *name()
{
  return C_("modulename", "upscale");
}

const char *aliases()
{
  return _("enlarge|resize|resample|scale");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("make the image larger by a fixed factor\n\n"
       "modules after this one work on the larger image,\n"
       "so grain and similar effects are made at the new size"),
     _("corrective"),
     _("linear or non-linear, RGB, scene-referred"),
     _("linear or non-linear, RGB"),
     _("linear or non-linear, RGB, scene-referred"));
}

int flags()
{
  // not tileable: darktable's tiling assumes a module keeps the pixel count,
  // and this one does not. If the whole picture does not fit the graphics
  // card, darktable runs it on the CPU instead.
  return IOP_FLAGS_ONE_INSTANCE;
}

int default_group()
{
  return IOP_GROUP_TECHNICAL;
}

int operation_tags()
{
  return IOP_TAG_DISTORT;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

// how many input pixels each side the filter reaches
static int _filter_width(const dt_iop_upscale_method_t method)
{
  switch(method)
  {
    case DT_IOP_UPSCALE_BILINEAR: return 1;
    case DT_IOP_UPSCALE_BICUBIC:
    case DT_IOP_UPSCALE_LANCZOS2: return 2;
    case DT_IOP_UPSCALE_LANCZOS3:
    default:                      return 3;
  }
}

// same filters as darktable's interpolation code and as upscale.cl
static float _filter_weight(const dt_iop_upscale_method_t method, const float t)
{
  const float a = fabsf(t);
  switch(method)
  {
    case DT_IOP_UPSCALE_BILINEAR:
      return a < 1.0f ? 1.0f - a : 0.0f;

    case DT_IOP_UPSCALE_BICUBIC:
      if(a <= 1.0f) return ((3.0f * a - 5.0f) * a * a + 2.0f) * 0.5f;
      if(a < 2.0f)  return (a * ((5.0f - a) * a - 8.0f) + 4.0f) * 0.5f;
      return 0.0f;

    case DT_IOP_UPSCALE_LANCZOS2:
    case DT_IOP_UPSCALE_LANCZOS3:
    default:
    {
      const float w = method == DT_IOP_UPSCALE_LANCZOS2 ? 2.0f : 3.0f;
      if(a >= w) return 0.0f;
      if(a < 1e-6f) return 1.0f;
      const float pt = M_PI_F * t;
      return w * sinf(pt) * sinf(pt / w) / (pt * pt);
    }
  }
}

#define UPSCALE_MAX_TAPS 6

// for every output column (or row): the input pixels it reads and their
// weights, edge pixels repeated. Output pixel i sits at input position
// (offset + i) / scale, like in darktable's resampler and in upscale.cl
static void _make_taps(const dt_iop_upscale_method_t method,
                       const int out_len,
                       const int in_len,
                       const int offset,
                       const float scale,
                       int *const idx,
                       float *const wgt)
{
  const int kw = _filter_width(method);
  const int taps = 2 * kw;
  for(int o = 0; o < out_len; o++)
  {
    const float f = (float)(offset + o) / scale;
    const int first = (int)floorf(f) - kw + 1;
    float sum = 0.0f;
    for(int k = 0; k < UPSCALE_MAX_TAPS; k++)
    {
      const float w = k < taps ? _filter_weight(method, (float)(first + k) - f) : 0.0f;
      wgt[o * UPSCALE_MAX_TAPS + k] = w;
      idx[o * UPSCALE_MAX_TAPS + k] = CLAMP(first + k, 0, in_len - 1);
      sum += w;
    }
    const float norm = sum != 0.0f ? 1.0f / sum : 1.0f;
    for(int k = 0; k < UPSCALE_MAX_TAPS; k++)
      wgt[o * UPSCALE_MAX_TAPS + k] *= norm;
  }
}

// two passes, across then down, for images (ch 4) and masks (ch 1)
static void _resample(const dt_iop_upscale_method_t method,
                      const float *const in,
                      float *const out,
                      const int ch,
                      const dt_iop_roi_t *const iroi,
                      const dt_iop_roi_t *const oroi)
{
  const int iw = iroi->width, ih = iroi->height;
  const int ow = oroi->width, oh = oroi->height;

  int *xi = dt_alloc_aligned(sizeof(int) * ow * UPSCALE_MAX_TAPS);
  float *xw = dt_alloc_align_float((size_t)ow * UPSCALE_MAX_TAPS);
  int *yi = dt_alloc_aligned(sizeof(int) * oh * UPSCALE_MAX_TAPS);
  float *yw = dt_alloc_align_float((size_t)oh * UPSCALE_MAX_TAPS);
  float *tmp = dt_alloc_align_float((size_t)ow * ih * ch);
  if(!xi || !xw || !yi || !yw || !tmp)
  {
    memset(out, 0, sizeof(float) * ow * oh * ch);
    goto done;
  }

  _make_taps(method, ow, iw, oroi->x, oroi->scale, xi, xw);
  _make_taps(method, oh, ih, oroi->y, oroi->scale, yi, yw);

  DT_OMP_FOR()
  for(int row = 0; row < ih; row++)
  {
    const float *const line = in + (size_t)row * iw * ch;
    float *const t = tmp + (size_t)row * ow * ch;
    for(int x = 0; x < ow; x++)
    {
      float acc[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
      for(int k = 0; k < UPSCALE_MAX_TAPS; k++)
      {
        const float w = xw[x * UPSCALE_MAX_TAPS + k];
        const float *const px = line + (size_t)xi[x * UPSCALE_MAX_TAPS + k] * ch;
        for(int c = 0; c < ch; c++) acc[c] += w * px[c];
      }
      for(int c = 0; c < ch; c++) t[(size_t)x * ch + c] = acc[c];
    }
  }

  DT_OMP_FOR()
  for(int y = 0; y < oh; y++)
  {
    float *const o = out + (size_t)y * ow * ch;
    for(int x = 0; x < ow * ch; x++)
    {
      float acc = 0.0f;
      for(int k = 0; k < UPSCALE_MAX_TAPS; k++)
        acc += yw[y * UPSCALE_MAX_TAPS + k]
               * tmp[(size_t)yi[y * UPSCALE_MAX_TAPS + k] * ow * ch + x];
      o[x] = acc;
    }
  }

done:
  dt_free_align(xi);
  dt_free_align(xw);
  dt_free_align(yi);
  dt_free_align(yw);
  dt_free_align(tmp);
}

static float _factor(const dt_dev_pixelpipe_iop_t *const piece)
{
  const dt_iop_upscale_data_t *const d = piece->data;
  if(!d) return 1.0f;
  switch(d->factor)
  {
    case DT_IOP_UPSCALE_1_5: return 1.5f;
    case DT_IOP_UPSCALE_3:   return 3.0f;
    case DT_IOP_UPSCALE_4:   return 4.0f;
    case DT_IOP_UPSCALE_2:
    default:                 return 2.0f;
  }
}

void modify_roi_out(dt_iop_module_t *self,
                    dt_dev_pixelpipe_iop_t *piece,
                    dt_iop_roi_t *roi_out,
                    const dt_iop_roi_t *const roi_in)
{
  *roi_out = *roi_in;

  const float f = _factor(piece);

  roi_out->x = MAX(0, (int)floorf(roi_in->x * f));
  roi_out->y = MAX(0, (int)floorf(roi_in->y * f));
  roi_out->width = MAX(1, (int)ceilf(roi_in->width * f));
  roi_out->height = MAX(1, (int)ceilf(roi_in->height * f));
}

// how much enlarging is left for this module to do, after asking the
// modules before it for a finer picture where they can give one
static float _local_scale(const dt_dev_pixelpipe_iop_t *const piece,
                          const float in_scale,
                          const float out_scale)
{
  const float f = _factor(piece);
  return (in_scale > 0.0f && out_scale > 0.0f) ? f * out_scale / in_scale : f;
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *const roi_out,
                   dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;

  const float f = _factor(piece);

  // a zoomed-out darkroom view or a thumbnail does not need any enlarging:
  // the modules before this one simply render more of their own pixels.
  // Only what goes past full resolution (export, zoomed-in views) is
  // left for the interpolation.
  const float in_scale = roi_out->scale > 0.0f ? MIN(1.0f, roi_out->scale * f)
                                               : roi_out->scale;
  const float local = _local_scale(piece, in_scale, roi_out->scale);

  roi_in->scale = in_scale;
  roi_in->x = (int)floorf(roi_out->x / local);
  roi_in->y = (int)floorf(roi_out->y / local);
  roi_in->width = MAX(1, (int)ceilf(roi_out->width / local));
  roi_in->height = MAX(1, (int)ceilf(roi_out->height / local));

  // keep the request inside what the modules before can give
  const int max_w = (int)ceilf(piece->buf_in.width * roi_in->scale);
  const int max_h = (int)ceilf(piece->buf_in.height * roi_in->scale);
  roi_in->x = CLAMP(roi_in->x, 0, MAX(0, max_w - 1));
  roi_in->y = CLAMP(roi_in->y, 0, MAX(0, max_h - 1));
  if(roi_in->x + roi_in->width > max_w)
    roi_in->width = MAX(1, max_w - roi_in->x);
  if(roi_in->y + roi_in->height > max_h)
    roi_in->height = MAX(1, max_h - roi_in->y);
}

gboolean distort_transform(dt_iop_module_t *self,
                           dt_dev_pixelpipe_iop_t *piece,
                           float *points,
                           size_t points_count)
{
  const float f = _factor(piece);

  DT_OMP_FOR_SIMD(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i++)
    points[i] *= f;

  return TRUE;
}

gboolean distort_backtransform(dt_iop_module_t *self,
                               dt_dev_pixelpipe_iop_t *piece,
                               float *points,
                               size_t points_count)
{
  const float inv = 1.0f / _factor(piece);

  DT_OMP_FOR_SIMD(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i++)
    points[i] *= inv;

  return TRUE;
}

// the resampling works on buffers that start at 0,0, with the enlargement
// of this module alone in oroi->scale. The output start keeps the part of a pixel lost when the input
// start was rounded down, otherwise the picture jumps a little when panning.
static void _local_rois(const dt_dev_pixelpipe_iop_t *const piece,
                        const dt_iop_roi_t *const roi_in,
                        const dt_iop_roi_t *const roi_out,
                        dt_iop_roi_t *iroi,
                        dt_iop_roi_t *oroi)
{
  const float local = _local_scale(piece, roi_in->scale, roi_out->scale);

  *iroi = *roi_in;
  *oroi = *roi_out;
  iroi->x = iroi->y = 0;
  oroi->x = MAX(0, (int)roundf(roi_out->x - local * roi_in->x));
  oroi->y = MAX(0, (int)roundf(roi_out->y - local * roi_in->y));
  oroi->scale = local;
}

static inline gboolean _is_copy(const dt_iop_roi_t *const oroi)
{
  return fabsf(oroi->scale - 1.0f) < 1e-5f;
}

// 1:1 case (zoomed-out views): copy with the offset, repeating the edge
// pixel if the request reaches past the input
static void _copy_offset(float *const out,
                         const float *const in,
                         const dt_iop_roi_t *const iroi,
                         const dt_iop_roi_t *const oroi)
{
  const int iw = iroi->width;
  const int ih = iroi->height;
  const int ow = oroi->width;
  const int oh = oroi->height;
  const int dx = oroi->x;
  const int dy = oroi->y;

  DT_OMP_FOR()
  for(int row = 0; row < oh; row++)
  {
    const int sy = CLAMP(row + dy, 0, ih - 1);
    for(int col = 0; col < ow; col++)
    {
      const int sx = CLAMP(col + dx, 0, iw - 1);
      copy_pixel(out + 4 * ((size_t)row * ow + col), in + 4 * ((size_t)sy * iw + sx));
    }
  }
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const dt_iop_upscale_data_t *const d = piece->data;

  dt_iop_roi_t iroi, oroi;
  _local_rois(piece, roi_in, roi_out, &iroi, &oroi);

  if(_is_copy(&oroi))
    _copy_offset((float *)ovoid, (const float *)ivoid, &iroi, &oroi);
  else
    _resample(d->method, (const float *)ivoid, (float *)ovoid, 4, &iroi, &oroi);
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_upscale_data_t *const d = piece->data;
  const dt_iop_upscale_global_data_t *const gd = self->global_data;
  const int devid = piece->pipe->devid;

  dt_iop_roi_t iroi, oroi;
  _local_rois(piece, roi_in, roi_out, &iroi, &oroi);

  const int owidth = roi_out->width;
  const int oheight = roi_out->height;
  const int iwidth = roi_in->width;
  const int iheight = roi_in->height;
  const int dx = oroi.x;
  const int dy = oroi.y;

  if(_is_copy(&oroi))
  {
    // plain copy on the card when the output lies inside the input,
    // otherwise the kernel below handles the edge
    if(dx + owidth <= iwidth && dy + oheight <= iheight)
    {
      size_t src[] = { dx, dy, 0 };
      size_t dst[] = { 0, 0, 0 };
      size_t region[] = { owidth, oheight, 1 };
      return dt_opencl_enqueue_copy_image(devid, dev_in, dev_out, src, dst, region);
    }
  }

  const float scale = oroi.scale;
  const int method = CLAMP((int)d->method, 0, DT_IOP_UPSCALE_LANCZOS3);
  const int kwidth = _filter_width(d->method);

  return dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_upscale, owidth, oheight,
                                          CLARG(dev_in), CLARG(dev_out),
                                          CLARG(owidth), CLARG(oheight),
                                          CLARG(iwidth), CLARG(iheight),
                                          CLARG(scale), CLARG(dx), CLARG(dy),
                                          CLARG(method), CLARG(kwidth));
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 202; // upscale.cl, from programs.conf
  dt_iop_upscale_global_data_t *gd = malloc(sizeof(dt_iop_upscale_global_data_t));
  self->data = gd;
  gd->kernel_upscale = dt_opencl_create_kernel(program, "upscale");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  const dt_iop_upscale_global_data_t *const gd = self->data;
  if(gd) dt_opencl_free_kernel(gd->kernel_upscale);
  free(self->data);
  self->data = NULL;
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  const dt_iop_upscale_data_t *const d = piece->data;

  dt_iop_roi_t iroi, oroi;
  _local_rois(piece, roi_in, roi_out, &iroi, &oroi);

  if(_is_copy(&oroi))
  {
    const int iw = iroi.width, ih = iroi.height;
    DT_OMP_FOR()
    for(int row = 0; row < oroi.height; row++)
    {
      const int sy = CLAMP(row + oroi.y, 0, ih - 1);
      for(int col = 0; col < oroi.width; col++)
        out[(size_t)row * oroi.width + col] = in[(size_t)sy * iw + CLAMP(col + oroi.x, 0, iw - 1)];
    }
  }
  else
    _resample(d->method, in, out, 1, &iroi, &oroi);
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  // not tileable, this only tells darktable how much memory it needs
  tiling->factor = 2.0f;
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 0;
  tiling->align = 1;
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1, sizeof(dt_iop_upscale_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
  piece->data = NULL;
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_upscale_gui_data_t *g = IOP_GUI_ALLOC(upscale);

  g->factor = dt_bauhaus_combobox_from_params(self, "factor");
  gtk_widget_set_tooltip_text(g->factor,
                              _("how much larger the image gets\n\n"
                                "2× means four times the pixels, so the modules\n"
                                "after this one get slower and need more memory"));

  g->method = dt_bauhaus_combobox_from_params(self, "method");
  gtk_widget_set_tooltip_text(g->method,
                              _("how the new pixels are made\n\n"
                                "bilinear is the softest, bicubic is in between,\n"
                                "lanczos keeps the most detail but can show a thin\n"
                                "halo along hard edges"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
