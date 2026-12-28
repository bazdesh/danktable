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

#include <float.h>
#include <gtk/gtk.h>
#include <math.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(3, dt_iop_finalize_params_t)

typedef enum dt_iop_finalize_shape_t
{
  DT_FINALIZE_CONSTANT = 0, // $DESCRIPTION: "constant border"
  DT_FINALIZE_SQUARE = 1,   // $DESCRIPTION: "square"
} dt_iop_finalize_shape_t;

// smallest to largest, named like in spektrafilm
typedef enum dt_iop_finalize_format_t
{
  DT_FINALIZE_FORMAT_NONE = 0,   // $DESCRIPTION: "as is"
  DT_FINALIZE_FORMAT_S8 = 1,     // $DESCRIPTION: "Super 8"
  DT_FINALIZE_FORMAT_16 = 2,     // $DESCRIPTION: "16mm"
  DT_FINALIZE_FORMAT_S16 = 3,    // $DESCRIPTION: "Super 16"
  DT_FINALIZE_FORMAT_HALF = 4,   // $DESCRIPTION: "half-frame"
  DT_FINALIZE_FORMAT_S35 = 5,    // $DESCRIPTION: "S35"
  DT_FINALIZE_FORMAT_35 = 6,     // $DESCRIPTION: "35mm"
  DT_FINALIZE_FORMAT_VV = 7,     // $DESCRIPTION: "VistaVision"
  DT_FINALIZE_FORMAT_XPAN = 8,   // $DESCRIPTION: "XPan"
  DT_FINALIZE_FORMAT_65 = 9,     // $DESCRIPTION: "65mm 5-perf"
  DT_FINALIZE_FORMAT_645 = 10,   // $DESCRIPTION: "645"
  DT_FINALIZE_FORMAT_66 = 11,    // $DESCRIPTION: "6x6"
  DT_FINALIZE_FORMAT_67 = 12,    // $DESCRIPTION: "6x7"
  DT_FINALIZE_FORMAT_IMAX = 13,  // $DESCRIPTION: "IMAX"
  DT_FINALIZE_FORMAT_69 = 14,    // $DESCRIPTION: "6x9"
  DT_FINALIZE_FORMAT_612 = 15,   // $DESCRIPTION: "6x12"
  DT_FINALIZE_FORMAT_617 = 16,   // $DESCRIPTION: "6x17"
  DT_FINALIZE_FORMAT_4X5 = 17,   // $DESCRIPTION: "4x5"
  DT_FINALIZE_FORMAT_8X10 = 18,  // $DESCRIPTION: "8x10"
} dt_iop_finalize_format_t;

// long and short side of the exposed frame in mm
static const float _format_mm[][2] = {
  { 1.0f, 1.0f },      { 5.79f, 4.01f },   { 10.26f, 7.49f },   { 12.52f, 7.41f },
  { 24.0f, 18.0f },    { 24.89f, 18.66f }, { 36.0f, 24.0f },    { 37.72f, 25.17f },
  { 65.0f, 24.0f },    { 52.63f, 23.01f }, { 56.0f, 41.5f },    { 56.0f, 56.0f },
  { 69.5f, 56.0f },    { 69.6f, 48.5f },   { 84.0f, 56.0f },    { 112.0f, 56.0f },
  { 168.0f, 56.0f },   { 120.0f, 95.0f },  { 244.0f, 194.0f },
};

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
  dt_iop_finalize_format_t crop_format; // $DEFAULT: DT_FINALIZE_FORMAT_NONE $DESCRIPTION: "film format"
  gboolean crop_turn; // $DEFAULT: FALSE $DESCRIPTION: "rotate format"
  float crop_size;   // $MIN: 50.0 $MAX: 100.0 $DEFAULT: 100.0 $DESCRIPTION: "crop size"
  float crop_x;      // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "horizontal shift"
  float crop_y;      // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "vertical shift"
  float level;       // $MIN: -10.0 $MAX: 10.0 $DEFAULT: 0.0 $DESCRIPTION: "level"
} dt_iop_finalize_params_t;

typedef dt_iop_finalize_params_t dt_iop_finalize_data_t;

