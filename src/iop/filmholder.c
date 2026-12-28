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

// film holder: what a scan of a negative shows around the film. the holder's
// opening, with rounded corners and an uneven edge, covers the outer part of
// the film, and a little light falls on it. sprocket holes are places without
// film, where the light of the scan comes through brighter than anywhere.
// it belongs between the film simulation and the module that inverts it.

#include "bauhaus/bauhaus.h"
#include "common/opencl.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "iop/film_edge.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(9, dt_iop_filmholder_params_t)

typedef enum dt_iop_filmholder_shape_t
{
  DT_FILMHOLDER_KS = 0,   // $DESCRIPTION: "photo film (KS)"
  DT_FILMHOLDER_BH = 1,   // $DESCRIPTION: "cine negative (BH)"
  DT_FILMHOLDER_DH = 2,   // $DESCRIPTION: "cine intermediate (DH)"
} dt_iop_filmholder_shape_t;

typedef enum dt_iop_filmholder_type_t
{
  DT_FILMHOLDER_MACHINED = 0,    // $DESCRIPTION: "machined"
  DT_FILMHOLDER_FILED_CRISP = 1, // $DESCRIPTION: "filed out, crisp"
  DT_FILMHOLDER_FILED_ROUGH = 2, // $DESCRIPTION: "filed out, rough"
  DT_FILMHOLDER_FILED_SOFT = 3,  // $DESCRIPTION: "filed out, soft"
} dt_iop_filmholder_type_t;

typedef struct dt_iop_filmholder_params_t
{
  gboolean holder;      // $DEFAULT: TRUE $DESCRIPTION: "film holder"
  float sides;          // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 0.8 $DESCRIPTION: "sides"
  float top_bottom;     // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 0.8 $DESCRIPTION: "top and bottom"
  float overlap;        // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.3 $DESCRIPTION: "overlap"
  float shift_x;        // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "horizontal shift"
  float shift_y;        // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "vertical shift"
  float rotation;       // $MIN: -5.0 $MAX: 5.0 $DEFAULT: 0.0 $DESCRIPTION: "rotation"
  float jitter;         // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 20.0 $DESCRIPTION: "random placement"
  float corner;         // $MIN: 0.0 $MAX: 5.0 $DEFAULT: 1.5 $DESCRIPTION: "corner radius"
  float softness;       // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.12 $DESCRIPTION: "softness"
  float waviness;       // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 0.15 $DESCRIPTION: "waviness"
  float roughness;      // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.08 $DESCRIPTION: "roughness"
  float bow;            // $MIN: -2.0 $MAX: 2.0 $DEFAULT: 0.25 $DESCRIPTION: "bow"
  int variant;          // $MIN: 0 $MAX: 999 $DEFAULT: 0 $DESCRIPTION: "edge variant"
  float light;          // $MIN: 0.0 $MAX: 150.0 $DEFAULT: 7.0 $DESCRIPTION: "holder light"
  float light_width;    // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 0.5 $DESCRIPTION: "light width"
  float wear;           // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "wear"
  gboolean holes;       // $DEFAULT: TRUE $DESCRIPTION: "sprocket holes"
  dt_iop_filmholder_shape_t hole_shape; // $DEFAULT: DT_FILMHOLDER_KS $DESCRIPTION: "shape"
  float hole_round;     // $MIN: 0.0 $MAX: 190.0 $DEFAULT: 100.0 $DESCRIPTION: "roundness"
  float hole_softness;  // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.04 $DESCRIPTION: "softness"
  int hole_count;       // $MIN: 1 $MAX: 16 $DEFAULT: 8 $DESCRIPTION: "holes per frame"
  float hole_reach;     // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 1.2 $DESCRIPTION: "reach"
  float hole_offset;    // $MIN: -50.0 $MAX: 50.0 $DEFAULT: 0.0 $DESCRIPTION: "offset"
  float hole_light;     // $MIN: 0.0 $MAX: 200.0 $DEFAULT: 100.0 $DESCRIPTION: "light"
  float hole_rim;       // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 60.0 $DESCRIPTION: "rim"
  float hole_size;      // $MIN: 75.0 $MAX: 125.0 $DEFAULT: 100.0 $DESCRIPTION: "size"
  float light_tint;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "film tint"
  float hole_shift;     // $MIN: -3.0 $MAX: 3.0 $DEFAULT: 0.0 $DESCRIPTION: "asymmetry"
  float hole_tilt;      // $MIN: -3.0 $MAX: 3.0 $DEFAULT: 0.0 $DESCRIPTION: "tilt"
  dt_iop_filmholder_type_t type; // $DEFAULT: DT_FILMHOLDER_MACHINED $DESCRIPTION: "type"
  float gap;            // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.0 $DESCRIPTION: "gap"
  float corner_uneven;  // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "uneven corners"
  float depth;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "thickness"
  float picture_light;  // $MIN: 0.0 $MAX: 200.0 $DEFAULT: 100.0 $DESCRIPTION: "picture light"
  // one more for each type, 50% is about like on scans
  float marks;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "tool marks"
  float torn;           // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "torn patches"
  float specks;         // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "specks"
  float shadow;         // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "frame shadow"
  float flaws;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "imperfections"
} dt_iop_filmholder_params_t;

typedef dt_iop_filmholder_params_t dt_iop_filmholder_data_t;

typedef struct dt_iop_filmholder_global_data_t
{
  int kernel_filmholder, kernel_view;
} dt_iop_filmholder_global_data_t;

typedef struct dt_iop_filmholder_gui_data_t
{
  GtkNotebook *notebook;
  dt_gui_collapsible_section_t light_section, texture_section, place_section, edge_section;
  GtkWidget *holder, *type, *sides, *top_bottom, *overlap, *gap, *depth;
  GtkWidget *light, *light_width, *picture_light, *light_tint, *shadow;
  GtkWidget *wear, *marks, *torn, *specks, *flaws;
  GtkWidget *shift_x, *shift_y, *rotation, *jitter;
  GtkWidget *corner, *corner_uneven, *softness, *waviness, *roughness, *bow, *variant;
  GtkWidget *holes, *hole_shape, *hole_round, *hole_softness, *hole_count, *hole_size;
  GtkWidget *hole_reach, *hole_offset, *hole_shift, *hole_tilt, *hole_light, *hole_rim;
} dt_iop_filmholder_gui_data_t;

// the two rows of holes along the long sides, all sizes in long sides
typedef struct dt_film_holes_t
{
  int on, along_x;
  float arc;               // radius of the inner end, 0 for a straight one
  float half, end;         // from the center to a row's side and to its ends
  float reach, width, depth, pitch, radius, offset;
  float shift, cs, sn;     // the film is one piece, so both rows move together
  float bow, soft, rim_width;
  float light, rim;
} dt_film_holes_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  if(old_version < 1 || old_version > 8) return 1;
  dt_iop_filmholder_params_t *n = calloc(1, sizeof(dt_iop_filmholder_params_t));
  if(!n) return 1;
  // each version added something at the end: v2 the size of the holes, v3 the
  // tint of the light and where the film lies, v4 the type of the holder, v5
  // the uneven corners, which filed out ones always had, v6 the thickness,
  // v7 the light from the picture, v8 one setting for each type,
  // v9 the imperfections
  const size_t size[] = { offsetof(dt_iop_filmholder_params_t, hole_size),
                          offsetof(dt_iop_filmholder_params_t, light_tint),
                          offsetof(dt_iop_filmholder_params_t, type),
                          offsetof(dt_iop_filmholder_params_t, corner_uneven),
                          offsetof(dt_iop_filmholder_params_t, depth),
                          offsetof(dt_iop_filmholder_params_t, picture_light),
                          offsetof(dt_iop_filmholder_params_t, marks),
                          offsetof(dt_iop_filmholder_params_t, flaws) };
  n->hole_size = 100.0f;
  memcpy(n, old_params, size[old_version - 1]);
  if(old_version < 8) n->marks = n->torn = n->specks = n->shadow = 50.0f;
  if(n->type != DT_FILMHOLDER_MACHINED)
  {
    if(old_version < 5) n->corner_uneven = 55.0f;
    if(old_version < 6) n->depth = 50.0f;
  }
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmholder_params_t);
  *new_version = 9;
  return 0;
}

const char *name()
{
  return _("film holder");
}

const char *aliases()
{
  return _("frame|border|sprocket|perforation|scan");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("film holder and sprocket holes, like in a scan of a negative.\n"
       "place it between a film simulation and its inversion"),
     _("creative"),
     _("linear, RGB"),
     _("linear, RGB"),
     _("linear, RGB"));
}

int default_group()
{
  return IOP_GROUP_EFFECT | IOP_GROUP_EFFECTS;
}

int operation_tags()
{
  return IOP_TAG_DISTORT;
}

int flags()
{
  // not tileable: the canvas grows, and darktable's tiling assumes a module
  // keeps the pixel count
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_ONE_INSTANCE;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

// the furthest the shadow of a matte holder gets into the frame
#define SHADOW_REACH 0.045f

static void _setup(const dt_dev_pixelpipe_iop_t *const piece,
                   const int width,
                   const int height,
                   const float scale,
                   dt_film_edge_t *const g)
{
  const dt_iop_filmholder_data_t *const d = piece->data;
  const dt_film_edge_params_t e = {
    .sides = d->holder ? d->sides : 0.0f,
    .top_bottom = d->holder ? d->top_bottom : 0.0f, .overlap = d->overlap,
    .shift_x = d->shift_x, .shift_y = d->shift_y,
    .rotation = d->rotation, .jitter = d->jitter,
    .corner = d->corner, .softness = d->softness,
    .corner_uneven = d->corner_uneven,
    .waviness = d->waviness, .roughness = d->roughness, .bow = d->bow,
    .variant = d->variant, .salt = 0x51ed270bU, .shift_opening = TRUE };
  _film_edge_setup(&e, piece->pipe->image.id, width, height, scale, g);
  // without a holder the opening is far bigger than the film
  if(!d->holder) g->ax = g->ay = 100.0f;
  else if(d->type == DT_FILMHOLDER_FILED_SOFT) g->reach += SHADOW_REACH;

  // softness is the holder out of focus, so the small bumps go with it
  g->blur = g->soft / FILM_EDGE_ROUGH_LENGTH;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, sizeof(dt_iop_filmholder_params_t));
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1, sizeof(dt_iop_filmholder_data_t));
}

void cleanup_pipe(dt_iop_module_t *self,
                  dt_dev_pixelpipe_t *pipe,
                  dt_dev_pixelpipe_iop_t *piece)
{
  free(piece->data);
  piece->data = NULL;
}

void modify_roi_out(dt_iop_module_t *self,
                    dt_dev_pixelpipe_iop_t *piece,
                    dt_iop_roi_t *roi_out,
                    const dt_iop_roi_t *roi_in)
{
  *roi_out = *roi_in;
  dt_film_edge_t g;
  _setup(piece, roi_in->width, roi_in->height, 1.0f, &g);
  roi_out->width = roi_in->width + g.bl + g.br;
  roi_out->height = roi_in->height + g.bt + g.bb;
}

// how far the light on the holder comes from, in heights of the holder
#define VIEW_REACH 4.0f

