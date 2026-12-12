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
#include "common/interpolation.h"
#include "common/iop_profile.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <math.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(2, dt_iop_finalize_params_t)

typedef enum dt_iop_finalize_shape_t
{
  DT_FINALIZE_CONSTANT = 0, // $DESCRIPTION: "constant border"
  DT_FINALIZE_SQUARE = 1,   // $DESCRIPTION: "square"
} dt_iop_finalize_shape_t;

typedef struct dt_iop_finalize_params_t
{
  int long_side;     // $MIN: 0 $MAX: 12000 $DEFAULT: 2048 $DESCRIPTION: "long side"
  float amount;      // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 1.0 $DESCRIPTION: "amount"
  float radius;      // $MIN: 0.2 $MAX: 3.0 $DEFAULT: 0.8 $DESCRIPTION: "radius"
  float threshold;   // $MIN: 0.0 $MAX: 0.1 $DEFAULT: 0.0 $DESCRIPTION: "threshold"
  float halo_limit;  // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "halo limit"
  dt_iop_finalize_shape_t shape; // $DEFAULT: DT_FINALIZE_CONSTANT $DESCRIPTION: "shape"
  float border;      // $MIN: 0.0 $MAX: 0.5 $DEFAULT: 0.05 $DESCRIPTION: "border size"
  gboolean full_preview; // $DEFAULT: FALSE $DESCRIPTION: "full resolution preview"
} dt_iop_finalize_params_t;

typedef dt_iop_finalize_params_t dt_iop_finalize_data_t;

typedef struct dt_iop_finalize_gui_data_t
{
  GtkWidget *long_side, *full_preview, *amount, *radius, *threshold, *halo_limit, *shape, *border;
} dt_iop_finalize_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v2 added the full resolution preview, off for older edits
  if(old_version != 1) return 1;
  dt_iop_finalize_params_t *n = calloc(1, sizeof(dt_iop_finalize_params_t));
  if(!n) return 1;
  memcpy(n, old_params, offsetof(dt_iop_finalize_params_t, full_preview));
  n->full_preview = FALSE;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_finalize_params_t);
  *new_version = 2;
  return 0;
}

const char *name()
{
  return _("finalize");
}

const char *aliases()
{
  return _("output sharpening|export sharpening|resize|frame|border");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self,
                                _("make the final picture: size it down to the export size,\n"
                                  "sharpen it at that size and put a white frame around it"),
                                _("creative"),
                                _("non-linear, RGB, display-referred"),
                                _("geometric, RGB"),
                                _("non-linear, RGB, display-referred"));
}

int default_group()
{
  return IOP_GROUP_EFFECT | IOP_GROUP_EFFECTS;
}