typedef struct dt_iop_finalize_gui_data_t
{
  dt_gui_collapsible_section_t crop_section;
  GtkWidget *crop_format, *crop_turn, *crop_size, *crop_x, *crop_y, *level;
  GtkWidget *long_side, *full_preview, *amount, *radius, *threshold, *halo_limit, *shape, *border;
} dt_iop_finalize_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v2 added the full resolution preview, v3 the crop. both off for older edits
  if(old_version != 1 && old_version != 2) return 1;
  dt_iop_finalize_params_t *n = calloc(1, sizeof(dt_iop_finalize_params_t));
  if(!n) return 1;
  memcpy(n, old_params, old_version == 1 ? offsetof(dt_iop_finalize_params_t, full_preview)
                                         : offsetof(dt_iop_finalize_params_t, crop_format));
  n->crop_size = 100.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_finalize_params_t);
  *new_version = 3;
  return 0;
}

const char *name()
{
  return _("finalize");
}

const char *aliases()
{
  return _("output sharpening|export sharpening|resize|frame|border|crop");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description(self,
                                _("crop, resize, sharpen and frame the final image"),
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
  int cx, cy;       // the part of the input the crop lies in, in its pixels
  int cw, ch;       // the crop itself, unless that is turned
  int pw, ph;       // size of the crop
  float mx, my;     // its center in the input
  float cs, sn;     // how it is turned
  float scale;      // how much the picture is resized
  int iw, ih;       // picture inside the frame
  int ow, oh;       // whole output with the frame
  int bx, by;       // frame on the left and on the top
} _finalize_geometry_t;

static inline gboolean _turned(const _finalize_geometry_t *g)
{
  return g->sn != 0.f;
}

// the largest crop of the chosen format that fits, or a smaller one. a
// turned one is made to stay on the image, so no empty corners show
static void _crop(const dt_iop_finalize_data_t *d, const int w, const int h, _finalize_geometry_t *g)
{
  float aspect = (float)w / h;
  if(d->crop_format > DT_FINALIZE_FORMAT_NONE && d->crop_format <= DT_FINALIZE_FORMAT_8X10)
  {
    const float *const mm = _format_mm[d->crop_format];
    const gboolean wide = (w >= h) != (d->crop_turn != FALSE);
    aspect = wide ? mm[0] / mm[1] : mm[1] / mm[0];
  }

  const gboolean turn = fabsf(d->level) > 1e-3f;
  // the same direction as in rotate and perspective
  const float angle = turn ? -CLAMP(d->level, -45.f, 45.f) * (float)M_PI / 180.f : 0.f;
  g->cs = cosf(angle);
  g->sn = sinf(angle);
  const float as = fabsf(g->sn);
  const float fit = fminf(w / (g->cs + as / aspect), h / (as + g->cs / aspect))
    * CLAMP(d->crop_size, 1.f, 100.f) / 100.f;
  g->pw = CLAMP((int)roundf(fit), 1, w);
  g->ph = CLAMP((int)roundf(fit / aspect), 1, h);

  const float x = 0.5f + 0.5f * CLAMP(d->crop_x, -100.f, 100.f) / 100.f;
  const float y = 0.5f + 0.5f * CLAMP(d->crop_y, -100.f, 100.f) / 100.f;
  if(!turn)
  {
    g->cw = g->pw;
    g->ch = g->ph;
    g->cx = (int)roundf(x * (w - g->cw));
    g->cy = (int)roundf(y * (h - g->ch));
    g->mx = g->cx + 0.5f * g->cw;
    g->my = g->cy + 0.5f * g->ch;
    return;
  }

  // the upright box around the turned crop
  const float bw = g->pw * g->cs + g->ph * as;
  const float bh = g->pw * as + g->ph * g->cs;
  g->mx = 0.5f * bw + x * fmaxf(w - bw, 0.f);
  g->my = 0.5f * bh + y * fmaxf(h - bh, 0.f);
  g->cx = CLAMP((int)floorf(g->mx - 0.5f * bw), 0, w - 1);
  g->cy = CLAMP((int)floorf(g->my - 0.5f * bh), 0, h - 1);
  g->cw = CLAMP((int)ceilf(g->mx + 0.5f * bw) - g->cx, 1, w - g->cx);
  g->ch = CLAMP((int)ceilf(g->my + 0.5f * bh) - g->cy, 1, h - g->cy);
}

static _finalize_geometry_t _geometry_full(const dt_iop_finalize_data_t *d,
                                           const int full_w,
                                           const int full_h)
{
  _finalize_geometry_t g;
  _crop(d, full_w, full_h, &g);
  const int w = g.pw;
  const int h = g.ph;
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
  g.cx = CLAMP((int)roundf(f.cx / shrink), 0, w - 1);
  g.cy = CLAMP((int)roundf(f.cy / shrink), 0, h - 1);
  g.cw = CLAMP((int)roundf(f.cw / shrink), 1, w - g.cx);
  g.ch = CLAMP((int)roundf(f.ch / shrink), 1, h - g.cy);
  g.pw = MAX((int)roundf(f.pw / shrink), 1);
  g.ph = MAX((int)roundf(f.ph / shrink), 1);
  g.mx = f.mx / shrink;
  g.my = f.my / shrink;
  g.cs = f.cs;
  g.sn = f.sn;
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
  int cx, cy;       // where the crop starts in the input at its zoom
  float mx, my;     // center of a turned crop, from there and in output pixels
  float cs, sn;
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
  p.cx = (int)roundf(g->cx * in_scale);
  p.cy = (int)roundf(g->cy * in_scale);
  p.ratio = out_scale * g->scale / in_scale;
  p.mx = (g->mx * in_scale - p.cx) * p.ratio;
  p.my = (g->my * in_scale - p.cy) * p.ratio;
  p.cs = g->cs;
  p.sn = g->sn;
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

// where a pixel of the picture lies in the box around the turned crop, both
// at the size of the output
static inline void _turn(const _finalize_place_t *p, const float px, const float py, float *x, float *y)
{
  const float dx = px + 0.5f - 0.5f * p->w;
  const float dy = py + 0.5f - 0.5f * p->h;
  *x = p->cs * dx + p->sn * dy + p->mx - 0.5f;
  *y = -p->sn * dx + p->cs * dy + p->my - 0.5f;
}

// the part of that box a part of the picture is made from
static void _turn_box(const _finalize_place_t *p, const int pad,
                      int *x0, int *y0, int *x1, int *y1)
{
  float lx = FLT_MAX, ly = FLT_MAX, hx = -FLT_MAX, hy = -FLT_MAX;
  for(int k = 0; k < 4; k++)
  {
    float x, y;
    _turn(p, k & 1 ? *x1 : *x0, k & 2 ? *y1 : *y0, &x, &y);
    lx = fminf(lx, x);
    ly = fminf(ly, y);
    hx = fmaxf(hx, x);
    hy = fmaxf(hy, y);
  }
  *x0 = MAX((int)floorf(lx) - pad, 0);
  *y0 = MAX((int)floorf(ly) - pad, 0);
  *x1 = MAX((int)ceilf(hx) + pad, *x0 + 1);
  *y1 = MAX((int)ceilf(hy) + pad, *y0 + 1);
}

gboolean distort_transform(dt_iop_module_t *self,
                           dt_dev_pixelpipe_iop_t *piece,
                           float *const restrict points,
                           size_t points_count)
{
  const dt_iop_finalize_data_t *d = piece->data;
  const _finalize_geometry_t g = _geometry(d, piece, piece->buf_in.width, piece->buf_in.height);
  if(!_sizes_from_here(piece, &g)) return TRUE;
  const float sx = (float)g.iw / MAX(g.pw, 1);
  const float sy = (float)g.ih / MAX(g.ph, 1);

  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    const float x = points[i] - g.mx;
    const float y = points[i + 1] - g.my;
    points[i] = (g.cs * x - g.sn * y + 0.5f * g.pw) * sx + g.bx;
    points[i + 1] = (g.sn * x + g.cs * y + 0.5f * g.ph) * sy + g.by;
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
  const float sx = (float)g.iw / MAX(g.pw, 1);
  const float sy = (float)g.ih / MAX(g.ph, 1);

  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    const float x = (points[i] - g.bx) / sx - 0.5f * g.pw;
    const float y = (points[i + 1] - g.by) / sy - 0.5f * g.ph;
    points[i] = g.cs * x + g.sn * y + g.mx;
    points[i + 1] = -g.sn * x + g.cs * y + g.my;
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
        float bx = px, by = py;
        if(_turned(&g)) _turn(&p, px, py, &bx, &by);
        const float x = bx / p.ratio + p.cx - roi_in->x;
        const float y = by / p.ratio + p.cy - roi_in->y;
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

  // the crop is all there is of the input, nothing outside it is asked for
  const int img_w = MAX(MIN((int)roundf(g.cw * in_scale),
                            (int)roundf(piece->buf_in.width * in_scale) - p.cx), 1);
  const int img_h = MAX(MIN((int)roundf(g.ch * in_scale),
                            (int)roundf(piece->buf_in.height * in_scale) - p.cy), 1);

  int x0, y0, x1, y1;
  if(!_needed(&p, roi_out, _margin(roi_out->scale), &x0, &y0, &x1, &y1))
  {
    // nothing of the picture is visible: still ask for a little
    roi_in->x = p.cx;
    roi_in->y = p.cy;
    roi_in->width = MIN(img_w, 16);
    roi_in->height = MIN(img_h, 16);
    return;
  }

  // room for the resampling filter around the needed part
  const dt_interpolation_t *itor = dt_interpolation_new(DT_INTERPOLATION_USERPREF);
  if(_turned(&g)) _turn_box(&p, itor->width + 1, &x0, &y0, &x1, &y1);
  const int pad = (int)ceilf(itor->width / fminf(p.ratio, 1.f)) + 2;

  const int ix0 = MAX((int)floorf(x0 / p.ratio) - pad, 0);
  const int iy0 = MAX((int)floorf(y0 / p.ratio) - pad, 0);
  const int ix1 = MIN((int)ceilf(x1 / p.ratio) + pad, img_w);
  const int iy1 = MIN((int)ceilf(y1 / p.ratio) + pad, img_h);

  roi_in->x = MIN(ix0, img_w - 1);
  roi_in->y = MIN(iy0, img_h - 1);
  roi_in->width = MAX(ix1 - roi_in->x, 1);
  roi_in->height = MAX(iy1 - roi_in->y, 1);
  roi_in->x += p.cx;
  roi_in->y += p.cy;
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
  // where the input starts, seen from the crop
  const int in_x = roi_in->x - p.cx;
  const int in_y = roi_in->y - p.cy;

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
  const int pic_w = x1 - x0;
  const int pic_h = y1 - y0;
  const int pic_x = x0;
  const int pic_y = y0;

  // a turned crop is made in two steps: the box around it is resized like
  // any other picture, then the crop is taken out of that at the same size
  const gboolean turned = _turned(&g);
  const dt_interpolation_t *itor = dt_interpolation_new(DT_INTERPOLATION_USERPREF);
  if(turned)
  {
    _turn_box(&p, itor->width + 1, &x0, &y0, &x1, &y1);
    x1 = MAX(MIN(x1, (int)ceilf((in_x + roi_in->width) * p.ratio)), x0 + 1);
    y1 = MAX(MIN(y1, (int)ceilf((in_y + roi_in->height) * p.ratio)), y0 + 1);
  }
  int sw = x1 - x0;
  int sh = y1 - y0;

  // the pixels here carry the output profile's tone curve. resizing them
  // like that darkens fine bright detail, so the curve is taken off for the
  // resize and put back after, and the same for turning it. a plain copy
  // needs none of that
  const gboolean resize = fabsf(p.ratio - 1.f) > 1e-6f;
  const dt_iop_order_iccprofile_info_t *const profile
      = resize || turned ? dt_ioppr_get_pipe_output_profile_info(piece->pipe) : NULL;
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
      const int iy = CLAMP(y0 + j - in_y, 0, roi_in->height - 1);
      for(int i = 0; i < sw; i++)
      {
        const int ix = CLAMP(x0 + i - in_x, 0, roi_in->width - 1);
        const float *const from = in + 4 * ((size_t)iy * roi_in->width + ix);
        float *const to = sized + 4 * ((size_t)j * sw + i);
        if(profile) dt_ioppr_decode_rgb(from, to, profile);
        else copy_pixel(to, from);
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

    const dt_iop_roi_t from = { .x = in_x, .y = in_y,
                                .width = roi_in->width, .height = roi_in->height,
                                .scale = 1.f };
    const dt_iop_roi_t to = { .x = x0, .y = y0, .width = sw, .height = sh, .scale = p.ratio };
    dt_interpolation_resample_tile(itor, sized, &to, linear, &from);
    dt_free_align(linear);
  }

  if(turned)
  {
    float *box = sized;
    sized = dt_alloc_align_float(4 * (size_t)pic_w * pic_h);
    if(!sized)
    {
      dt_free_align(box);
      return;
    }
    DT_OMP_FOR()
    for(int j = 0; j < pic_h; j++)
      for(int i = 0; i < pic_w; i++)
      {
        float x, y;
        _turn(&p, pic_x + i, pic_y + j, &x, &y);
        dt_interpolation_compute_pixel4c(itor, box, sized + 4 * ((size_t)j * pic_w + i),
                                         CLAMP(x - x0, 0.f, sw - 1.f), CLAMP(y - y0, 0.f, sh - 1.f),
                                         sw, sh, 4 * sw);
      }
    dt_free_align(box);
    x0 = pic_x;
    y0 = pic_y;
    sw = pic_w;
    sh = pic_h;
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

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  dt_iop_finalize_gui_data_t *g = self->gui_data;
  const dt_iop_finalize_params_t *const p = self->params;
  if(!w || w == g->crop_format)
    gtk_widget_set_sensitive(g->crop_turn, p->crop_format != DT_FINALIZE_FORMAT_NONE
                                             && p->crop_format != DT_FINALIZE_FORMAT_66);
}

void gui_update(dt_iop_module_t *self)
{
  dt_iop_finalize_gui_data_t *g = self->gui_data;
  _show_long_side(self);
  gui_changed(self, NULL, NULL);
  dt_gui_update_collapsible_section(&g->crop_section);
}

static GtkWidget *_crop_slider(dt_iop_module_t *self, const char *param, const char *tooltip)
{
  GtkWidget *w = dt_bauhaus_slider_from_params(self, param);
  dt_bauhaus_slider_set_format(w, "%");
  // the values are already in percent
  dt_bauhaus_slider_set_factor(w, 1.0f);
  dt_bauhaus_slider_set_digits(w, 1);
  gtk_widget_set_tooltip_text(w, tooltip);
  return w;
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
                              _("long side in pixels, frame included. 0 keeps the size.\n"
                                "export with the size set to 0 x 0"));
  g_signal_connect(G_OBJECT(g->long_side), "activate", G_CALLBACK(_long_side_activate), self);
  dt_gui_connect_focus(g->long_side, NULL, _long_side_leave, self);
  dt_gui_box_add(self->widget, dt_gui_hbox(label, g->long_side, dt_ui_label_new(_("px"))));

  g->full_preview = dt_bauhaus_toggle_from_params(self, "full_preview");
  gtk_widget_set_tooltip_text(g->full_preview,
                              _("show the exact exported pixels at 100% zoom. slower"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "sharpening")));
  g->amount = dt_bauhaus_slider_from_params(self, "amount");
  dt_bauhaus_slider_set_format(g->amount, "%");
  dt_bauhaus_slider_set_digits(g->amount, 0);
  gtk_widget_set_tooltip_text(g->amount, _("0% is off"));

  g->radius = dt_bauhaus_slider_from_params(self, "radius");
  dt_bauhaus_slider_set_format(g->radius, " px");
  dt_bauhaus_slider_set_digits(g->radius, 2);
  gtk_widget_set_tooltip_text(g->radius,
                              _("size of the sharpened details, in exported pixels.\n"
                                "judge it at 100% zoom"));

  g->threshold = dt_bauhaus_slider_from_params(self, "threshold");
  dt_bauhaus_slider_set_format(g->threshold, "%");
  dt_bauhaus_slider_set_digits(g->threshold, 1);
  gtk_widget_set_tooltip_text(g->threshold,
                              _("higher leaves grain and noise unsharpened"));

  g->halo_limit = dt_bauhaus_slider_from_params(self, "halo_limit");
  dt_bauhaus_slider_set_format(g->halo_limit, "%");
  dt_bauhaus_slider_set_digits(g->halo_limit, 0);
  gtk_widget_set_tooltip_text(g->halo_limit,
                              _("higher keeps bright and dark outlines down"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "frame")));
  g->shape = dt_bauhaus_combobox_from_params(self, "shape");
  gtk_widget_set_tooltip_text(g->shape,
                              _("same border on every side, or a square image"));

  g->border = dt_bauhaus_slider_from_params(self, "border");
  dt_bauhaus_slider_set_format(g->border, "%");
  dt_bauhaus_slider_set_digits(g->border, 1);
  gtk_widget_set_tooltip_text(g->border,
                              _("width of the white frame. 0% is none"));

  dt_gui_new_collapsible_section(&g->crop_section, "plugins/darkroom/finalize/expand_crop",
                                 C_("section", "crop"), GTK_BOX(self->widget), DT_ACTION(self));
  GtkWidget *main_box = self->widget;
  self->widget = GTK_WIDGET(g->crop_section.container);
  g->crop_format = dt_bauhaus_combobox_from_params(self, "crop_format");
  gtk_widget_set_tooltip_text(g->crop_format,
                              _("crops the finished image to the shape of this film.\n"
                                "upright for vertical images"));
  // the ratio after the name, as in the crop module. formats that show the same
  // one share an entry. edits that use another of them still load, see
  // dt_bauhaus_combobox_set_from_value()
  gchar *ratios[G_N_ELEMENTS(_format_mm)] = { NULL };
  gchar *names[G_N_ELEMENTS(_format_mm)] = { NULL };
  for(int k = 1; k < G_N_ELEMENTS(_format_mm); k++)
  {
    ratios[k] = g_strdup_printf("%4.2f", _format_mm[k][0] / _format_mm[k][1]);
    int first = 1;
    while(strcmp(ratios[first], ratios[k])) first++;
    // three names would push the ratio out of view, and this one is 35mm film too
    if(k == DT_FINALIZE_FORMAT_VV) continue;
    const char *name = dt_bauhaus_combobox_get_entry(g->crop_format, k);
    dt_util_str_cat(&names[first], "%s%s", names[first] ? ", " : "", name);
  }
  for(int k = G_N_ELEMENTS(_format_mm) - 1; k > 0; k--)
  {
    if(names[k])
    {
      dt_util_str_cat(&names[k], "  %s", ratios[k]);
      dt_bauhaus_combobox_set_entry_label(g->crop_format, k, names[k]);
    }
    else
      dt_bauhaus_combobox_remove_at(g->crop_format, k);
    g_free(names[k]);
    g_free(ratios[k]);
  }
  g->crop_turn = dt_bauhaus_toggle_from_params(self, "crop_turn");
  gtk_widget_set_tooltip_text(g->crop_turn,
                              _("upright instead of wide, or the other way around"));
  g->level = dt_bauhaus_slider_from_params(self, "level");
  dt_bauhaus_slider_set_format(g->level, "°");
  dt_bauhaus_slider_set_digits(g->level, 2);
  gtk_widget_set_tooltip_text(g->level,
                              _("turns the image to straighten it.\n"
                                "the crop gets smaller, so no empty corners show"));
  g->crop_size = _crop_slider(self, "crop_size", _("100% is the largest that fits.\n"
                                                 "smaller leaves room to move it both ways"));
  g->crop_x = _crop_slider(self, "crop_x", _("moves the crop left or right"));
  g->crop_y = _crop_slider(self, "crop_y", _("moves the crop up or down"));
  self->widget = main_box;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-mode cstyle; indent-width 2; replace-tabs on; remove-trailing-spaces modified;
// clang-format on