// a couple of mm, in long sides of the film
static float _plate_height(const dt_iop_filmholder_data_t *const d)
{
  return 0.015f + 0.06f * d->depth / 100.0f;
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, 1.0f, &g);
  _film_edge_roi_in(&g, piece, roi_out, roi_in);

  // the light on the holder needs the picture next to it
  const dt_iop_filmholder_data_t *const d = piece->data;
  if(!d->holder || d->picture_light <= 0.0f) return;
  dt_film_edge_grid_t m;
  _film_edge_grid(&g, piece, roi_out->scale, &m);
  const float x0 = (roi_out->x - m.ox - m.cx) * m.to_l;
  const float y0 = (roi_out->y - m.oy - m.cy) * m.to_l;
  const float x1 = x0 + roi_out->width * m.to_l, y1 = y0 + roi_out->height * m.to_l;
  const float clear = g.reach + g.corner + g.soft + 0.02f;
  if(x0 > clear - g.ax && x1 < g.ax - clear && y0 > clear - g.ay && y1 < g.ay - clear) return;

  const int more = (int)ceilf(VIEW_REACH * 1.1f * _plate_height(d) / m.to_l);
  const int left = MAX(0, roi_in->x - more), top = MAX(0, roi_in->y - more);
  roi_in->width = MIN(m.pw, roi_in->x + roi_in->width + more) - left;
  roi_in->height = MIN(m.ph, roi_in->y + roi_in->height + more) - top;
  roi_in->x = left;
  roi_in->y = top;
}

int distort_transform(dt_iop_module_t *self,
                      dt_dev_pixelpipe_iop_t *piece,
                      float *points,
                      const size_t points_count)
{
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, 1.0f, &g);
  _film_edge_move(points, points_count, g.bl, g.bt);
  return 1;
}

int distort_backtransform(dt_iop_module_t *self,
                          dt_dev_pixelpipe_iop_t *piece,
                          float *points,
                          size_t points_count)
{
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, 1.0f, &g);
  _film_edge_move(points, points_count, -g.bl, -g.bt);
  return 1;
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, 1.0f, &g);
  _film_edge_mask(&g, piece, in, out, roi_in, roi_out);
}

// 35 mm film: a frame is 36 mm long and moves on by 38 mm, which is 8 holes
#define FRAME_MM 36.0f
#define ADVANCE_MM 38.0f
#define HOLE_PITCH_MM 4.75f
#define HOLE_DEPTH_MM 2.794f

// how much of the film's length is picture: what film gate got, compared to
// what it made of it
static float _picture_share(const dt_dev_pixelpipe_iop_t *const piece)
{
  for(const GList *l = piece->pipe->nodes; l; l = g_list_next(l))
  {
    const dt_dev_pixelpipe_iop_t *const p = l->data;
    if(p == piece) break;
    if(!p->enabled || !dt_iop_module_is(p->module, "filmgate")) continue;
    const gboolean wide = p->buf_in.width >= p->buf_in.height;
    const float in = wide ? p->buf_in.width : p->buf_in.height;
    const float out = wide ? p->buf_out.width : p->buf_out.height;
    if(in > 0.0f && out >= in) return in / out;
  }
  return 1.0f;
}

static void _holes_setup(const dt_dev_pixelpipe_iop_t *const piece,
                         const dt_film_edge_t *const g,
                         const float pixel,
                         dt_film_holes_t *const h)
{
  // width along the film and corner radius in mm. the ends of a BH hole are
  // part of a circle and meet its sides in sharp corners
  static const float width[] = { 1.981f, 1.854f, 1.854f };
  static const float corner[] = { 0.508f, 0.0f, 0.330f };
  static const float arc[] = { 0.0f, 1.397f, 0.0f };

  const dt_iop_filmholder_data_t *const d = piece->data;
  const int shape = CLAMP(d->hole_shape, DT_FILMHOLDER_KS, DT_FILMHOLDER_DH);
  const int count = MAX(1, d->hole_count);
  h->on = d->holes;
  h->along_x = g->hx >= g->hy;
  h->half = fminf(g->hx, g->hy);
  h->end = fmaxf(g->hx, g->hy);
  h->reach = d->hole_reach / 100.0f;
  h->pitch = _picture_share(piece) * ADVANCE_MM / FRAME_MM / count;
  const float mm = h->pitch / HOLE_PITCH_MM * d->hole_size / 100.0f;
  h->width = 0.5f * width[shape] * mm;
  h->depth = 0.5f * HOLE_DEPTH_MM * mm;
  h->arc = arc[shape] * mm;
  h->radius = fminf(corner[shape] * mm * d->hole_round / 100.0f, h->width);
  // an even number of holes leaves the middle of the frame between two of
  // them. the film moves on by whole holes, so from one image to the next
  // they only wander a little
  h->offset = h->pitch * ((count % 2 ? 0.0f : 0.5f)
                          + d->hole_offset / 100.0f + 0.25f * g->phase);
  h->shift = d->hole_shift / 100.0f;
  const float tilt = d->hole_tilt * (float)M_PI / 180.0f;
  h->cs = cosf(tilt);
  h->sn = h->along_x ? sinf(tilt) : -sinf(tilt);
  h->bow = g->bow;
  // the film is in focus, so by default its holes are sharper than the
  // holder's edge. the rim goes with it, or a soft hole would swallow it
  const float soft = d->hole_softness / 100.0f;
  h->soft = fmaxf(soft, 0.7f * pixel);
  h->rim_width = fmaxf(1.5f * soft, 0.8f * pixel);
  h->light = d->hole_light / 100.0f;
  h->rim = d->hole_rim / 100.0f;
}

// the light a holder shows. it is opaque, but the cut wall of its opening
// catches some of the light from below: a thin strip along the edge, with
// lines from how it was made, and worn where it ends
typedef struct dt_film_shine_t
{
  int type;
  float light, width, gap, wear, pixel, soft, depth;
  float own;               // the setting of this type, 1 is like on scans
  float ax, ay;            // half the size of the opening
  float gain[3], bend[3];  // tint of the light, and how it changes with it
  uint32_t seed;
} dt_film_shine_t;

// green light through unexposed color negative film
#define FILM_BASE_GREEN 0.28f

// never quite no light: that would be an endless density after the inversion,
// and sharpening there turns the end of the soft edge into jagged pixels
#define LEAST_LIGHT 0.0001845f

static void _shine_setup(const dt_iop_filmholder_data_t *const d,
                         const dt_film_edge_t *const g,
                         const float pixel,
                         dt_film_shine_t *const s)
{
  // same scale as film gate's fog: 100% is as much light as a middle gray
  s->light = 0.1845f * d->light / 100.0f;
  s->type = d->type;
  s->width = d->light_width / 100.0f;
  s->gap = d->type == DT_FILMHOLDER_MACHINED ? 0.0f : d->gap / 100.0f;
  s->wear = d->wear / 100.0f;
  s->own = 0.02f * (d->type == DT_FILMHOLDER_FILED_CRISP ? d->torn
                    : d->type == DT_FILMHOLDER_FILED_ROUGH ? d->specks
                    : d->type == DT_FILMHOLDER_FILED_SOFT ? d->shadow : d->marks);
  s->pixel = pixel;
  s->soft = g->soft;
  s->depth = d->depth / 100.0f;
  s->ax = g->ax;
  s->ay = g->ay;
  // fitted to Kodak's color negative films, which are all much alike: their
  // orange base, and that they get denser in blue than in red
  static const float base[] = { 0.26f, 0.0f, -0.29f };
  static const float bend[] = { -0.17f, 0.0f, 0.20f };
  for(int c = 0; c < 3; c++)
  {
    s->gain[c] = powf(10.0f, base[c] * d->light_tint / 100.0f);
    s->bend[c] = bend[c] * d->light_tint / 100.0f;
  }
  s->seed = g->seed ^ 0x3c6ef372U;
}

// which way the wall faces at (x, y), seen in the turned opening (u, v). returns
// the corner it is closest to
static inline int _facing(const dt_film_edge_t *const g, const float x, const float y,
                          float *const u, float *const v, float *const fx, float *const fy)
{
  *u = g->cs * x + g->sn * y;
  *v = -g->sn * x + g->cs * y;
  const int k = (*v > 0.0f ? 2 : 0) + (*u > 0.0f ? 1 : 0);
  const float qx = fabsf(*u) - g->ax + (*u > 0.0f ? g->over[1] : g->over[0]) + g->corners[k];
  const float qy = fabsf(*v) - g->ay + (*v > 0.0f ? g->over[3] : g->over[2]) + g->corners[k];
  *fx = fmaxf(qx, 0.0f);
  *fy = fmaxf(qy, 0.0f);
  if(*fx + *fy <= 0.0f)
  {
    if(qx > qy) *fx = 1.0f; else *fy = 1.0f;
  }
  const float len = sqrtf(*fx * *fx + *fy * *fy);
  *fx *= (*u > 0.0f ? 1.0f : -1.0f) / len;
  *fy *= (*v > 0.0f ? 1.0f : -1.0f) / len;
  return k;
}

// a holder has a thickness. its lower edge lies on the film, the upper one is
// closer to the lens: seen from there they are never quite one above the
// other, and each side shows more or less of the wall and catches its own light
static inline void _look_at(const dt_film_shine_t *const s, const dt_film_edge_t *const g,
                            const float x, const float y,
                            float *const gap, float *const width, float *const light)
{
  *gap = s->gap;
  *width = s->width;
  *light = s->light;
  if(s->depth <= 0.0f) return;

  float u, v, fx, fy;
  const int k = _facing(g, x, y, &u, &v, &fx, &fy);
  const float round = 4.0f * fx * fx * fy * fy;

  const uint32_t seed = s->seed + 0x6a09e667U;
  float lean[6];
  for(int i = 0; i < 6; i++)
  {
    // never close to 0, or both edges would line up after all
    const float c = 2.0f * _cell(i, seed) - 1.0f;
    lean[i] = c < 0.0f ? 0.5f * c - 0.5f : 0.5f * c + 0.5f;
  }
  const float turn = (2.0f * _cell(6, seed) - 1.0f) * (u * fy - v * fx) / g->ax;
  const float own = 2.0f * _cell(8 + k, seed) - 1.0f;
  const float own2 = 2.0f * _cell(12 + k, seed) - 1.0f;

  *gap *= fmaxf(1.0f + s->depth * (1.2f * (lean[0] * fx + lean[1] * fy) + 0.6f * turn + 1.0f * round * own), 0.0f);
  // more of the walls that are further from the middle
  *width *= fmaxf(1.0f + s->depth * (0.5f * (fx * fx - fy * fy) + 0.7f * (lean[2] * fx + lean[3] * fy)
                                     + 0.4f * round * own2), 0.25f);
  *light *= exp2f(s->depth * 1.2f * (lean[4] * fx + lean[5] * fy));
}