int operation_tags()
{
  return IOP_TAG_DISTORT | IOP_TAG_DECORATION;
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_ONE_INSTANCE;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

// sizes of the finished picture, in its own pixels
typedef struct _finalize_geometry_t
{
  float scale;      // how much the picture is resized
  int iw, ih;       // picture inside the frame
  int ow, oh;       // whole output with the frame
  int bx, by;       // frame on the left and on the top
} _finalize_geometry_t;

static _finalize_geometry_t _geometry_full(const dt_iop_finalize_data_t *d, const int w, const int h)
{
  _finalize_geometry_t g;
  const int in_long = MAX(MAX(w, h), 1);
  const float border = CLAMP(d->border, 0.f, 0.9f);

  // the border is a share of the whole output, as in the framing module
  const int out_long = d->long_side > 0 ? d->long_side : (int)roundf(in_long / (1.f - border));
  const int pic_long = MAX((int)roundf(out_long * (1.f - border)), 1);
  g.scale = (float)pic_long / in_long;

  if(w >= h)
  {
    g.iw = pic_long;
    g.ih = MAX((int)roundf(h * g.scale), 1);
  }
  else
  {
    g.ih = pic_long;
    g.iw = MAX((int)roundf(w * g.scale), 1);
  }

  if(d->shape == DT_FINALIZE_SQUARE)
  {
    g.ow = g.oh = MAX(out_long, MAX(g.iw, g.ih));
  }
  else
  {
    const int frame = MAX(out_long - pic_long, 0);
    g.ow = g.iw + frame;
    g.oh = g.ih + frame;
  }
  g.bx = (g.ow - g.iw) / 2;
  g.by = (g.oh - g.ih) / 2;
  return g;
}

// the darkroom's small preview works on a shrunken copy of the image and
// expects every module to give a picture shrunk by the same amount
// (develop.c:3111). the long side is meant for the full image, so the
// sizes are worked out there and shrunk back for such a pipe; without it
// the crop and the zoom in the darkroom land on the wrong place
static _finalize_geometry_t _geometry(const dt_iop_finalize_data_t *d,
                                      const dt_dev_pixelpipe_iop_t *piece,
                                      const int w,
                                      const int h)
{
  const float shrink = piece->pipe->iscale;
  if(fabsf(shrink - 1.f) < 1e-6f || shrink <= 0.f) return _geometry_full(d, w, h);

  const _finalize_geometry_t f = _geometry_full(d, (int)roundf(w * shrink), (int)roundf(h * shrink));
  _finalize_geometry_t g;
  g.scale = f.scale;
  g.iw = MAX((int)roundf(f.iw / shrink), 1);
  g.ih = MAX((int)roundf(f.ih / shrink), 1);
  g.ow = MAX((int)roundf(f.ow / shrink), g.iw);
  g.oh = MAX((int)roundf(f.oh / shrink), g.ih);
  g.bx = (g.ow - g.iw) / 2;
  g.by = (g.oh - g.ih) / 2;
  return g;
}

// the sharpening radius at the current zoom, in pixels on screen
static float _radius_at(const dt_iop_finalize_data_t *d, const float scale)
{
  return fmaxf(d->radius * scale, 0.1f);
}

static int _blur_reach(const float r)
{
  return MAX((int)ceilf(3.f * r), 1);
}

static int _halo_reach(const float r)
{
  return MAX((int)ceilf(r), 1);
}

// extra rows and columns around the visible part that the sharpening needs.
// sized for the largest radius, so moving the sharpening sliders never
// changes what is asked from the modules before: their cached output is
// reused and only this module runs again
static int _margin(const float scale)
{
  const float r = fmaxf(3.f * scale, 0.1f);
  return _blur_reach(r) + _halo_reach(r) + 1;
}

// the picture inside the frame, placed in the output at the current zoom
typedef struct _finalize_place_t
{
  int x, y, w, h;   // in output pixels at this zoom
  float ratio;      // output pixels per input pixel
} _finalize_place_t;

static _finalize_place_t _place(const _finalize_geometry_t *g,
                                const float out_scale,
                                const float in_scale)
{
  _finalize_place_t p;
  p.x = (int)roundf(g->bx * out_scale);
  p.y = (int)roundf(g->by * out_scale);
  p.w = MAX((int)roundf(g->iw * out_scale), 1);
  p.h = MAX((int)roundf(g->ih * out_scale), 1);
  p.ratio = out_scale * g->scale / in_scale;
  return p;
}

// export always resizes from the full resolution. the darkroom normally
// takes the input already at the size it shows, which is quick but not
// exactly the export; with the full resolution preview, 100% zoom and up
// render from the full resolution too and match the export pixel for pixel
static float _input_scale(const dt_dev_pixelpipe_iop_t *piece,
                          const _finalize_geometry_t *g,
                          const float out_scale)
{
  const dt_iop_finalize_data_t *d = piece->data;
  if((piece->pipe->type & DT_DEV_PIXELPIPE_EXPORT)
     || (d->full_preview && out_scale >= 0.999f))
    return 1.f;
  return fminf(1.f, out_scale * g->scale);
}

// while a module before this one is being edited (crop, for one), darktable
// leaves this module out and passes the image through unchanged
// (pixelpipe_hb.c:4089). crop saves its box when it loses focus, when the
// sizes are still those of the image without this module; moving the points
// then would put the crop in the wrong place
static gboolean _sizes_from_here(const dt_dev_pixelpipe_iop_t *piece,
                                 const _finalize_geometry_t *g)
{
  return piece->buf_out.width == g->ow && piece->buf_out.height == g->oh;
}

gboolean distort_transform(dt_iop_module_t *self,
                           dt_dev_pixelpipe_iop_t *piece,
                           float *const restrict points,
                           size_t points_count)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const _finalize_geometry_t g = _geometry(d, piece, piece->buf_in.width, piece->buf_in.height);
  if(!_sizes_from_here(piece, &g)) return TRUE;
  const float sx = (float)g.iw / MAX(piece->buf_in.width, 1);
  const float sy = (float)g.ih / MAX(piece->buf_in.height, 1);

  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    points[i] = points[i] * sx + g.bx;
    points[i + 1] = points[i + 1] * sy + g.by;
  }
  return TRUE;
}