// soft random patches from 0 to 1, two layers
static inline float _patches(float x, float y, float blur, uint32_t seed)
{
  float sum = 0.0f, amp = 0.65f;
  for(int k = 0; k < 2; k++)
  {
    const float fx = floorf(x), fy = floorf(y);
    const float rx = x - fx, ry = y - fy;
    const float wx = rx * rx * (3.0f - 2.0f * rx), wy = ry * ry * (3.0f - 2.0f * ry);
    const int i = (int)fx, j = (int)fy;
    const uint32_t s0 = _hash((uint32_t)j * 0x85ebca6bU ^ seed);
    const uint32_t s1 = _hash((uint32_t)(j + 1) * 0x85ebca6bU ^ seed);
    const float a = _cell(i, s0) + (_cell(i + 1, s0) - _cell(i, s0)) * wx;
    const float b = _cell(i, s1) + (_cell(i + 1, s1) - _cell(i, s1)) * wx;
    sum += amp * (0.5f + (a + (b - a) * wy - 0.5f) * _in_focus(blur));
    amp = 0.35f;
    blur *= 2.0f;
    // the second layer is turned, or the grid behind both would show
    const float tx = 1.6f * x - 1.2f * y;
    y = 1.2f * x + 1.6f * y;
    x = tx;
    seed += 0x632be5abU;
  }
  return sum;
}

// points across a blur of 1 to both sides, each standing for as much light
#define BLUR_POINTS 12
static const float _blur_point[BLUR_POINTS] =
  { -0.7540f, -0.5579f, -0.4122f, -0.2855f, -0.1683f, -0.0556f,
     0.0556f,  0.1683f,  0.2855f,  0.4122f,  0.5579f,  0.7540f };

// light from the holder at (x, y), dist away from its opening. hole is how
// much of a sprocket hole lies below: more light gets to the wall there.
// the holder is out of focus by the softness of its edge, and so is all of
// this
static inline float _shine(const dt_film_shine_t *const s,
                           const float x, const float y, const float dist, const float hole)
{
  if(dist < -s->soft) return 0.0f;
  // more out of focus toward the upper edge
  const float spread = s->soft * (1.0f + 1.6f * s->depth * CLAMP(dist / fmaxf(s->width, 1e-6f), 0.0f, 1.5f));
  if(s->width <= 0.0f || dist > 2.0f * s->width + spread + 2.0f * s->pixel)
    return LEAST_LIGHT;

  // what is too fine for this view averages out just like what is blurred
  const float blur = sqrtf(spread * spread + 2.25f * s->pixel * s->pixel);

  // crumbs where the strip ends. they are no deeper than they are wide:
  // steep ones turn into jagged pixels when the print gets sharpened
  const float crumb = 0.45f * fminf(s->width, 0.006f);
  const float worn = s->wear * crumb
    * (2.0f * _patches(x / crumb, y / crumb, blur / crumb, s->seed) - 1.1f);
  const float end = s->width + worn;
  const float end_soft = fmaxf(0.4f * s->width, 1.5f * s->pixel);

  // lines along the edge that come and go, and slow changes of the light
  const float gone = _patches(x / 0.02f, y / 0.02f, blur / 0.02f, s->seed + 2U);
  const float slow = _patches(x / 0.09f, y / 0.09f, blur / 0.09f, s->seed + 3U) - 0.5f;
  // the points below blur the lines, this only covers the gaps between them
  const float gaps = sqrtf(0.0625f * spread * spread + 2.25f * s->pixel * s->pixel);
  const float lines = 5.0f * s->own * s->wear * gone;
  const float light = s->light * exp2f(3.0f * s->wear * slow) * (1.0f + 2.5f * hole);

  float sum = 0.0f;
  for(int k = 0; k < BLUR_POINTS; k++)
  {
    const float at = dist + spread * _blur_point[k];
    // there is film before the edge, not holder
    const float holder = CLAMP(0.5f + at / (0.15f * s->soft), 0.0f, 1.0f);
    if(holder <= 0.0f) continue;
    const float line = _wobble(at / 0.0018f, 2, gaps / 0.0018f, s->seed + 1U) - 0.5f;
    const float away = 1.0f - 0.7f * CLAMP(at / s->width, 0.0f, 1.0f);
    const float l = light * exp2f(lines * line) * away;
    // fading in stops, as the inversion sees it: a fade of the light itself
    // would end in a sharp step there
    sum += holder * (l > LEAST_LIGHT
                     ? LEAST_LIGHT * powf(l / LEAST_LIGHT, _fade(at - end, end_soft))
                     : LEAST_LIGHT);
  }
  return sum / BLUR_POINTS;
}

// smooth random values from 0 to 1, one layer
static inline float _grain(const float x, const float y, const uint32_t seed)
{
  const float fx = floorf(x), fy = floorf(y);
  const float rx = x - fx, ry = y - fy;
  const float wx = rx * rx * (3.0f - 2.0f * rx), wy = ry * ry * (3.0f - 2.0f * ry);
  const int i = (int)fx, j = (int)fy;
  const uint32_t s0 = _hash((uint32_t)j * 0x85ebca6bU ^ seed);
  const uint32_t s1 = _hash((uint32_t)(j + 1) * 0x85ebca6bU ^ seed);
  const float a = _cell(i, s0) + (_cell(i + 1, s0) - _cell(i, s0)) * wx;
  const float b = _cell(i, s1) + (_cell(i + 1, s1) - _cell(i, s1)) * wx;
  return a + (b - a) * wy;
}

// strokes of a file, from 0 to 1: long and thin, at an angle to the edge
static inline float _strokes(const float along, const float across, const float angle,
                             const float thick, const float length, const uint32_t seed)
{
  const float ca = cosf(angle), sa = sinf(angle);
  const float p = (along * ca + across * sa) / length;
  const float q = (across * ca - along * sa) / thick;
  return 0.65f * _grain(p, q, seed) + 0.35f * _grain(2.3f * p, 2.1f * q, seed + 1U);
}

// a file that slipped tears out grains: up to 1 on a grain, 0 in between
static inline float _pebbles(const float x, const float y, const uint32_t seed)
{
  const float fx = floorf(x), fy = floorf(y);
  float best = 0.0f;
  for(int j = -1; j <= 1; j++)
    for(int i = -1; i <= 1; i++)
    {
      const int cx = (int)fx + i, cy = (int)fy + j;
      const uint32_t row = _hash((uint32_t)cy * 0x85ebca6bU ^ seed);
      const float dx = cx + _cell(cx, row) - x;
      const float dy = cy + _cell(cx, row + 1U) - y;
      const float size = 0.30f + 0.50f * _cell(cx, row + 2U);
      const float shine = 0.5f + 0.5f * _cell(cx, row + 3U);
      best = fmaxf(best, shine * (1.0f - _fade(size - sqrtf(dx * dx + 1.8f * dy * dy), 0.25f)));
    }
  return best;
}

// points across a round blur of 1, denser towards its middle, each standing
// for as much light
#define ROUND_POINTS 24
static const float _round_point[ROUND_POINTS][2] =
  { { 0.1049f, 0.0330f }, { -0.1301f, 0.1543f }, { 0.0228f, -0.2007f },
    { 0.1731f, 0.2558f }, { -0.3150f, -0.0232f }, { 0.3067f, -0.1607f },
    { -0.1008f, 0.4167f }, { -0.1972f, -0.3511f }, { 0.4415f, 0.1934f },
    { -0.4617f, 0.2245f }, { 0.2297f, -0.4528f }, { 0.1732f, 0.5779f },
    { -0.5224f, -0.2711f }, { 0.6302f, -0.1051f }, { -0.3892f, 0.5898f },
    { -0.0903f, -0.6815f }, { 0.5854f, 0.5244f }, { -0.8052f, 0.0664f },
    { 0.6107f, -0.5724f }, { -0.0399f, 0.9469f }, { -0.6263f, -0.7203f },
    { 1.0562f, 0.1748f }, { -0.9642f, 0.7054f }, { 0.3077f, -1.3244f } };

// light left by strokes that change their angle every now and then, when the
// file was held differently. where one stretch ends the next one fades in.
// steps is how much darker a stroke is than the metal between them
static inline float _filed(const gboolean crisp, const float along, const float across,
                           const float slow, const float steps, const float blur, const uint32_t seed)
{
  const float turn = (along + 0.7f * across) / (crisp ? 0.055f : 0.12f);
  const float start = floorf(turn);
  const float in = CLAMP((turn - start) / 0.12f, 0.0f, 1.0f);
  const float focus = _in_focus(blur / (crisp ? 0.0013f : 0.0014f));
  // the light of all strokes together, which is what a blur leaves
  const float metal = CLAMP(crisp ? 0.26f + 0.46f * slow : 0.84f + 0.80f * slow, 0.0f, 1.0f);
  const float even = metal + (1.0f - metal) * exp2f(-steps);
  float sum = 0.0f;
  for(int k = in < 1.0f ? 1 : 0; k >= 0; k--)
  {
    const int grip = (int)start - k;
    const float share = k ? 1.0f - in : in;
    const float lean = _cell(grip, seed + 9U);
    const uint32_t marks = seed + 10U + 7U * (uint32_t)grip;
    float stroke;
    if(crisp)
    {
      const float angle = (_cell(grip, seed + 8U) < 0.5f ? -1.0f : 1.0f) * (0.12f + 0.24f * lean);
      const float v = _strokes(along, across, angle, 0.0013f, 0.012f, marks);
      stroke = 1.0f - _fade(v - 0.44f - 0.30f * slow, 0.26f);
    }
    else
    {
      const float v = _strokes(along, across, 0.15f + 0.70f * lean, 0.0011f, 0.0045f, marks);
      stroke = 1.0f - _fade(v - 0.70f - 0.45f * slow, 0.09f);
    }
    sum += share * (even + (exp2f(-steps * stroke) - even) * focus);
  }
  return sum;
}

// the same for an opening someone filed out to show the edge of the film: the
// holder lies flat on the film first (the gap), then comes the filed wall. all
// of it is out of focus by the softness, and as the wall leads away from the
// film, more and more so. nothing shines through these holders, the wall only
// reflects, each in its way (guessed from scans):
// crisp: shiny plastic, glints that get weaker away from the film
// rough: glossy and dark, lit mostly from the sprocket holes, with a pale gap
// soft: matte, an even glow
// hole is how much of a sprocket hole lies below the gap, spill how much light
// from the holes falls on the wall
static inline float _shine_filed(const dt_film_shine_t *const s,
                                 const float x, const float y, const float dist,
                                 const float hole, const float spill)
{
  const float share = 1.0f - _fade(dist, s->soft);
  if(share <= 0.0f) return 0.0f;

  const gboolean crisp = s->type == DT_FILMHOLDER_FILED_CRISP;
  const gboolean rough = s->type == DT_FILMHOLDER_FILED_ROUGH;
  // a lens that is open wider blurs what lies further away sooner. on the
  // shiny one the marks are closer to the focus than the edge
  const float base = crisp ? 0.30f * s->soft : s->soft;
  const float deep = crisp ? 0.40f * s->soft : (rough ? 2.2f : 3.6f) * sqrtf(0.0015f * s->soft) + 0.6f * s->soft;
  const float high = 2.0f * s->depth * deep;
  if(s->width <= 0.0f || dist > 1.6f * s->gap + 5.0f * s->width + 2.0f * (s->soft + high) + 2.0f * s->pixel)
    return share * LEAST_LIGHT;

  const float px = 1.5f * s->pixel;
  const uint32_t seed = s->seed + 0x51ed27U * (uint32_t)s->type;

  const float near = _patches(x / 0.05f, y / 0.05f, 0.0f, seed + 5U);
  const float gap = s->gap * (0.75f + 0.5f * near);

  // the lower edge of the wall is about as sharp as the film
  const float spread = base + high * CLAMP((dist - gap) / s->width, 0.0f, 1.3f);
  const float blur = sqrtf(spread * spread + px * px);

  // where the wall ends: a file never cuts straight
  const float often = 0.57f - 0.25f * (s->own - 1.0f);
  const float slip = crisp
    ? s->wear * fminf(8.0f * s->own, 1.0f) * 0.43f / (1.0f - often)
      * fmaxf(_patches(x / 0.09f, y / 0.09f, 0.0f, seed) - often, 0.0f) : 0.0f;
  float width = 1.0f;
  if(crisp)
    width += 9.0f * slip
      + s->wear * (1.2f * (_patches(x / 0.03f, y / 0.03f, blur / 0.03f, seed + 6U) - 0.6f)
                   + 0.5f * (_patches(x / 0.006f, y / 0.006f, blur / 0.006f, seed + 7U) - 0.5f));
  else if(rough)
    width += s->wear * (0.6f * (_patches(x / 0.007f, y / 0.007f, blur / 0.007f, seed) - 0.5f)
                        + 1.0f * (_patches(x / 0.05f, y / 0.05f, blur / 0.05f, seed + 6U) - 0.5f));
  else
    width += s->wear * (0.4f * (_patches(x / 0.015f, y / 0.015f, blur / 0.015f, seed) - 0.5f)
                        + 1.0f * (_patches(x / 0.10f, y / 0.10f, blur / 0.10f, seed + 6U) - 0.5f));
  const float end = gap + s->width * fmaxf(width, 0.15f);
  // nothing of the wall gets blurred this far
  if(dist > end + 1.5f * spread + fmaxf(0.5f * spread, px)) return share * LEAST_LIGHT;

  const float slow = _patches(x / 0.04f, y / 0.04f, 0.0f, seed + 3U) - 0.5f;
  const float torn = CLAMP(12.0f * slip, 0.0f, 1.0f);
  const float light = s->light * (rough ? 1.2f + 3.2f * spill : 1.0f + 2.5f * spill);
  // glossy walls are lit more evenly close to the holes
  const float steps = s->wear * (rough ? (6.5f - 3.9f * fminf(spill, 1.0f)) * fminf(2.0f * s->own, 1.0f) : 5.6f);
  const float ledge = s->light * (crisp ? 0.18f * hole : rough ? 0.11f + 0.40f * hole : 0.11f * hole);

  // the blur mixes light from all around. details finer than the distance
  // between its points average out before
  const float fine = sqrtf(0.3f * spread * spread + px * px);
  const float edge = fmaxf(0.5f * spread, px);
  const float rim_width = sqrtf(0.0144f * s->width * s->width + edge * edge);

  // the marks follow the side they are on, both sides meet in the corner
  const float side = _fade(fabsf(x) - s->ax - fabsf(y) + s->ay, 0.008f);
  float sum = 0.0f;
  for(int k = 0; k < 2; k++)
  {
    const float part = k ? 1.0f - side : side;
    if(part <= 0.0f) continue;
    const float along = k ? y : x;
    // some light gets under the holder too, most of it through sprocket holes
    const float rub = (_strokes(along, dist, 0.9f, 0.0030f, 0.020f, seed + 13U) - 0.5f) * _in_focus(blur / 0.0030f);
    const float lip = ledge * exp2f(3.0f * s->wear * rub);
    for(int n = 0; n < ROUND_POINTS; n++)
    {
      const float t = along + spread * _round_point[n][0];
      const float at = dist + spread * _round_point[n][1];
      const float across = at - gap;
      const float covered = _fade(across, edge);
      const float under = LEAST_LIGHT + lip * covered;
      const float lit = (1.0f - covered) * _fade(at - end, edge);
      if(lit <= 0.0f)
      {
        sum += part * under;
        continue;
      }

      // light on the wall. bare spots throw none of it at the scanner
      float wall;
      if(crisp)
      {
        // fainter and finer marks below the others
        const float w = (_strokes(t, across, 0.15f, 0.0007f, 0.005f, seed + 14U) - 0.5f) * _in_focus(fine / 0.0007f);
        wall = 0.0f;
        if(torn < 1.0f)
          wall += (1.0f - torn) * exp2f(-0.7f * steps * w) * _filed(TRUE, t, across, slow, steps, fine, seed);
        if(torn > 0.0f)
        {
          const float grain = 0.33f + (_pebbles(t / 0.0021f, across / 0.0021f, seed + 11U) - 0.33f)
            * _in_focus(fine / 0.0021f) + 0.6f * w;
          // the torn part is dark along both of its edges, more or less
          const float dark = _fade(fminf(across, end - at) - 0.0010f - 0.0020f * w, 0.0012f);
          wall += torn * exp2f(-steps * (0.95f + 1.0f * near) * grain * (1.0f - 0.8f * dark));
        }
        wall *= exp2f(s->wear * (1.7f + 3.0f * slow - 2.4f * CLAMP(across / (end - gap), 0.0f, 1.0f)));
      }
      else if(rough)
      {
        // dull specks come in clumps, more of them further up
        const float clump = _patches(t / 0.013f, across / 0.006f, fine / 0.006f, seed + 12U) - 0.5f;
        const float high_up = CLAMP(across / s->width, 0.0f, 1.0f);
        wall = _filed(FALSE, t, across, slow + s->own * (1.2f * clump - 0.35f * high_up)
                                       - 0.15f * fmaxf(s->own - 1.0f, 0.0f), steps, fine, seed)
          * exp2f(s->wear * (0.5f + 3.0f * slow + 3.0f * s->own * high_up * clump));
      }
      else
        wall = exp2f(s->wear * (0.8f * (_strokes(t, across, 1.25f, 0.0050f, 0.015f, seed + 10U) - 0.5f) * _in_focus(fine / 0.0050f)
                                + 1.5f * slow
                                + 1.2f * (_patches(t / 0.012f, across / 0.012f, fine / 0.012f, seed + 12U) - 0.5f)));
      // the lower edge catches the most light, less and less gets further up
      const float up = CLAMP(across / (end - gap), 0.0f, 1.0f);
      const float rim = across / rim_width;
      wall *= light * exp2f(s->depth * 1.2f * (0.12f * s->width / rim_width * expf(-rim * rim) - (crisp ? 0.0f : up)));
      sum += part * (under + fmaxf(wall - under, 0.0f) * lit);
    }
  }
  return share * sum / ROUND_POINTS;
}

// how much light is left on the film right before the edge of a matte holder:
// the lamp does not reach it straight any more, only what the holder reflects.
// that makes specks and scratches of the film visible, and the more light the
// holder throws back the further in. strong is that light, 1 as usual, and
// cover how much of the light here comes from the holder
static inline float _shadow(const dt_film_shine_t *const s, const float wide,
                            const float strong, const float x, const float y, const float dist,
                            float *const cover)
{
  *cover = 0.0f;
  const uint32_t seed = s->seed + 0x9e3779b9U;
  // no side is even, it gets wide in places and nearly ends in others
  const float even = 1.8f * (_patches(x / 0.05f, y / 0.05f, 0.0f, seed) - 0.5f)
    + 2.4f * (_patches(x / 0.16f, y / 0.16f, 0.0f, seed + 7U) - 0.5f);
  const float reach = fminf(0.0055f * wide * s->own * exp2f(even) * powf(CLAMP(strong, 0.15f, 5.0f), 0.7f),
                            0.7f * SHADOW_REACH);
  const float in = -dist / fmaxf(reach, 1e-6f);
  const float melt = 0.45f + s->soft / fmaxf(reach, 1e-6f);
  if(s->own <= 0.0f || in >= 0.9f + melt) return 1.0f;
  const float blur = sqrtf(0.25f * s->soft * s->soft + 2.25f * s->pixel * s->pixel);
  // two layers at odd angles, or the grid behind the patches would show
  const float u = (0.8f * x - 0.6f * y) / 0.0010f, w = (0.6f * x + 0.8f * y) / 0.0010f;
  const float speck = 0.75f * (_patches(u, w, blur / 0.0010f, seed + 2U)
                               + _patches(0.93f * w - 0.52f * u, 0.93f * u + 0.52f * w, blur / 0.0010f, seed + 17U) - 1.0f);
  // scratches run along the film
  const gboolean lies = s->ax >= s->ay;
  const float v = _strokes(lies ? x : y, lies ? y : x, 0.05f, 0.0005f, 0.013f, seed + 5U);
  const float scratch = (_fade(0.80f - v, 0.06f) - _fade(v - 0.18f, 0.06f)) * _in_focus(blur / 0.0005f);
  const float dull = _patches(x / 0.02f, y / 0.02f, 0.0f, seed + 9U) - 0.5f;
  // scuffed film right at the holder, in places
  const float some = CLAMP(4.0f * (_patches(x / 0.035f, y / 0.035f, 0.0f, seed + 13U) - 0.42f), 0.0f, 1.0f);
  const float scuff = 0.009f * s->wear * some
    * fmaxf(_patches(x / 0.007f, y / 0.004f, blur / 0.004f, seed + 11U) - 0.50f, 0.0f);
  const float hair = _strokes(lies ? x : y, lies ? y : x, 0.35f, 0.0006f, 0.005f, seed + 15U) - 0.5f;
  const float dim = _fade(-dist - scuff, 0.0008f + 0.5f * s->soft) * fminf(scuff / 0.0006f, 1.0f)
    * fmaxf(1.4f + 5.0f * hair * _in_focus(blur / 0.0006f), 0.0f);

  const float all = fminf(2.5f * s->own, 1.0f);
  *cover = _fade(in - 0.9f, melt) * all;
  const float seen = 2.0f * s->wear * CLAMP(strong, 0.5f, 1.5f);
  return exp2f(-*cover * (0.95f + 0.8f * dull + seen * (1.6f * speck + 0.5f * scratch)) - dim * all);
}

// distance to the nearest hole, negative inside
static inline float _hole_distance(const dt_film_holes_t *const h, const float x, const float y)
{
  const float along = h->along_x ? x : y;
  const float over = h->along_x ? y : x;
  const float t = h->cs * along + h->sn * over;
  const float n = fabsf(h->cs * over - h->sn * along - h->shift);
  const float p = t - h->offset;
  const float side = fabsf(p - h->pitch * floorf(p / h->pitch + 0.5f));
  // from the middle of the hole, across the film
  const float across = n - (h->half - h->reach - _bow(h->bow, h->half, t, h->end) + h->depth);
  if(h->arc > 0.0f)
    return fmaxf(side - h->width, sqrtf(side * side + across * across) - h->arc);

  const float qt = side - h->width + h->radius;
  const float qn = fabsf(across) - h->depth + h->radius;
  const float ot = fmaxf(qt, 0.0f), on = fmaxf(qn, 0.0f);
  return sqrtf(ot * ot + on * on) + fminf(fmaxf(qt, qn), 0.0f) - h->radius;
}