gboolean distort_backtransform(dt_iop_module_t *self,
                               dt_dev_pixelpipe_iop_t *piece,
                               float *const restrict points,
                               size_t points_count)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const _finalize_geometry_t g = _geometry(d, piece, piece->buf_in.width, piece->buf_in.height);
  if(!_sizes_from_here(piece, &g)) return TRUE;
  const float sx = (float)g.iw / MAX(piece->buf_in.width, 1);
  const float sy = (float)g.ih / MAX(piece->buf_in.height, 1);

  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    points[i] = (points[i] - g.bx) / sx;
    points[i + 1] = (points[i + 1] - g.by) / sy;
  }
  return TRUE;
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const _finalize_geometry_t g = _geometry(d, piece, piece->buf_in.width, piece->buf_in.height);
  const _finalize_place_t p = _place(&g, roi_out->scale, roi_in->scale);
  const dt_interpolation_t *itor = dt_interpolation_new(DT_INTERPOLATION_USERPREF_WARP);

  DT_OMP_FOR(collapse(2))
  for(int row = 0; row < roi_out->height; row++)
    for(int col = 0; col < roi_out->width; col++)
    {
      const int px = roi_out->x + col - p.x;
      const int py = roi_out->y + row - p.y;
      float v = 0.f;
      if(px >= 0 && py >= 0 && px < p.w && py < p.h)
      {
        const float x = px / p.ratio - roi_in->x;
        const float y = py / p.ratio - roi_in->y;
        v = CLIP(dt_interpolation_compute_sample(itor, in, x, y, roi_in->width, roi_in->height,
                                                 1, roi_in->width));
      }
      out[(size_t)row * roi_out->width + col] = v;
    }
}

void modify_roi_out(dt_iop_module_t *self,
                    dt_dev_pixelpipe_iop_t *piece,
                    dt_iop_roi_t *roi_out,
                    const dt_iop_roi_t *const roi_in)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const _finalize_geometry_t g = _geometry(d, piece, roi_in->width, roi_in->height);
  *roi_out = *roi_in;
  roi_out->x = 0;
  roi_out->y = 0;
  roi_out->width = g.ow;
  roi_out->height = g.oh;
}