// how much light from the holes falls on the wall at this place along the film,
// 0 to 1, up being the height over it. low down only what is right in front of
// a hole gets light, further up it comes from a wider angle and spreads
static inline float _hole_fan(const dt_film_holes_t *const h, const float x, const float y, const float up)
{
  const float along = h->along_x ? x : y;
  const float over = h->along_x ? y : x;
  const float t = h->cs * along + h->sn * over;
  const float n = fabsf(h->cs * over - h->sn * along - h->shift);
  const float p = t - h->offset;
  const float side = fabsf(p - h->pitch * floorf(p / h->pitch + 0.5f));
  const float blur = 0.5f * (0.0015f + h->soft);
  const float up2 = up * up + blur * blur;
  // the closest hole and one to each side of it
  float sum = 0.0f;
  for(int k = -1; k <= 1; k++)
  {
    const float a = h->width - side + k * h->pitch, b = h->width + side - k * h->pitch;
    sum += 0.5f * (a / sqrtf(a * a + up2) + b / sqrtf(b * b + up2));
  }
  // holes are only along the long sides
  const float before = h->half - h->reach - _bow(h->bow, h->half, t, h->end) - n;
  return fminf(sum, 1.0f) * expf(-fmaxf(before, 0.0f) / 0.009f);
}

// how much of that goes for a holder. it comes in over the first bit of
// thickness, or the slider would jump right after 0
static inline float _fan_share(const dt_film_shine_t *const s)
{
  return s->type == DT_FILMHOLDER_MACHINED ? fminf(10.0f * s->depth, 1.0f) : 1.0f;
}

// the light is white, and the inversion takes the orange of the film away, so
// it prints yellow. light that has the color of film prints gray instead.
// what comes through a sprocket hole has not seen any film, so it keeps more
// of the yellow. share is how much of the pixel the holder covers
static inline void _tint(const dt_film_shine_t *const s, const float shine, const float share,
                         const float hole, float rgb[3])
{
  if(s->gain[0] == 1.0f || shine <= 0.0f)
  {
    rgb[0] = rgb[1] = rgb[2] = shine;
    return;
  }
  const float level = shine / (fmaxf(share, 1e-3f) * FILM_BASE_GREEN);
  const float much = 1.0f - 0.5f * hole;
  for(int c = 0; c < 3; c++)
    rgb[c] = shine * powf(s->gain[c] * powf(level, s->bend[c]), much);
}

// what keeps a real scan from being clean: light that is not quite even,
// scratches on the film, and a fine texture over all of it. only around the
// picture, which has its own
typedef struct dt_film_flaws_t
{
  float amount;            // 1 is about like on scans
  float pixel;
  int along_x;
  uint32_t seed;
  // the edge of the picture, when film gate drew one, and how to get from here
  // to its long sides
  gboolean framed;
  dt_film_edge_t gate;
  float scale, dx, dy;
} dt_film_flaws_t;

static void _flaws_setup(const dt_dev_pixelpipe_iop_t *const piece,
                         const dt_film_holes_t *const h,
                         const uint32_t seed,
                         const float pixel,
                         const float scale,
                         dt_film_flaws_t *const f)
{
  const dt_iop_filmholder_data_t *const d = piece->data;
  memset(f, 0, sizeof(*f));
  f->amount = 0.02f * d->flaws;
  f->pixel = pixel;
  f->along_x = h->along_x;
  f->seed = _hash(piece->pipe->image.id * 0x9e3779b9U) ^ seed;
  for(const GList *l = piece->pipe->nodes; l; l = g_list_next(l))
  {
    const dt_dev_pixelpipe_iop_t *const p = l->data;
    if(p == piece) return;
    if(!p->enabled || !dt_iop_module_is(p->module, "filmgate")) continue;
    // something in between may have cut or turned it
    if(abs(p->buf_out.width - piece->buf_in.width) > 2
       || abs(p->buf_out.height - piece->buf_in.height) > 2) return;
    const dt_film_gate_data_t *const gate = p->data;
    const float side = MAX(p->buf_in.width, p->buf_in.height);
    _film_edge_setup(&gate->edge, piece->pipe->image.id, p->buf_in.width, p->buf_in.height, scale, &f->gate);
    f->scale = MAX(piece->buf_in.width, piece->buf_in.height) / side;
    f->dx = 0.5f * (f->gate.br - f->gate.bl) / side;
    f->dy = 0.5f * (f->gate.bb - f->gate.bt) / side;
    f->framed = TRUE;
    return;
  }
}

// from 0 on the picture to 1 on the frame around it
static inline float _off_picture(const dt_film_flaws_t *const f, const float x, const float y)
{
  if(!f->framed) return 0.0f;
  const float dist = _edge_distance(&f->gate, x * f->scale + f->dx, y * f->scale + f->dy);
  return CLAMP((dist - f->gate.soft) / 0.0025f, 0.0f, 1.0f);
}

// a few long scratches along the film, 0 to 1
static inline float _scratches(const float along, const float across, const float pixel, const uint32_t seed)
{
  const float apart = 0.0016f;
  const int row = (int)floorf(across / apart);
  float most = 0.0f;
  for(int j = row - 1; j <= row + 1; j++)
  {
    if(_cell(j, seed) >= 0.3f) continue;
    const float half_way = 0.10f + 0.40f * _cell(j, seed + 1U);
    const float past = fabsf(along - (_cell(j, seed + 2U) - 0.5f)) - half_way;
    if(past >= 0.0f) continue;
    const float at = (j + _cell(j, seed + 3U)) * apart + 0.0015f * (_cell(j, seed + 4U) - 0.5f) * along;
    // thinner than a pixel it only takes away some of its light
    const float thick = 0.00010f + 0.00012f * _cell(j, seed + 5U);
    const float shown = fmaxf(thick, 0.6f * pixel);
    most = fmaxf(most, _fade(fabsf(across - at) - shown, 0.5f * shown) * thick / shown
                       * (0.4f + 0.6f * _cell(j, seed + 6U)) * fminf(-past / 0.05f, 1.0f));
  }
  return most;
}

// what is left of the light at (x, y). film is how much of it lies open there,
// off how far this is from the picture
static inline void _flawed(const dt_film_flaws_t *const f, const float x, const float y, const float film,
                           const float off, float left[3])
{
  const float share = f->amount * fmaxf(off, 1.0f - film);
  if(share <= 0.0f)
  {
    left[0] = left[1] = left[2] = 1.0f;
    return;
  }
  const float along = f->along_x ? x : y, across = f->along_x ? y : x;
  const float uneven = 0.9f * (_patches(x / 0.20f, y / 0.20f, 0.0f, f->seed) - 0.5f)
    + 0.5f * (_patches(x / 0.04f, y / 0.04f, 0.0f, f->seed + 3U) - 0.5f);
  const float hue = 0.35f * (_patches(x / 0.15f, y / 0.15f, 0.0f, f->seed + 5U) - 0.5f);
  // two layers at odd angles, or the grid behind the patches would show
  const float size = 0.0006f, blur = 1.2f * f->pixel / size;
  const float u = (0.8f * x - 0.6f * y) / size, w = (0.6f * x + 0.8f * y) / size;
  const float fine = _patches(u, w, blur, f->seed + 7U)
    + _patches(0.93f * w - 0.52f * u, 0.93f * u + 0.52f * w, blur, f->seed + 9U) - 1.0f;
  // scratches from the film's way through camera and scanner: long ones, and
  // only beside the long sides. next to the short ones they would have to go
  // on over the picture
  float scratch = 0.0f;
  if(f->framed)
  {
    const float gx = x * f->scale + f->dx, gy = y * f->scale + f->dy;
    const float past = f->along_x
      ? fabsf(f->gate.cs * gy - f->gate.sn * gx) - f->gate.ay + fminf(f->gate.over[2], f->gate.over[3])
      : fabsf(f->gate.cs * gx + f->gate.sn * gy) - f->gate.ax + fminf(f->gate.over[0], f->gate.over[1]);
    scratch = _scratches(along, across, f->pixel, f->seed + 11U) * CLAMP(past / 0.002f, 0.0f, 1.0f);
  }
  const float all = share * (uneven + (0.38f - 0.22f * film) * fine - 0.6f * scratch * film);
  left[0] = exp2f(all + share * hue);
  left[1] = exp2f(all);
  left[2] = exp2f(all - share * hue);
}

// the holder is lit by what comes through the film: its clear border, and the
// picture in the colors of the negative. for that a small copy of the film is
// kept, with smaller and smaller ones after it
#define VIEW_LEVELS 8
typedef struct dt_film_view_t
{
  float amount;
  float plate;             // how high the upper edge is, in long sides
  float cell, x0, y0;      // in pixels of the scaled picture
  int width, height, levels;
  float clear[4];          // light through the clear film
} dt_film_view_t;

// what a point of the wall sees when it looks down at the film: away from the
// wall, along it, and the size of each spot, all in heights of the point. the
// points stand for equal amounts of light, a lamp below shines evenly
#define VIEW_POINTS 32
static const float _view_point[VIEW_POINTS][3] =
  { { 0.305f, 0.000f, 0.217f }, { 0.296f, -0.350f, 0.286f }, { 0.496f, 0.266f, 0.333f },
    { 0.621f, -0.190f, 0.372f }, { 0.240f, 0.687f, 0.408f }, { 0.788f, 0.144f, 0.440f },
    { 0.708f, -0.509f, 0.472f }, { 0.713f, 0.614f, 0.503f }, { 1.002f, -0.112f, 0.534f },
    { 0.521f, -0.943f, 0.565f }, { 1.069f, 0.413f, 0.596f }, { 1.113f, -0.490f, 0.627f },
    { 0.713f, 1.072f, 0.659f }, { 1.358f, 0.094f, 0.693f }, { 1.033f, -0.999f, 0.727f },
    { 1.275f, 0.820f, 0.762f }, { 1.559f, -0.356f, 0.799f }, { 0.272f, -1.663f, 0.838f },
    { 1.720f, 0.443f, 0.879f }, { 1.605f, -0.963f, 0.922f }, { 1.367f, 1.424f, 0.968f },
    { 2.080f, -0.089f, 1.017f }, { 1.299f, -1.772f, 1.069f }, { 2.097f, 0.997f, 1.125f },
    { 2.315f, -0.821f, 1.185f }, { 1.125f, 2.346f, 1.251f }, { 2.735f, 0.380f, 1.322f },
    { 2.289f, -1.838f, 1.401f }, { 2.479f, 1.908f, 1.487f }, { 3.302f, -0.515f, 1.584f },
    { 1.420f, -3.287f, 1.691f }, { 3.651f, 1.225f, 1.813f } };