// the part of the picture (in its own coordinates at this zoom) that an
// output region needs, with the margin for sharpening. FALSE if the region
// only shows the frame
static gboolean _needed(const _finalize_place_t *p,
                        const dt_iop_roi_t *const roi_out,
                        const int margin,
                        int *x0, int *y0, int *x1, int *y1)
{
  *x0 = MAX(roi_out->x - p->x - margin, 0);
  *y0 = MAX(roi_out->y - p->y - margin, 0);
  *x1 = MIN(roi_out->x + roi_out->width - p->x + margin, p->w);
  *y1 = MIN(roi_out->y + roi_out->height - p->y + margin, p->h);
  return *x1 > *x0 && *y1 > *y0;
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *const roi_out,
                   dt_iop_roi_t *roi_in)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const _finalize_geometry_t g = _geometry(d, piece, piece->buf_in.width, piece->buf_in.height);
  const float in_scale = _input_scale(piece, &g, roi_out->scale);
  const _finalize_place_t p = _place(&g, roi_out->scale, in_scale);

  *roi_in = *roi_out;
  roi_in->scale = in_scale;

  const int img_w = MAX((int)roundf(piece->buf_in.width * in_scale), 1);
  const int img_h = MAX((int)roundf(piece->buf_in.height * in_scale), 1);

  int x0, y0, x1, y1;
  if(!_needed(&p, roi_out, _margin(roi_out->scale), &x0, &y0, &x1, &y1))
  {
    // nothing of the picture is visible: still ask for a little
    roi_in->x = roi_in->y = 0;
    roi_in->width = MIN(img_w, 16);
    roi_in->height = MIN(img_h, 16);
    return;
  }

  // room for the resampling filter around the needed part
  const dt_interpolation_t *itor = dt_interpolation_new(DT_INTERPOLATION_USERPREF);
  const int pad = (int)ceilf(itor->width / fminf(p.ratio, 1.f)) + 2;

  const int ix0 = MAX((int)floorf(x0 / p.ratio) - pad, 0);
  const int iy0 = MAX((int)floorf(y0 / p.ratio) - pad, 0);
  const int ix1 = MIN((int)ceilf(x1 / p.ratio) + pad, img_w);
  const int iy1 = MIN((int)ceilf(y1 / p.ratio) + pad, img_h);

  roi_in->x = MIN(ix0, img_w - 1);
  roi_in->y = MIN(iy0, img_h - 1);
  roi_in->width = MAX(ix1 - roi_in->x, 1);
  roi_in->height = MAX(iy1 - roi_in->y, 1);
}

static inline float _luma(const float *const px)
{
  return 0.2126f * px[0] + 0.7152f * px[1] + 0.0722f * px[2];
}

// gaussian blur of a single channel buffer, edges repeated
static void _blur(float *const restrict buf,
                  float *const restrict tmp,
                  const int w,
                  const int h,
                  const float sigma)
{
  const int reach = _blur_reach(sigma);
  float *kernel = dt_alloc_align_float(2 * reach + 1);
  if(!kernel) return;
  float sum = 0.f;
  for(int k = -reach; k <= reach; k++)
  {
    kernel[k + reach] = expf(-0.5f * k * k / (sigma * sigma));
    sum += kernel[k + reach];
  }
  for(int k = 0; k <= 2 * reach; k++) kernel[k] /= sum;

  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      float v = 0.f;
      for(int k = -reach; k <= reach; k++)
        v += kernel[k + reach] * buf[(size_t)y * w + CLAMP(x + k, 0, w - 1)];
      tmp[(size_t)y * w + x] = v;
    }

  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
    for(int x = 0; x < w; x++)
    {
      float v = 0.f;
      for(int k = -reach; k <= reach; k++)
        v += kernel[k + reach] * tmp[(size_t)CLAMP(y + k, 0, h - 1) * w + x];
      buf[(size_t)y * w + x] = v;
    }

  dt_free_align(kernel);
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const float *const in = (const float *)ivoid;
  float *const out = (float *)ovoid;
  const _finalize_geometry_t g = _geometry(d, piece, piece->buf_in.width, piece->buf_in.height);
  const _finalize_place_t p = _place(&g, roi_out->scale, roi_in->scale);
  const size_t out_px = (size_t)roi_out->width * roi_out->height;

  // white frame everywhere first
  DT_OMP_FOR()
  for(size_t k = 0; k < out_px; k++)
  {
    out[4 * k + 0] = 1.f;
    out[4 * k + 1] = 1.f;
    out[4 * k + 2] = 1.f;
    out[4 * k + 3] = 1.f;
  }

  // the visible part of the picture, and the same with the sharpening margin
  int vx0, vy0, vx1, vy1;
  if(!_needed(&p, roi_out, 0, &vx0, &vy0, &vx1, &vy1)) return;
  const int margin = _margin(roi_out->scale);
  int x0, y0, x1, y1;
  _needed(&p, roi_out, margin, &x0, &y0, &x1, &y1);
  const int sw = x1 - x0;
  const int sh = y1 - y0;

  // the pixels here carry the output profile's tone curve. resizing them
  // like that darkens fine bright detail, so the curve is taken off for the
  // resize and put back after. a plain copy needs none of that
  const gboolean resize = fabsf(p.ratio - 1.f) > 1e-6f;
  const dt_iop_order_iccprofile_info_t *const profile
      = resize ? dt_ioppr_get_pipe_output_profile_info(piece->pipe) : NULL;
  float *sized = dt_alloc_align_float(4 * (size_t)sw * sh);
  if(!sized) return;

  if(!resize)
  {
    // the darkroom's usual case: the input is already at the size shown, so
    // the picture is taken as it is. Copied here rather than by the resampler,
    // whose 1:1 copy starts at the corner of the input and so would shift the
    // picture by the extra room asked around it. Rounding can make the picture
    // a pixel larger than the input: its last pixel is repeated there
    DT_OMP_FOR()
    for(int j = 0; j < sh; j++)
    {
      const int iy = CLAMP(y0 + j - roi_in->y, 0, roi_in->height - 1);
      for(int i = 0; i < sw; i++)
      {
        const int ix = CLAMP(x0 + i - roi_in->x, 0, roi_in->width - 1);
        copy_pixel(sized + 4 * ((size_t)j * sw + i), in + 4 * ((size_t)iy * roi_in->width + ix));
      }
    }
  }
  else
  {
    const size_t in_px = (size_t)roi_in->width * roi_in->height;
    float *linear = dt_alloc_align_float(4 * in_px);
    if(!linear)
    {
      dt_free_align(sized);
      return;
    }

    if(profile)
    {
      DT_OMP_FOR()
      for(size_t k = 0; k < in_px; k++)
        dt_ioppr_decode_rgb(in + 4 * k, linear + 4 * k, profile);
    }
    else
      memcpy(linear, in, sizeof(float) * 4 * in_px);

    const dt_iop_roi_t from = { .x = roi_in->x, .y = roi_in->y,
                                .width = roi_in->width, .height = roi_in->height,
                                .scale = 1.f };
    const dt_iop_roi_t to = { .x = x0, .y = y0, .width = sw, .height = sh, .scale = p.ratio };
    const dt_interpolation_t *itor = dt_interpolation_new(DT_INTERPOLATION_USERPREF);
    dt_interpolation_resample_tile(itor, sized, &to, linear, &from);
    dt_free_align(linear);
  }

  if(profile)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < (size_t)sw * sh; k++)
    {
      dt_aligned_pixel_t px;
      copy_pixel(px, sized + 4 * k);
      dt_ioppr_encode_rgb(px, sized + 4 * k, profile);
    }
  }

  // sharpening on the brightness only, so edges get no color fringes
  float *lum = NULL, *soft = NULL, *tmp = NULL;
  const gboolean sharpen = d->amount > 0.f;
  const float r = _radius_at(d, roi_out->scale);
  const int hreach = _halo_reach(r);
  if(sharpen)
  {
    lum = dt_alloc_align_float((size_t)sw * sh);
    soft = dt_alloc_align_float((size_t)sw * sh);
    tmp = dt_alloc_align_float((size_t)sw * sh);
  }
  const gboolean do_sharpen = sharpen && lum && soft && tmp;
  if(do_sharpen)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < (size_t)sw * sh; k++)
      lum[k] = soft[k] = _luma(sized + 4 * k);
    _blur(soft, tmp, sw, sh, r);
  }

  const float amount = d->amount;
  const float threshold = d->threshold;
  const float halo = CLAMP(d->halo_limit, 0.f, 1.f);

  DT_OMP_FOR()
  for(int y = vy0; y < vy1; y++)
  {
    const int oy = y + p.y - roi_out->y;
    const int sy = y - y0;
    for(int x = vx0; x < vx1; x++)
    {
      const int ox = x + p.x - roi_out->x;
      const int sx = x - x0;
      const size_t s = (size_t)sy * sw + sx;
      float *const o = out + 4 * ((size_t)oy * roi_out->width + ox);
      const float *const src = sized + 4 * s;

      float delta = 0.f;
      if(do_sharpen)
      {
        const float l = lum[s];
        float detail = l - soft[s];
        // small differences (noise, grain) are left alone
        if(threshold > 0.f)
          detail *= 1.f - expf(-(detail * detail) / (threshold * threshold));
        float sharp = l + amount * detail;

        // keep the sharpened edge from going brighter or darker than its
        // neighbors, which is what shows as a halo
        if(halo > 0.f)
        {
          float lo = l, hi = l;
          for(int j = -hreach; j <= hreach; j++)
          {
            const int yy = CLAMP(sy + j, 0, sh - 1);
            for(int i = -hreach; i <= hreach; i++)
            {
              const int xx = CLAMP(sx + i, 0, sw - 1);
              const float v = lum[(size_t)yy * sw + xx];
              lo = fminf(lo, v);
              hi = fmaxf(hi, v);
            }
          }
          const float held = CLAMP(sharp, lo, hi);
          sharp += halo * (held - sharp);
        }
        delta = sharp - l;
      }

      o[0] = src[0] + delta;
      o[1] = src[1] + delta;
      o[2] = src[2] + delta;
      o[3] = 1.f;
    }
  }

  dt_free_align(lum);
  dt_free_align(soft);
  dt_free_align(tmp);
  dt_free_align(sized);
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, sizeof(dt_iop_finalize_params_t));
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1, sizeof(dt_iop_finalize_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
  piece->data = NULL;
}