static size_t _view_setup(const dt_iop_filmholder_data_t *const d,
                          const dt_film_edge_grid_t *const m,
                          const dt_iop_roi_t *const roi_in,
                          dt_film_view_t *const w)
{
  w->amount = d->holder ? d->picture_light / 100.0f : 0.0f;
  w->plate = _plate_height(d);
  const int cell = MAX(1, (int)roundf(0.003f / m->to_l));
  const int x0 = roi_in->x / cell, y0 = roi_in->y / cell;
  w->cell = cell;
  w->x0 = x0 * cell;
  w->y0 = y0 * cell;
  w->width = (roi_in->x + roi_in->width - 1) / cell - x0 + 1;
  w->height = (roi_in->y + roi_in->height - 1) / cell - y0 + 1;
  // cells of all the copies
  size_t cells = 0;
  int iw = w->width, ih = w->height;
  for(w->levels = 0; w->levels < VIEW_LEVELS; w->levels++)
  {
    cells += (size_t)iw * ih;
    iw = (iw + 1) / 2;
    ih = (ih + 1) / 2;
  }
  return cells;
}

static int _compare(const void *a, const void *b)
{
  const float x = *(const float *)a, y = *(const float *)b;
  return (x > y) - (x < y);
}

// the smaller copies, and the light through the clear film
static void _view_finish(const dt_dev_pixelpipe_iop_t *const piece,
                         const dt_film_edge_grid_t *const m,
                         dt_film_view_t *const w,
                         float *const view)
{
  float *from = view;
  int iw = w->width, ih = w->height;
  for(int l = 1; l < w->levels; l++)
  {
    float *const to = from + (size_t)iw * ih * 4;
    const int nw = (iw + 1) / 2, nh = (ih + 1) / 2;
    for(int j = 0; j < nh; j++)
      for(int i = 0; i < nw; i++)
      {
        const int i1 = MIN(2 * i + 1, iw - 1), j1 = MIN(2 * j + 1, ih - 1);
        for(int c = 0; c < 4; c++)
          to[((size_t)j * nw + i) * 4 + c] = 0.25f
            * (from[((size_t)2 * j * iw + 2 * i) * 4 + c] + from[((size_t)2 * j * iw + i1) * 4 + c]
               + from[((size_t)j1 * iw + 2 * i) * 4 + c] + from[((size_t)j1 * iw + i1) * 4 + c]);
      }
    from = to;
    iw = nw;
    ih = nh;
  }

  // unexposed Kodak color negative film, when there is no frame to measure
  static const float base[] = { 0.51f, FILM_BASE_GREEN, 0.144f, 1.0f };
  for(int c = 0; c < 4; c++) w->clear[c] = base[c];
  if(_picture_share(piece) > 0.999f) return;

  // film gate's frame: the outermost cells of the film
  const int ring = MAX(1, (int)roundf(0.003f / (m->to_l * w->cell)));
  const int right = (m->pw - 1) / (int)w->cell, bottom = (m->ph - 1) / (int)w->cell;
  const int x0 = (int)w->x0 / (int)w->cell, y0 = (int)w->y0 / (int)w->cell;
  float *const cells = malloc(sizeof(float) * w->width * w->height);
  if(!cells) return;
  for(int c = 0; c < 3; c++)
  {
    size_t n = 0;
    for(int j = 0; j < w->height; j++)
      for(int i = 0; i < w->width; i++)
        if(i + x0 < ring || j + y0 < ring || i + x0 > right - ring || j + y0 > bottom - ring)
          cells[n++] = view[((size_t)j * w->width + i) * 4 + c];
    if(n < 8) break;
    // flares and notches only make the film denser. without a film simulation
    // the frame is black, and nothing to go by
    qsort(cells, n, sizeof(float), _compare);
    if(cells[n * 3 / 4] < 0.01f) break;
    w->clear[c] = cells[n * 3 / 4];
  }
  free(cells);
}

// light around (px, py) of the scaled picture
static inline void _view_at(const dt_film_view_t *const w, const float *const view,
                            const float px, const float py, const float size, float sum[3])
{
  const float level = CLAMP(log2f(fmaxf(size / w->cell, 1.0f)), 0.0f, w->levels - 1.0f);
  const float *copy = view;
  int iw = w->width, ih = w->height;
  float cell = w->cell;
  for(int l = 0; l < w->levels && l < level + 1.0f; l++)
  {
    const float share = 1.0f - fabsf(level - l);
    if(share > 0.0f)
    {
      const float fx = CLAMP((px - w->x0) / cell - 0.5f, 0.0f, iw - 1.0f);
      const float fy = CLAMP((py - w->y0) / cell - 0.5f, 0.0f, ih - 1.0f);
      const int i0 = (int)fx, j0 = (int)fy;
      const int i1 = MIN(i0 + 1, iw - 1), j1 = MIN(j0 + 1, ih - 1);
      const float rx = fx - i0, ry = fy - j0;
      for(int c = 0; c < 3; c++)
        sum[c] += share
          * ((1.0f - ry) * ((1.0f - rx) * copy[((size_t)j0 * iw + i0) * 4 + c] + rx * copy[((size_t)j0 * iw + i1) * 4 + c])
             + ry * ((1.0f - rx) * copy[((size_t)j1 * iw + i0) * 4 + c] + rx * copy[((size_t)j1 * iw + i1) * 4 + c]));
    }
    copy += (size_t)iw * ih * 4;
    iw = (iw + 1) / 2;
    ih = (ih + 1) / 2;
    cell *= 2.0f;
  }
}

// how the light on the holder changes against light through clear film only.
// the wall sees the border first and more of the picture further up. light
// from the sprocket holes is white and comes on top of that, so close to them
// the picture fades
static inline void _from_picture(const dt_film_shine_t *const s, const dt_film_edge_t *const g,
                                 const dt_film_edge_grid_t *const m,
                                 const dt_film_view_t *const w, const float *const view,
                                 const float x, const float y, const float dist,
                                 const float through, const float spill, float change[3])
{
  float u, v, fx, fy;
  _facing(g, x, y, &u, &v, &fx, &fy);
  const float nx = g->cs * fx - g->sn * fy, ny = g->sn * fx + g->cs * fy;
  const float up = CLAMP((dist - s->gap) / fmaxf(s->width, 1e-6f), 0.0f, 1.2f);
  const float high = w->plate * (0.1f + 0.9f * up);
  const float out = fmaxf(dist, 0.0f);

  float light[3] = { 0.0f };
  for(int n = 0; n < VIEW_POINTS; n++)
  {
    const float away = out + high * _view_point[n][0], along = high * _view_point[n][1];
    _view_at(w, view, (x - nx * away - ny * along) / m->to_l + m->cx,
             (y - ny * away + nx * along) / m->to_l + m->cy, high * _view_point[n][2] / m->to_l, light);
  }

  // an average picture takes about this much away. holder light was set by
  // scans, so it is part of it already
  const float usual = 1.0f - 0.4f * fminf(up, 1.0f);

  // the same shares of light as in _shine() and _shine_filed()
  const gboolean rough = s->type == DT_FILMHOLDER_FILED_ROUGH;
  const float wall = CLAMP((dist - s->gap) / fmaxf(0.2f * s->width, 1e-6f) + 0.5f, 0.0f, 1.0f);
  const float film = rough ? 0.11f + (1.2f - 0.11f) * wall
                           : s->type == DT_FILMHOLDER_MACHINED ? 1.0f : 0.02f + 0.98f * wall;
  const float hole = rough ? 0.40f * through * (1.0f - wall) + 3.2f * spill * wall
                           : 2.5f * (through * (1.0f - wall) + spill * wall);
  for(int c = 0; c < 3; c++)
  {
    const float seen = light[c] / (VIEW_POINTS * usual * w->clear[c]);
    change[c] = powf(CLAMP((film * seen + hole) / (film + hole), 0.02f, 4.0f), w->amount);
  }
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filmholder_data_t *const d = piece->data;
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, roi_out->scale, &g);
  dt_film_edge_grid_t m;
  _film_edge_grid(&g, piece, roi_out->scale, &m);
  dt_film_shine_t l;
  _shine_setup(d, &g, m.to_l, &l);
  dt_film_holes_t h;
  _holes_setup(piece, &g, m.to_l, &h);
  dt_film_flaws_t f;
  _flaws_setup(piece, &h, l.seed, m.to_l, roi_out->scale, &f);

  const float *const in = (const float *)ivoid;
  float *const out = (float *)ovoid;
  const int ow = roi_out->width;
  const int oh = roi_out->height;

  // the light of the holes went straight up the wall before holders had a
  // thickness, and machined ones without one keep that
  const float fan = _fan_share(&l);

  dt_film_view_t w;
  const size_t cells = _view_setup(d, &m, roi_in, &w);
  float *const view = w.amount > 0.0f ? dt_alloc_align_float(cells * 4) : NULL;
  if(view)
  {
    const int cell = w.cell;
    const int fx = (int)w.x0 - roi_in->x, fy = (int)w.y0 - roi_in->y;
    DT_OMP_FOR()
    for(int j = 0; j < w.height; j++)
      for(int i = 0; i < w.width; i++)
      {
        const int i0 = MAX(0, fx + i * cell), i1 = MIN(roi_in->width, fx + (i + 1) * cell);
        const int j0 = MAX(0, fy + j * cell), j1 = MIN(roi_in->height, fy + (j + 1) * cell);
        float sum[4] = { 0.0f };
        for(int q = j0; q < j1; q++)
          for(int p = i0; p < i1; p++)
            for(int c = 0; c < 3; c++) sum[c] += fmaxf(in[((size_t)q * roi_in->width + p) * 4 + c], 0.0f);
        for(int c = 0; c < 4; c++)
          view[((size_t)j * w.width + i) * 4 + c] = sum[c] / ((i1 - i0) * (j1 - j0));
      }
    _view_finish(piece, &m, &w, view);
  }

  DT_OMP_FOR()
  for(int j = 0; j < oh; j++)
  {
    const int py = roi_out->y + j - m.oy;  // row in the scaled picture
    const int iy = py - roi_in->y;
    const gboolean row_in = iy >= 0 && iy < roi_in->height;
    const float y = (py + 0.5f - m.cy) * m.to_l;
    float *const o = out + (size_t)j * ow * 4;
    for(int i = 0; i < ow; i++)
    {
      const int px = roi_out->x + i - m.ox;
      const int ix = px - roi_in->x;
      float *const op = o + (size_t)i * 4;
      const float x = (px + 0.5f - m.cx) * m.to_l;

      float hole = 0.0f, glow = 0.0f, dim = 1.0f;
      if(h.on)
      {
        // no edge of a hole is quite clean
        const float to_hole = _hole_distance(&h, x, y)
          + f.amount * 0.0003f * (_patches(x / 0.005f, y / 0.005f, h.soft / 0.005f, f.seed + 21U) - 0.5f);
        hole = _fade(to_hole, h.soft);
        glow = _fade(to_hole, 0.0015f + h.soft + g.soft);
        // the cut edge of the film scatters some of the light away
        const float r = to_hole / h.rim_width;
        const float some = f.amount > 0.0f
          ? CLAMP(1.0f + f.amount * (2.2f * _patches(x / 0.012f, y / 0.012f, 0.0f, f.seed + 23U) - 1.3f), 0.1f, 1.4f)
          : 1.0f;
        dim = fmaxf(1.0f - h.rim * some * expf(-r * r), 0.0f);
      }

      const float dist = _edge_distance(&g, x, y);
      dt_film_shine_t here = l;
      if(dist > -0.05f) _look_at(&l, &g, x, y, &here.gap, &here.width, &here.light);

      // right at the film the holder shows through the holes. on the wall it is
      // their light that falls on it
      const float through = h.light * glow;
      const float high = (dist - here.gap) / fmaxf(l.width, 1e-6f);
      // without holes the light comes from all around
      float bare = glow, spill = l.type == DT_FILMHOLDER_FILED_ROUGH ? 0.6f : 0.0f;
      if(h.on)
      {
        spill = through;
        if(fan > 0.0f && dist > -l.soft)
        {
          const float wide = h.light * _hole_fan(&h, x, y, w.plate * CLAMP(high, 0.0f, 1.3f));
          // the more of it, the less light here has been through film
          const float white = fminf(3.5f * wide / (1.0f + 2.5f * wide), 1.0f);
          bare += fan * (white - bare) * CLAMP(5.0f * high + 0.5f, 0.0f, 1.0f);
          spill += fan * (wide - spill);
        }
      }
      // past the film there is only the holder
      const gboolean inside = row_in && ix >= 0 && ix < roi_in->width;
      const float a = inside ? _fade(dist, g.soft) : 0.0f;
      const float off = inside ? _off_picture(&f, x, y) : 1.0f;

      const float all = l.type == DT_FILMHOLDER_MACHINED ? _shine(&here, x, y, dist, spill)
                                                         : _shine_filed(&here, x, y, dist, through, spill);
      float shine[3];
      _tint(&l, all, 1.0f - a, bare, shine);
      // the least light stays, or this could get below it
      const float least = LEAST_LIGHT * (1.0f - a);
      if(view && all > 1.001f * least && a < 1.0f)
      {
        float change[3];
        _from_picture(&here, &g, &m, &w, view, x, y, dist, through, h.on ? spill : 0.0f, change);
        for(int c = 0; c < 3; c++) shine[c] *= 1.0f + (change[c] - 1.0f) * (1.0f - least / all);
      }

      float left[3] = { 1.0f, 1.0f, 1.0f };
      if(f.amount > 0.0f) _flawed(&f, x, y, a * (1.0f - hole), off, left);
      if(!inside)
      {
        for(int c = 0; c < 3; c++) op[c] = shine[c] * left[c];
        op[3] = 0.0f;
        continue;
      }

      const float *const ip = in + ((size_t)iy * roi_in->width + ix) * 4;
      // what the lamp leaves of the film, and light from the holder on it. it
      // ends at the picture
      float film[3] = { 1.0f, 1.0f, 1.0f };
      if(l.type == DT_FILMHOLDER_FILED_SOFT && a > 0.0f && hole < 1.0f && dist > -SHADOW_REACH - l.soft
         && (off > 0.0f || !f.framed))
      {
        float back[3] = { 1.0f, 1.0f, 1.0f };
        if(view)
        {
          float u, v, fx, fy;
          _facing(&g, x, y, &u, &v, &fx, &fy);
          const float to = here.gap + 0.6f * here.width;
          _from_picture(&here, &g, &m, &w, view, x + (g.cs * fx - g.sn * fy) * (to - dist),
                        y + (g.sn * fx + g.cs * fy) * (to - dist), to, 0.0f,
                        h.on ? h.light * _hole_fan(&h, x, y, 0.5f * w.plate) : 0.0f, back);
        }
        const float light = 0.25f * back[0] + 0.6f * back[1] + 0.15f * back[2];
        float cover;
        // 70% is where holder light starts for this type
        const float dark = _shadow(&l, here.width / fmaxf(l.width, 1e-6f),
                                   light * here.light / (0.7f * 0.1845f), x, y, dist, &cover);
        for(int c = 0; c < 3; c++)
          film[c] = powf(powf(dark, 1.0f + l.bend[c]) * powf(back[c] / light, 0.6f * cover),
                         (1.0f - hole) * (f.framed ? off : 1.0f));
      }
      for(int c = 0; c < 3; c++)
        op[c] = ((ip[c] * film[c] + (h.light - ip[c]) * hole) * dim * a + shine[c]) * left[c];
      op[3] = ip[3];
    }
  }
  dt_free_align(view);
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filmholder_data_t *const d = piece->data;
  const dt_iop_filmholder_global_data_t *const gd = self->global_data;
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, roi_out->scale, &g);
  dt_film_edge_grid_t m;
  _film_edge_grid(&g, piece, roi_out->scale, &m);
  dt_film_shine_t l;
  _shine_setup(d, &g, m.to_l, &l);
  dt_film_holes_t h;
  _holes_setup(piece, &g, m.to_l, &h);
  dt_film_flaws_t f;
  _flaws_setup(piece, &h, l.seed, m.to_l, roi_out->scale, &f);

  const int ow = roi_out->width, oh = roi_out->height;
  const int iw = roi_in->width, ih = roi_in->height;
  const int dx = roi_out->x - m.ox, dy = roi_out->y - m.oy;
  const int ix0 = roi_in->x, iy0 = roi_in->y;
  const float fan = _fan_share(&l);
  const float clear = g.reach + g.corner + g.soft;
  const float gate_clear = f.gate.reach + f.gate.corner + f.gate.soft;

  const int devid = piece->pipe->devid;
  dt_film_view_t w;
  const size_t cells = _view_setup(d, &m, roi_in, &w);
  const size_t first = (size_t)w.width * w.height * 4 * sizeof(float);
  const size_t all = w.amount > 0.0f ? cells * 4 * sizeof(float) : 4 * sizeof(float);
  cl_int err = DT_OPENCL_SYSMEM_ALLOCATION;
  cl_mem dev_view = NULL;
  float *const view = dt_calloc_align_float(all / sizeof(float));
  if(!view) goto error;
  if(w.amount > 0.0f)
  {
    err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
    cl_mem dev_first = dt_opencl_alloc_device_buffer(devid, first);
    if(!dev_first) goto error;
    const int cell = w.cell;
    const int fx = (int)w.x0 - roi_in->x, fy = (int)w.y0 - roi_in->y;
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_view, w.width, w.height,
                                           CLARG(dev_in), CLARG(dev_first), CLARG(w.width), CLARG(w.height),
                                           CLARG(iw), CLARG(ih), CLARG(cell), CLARG(fx), CLARG(fy));
    if(err == CL_SUCCESS) err = dt_opencl_read_buffer_from_device(devid, view, dev_first, 0, first, CL_TRUE);
    dt_opencl_release_mem_object(dev_first);
    if(err != CL_SUCCESS) goto error;
    _view_finish(piece, &m, &w, view);
  }
  dev_view = dt_opencl_copy_host_to_device_constant(devid, all, view);
  err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  if(!dev_view) goto error;

  err = dt_opencl_enqueue_kernel_2d_args
    (devid, gd->kernel_filmholder, ow, oh,
     CLARG(dev_in), CLARG(dev_out), CLARG(ow), CLARG(oh),
     CLARG(iw), CLARG(ih), CLARG(ix0), CLARG(iy0), CLARG(dx), CLARG(dy),
     CLARG(m.to_l), CLARG(m.cx), CLARG(m.cy),
     CLARG(g.cs), CLARG(g.sn), CLARG(g.ax), CLARG(g.ay),
     CLARRAY(4, g.over), CLARG(g.wav), CLARG(g.rough), CLARG(g.bow),
     CLARRAY(4, g.corners), CLARG(g.soft), CLARG(clear), CLARG(g.seed),
     CLARG(l.type), CLARG(l.light), CLARG(l.width), CLARG(l.gap), CLARG(l.depth), CLARG(fan),
     CLARG(l.wear), CLARG(l.own), CLARG(l.seed),
     CLARG(l.gain[0]), CLARG(l.gain[1]), CLARG(l.gain[2]),
     CLARG(l.bend[0]), CLARG(l.bend[1]), CLARG(l.bend[2]),
     CLARG(h.on), CLARG(h.along_x), CLARG(h.half), CLARG(h.end),
     CLARG(h.reach), CLARG(h.width), CLARG(h.depth), CLARG(h.pitch), CLARG(h.radius), CLARG(h.arc),
     CLARG(h.offset), CLARG(h.shift), CLARG(h.cs), CLARG(h.sn),
     CLARG(h.soft), CLARG(h.rim_width), CLARG(h.light), CLARG(h.rim),
     CLARG(dev_view), CLARG(w.amount), CLARG(w.plate), CLARG(w.cell), CLARG(w.x0), CLARG(w.y0),
     CLARG(w.width), CLARG(w.height), CLARG(w.levels), CLARRAY(4, w.clear),
     CLARG(f.amount), CLARG(f.seed), CLARG(f.framed), CLARG(f.scale), CLARG(f.dx), CLARG(f.dy),
     CLARG(f.gate.cs), CLARG(f.gate.sn), CLARG(f.gate.ax), CLARG(f.gate.ay),
     CLARRAY(4, f.gate.over), CLARG(f.gate.wav), CLARG(f.gate.rough), CLARG(f.gate.bow),
     CLARRAY(4, f.gate.corners), CLARG(f.gate.soft), CLARG(gate_clear), CLARG(f.gate.seed),
     CLARG(f.gate.notch_edge), CLARG(f.gate.notch_at), CLARG(f.gate.notch_half),
     CLARG(f.gate.notch_depth), CLARG(f.gate.notch_gap), CLARG(f.gate.long_edge),
     CLARRAY(2, f.gate.flare), CLARRAY(2, f.gate.flare_end));

error:
  dt_opencl_release_mem_object(dev_view);
  dt_free_align(view);
  return err;
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 203; // filmgate.cl, from programs.conf
  dt_iop_filmholder_global_data_t *gd = malloc(sizeof(dt_iop_filmholder_global_data_t));
  self->data = gd;
  gd->kernel_filmholder = dt_opencl_create_kernel(program, "filmholder");
  gd->kernel_view = dt_opencl_create_kernel(program, "filmholder_view");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_filmholder_global_data_t *gd = self->data;
  if(gd)
  {
    dt_opencl_free_kernel(gd->kernel_filmholder);
    dt_opencl_free_kernel(gd->kernel_view);
  }
  free(self->data);
  self->data = NULL;
}