static void _show_long_side(dt_iop_module_t *self)
{
  dt_iop_finalize_gui_data_t *g = self->gui_data;
  const dt_iop_finalize_params_t *p = self->params;
  gchar *text = g_strdup_printf("%d", p->long_side);
  gtk_entry_set_text(GTK_ENTRY(g->long_side), text);
  g_free(text);
}

// the typed size is taken on enter or when the box is left, so the
// picture is not redrawn for every digit
static void _long_side_commit(dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_finalize_gui_data_t *g = self->gui_data;
  dt_iop_finalize_params_t *p = self->params;
  const char *text = gtk_entry_get_text(GTK_ENTRY(g->long_side));
  char *end = NULL;
  const long value = strtol(text, &end, 10);
  if(end != text)
  {
    const int size = CLAMP(value, 0, 12000);
    if(size != p->long_side)
    {
      p->long_side = size;
      dt_dev_add_history_item(darktable.develop, self, TRUE);
    }
  }
  // anything that was not a number goes back to the current size
  _show_long_side(self);
}

static void _long_side_activate(GtkEntry *entry, dt_iop_module_t *self)
{
  _long_side_commit(self);
}

static void _long_side_leave(GtkEventController *controller, dt_iop_module_t *self)
{
  _long_side_commit(self);
}