// from white to orange in the print happens within the first few percent
static float _light_curve(const float value, const dt_bauhaus_curve_t dir)
{
  return dir == DT_BAUHAUS_SET ? cbrtf(fmaxf(value, 0.0f)) : value * value * value;
}

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  dt_iop_filmholder_gui_data_t *g = self->gui_data;
  dt_iop_filmholder_params_t *p = self->params;
  if(w == g->type)
  {
    // sizes and light like on scans with such a holder, to start from
    static const float start[][10] = {
      // light, width, gap, tint, wear, softness, corner, waviness, uneven corners, size
      { 7.0f, 0.5f, 0.0f, 0.0f, 50.0f, 0.12f, 1.5f, 0.15f, 0.0f, 0.8f },
      { 90.0f, 0.9f, 0.0f, 100.0f, 60.0f, 0.12f, 3.0f, 0.4f, 55.0f, 3.0f },
      { 100.0f, 1.6f, 0.9f, 100.0f, 60.0f, 0.04f, 2.5f, 0.3f, 55.0f, 4.0f },
      { 70.0f, 1.5f, 0.9f, 100.0f, 50.0f, 0.12f, 2.0f, 0.3f, 55.0f, 4.0f },
    };
    const float *const v = start[CLAMP(p->type, DT_FILMHOLDER_MACHINED, DT_FILMHOLDER_FILED_SOFT)];
    GtkWidget *const sliders[] = { g->light, g->light_width, g->gap, g->light_tint, g->wear, g->softness,
                                   g->corner, g->waviness, g->corner_uneven, g->sides, g->top_bottom };
    float *const values[] = { &p->light, &p->light_width, &p->gap, &p->light_tint, &p->wear, &p->softness,
                              &p->corner, &p->waviness, &p->corner_uneven, &p->sides, &p->top_bottom };
    // all in one step of the history, together with the type
    DT_ENTER_GUI_UPDATE();
    for(size_t i = 0; i < G_N_ELEMENTS(sliders); i++)
    {
      *values[i] = v[MIN(i, 9)];
      dt_bauhaus_slider_set(sliders[i], *values[i]);
    }
    DT_LEAVE_GUI_UPDATE();
  }
  if(!w || w == g->type)
  {
    gtk_widget_set_visible(g->marks, p->type == DT_FILMHOLDER_MACHINED);
    gtk_widget_set_visible(g->torn, p->type == DT_FILMHOLDER_FILED_CRISP);
    gtk_widget_set_visible(g->specks, p->type == DT_FILMHOLDER_FILED_ROUGH);
    gtk_widget_set_visible(g->shadow, p->type == DT_FILMHOLDER_FILED_SOFT);
  }
  if(!w || w == g->type || w == g->holder)
    gtk_widget_set_sensitive(g->gap, p->holder && p->type != DT_FILMHOLDER_MACHINED);
  if(!w || w == g->holder)
  {
    // random placement, bow and variant also go for the holes
    GtkWidget *const widgets[] = { g->type, g->sides, g->top_bottom, g->overlap, g->light,
                                   g->light_width, g->depth, g->picture_light, g->light_tint, g->wear,
                                   g->marks, g->torn, g->specks, g->shadow, g->shift_x, g->shift_y,
                                   g->rotation, g->corner, g->corner_uneven, g->softness, g->waviness,
                                   g->roughness };
    for(size_t i = 0; i < G_N_ELEMENTS(widgets); i++)
      gtk_widget_set_sensitive(widgets[i], p->holder);
  }
  if(!w || w == g->holes || w == g->hole_shape)
  {
    GtkWidget *const widgets[] = { g->hole_shape, g->hole_softness, g->hole_count, g->hole_size,
                                   g->hole_reach, g->hole_offset, g->hole_shift, g->hole_tilt,
                                   g->hole_light, g->hole_rim };
    for(size_t i = 0; i < G_N_ELEMENTS(widgets); i++)
      gtk_widget_set_sensitive(widgets[i], p->holes);
    gtk_widget_set_sensitive(g->hole_round, p->holes && p->hole_shape != DT_FILMHOLDER_BH);
  }
}

void gui_update(dt_iop_module_t *self)
{
  dt_iop_filmholder_gui_data_t *g = self->gui_data;
  gui_changed(self, NULL, NULL);
  dt_gui_update_collapsible_section(&g->light_section);
  dt_gui_update_collapsible_section(&g->texture_section);
  dt_gui_update_collapsible_section(&g->place_section);
  dt_gui_update_collapsible_section(&g->edge_section);
}

// new widgets go into the section from here on. each one gets a box of its own,
// as sections put into the same box end up in reverse order
static void _start_section(dt_iop_module_t *self,
                           GtkWidget *const page,
                           dt_gui_collapsible_section_t *const section,
                           const char *const confname,
                           const char *const label)
{
  GtkWidget *const box = dt_gui_vbox();
  dt_gui_box_add(page, box);
  dt_gui_new_collapsible_section(section, confname, label, GTK_BOX(box), DT_ACTION(self));
  self->widget = GTK_WIDGET(section->container);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmholder_gui_data_t *g = IOP_GUI_ALLOC(filmholder);

  static dt_action_def_t notebook_def = { };
  g->notebook = dt_ui_notebook_new(&notebook_def);
  dt_action_define_iop(self, NULL, N_("page"), GTK_WIDGET(g->notebook), &notebook_def);

  self->widget = dt_ui_notebook_page(g->notebook, N_("holder"),
                                     _("the holder around the film"));
  GtkWidget *const page = self->widget;
  g->holder = dt_bauhaus_toggle_from_params(self, "holder");
  gtk_widget_set_tooltip_text(g->holder, _("off leaves only the sprocket holes"));
  g->type = dt_bauhaus_combobox_from_params(self, "type");
  gtk_widget_set_tooltip_text(g->type,
                              _("how the opening was made. also sets sizes and light\n"
                                "to start from"));
  g->sides = _film_edge_slider(self, "sides", "%", 2, FALSE,
                               _("width of the holder left and right"));
  g->top_bottom = _film_edge_slider(self, "top_bottom", "%", 2, FALSE,
                                    _("height of the holder above and below"));
  g->overlap = _film_edge_slider(self, "overlap", "%", 2, TRUE,
                                 _("how far the holder covers the film"));
  g->gap = _film_edge_slider(self, "gap", "%", 2, TRUE,
                             _("white line between the film and the filed edge"));
  g->depth = _film_edge_slider(self, "depth", "%", 0, FALSE,
                               _("how thick the holder is. its upper edge moves away\n"
                                 "from the lower one and gets more out of focus"));

  _start_section(self, page, &g->light_section, "plugins/darkroom/filmholder/expand_light",
                 C_("section", "light"));
  g->light = _film_edge_slider(self, "light", "%", 2, FALSE,
                               _("light on the edge of the holder: white, cream, yellow,\n"
                                 "then orange in the print. saturation in film lab adds to it"));
  dt_bauhaus_slider_set_curve(g->light, _light_curve);
  g->light_width = _film_edge_slider(self, "light_width", "%", 2, TRUE,
                                     _("how far the light reaches over the holder"));
  g->picture_light = _film_edge_slider(self, "picture_light", "%", 0, FALSE,
                                       _("light that comes to the holder through the picture.\n"
                                         "0% is clear film only, 100% about like in reality"));
  g->light_tint = _film_edge_slider(self, "light_tint", "%", 0, FALSE,
                                    _("gives the light the color of the film. the print turns\n"
                                      "from yellow toward gray"));
  // only soft holders have one
  g->shadow = _film_edge_slider(self, "shadow", "%", 0, FALSE,
                                _("how far the shadow of the holder gets into the frame.\n"
                                  "it gets further in where the holder throws back more light"));

  _start_section(self, page, &g->texture_section, "plugins/darkroom/filmholder/expand_texture",
                 C_("section", "texture"));
  g->wear = _film_edge_slider(self, "wear", "%", 0, FALSE,
                              _("lines, nicks and uneven light on the holder"));
  // only the one of the current type shows
  g->marks = _film_edge_slider(self, "marks", "%", 0, FALSE,
                               _("fine lines along the edge from how it was made"));
  g->torn = _film_edge_slider(self, "torn", "%", 0, FALSE,
                              _("where the file slipped and tore out grains:\n"
                                "more is more often"));
  g->specks = _film_edge_slider(self, "specks", "%", 0, FALSE,
                                _("dull specks on the wall and how much they clump"));
  g->flaws = _film_edge_slider(self, "flaws", "%", 0, FALSE,
                               _("scratches, uneven light and a fine texture\n"
                                 "around the picture, never on it"));

  _start_section(self, page, &g->place_section, "plugins/darkroom/filmholder/expand_placement",
                 C_("section", "placement"));
  g->shift_x = _film_edge_slider(self, "shift_x", "%", 0, FALSE,
                                 _("moves the holder left or right"));
  g->shift_y = _film_edge_slider(self, "shift_y", "%", 0, FALSE,
                                 _("moves the holder up or down"));
  g->rotation = _film_edge_slider(self, "rotation", "°", 2, FALSE,
                                  _("tilts the holder"));
  g->jitter = _film_edge_slider(self, "jitter", "%", 0, FALSE,
                                _("different position and tilt for every image"));

  _start_section(self, page, &g->edge_section, "plugins/darkroom/filmholder/expand_edge",
                 C_("section", "edge"));
  g->corner = _film_edge_slider(self, "corner", "%", 2, TRUE,
                                _("roundness of the corners"));
  g->corner_uneven = _film_edge_slider(self, "corner_uneven", "%", 0, FALSE,
                                       _("gives every corner its own roundness.\n"
                                         "edge variant picks another set"));
  g->softness = _film_edge_slider(self, "softness", "%", 3, TRUE,
                                  _("how far out of focus the holder is"));
  g->waviness = _film_edge_slider(self, "waviness", "%", 2, TRUE,
                                  _("slow bends along the edge"));
  g->roughness = _film_edge_slider(self, "roughness", "%", 3, TRUE,
                                   _("small bumps along the edge"));
  g->bow = _film_edge_slider(self, "bow", "%", 2, FALSE,
                             _("bends the sides out, or in below 0"));
  g->variant = dt_bauhaus_slider_from_params(self, "variant");
  gtk_widget_set_tooltip_text(g->variant,
                              _("another random edge and position"));

  self->widget = dt_ui_notebook_page(g->notebook, N_("sprocket holes"),
                                     _("holes along the long sides of the film"));
  g->holes = dt_bauhaus_toggle_from_params(self, "holes");
  g->hole_shape = dt_bauhaus_combobox_from_params(self, "hole_shape");
  g->hole_round = _film_edge_slider(self, "hole_round", "%", 0, FALSE,
                                    _("roundness of the corners"));
  g->hole_softness = _film_edge_slider(self, "hole_softness", "%", 3, TRUE,
                                       _("softness of the holes"));
  g->hole_count = dt_bauhaus_slider_from_params(self, "hole_count");
  gtk_widget_set_tooltip_text(g->hole_count,
                              _("8 for 35 mm, 4 for half frame.\n"
                                "also sets the size of the holes"));
  g->hole_size = _film_edge_slider(self, "hole_size", "%", 0, FALSE,
                                   _("100% is like on real film"));
  g->hole_reach = _film_edge_slider(self, "hole_reach", "%", 2, TRUE,
                                    _("how far the holes come in from the edge of the film"));
  g->hole_offset = _film_edge_slider(self, "hole_offset", "%", 0, FALSE,
                                     _("moves the holes along the film"));
  g->hole_shift = _film_edge_slider(self, "hole_shift", "%", 2, FALSE,
                                    _("moves the film across: one row closer to the picture,\n"
                                      "the other further away"));
  g->hole_tilt = _film_edge_slider(self, "hole_tilt", "°", 2, FALSE,
                                   _("film that sat crooked in the camera"));
  g->hole_light = _film_edge_slider(self, "hole_light", "%", 0, FALSE,
                                    _("light through the holes, and what they throw on the holder.\n"
                                      "more is darker in the print"));
  g->hole_rim = _film_edge_slider(self, "hole_rim", "%", 0, FALSE,
                                  _("thin light line around the holes"));

  self->widget = GTK_WIDGET(g->notebook);
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