void gui_update(dt_iop_module_t *self)
{
  _show_long_side(self);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_finalize_gui_data_t *g = IOP_GUI_ALLOC(finalize);

  self->widget = dt_gui_vbox();

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "size")));
  GtkWidget *label = dt_ui_label_new(_("long side"));
  gtk_widget_set_hexpand(label, TRUE);
  g->long_side = dt_ui_entry_new(6);
  gtk_entry_set_alignment(GTK_ENTRY(g->long_side), 1.0f);
  gtk_entry_set_input_purpose(GTK_ENTRY(g->long_side), GTK_INPUT_PURPOSE_DIGITS);
  gtk_widget_set_tooltip_text(g->long_side,
                              _("length of the long side of the finished picture in pixels,\n"
                                "frame included. type it and press enter. export it with no\n"
                                "size set (0 x 0) so it keeps this size. 0 keeps the picture\n"
                                "at its size and only adds the frame"));
  g_signal_connect(G_OBJECT(g->long_side), "activate", G_CALLBACK(_long_side_activate), self);
  dt_gui_connect_focus(g->long_side, NULL, _long_side_leave, self);
  dt_gui_box_add(self->widget, dt_gui_hbox(label, g->long_side, dt_ui_label_new(_("px"))));

  g->full_preview = dt_bauhaus_toggle_from_params(self, "full_preview");
  gtk_widget_set_tooltip_text(g->full_preview,
                              _("at 100% zoom and above, render from the full resolution\n"
                                "image like the export does, so the darkroom shows exactly\n"
                                "the exported pixels. slower. when off, the darkroom works\n"
                                "from the image at the size it shows, which is quick and\n"
                                "close to the export. the export always uses the full\n"
                                "resolution"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "sharpening")));
  g->amount = dt_bauhaus_slider_from_params(self, "amount");
  dt_bauhaus_slider_set_format(g->amount, "%");
  dt_bauhaus_slider_set_digits(g->amount, 0);
  gtk_widget_set_tooltip_text(g->amount, _("how strong the sharpening is. 0% turns it off"));

  g->radius = dt_bauhaus_slider_from_params(self, "radius");
  dt_bauhaus_slider_set_format(g->radius, " px");
  dt_bauhaus_slider_set_digits(g->radius, 2);
  gtk_widget_set_tooltip_text(g->radius,
                              _("size of the details that get sharpened, in pixels of the\n"
                                "finished picture. look at it at 100% zoom: smaller views\n"
                                "only show an approximation"));

  g->threshold = dt_bauhaus_slider_from_params(self, "threshold");
  dt_bauhaus_slider_set_format(g->threshold, "%");
  dt_bauhaus_slider_set_digits(g->threshold, 1);
  gtk_widget_set_tooltip_text(g->threshold,
                              _("leave small differences in brightness alone, so grain and\n"
                                "noise in flat areas are not sharpened"));

  g->halo_limit = dt_bauhaus_slider_from_params(self, "halo_limit");
  dt_bauhaus_slider_set_format(g->halo_limit, "%");
  dt_bauhaus_slider_set_digits(g->halo_limit, 0);
  gtk_widget_set_tooltip_text(g->halo_limit,
                              _("stop edges from getting bright or dark outlines.\n"
                                "100% keeps every sharpened pixel within the brightness\n"
                                "of its neighbors, 0% lets them go"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "frame")));
  g->shape = dt_bauhaus_combobox_from_params(self, "shape");
  gtk_widget_set_tooltip_text(g->shape,
                              _("constant border: the same white border on every side\n"
                                "square: a square picture, with the photo centered in it"));

  g->border = dt_bauhaus_slider_from_params(self, "border");
  dt_bauhaus_slider_set_format(g->border, "%");
  dt_bauhaus_slider_set_digits(g->border, 1);
  gtk_widget_set_tooltip_text(g->border,
                              _("how much of the long side goes to the white border, both\n"
                                "sides together, as in the framing module. 0% gives no frame"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-mode cstyle; indent-width 2; replace-tabs on; remove-trailing-spaces modified;
// clang-format on
