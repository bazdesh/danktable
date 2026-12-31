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

DT_MODULE_INTROSPECTION(13, dt_iop_filmholder_params_t)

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
  float short_sides;    // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 0.8 $DESCRIPTION: "short sides"
  float long_sides;     // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 0.8 $DESCRIPTION: "long sides"
  float overlap;        // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.3 $DESCRIPTION: "overlap"
  float shift_along;    // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "shift along the film"
  float shift_across;   // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "shift across the film"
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
  float hole_rim;       // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 60.0 $DESCRIPTION: "edge line"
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
  float nicks;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "nicks"
  float specks;         // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "specks"
  float shadow;         // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 15.0 $DESCRIPTION: "frame shadow"
  float flaws;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "imperfections"
  float skew;           // $MIN: -3.0 $MAX: 3.0 $DEFAULT: 0.0 $DESCRIPTION: "skew"
  float sides_uneven;   // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.3 $DESCRIPTION: "uneven sides"
  float hole_rough;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "ragged edge"
  float hole_marks;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "tooth marks"
  float second;         // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.0 $DESCRIPTION: "second edge"
  float second_gap;     // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.8 $DESCRIPTION: "distance"
  float lines;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "edge lines"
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
  GtkWidget *holder, *type, *short_sides, *long_sides, *overlap, *gap, *second, *second_gap, *depth;
  GtkWidget *light, *light_width, *picture_light, *light_tint, *shadow;
  GtkWidget *wear, *marks, *lines, *nicks, *specks, *flaws;
  GtkWidget *shift_along, *shift_across, *rotation, *jitter;
  GtkWidget *corner, *corner_uneven, *skew, *sides_uneven, *softness, *waviness, *roughness, *bow, *variant;
  GtkWidget *holes, *hole_shape, *hole_round, *hole_softness, *hole_count, *hole_size;
  GtkWidget *hole_reach, *hole_offset, *hole_shift, *hole_tilt, *hole_light, *hole_rim, *hole_rough, *hole_marks;
} dt_iop_filmholder_gui_data_t;

// the two rows of holes along the long sides, all sizes in long sides
typedef struct dt_film_holes_t
{
  int on, along_x;
  float arc;               // radius of the inner end, 0 for a straight one
  float half, end;         // from the center to a row's side and to its ends
  float reach, width, depth, pitch, radius, offset;
  float shift, cs, sn;     // the film is one piece, so both rows move together
  float bow, soft, mm;     // a mm of film
  float light, rim;
  float rough;             // 1 is like on scans
  float marks[2];          // so are these, for each row. below 0 at the other end
  float look[2];           // which side of the edge shows more
  float pixel;
  uint32_t seed;
} dt_film_holes_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  if(old_version < 1 || old_version > 12) return 1;
  dt_iop_filmholder_params_t *n = calloc(1, sizeof(dt_iop_filmholder_params_t));
  if(!n) return 1;
  // each version added something at the end: v2 the size of the holes, v3 the
  // tint of the light and where the film lies, v4 the type of the holder, v5
  // the uneven corners, which filed out ones always had, v6 the thickness,
  // v7 the light from the picture, v8 one setting for each type,
  // v9 the imperfections, v10 the angles of the sides,
  // v11 the ragged edge of the holes and the marks next to them. v12 gave every
  // type a frame shadow, only the matte one had it before. v13 brought the second
  // edge, lines for machined holders, and nicks for all filed ones
  const size_t size[] = { offsetof(dt_iop_filmholder_params_t, hole_size),
                          offsetof(dt_iop_filmholder_params_t, light_tint),
                          offsetof(dt_iop_filmholder_params_t, type),
                          offsetof(dt_iop_filmholder_params_t, corner_uneven),
                          offsetof(dt_iop_filmholder_params_t, depth),
                          offsetof(dt_iop_filmholder_params_t, picture_light),
                          offsetof(dt_iop_filmholder_params_t, marks),
                          offsetof(dt_iop_filmholder_params_t, flaws),
                          offsetof(dt_iop_filmholder_params_t, skew),
                          offsetof(dt_iop_filmholder_params_t, hole_rough),
                          offsetof(dt_iop_filmholder_params_t, second),
                          offsetof(dt_iop_filmholder_params_t, second) };
  n->hole_size = 100.0f;
  memcpy(n, old_params, size[old_version - 1]);
  if(old_version < 8) n->marks = n->nicks = n->specks = n->shadow = 50.0f;
  if(n->type != DT_FILMHOLDER_MACHINED)
  {
    if(old_version < 5) n->corner_uneven = 55.0f;
    if(old_version < 6) n->depth = 50.0f;
  }
  if(old_version < 12 && n->type != DT_FILMHOLDER_FILED_SOFT) n->shadow = 0.0f;
  if(n->type == DT_FILMHOLDER_FILED_SOFT) n->nicks = 0.0f;
  n->second_gap = 0.8f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmholder_params_t);
  *new_version = 13;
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
// the half shadow of the others at 50%, about 1.4 mm. it was 0.55 mm on the one
// raw scan it was measured on, which looked harsh; a bigger lamp makes it longer
#define SHADE_REACH 0.038f
// how much more red and blue it takes from color film than green, so it prints
// as pink as on that scan
#define SHADE_RED 1.05f
#define SHADE_BLUE 1.13f

// how wide the half shadow is to each side of its middle. the higher the holder
// is above the lamp side of the film, the wider. the filed ones on the scans
// have none
static inline float _shade_reach(const dt_iop_filmholder_data_t *const d)
{
  return d->holder && d->type != DT_FILMHOLDER_FILED_SOFT ? SHADE_REACH * d->shadow / 50.0f : 0.0f;
}

// how far its middle is inside the edge: a little at most, or it gets too dark
// there. half of the light is left at the edge at first, and a quarter at 100%
static inline float _shade_in(const float reach)
{
  return 0.2f * reach * reach / SHADE_REACH;
}

// how much of a round lamp the film still sees past the edge of the holder:
// half of it in the middle of the half shadow, all of it further in
static inline float _shade(const float dist, const float reach, const float in)
{
  if(reach <= 0.0f || dist <= -reach - in) return 1.0f;
  const float t = CLAMP(-(dist + in) / reach, -1.0f, 1.0f);
  const float lamp = 0.5f + (asinf(t) + t * sqrtf(1.0f - t * t)) / (float)M_PI;
  // a very narrow one fades out instead of ending in a line
  return 1.0f - (1.0f - lamp) * fminf(10.0f * reach / SHADE_REACH, 1.0f);
}

// the same from all four sides. in a corner two of them take their share of the
// light. it ends at the picture, which is this far away, and on a narrow frame
// it gets weaker over the half next to that. too soft for the small bumps of the
// edge to show
static inline float _shades(const dt_film_edge_t *const g, const float x, const float y,
                            const float reach, const float in, const float away)
{
  if(reach <= 0.0f || away <= 0.0f) return 1.0f;
  const float u = g->cs * x + g->sn * y, v = g->cs * y - g->sn * x;
  float left = 1.0f;
  for(int e = 0; e < 4; e++)
  {
    const float half = e < 2 ? g->ax : g->ay, end = e < 2 ? g->ay : g->ax;
    const float out = (e & 1 ? 1.0f : -1.0f) * (e < 2 ? u : v), t = e < 2 ? v : u;
    const float dist = out - half + g->over[e] + 0.5f * (g->wav + g->rough)
      + _bow(g->bow, half, t, end) + _lean(g->lean[e], t, end);
    if(dist <= -reach - in) continue;
    const float close = fmaxf(1.0f - 2.0f * away / (away + fmaxf(-dist, 0.0f)), 0.0f);
    left *= 1.0f - (1.0f - _shade(dist, reach, in)) * (1.0f - close * close);
  }
  return left;
}

static void _setup(const dt_dev_pixelpipe_iop_t *const piece,
                   const int width,
                   const int height,
                   const float scale,
                   dt_film_edge_t *const g)
{
  const dt_iop_filmholder_data_t *const d = piece->data;
  const dt_film_edge_params_t e = {
    .short_sides = d->holder ? d->short_sides : 0.0f,
    .long_sides = d->holder ? d->long_sides : 0.0f, .overlap = d->overlap,
    .shift_along = d->shift_along, .shift_across = d->shift_across,
    .rotation = d->rotation, .jitter = d->jitter,
    .corner = d->corner, .softness = d->softness,
    .corner_uneven = d->corner_uneven,
    .skew = d->skew, .sides_uneven = d->sides_uneven,
    .nicks = d->type == DT_FILMHOLDER_MACHINED ? 0.0f : 0.02f * d->nicks,
    .waviness = d->waviness, .roughness = d->roughness, .bow = d->bow,
    .variant = d->variant, .salt = 0x51ed270bU, .shift_opening = TRUE,
    .turned_cw = dt_image_orientation(&piece->pipe->image) == ORIENTATION_ROTATE_CW_90_DEG };
  _film_edge_setup(&e, piece->pipe->image.id, width, height, scale, g);
  // without a holder the opening is far bigger than the film
  if(!d->holder) g->ax = g->ay = 100.0f;
  else if(d->type == DT_FILMHOLDER_FILED_SOFT) g->reach += SHADOW_REACH;
  // without film gate there is no clear film around the picture to show in them
  if(_picture_share(piece) > 0.999f)
    g->nick_most = fmaxf(fminf(fminf(g->over[0], g->over[1]), fminf(g->over[2], g->over[3])) - g->soft, 0.0f);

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

// the light on the holder needs the picture next to it, and its tint the frame
static gboolean _needs_view(const dt_iop_filmholder_data_t *const d)
{
  return d->holder && (d->picture_light > 0.0f || d->light_tint > 0.0f);
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, 1.0f, &g);
  _film_edge_roi_in(&g, piece, roi_out, roi_in);

  const dt_iop_filmholder_data_t *const d = piece->data;
  if(!_needs_view(d) && g.nicks <= 0.0f) return;
  dt_film_edge_grid_t m;
  _film_edge_grid(&g, piece, roi_out->scale, &m);
  const float x0 = (roi_out->x - m.ox - m.cx) * m.to_l;
  const float y0 = (roi_out->y - m.oy - m.cy) * m.to_l;
  const float x1 = x0 + roi_out->width * m.to_l, y1 = y0 + roi_out->height * m.to_l;
  const float clear = g.reach + g.corner + g.soft + 0.02f;
  if(x0 > clear - g.ax && x1 < g.ax - clear && y0 > clear - g.ay && y1 < g.ay - clear) return;

  const float need = _needs_view(d) ? VIEW_REACH * 1.1f * _plate_height(d) : 0.013f;
  const int more = (int)ceilf(need / m.to_l);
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

// 35 mm film: a frame moves on by 38 mm, which is 8 holes
#define ADVANCE_MM 38.0f
#define HOLE_PITCH_MM 4.75f
#define HOLE_DEPTH_MM 2.794f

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
  // holder's edge
  const float soft = d->hole_softness / 100.0f;
  h->soft = fmaxf(soft, 0.7f * pixel);
  h->mm = h->pitch / HOLE_PITCH_MM;
  h->pixel = pixel;
  h->light = d->hole_light / 100.0f;
  // where the slider starts it is as on scans
  h->rim = d->hole_rim / 60.0f;
  h->rough = d->hole_rough / 50.0f;
  // which end of the holes and which row more depends on the camera
  for(int k = 0; k < 2; k++)
    h->marks[k] = d->hole_marks / 50.0f * (0.45f + 0.55f * _cell(k, g->seed + 0x31U))
      * (_cell(k + 2, g->seed + 0x31U) < 0.5f ? -1.0f : 1.0f);
  const float look = 2.0f * (float)M_PI * _cell(4, g->seed + 0x31U);
  h->look[0] = cosf(look);
  h->look[1] = sinf(look);
  h->seed = _hash((uint32_t)piece->pipe->image.id * 0x9e3779b9U ^ g->seed) + 0x7a1c3e5bU;
}

// what the cut edge of a hole lets through, next to clear film in green light
#define EDGE_LIGHT 0.5f

// the light a holder shows. it is opaque, but the cut wall of its opening
// catches some of the light from below: a thin strip along the edge, with
// lines from how it was made, and worn where it ends
typedef struct dt_film_shine_t
{
  int type;
  float light, width, gap, wear, pixel, soft, depth;
  float second, second_gap;  // width of the other plate's edge, and how far from this one
  float own;               // the setting of this type, 1 is like on scans
  float lines, off;        // a polished edge, and how much wider it is on this side
  float ax, ay;            // half the size of the opening
  float gain[3], bend[3];  // tint of the light, and how it changes with it
  float film[4], film_bend[4];  // the same for light that went through the film
  float base;              // green light through the clear film
  uint32_t seed;
} dt_film_shine_t;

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
  s->second = d->type == DT_FILMHOLDER_MACHINED ? 0.0f : d->second / 100.0f;
  s->second_gap = d->second_gap / 100.0f;
  s->lines = d->type == DT_FILMHOLDER_MACHINED ? 0.02f * d->lines : 0.0f;
  s->off = 0.0f;
  s->own = 0.02f * (d->type == DT_FILMHOLDER_FILED_ROUGH ? d->specks
                    : d->type == DT_FILMHOLDER_FILED_SOFT ? d->shadow : d->marks);
  s->pixel = pixel;
  s->soft = g->soft;
  s->depth = d->depth / 100.0f;
  s->ax = g->ax;
  s->ay = g->ay;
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
  const float qx = fabsf(*u) - g->ax + (*u > 0.0f ? g->over[1] : g->over[0]) + g->corners[k]
                   + _lean(g->lean[*u > 0.0f ? 1 : 0], *v, g->ay);
  const float qy = fabsf(*v) - g->ay + (*v > 0.0f ? g->over[3] : g->over[2]) + g->corners[k]
                   + _lean(g->lean[*v > 0.0f ? 3 : 2], *u, g->ax);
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
                            const float x, const float y, dt_film_shine_t *const here)
{
  if(s->depth <= 0.0f && s->second <= 0.0f && s->lines <= 0.0f) return;

  float u, v, fx, fy;
  const int k = _facing(g, x, y, &u, &v, &fx, &fy);
  const float round = 4.0f * fx * fx * fy * fy;

  const uint32_t seed = s->seed + 0x6a09e667U;
  float lean[8];
  for(int i = 0; i < 8; i++)
  {
    // never close to 0, or both edges would line up after all
    const float c = 2.0f * _cell(i < 6 ? i : i + 10, seed) - 1.0f;
    lean[i] = c < 0.0f ? 0.5f * c - 0.5f : 0.5f * c + 0.5f;
  }
  // the two plates never lie quite one above the other
  here->second_gap *= 1.0f + 0.7f * (lean[6] * fx + lean[7] * fy);
  here->off = 0.35f * (lean[6] * fx + lean[7] * fy);
  if(s->depth <= 0.0f) return;

  const float turn = (2.0f * _cell(6, seed) - 1.0f) * (u * fy - v * fx) / g->ax;
  const float own = 2.0f * _cell(8 + k, seed) - 1.0f;
  const float own2 = 2.0f * _cell(12 + k, seed) - 1.0f;

  here->gap *= fmaxf(1.0f + s->depth * (1.2f * (lean[0] * fx + lean[1] * fy) + 0.6f * turn + 1.0f * round * own), 0.0f);
  // more of the walls that are further from the middle
  here->width *= fmaxf(1.0f + s->depth * (0.5f * (fx * fx - fy * fy) + 0.7f * (lean[2] * fx + lean[3] * fy)
                                          + 0.4f * round * own2), 0.25f);
  here->light *= exp2f(s->depth * 1.2f * (lean[4] * fx + lean[5] * fy));
}

// how far a nick goes out at (x, y)
static inline float _nick_at(const dt_film_edge_t *const g, const float x, const float y)
{
  if(g->nicks <= 0.0f) return 0.0f;
  float u, v, fx, fy;
  _facing(g, x, y, &u, &v, &fx, &fy);
  return g->nicks * ((fx == 0.0f ? 0.0f : fx * fx * _nicks(g->seed, u > 0.0f ? 1 : 0, v, g->ay))
                     + (fy == 0.0f ? 0.0f : fy * fy * _nicks(g->seed, v > 0.0f ? 3 : 2, u, g->ax)));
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

// a machined wall that was polished: the plate below the film reflects light
// through it, an even strip next to the film and then thin lines side by side
// that get weaker, one for each cut of the tool. measured on two 6x7 scans
#define FILM_LINES 5
static inline float _edge_lines(const dt_film_shine_t *const s, const float x, const float y, const float dist)
{
  // place and light of each, next to the strip
  static const float at[FILM_LINES] = { -0.45f, 0.07f, 0.35f, 0.85f, 1.45f };
  static const float much[FILM_LINES] = { 0.10f, 0.28f, 0.26f, 0.20f, 0.14f };
  const float strip = 0.0045f * (1.0f + s->off);
  if(s->lines <= 0.0f || dist <= -s->soft || dist > 4.0f * strip) return 0.0f;
  const float blur = sqrtf(0.25f * s->soft * s->soft + 1.5f * s->pixel * s->pixel + 0.0002f * 0.0002f);
  const float along = _patches(x / 0.06f, y / 0.06f, 0.0f, s->seed + 21U) - 0.5f;
  const float over = dist / strip + 0.12f * along - 1.0f;
  float light = 0.16f * _fade(over, 2.0f * blur / strip)
    + 0.05f * expf(-1.3f * fmaxf(over, 0.0f)) * (1.0f - _fade(over, 2.0f * blur / strip));
  const float line = 0.00035f, wide = sqrtf(line * line + blur * blur);
  for(int k = 0; k < FILM_LINES; k++)
  {
    const float own = _cell(k, s->seed + 23U) - 0.5f;
    const float d = strip * (over - at[k] - 0.12f * own) / wide;
    light += (1.0f + own) * much[k] * line / wide * expf(-d * d);
  }
  return 0.1845f * s->lines * light * exp2f(1.2f * along) * _fade(over - 2.2f, 1.2f);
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

// marks of a file from 0 to 1: straight, side by side and at one angle, until
// the file was held differently. where one stretch ends the next one fades in.
// some stretches were cut nearly across, and some the other way
static inline float _file_marks(const float along, const float across, const float slant, const float turn,
                                const float thick, const float length, const uint32_t seed)
{
  const float part = (along + 0.4f * across) / 0.16f;
  const float start = floorf(part);
  const float in = CLAMP((part - start) / 0.06f, 0.0f, 1.0f);
  float sum = 0.0f;
  for(int k = in < 1.0f ? 1 : 0; k >= 0; k--)
  {
    const int grip = (int)start - k;
    const float held = _cell(grip, seed + 9U);
    const float angle = (_cell(grip, seed + 8U) < 0.25f ? -1.0f : 1.0f)
      * (_cell(grip, seed + 7U) < 0.15f ? 1.1f + 0.3f * held : slant + turn * held);
    sum += (k ? 1.0f - in : in) * _strokes(along, across, angle, thick, length, seed + 10U + 7U * (uint32_t)grip);
  }
  return sum;
}

// the filed walls of an opening. a holder is two plates with the film between
// them. they were clamped together and filed in one go, so the same nicks are on
// both, but in use they never lie quite one above the other. nothing shines
// through them, the walls only reflect (all measured on scans):
// lower: below the film and in focus. nearly as bright as the clear film, with
//   thin dull scratches, less light further away from the film
// upper: above the film, more and more out of focus. bright strokes that fade
// matte: no marks to see, an even glow
typedef enum dt_film_look_t
{
  DT_FILM_WALL_LOWER,
  DT_FILM_WALL_UPPER,
  DT_FILM_WALL_MATTE,
} dt_film_look_t;

typedef struct dt_film_wall_t
{
  dt_film_look_t look;
  float start, width;      // from the edge of the opening
  float light;
  float ledge;             // light under the holder before the wall
  gboolean gloss;          // black in the print, with chips in it
  float specks;
  uint32_t seed;
} dt_film_wall_t;

// how wide the wall is at (x, y). nick is 1 where the file slipped
static inline float _wall_width(const dt_film_shine_t *const s, const dt_film_wall_t *const w,
                                const float x, const float y, const float nick, const float blur)
{
  float width = 1.0f;
  if(w->look == DT_FILM_WALL_MATTE)
    width += s->wear * (0.4f * (_patches(x / 0.015f, y / 0.015f, blur / 0.015f, w->seed) - 0.5f)
                        + 1.0f * (_patches(x / 0.10f, y / 0.10f, blur / 0.10f, w->seed + 6U) - 0.5f));
  else
  {
    const gboolean lower = w->look == DT_FILM_WALL_LOWER;
    const float tooth = lower ? 0.0022f : 0.0045f;
    width += (lower ? 0.5f : 0.2f) * nick
      + s->wear * (1.6f * (_patches(x / 0.08f, y / 0.08f, blur / 0.08f, w->seed + 6U) - 0.5f)
                   + 0.7f * (_patches(x / 0.014f, y / 0.014f, blur / 0.014f, w->seed) - 0.5f)
                   + (lower ? 0.5f : 0.25f) * (_patches(x / tooth, y / tooth, blur / tooth, w->seed + 7U) - 0.5f));
  }
  return w->width * fmaxf(width, 0.15f);
}

// light from one wall at (x, y), dist away from the film. spill is how much
// light from the sprocket holes falls on it. past until the other plate is in
// front of it
static inline float _wall(const dt_film_shine_t *const s, const dt_film_wall_t *const w,
                          const float x, const float y, const float dist,
                          const float nick, const float spill, const float until)
{
  const gboolean lower = w->look == DT_FILM_WALL_LOWER;
  // a lens that is open wider blurs what lies further away sooner. the lower
  // plate lies on the film
  const float base = lower ? 0.30f * s->soft : s->soft;
  const float deep = lower ? 0.40f * s->soft
    : (w->look == DT_FILM_WALL_MATTE ? 3.6f : w->gloss ? 1.4f : 2.2f) * sqrtf(0.0015f * s->soft) + 0.6f * s->soft;
  const float high = 2.0f * s->depth * deep;
  if(w->width <= 0.0f || dist > 1.1f * w->start + 5.0f * w->width + 2.0f * (s->soft + high) + 2.0f * s->pixel)
    return LEAST_LIGHT;

  const float px = 1.5f * s->pixel;
  // the lower edge of the wall is about as sharp as the film
  const float spread = base + high * CLAMP((dist - w->start) / w->width, 0.0f, 1.3f);
  const float blur = sqrtf(spread * spread + px * px);
  const float end = fminf(w->start + _wall_width(s, w, x, y, nick, blur), until);
  // nothing of the wall gets blurred this far
  if(dist > end + 1.5f * spread + fmaxf(fmaxf(0.5f * spread, px), 0.2f * w->width)) return LEAST_LIGHT;

  // without a gap the wall goes on below the film. it must not fade in on top of
  // the film fading out, that would leave a thin line with less light
  const float apart = CLAMP(w->start / (s->soft + fmaxf(0.5f * spread, px)), 0.0f, 1.0f);
  // or comes back this far, and there is no light before it
  if(apart >= 1.0f && w->ledge <= 0.0f
     && dist < w->start - 1.4f * spread - fmaxf(0.5f * spread, px)) return LEAST_LIGHT;

  const uint32_t seed = w->seed;
  const float slow = _patches(x / 0.04f, y / 0.04f, 0.0f, seed + 3U) - 0.5f;
  const float pale = CLAMP(5.0f * (_patches(x / 0.05f, y / 0.05f, 0.0f, seed + 19U) - 0.52f), 0.0f, 1.0f);
  // glossy walls are lit more evenly close to the holes
  const float steps = s->wear * (w->look == DT_FILM_WALL_UPPER ? 1.0f - 0.6f * fminf(spill, 1.0f) : 1.0f);

  // the blur mixes light from all around. details finer than the distance
  // between its points average out before
  const float fine = sqrtf(0.3f * spread * spread + px * px);
  const float edge = fmaxf(0.5f * spread, px);
  // the upper plate has no clear end, it gets out of the light
  const float last = w->look == DT_FILM_WALL_UPPER ? fmaxf(edge, (w->gloss ? 0.05f : 0.15f) * w->width) : edge;
  const float rim_width = sqrtf(0.0144f * w->width * w->width + edge * edge);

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
    const float lip = w->ledge * exp2f(2.0f * s->wear * rub);
    for(int n = 0; n < ROUND_POINTS; n++)
    {
      const float t = along + spread * _round_point[n][0];
      const float at = dist + spread * _round_point[n][1];
      const float across = at - w->start;
      const float covered = apart * _fade(across, edge);
      const float under = LEAST_LIGHT + lip * covered;
      const float lit = (1.0f - covered) * _fade(at - end, last);
      if(lit <= 0.0f)
      {
        sum += part * under;
        continue;
      }

      // light on the wall in stops
      const float up = CLAMP(across / fmaxf(end - w->start, 1e-6f), 0.0f, 1.0f);
      float stops;
      if(lower)
      {
        const float marks = _file_marks(t, across, 0.10f, 0.50f, 0.0008f, 0.012f, seed);
        // thin scratches that throw none of the light at the lens, and what a
        // blur leaves of them
        const float thin = 0.14f + (1.0f - _fade(marks - 0.64f, 0.12f) - 0.14f) * _in_focus(fine / 0.0008f);
        const float faint = (_strokes(t, across, 0.25f, 0.0006f, 0.008f, seed + 14U) - 0.5f) * _in_focus(fine / 0.0006f);
        const float grit = _patches(t / 0.0013f, across / 0.0010f, fine / 0.0010f, seed + 16U) - 0.5f;
        stops = steps * (1.6f + 3.0f * slow - 4.5f * thin * (1.0f - nick) + 3.5f * faint + 2.5f * grit - 2.0f * up * up);
        if(nick > 0.0f)
        {
          // the metal is crumpled there, and paler where grains came out
          const float fold = _patches(t / 0.0026f, across / 0.0019f, 0.0f, seed + 12U) - 0.5f;
          stops -= steps * nick * (1.0f + pale) * 4.0f
            * (0.45f + (_fade(fabsf(fold) - 0.03f * pale, 0.06f) - 0.45f) * _in_focus(fine / 0.0010f))
            + steps * nick * 1.5f * pale;
        }
      }
      else if(w->look == DT_FILM_WALL_UPPER)
      {
        const float marks = _file_marks(t, across, 0.35f, 0.45f, w->gloss ? 0.0011f : 0.0015f,
                                        w->gloss ? 0.0090f : 0.0065f, seed) - 0.5f;
        const float clump = _patches(t / 0.013f, across / 0.006f, fine / 0.006f, seed + 12U) - 0.5f;
        // burrs, most of them along its lower edge
        const float burr = _patches(t / 0.0019f, across / 0.0024f, fine / 0.0019f, seed + 15U) - 0.5f;
        if(w->gloss)
        {
          const float chips = 1.0f - _fade(marks + 0.9f * w->specks * clump - 0.24f, 0.09f);
          stops = steps * (1.6f + 3.0f * slow + nick + 3.0f * burr - 1.5f * up
                           - 7.0f * (0.10f + (chips - 0.10f) * _in_focus(fine / 0.0015f)));
        }
        else
          stops = steps * (0.3f + 10.0f * (1.0f - 0.4f * up) * marks * _in_focus(fine / 0.0015f) + 4.0f * slow + 1.2f * nick
                           + (3.0f + 6.0f * fmaxf(1.0f - 4.0f * up, 0.0f)) * burr
                           + 5.0f * w->specks * (0.3f + 0.7f * up) * clump - 2.2f * up);
      }
      else
        stops = steps * (0.8f * (_strokes(t, across, 1.25f, 0.0050f, 0.015f, seed + 10U) - 0.5f) * _in_focus(fine / 0.0050f)
                         + 1.5f * slow
                         + 1.2f * (_patches(t / 0.012f, across / 0.012f, fine / 0.012f, seed + 12U) - 0.5f));
      // the lower edge catches the most light, less and less gets further up
      const float rim = across / rim_width;
      stops += s->depth * 1.2f * (0.12f * w->width / rim_width * expf(-rim * rim) - (lower ? 0.0f : up));
      sum += part * (under + fmaxf(w->light * exp2f(stops) - under, 0.0f) * lit);
    }
  }
  return sum / ROUND_POINTS;
}

// the walls of a filed holder at (x, y). hole is how much of a sprocket hole
// lies below the gap, spill how much light from the holes falls on the walls
static inline float _shine_filed(const dt_film_shine_t *const s,
                                 const float x, const float y, const float dist, const float out,
                                 const float hole, const float spill)
{
  const float share = 1.0f - _fade(dist, s->soft);
  if(share <= 0.0f) return 0.0f;

  const gboolean crisp = s->type == DT_FILMHOLDER_FILED_CRISP;
  const gboolean rough = s->type == DT_FILMHOLDER_FILED_ROUGH;
  const uint32_t seed = s->seed + 0x51ed27U * (uint32_t)s->type;
  const float nick = CLAMP(out / 0.0020f, 0.0f, 1.0f);
  const float near = _patches(x / 0.05f, y / 0.05f, 0.0f, seed + 5U);

  // the one that the settings are for, and the other plate
  dt_film_wall_t own = { .look = crisp ? DT_FILM_WALL_LOWER : rough ? DT_FILM_WALL_UPPER : DT_FILM_WALL_MATTE,
                         .start = s->gap * (0.75f + 0.5f * near), .width = s->width,
                         .light = s->light * (rough ? 0.8f + 5.0f * spill * spill : 1.0f + 2.5f * spill),
                         .ledge = s->light * (crisp ? 0.18f * hole : rough ? 0.07f + 0.44f * hole : 0.11f * hole),
                         .gloss = rough, .specks = s->own, .seed = seed };
  if(s->second <= 0.0f) return share * _wall(s, &own, x, y, dist, nick, spill, 10.0f);

  dt_film_wall_t other = { .look = crisp ? DT_FILM_WALL_UPPER : DT_FILM_WALL_LOWER,
                           .width = s->second, .light = s->light * (crisp ? 0.4f : 1.0f) * (1.0f + 2.5f * spill),
                           .specks = 0.5f, .seed = seed + 0x35a7bdU };
  if(crisp)
    other.start = own.start + s->width + s->second_gap * (0.85f + 0.3f * near);
  else
    own.start += s->second;
  // the upper plate hides the lower one
  const float a = _wall(s, &own, x, y, dist, nick, spill, crisp ? other.start : 10.0f);
  const float b = _wall(s, &other, x, y, dist, nick, spill, crisp ? 10.0f : own.start);
  return share * (a + b - LEAST_LIGHT);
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

// distance to the nearest hole, negative inside, and which part of the film
// that is
typedef struct dt_film_at_hole_t
{
  float dist;
  float p, across;         // from the middle of the hole, along and across the film
  int number, row;
  float nx, ny;            // away from the hole, along and across the film
} dt_film_at_hole_t;

static inline dt_film_at_hole_t _at_hole(const dt_film_holes_t *const h, const float x, const float y)
{
  dt_film_at_hole_t a;
  const float along = h->along_x ? x : y;
  const float over = h->along_x ? y : x;
  const float t = h->cs * along + h->sn * over;
  const float v = h->cs * over - h->sn * along - h->shift;
  a.number = (int)floorf((t - h->offset) / h->pitch + 0.5f);
  a.row = v > 0.0f;
  a.p = t - h->offset - h->pitch * a.number;
  a.across = fabsf(v) - (h->half - h->reach - _bow(h->bow, h->half, t, h->end) + h->depth);
  const float side = fabsf(a.p);
  const float qt = side - h->width + h->radius;
  const float qn = fabsf(a.across) - h->depth + h->radius;
  if(h->arc > 0.0f)
    a.dist = fmaxf(side - h->width, sqrtf(side * side + a.across * a.across) - h->arc);
  else
  {
    const float ot = fmaxf(qt, 0.0f), on = fmaxf(qn, 0.0f);
    a.dist = sqrtf(ot * ot + on * on) + fminf(fmaxf(qt, qn), 0.0f) - h->radius;
  }

  const float nx = fmaxf(qt, 0.0f) + (qt > qn ? 1e-6f : 0.0f), ny = fmaxf(qn, 0.0f) + (qt > qn ? 0.0f : 1e-6f);
  const float len = sqrtf(nx * nx + ny * ny);
  a.nx = (a.p > 0.0f ? nx : -nx) / len;
  a.ny = ((a.across > 0.0f) == a.row ? ny : -ny) / len;

  // a punched edge is straight, but bits of film stick out of it, a bit more
  // of them on the two sides across the film. all sizes measured on scans
  if(h->rough > 0.0f && fabsf(a.dist) < 0.15f * h->mm)
  {
    const float size = 0.026f * h->mm, blur = (h->pixel + 0.5f * h->soft) / size;
    const float some = h->rough * (qt > qn ? 1.0f : 0.6f) * h->mm;
    const float n = _patches(x / size, y / size, blur, h->seed + 21U);
    const float bits = _patches(0.7f * x / size - 0.5f * y / size, 0.5f * x / size + 0.7f * y / size,
                                blur, h->seed + 25U);
    a.dist += some * (0.014f * (n - 0.5f) + 0.17f * fmaxf(bits - 0.64f, 0.0f));
  }
  return a;
}

// the cut edge of the film lets hardly any light through, whatever its color: a
// thin dark line around the hole, all of it on the film. it is seen at a slight
// angle, so one side of the hole has more of it. returns its share, and in cut
// how much light it lets through
static inline float _edge_line(const dt_film_holes_t *const h, const float x, const float y,
                               const dt_film_at_hole_t *const a, float *const cut)
{
  const float dist = a->dist;
  if(h->rim <= 0.0f || dist > 0.3f * h->mm + 3.0f * h->pixel + h->soft) return 0.0f;
  const float uneven = _patches(x / (0.13f * h->mm), y / (0.13f * h->mm), 0.0f, h->seed + 23U) - 0.5f;
  const float seen = 0.5f + 0.5f * (a->nx * h->look[0] + a->ny * h->look[1]);
  const float n = _patches(x / (0.05f * h->mm), y / (0.05f * h->mm), h->pixel / (0.05f * h->mm), h->seed + 27U) - 0.5f;
  *cut *= exp2f(0.35f - 1.1f * seen - 1.6f * fminf(h->rough, 2.0f) * n);
  const float wide = fmaxf(h->rim, 1.0f) * fmaxf(1.0f + 0.6f * fminf(h->rough, 1.5f) * uneven, 0.2f) * h->mm;
  // thinner than a pixel it is wider and lighter
  const float line = 0.032f * wide;
  const float blur = sqrtf(0.25f * h->soft * h->soft + 0.5f * h->pixel * h->pixel);
  const float shown = sqrtf(line * line + blur * blur);
  return (0.6f + 0.36f * seen) * fminf(h->rim, 1.0f) * line / shown * _fade(dist - shown, 0.55f * shown);
}

// where the teeth of the camera pulled at the film it has small creases, drop
// shaped, at the same corner of one hole after the other. they let less green
// and blue through. density for red, green and blue
static inline void _tooth_marks(const dt_film_holes_t *const h, const dt_film_at_hole_t *const a, float dye[3])
{
  dye[0] = dye[1] = dye[2] = 0.0f;
  const float row = h->marks[a->row];
  if(row == 0.0f || a->dist < -h->soft - h->pixel || a->dist > 0.25f * h->mm || a->across > 0.0f) return;
  const float end = row < 0.0f ? -1.0f : 1.0f;
  const uint32_t own = _hash((uint32_t)a->number * 0x9e3779b1U ^ (h->seed + 31U + 7U * (uint32_t)a->row));
  const float much = fabsf(row) * (0.35f + 0.9f * _cell(0, own));
  const float size = (0.75f + 0.5f * _cell(1, own)) * fminf(0.7f + 0.3f * fabsf(row), 1.2f);
  // in mm from the tip, which is at the side of the hole, towards the picture
  const float from_side = (h->width - a->p * end) / h->mm;
  const float down = (-a->across - h->depth + 0.37f * h->mm) / h->mm / size;
  const float middle = 0.035f + 0.05f * (_cell(2, own) - 0.5f) + 0.10f * down * (_cell(3, own) - 0.2f);
  const float off = (from_side - middle) / size;
  const float blur = sqrtf(0.010f * 0.010f + (h->pixel * h->pixel + 0.25f * h->soft * h->soft) / (h->mm * h->mm));
  // it gets wider from the tip on and ends round
  const float half = 0.33f * CLAMP(down, 0.0f, 0.22f) + 0.004f;
  const float low = 0.23f - 1.1f * off * off / 0.07f - 0.25f * off;
  const float in = _fade(fabsf(off) - half, 1.6f * blur) * _fade(-down, 0.05f + blur) * _fade(down - low, 2.2f * blur);
  if(in <= 0.0f) return;
  const float fold = expf(-off * off / (0.0004f + blur * blur));
  const float hue = CLAMP(off / fmaxf(half, 0.01f), -1.0f, 1.0f);
  const float all = much * in * (0.95f + 0.9f * fold);
  dye[0] = all * (0.40f - 0.14f * hue);
  dye[1] = all * 0.70f;
  dye[2] = all * (0.64f + 0.26f * hue);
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
  const float level = shine / (fmaxf(share, 1e-3f) * s->base);
  const float much = 1.0f - 0.5f * hole;
  for(int c = 0; c < 3; c++)
    rgb[c] = shine * powf(s->gain[c] * powf(level, s->bend[c]), much);
}

// what keeps the holder from being clean: light that is not quite even, and a
// fine texture over all of it
typedef struct dt_film_flaws_t
{
  float amount;            // 1 is about like on scans
  float pixel;
  uint32_t seed;
} dt_film_flaws_t;

static void _flaws_setup(const dt_dev_pixelpipe_iop_t *const piece,
                         const uint32_t seed,
                         const float pixel,
                         dt_film_flaws_t *const f)
{
  const dt_iop_filmholder_data_t *const d = piece->data;
  f->amount = 0.02f * d->flaws;
  f->pixel = pixel;
  f->seed = _hash(piece->pipe->image.id * 0x9e3779b9U) ^ seed;
}

// what is left of the light at (x, y). film is how much of it lies open there
static inline void _flawed(const dt_film_flaws_t *const f, const float x, const float y, const float film,
                           float left[3])
{
  left[0] = left[1] = left[2] = 1.0f;
  // the holder is lit unevenly and has a fine texture. the frame gets none of
  // it: it is black, so all that shows is where it gets lighter, and that would
  // have to end before the picture
  const float holder = f->amount * (1.0f - film);
  if(holder > 0.0f)
  {
    const float uneven = 0.9f * (_patches(x / 0.20f, y / 0.20f, 0.0f, f->seed) - 0.5f)
      + 0.5f * (_patches(x / 0.04f, y / 0.04f, 0.0f, f->seed + 3U) - 0.5f);
    const float hue = 0.35f * (_patches(x / 0.15f, y / 0.15f, 0.0f, f->seed + 5U) - 0.5f);
    // two layers at odd angles, or the grid behind the patches would show
    const float size = 0.0006f, blur = 1.2f * f->pixel / size;
    const float u = (0.8f * x - 0.6f * y) / size, w = (0.6f * x + 0.8f * y) / size;
    const float fine = _patches(u, w, blur, f->seed + 7U)
      + _patches(0.93f * w - 0.52f * u, 0.93f * u + 0.52f * w, blur, f->seed + 9U) - 1.0f;
    const float all = holder * (uneven + 0.38f * fine);
    left[0] = exp2f(all + holder * hue);
    left[1] = exp2f(all);
    left[2] = exp2f(all - holder * hue);
  }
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

// Kodak's color negative films, which are all much alike, for every way
// spektrafilm can scan them: light through the clear film, and how the other
// colors change against green where the film gets denser
typedef struct dt_film_base_t
{
  float clear[3], bend[3];
} dt_film_base_t;

static const dt_film_base_t _film_base[] = {
  { { 0.51f, 0.28f, 0.144f }, { -0.17f, 0.0f, 0.20f } },  // daylight, seen by eye
  { { 0.48f, 0.26f, 0.169f }, { -0.17f, 0.0f, 0.14f } },  // camera, white LED
  { { 0.51f, 0.28f, 0.189f }, { -0.13f, 0.0f, 0.13f } },  // camera, halogen
  { { 0.40f, 0.22f, 0.161f }, { -0.04f, 0.0f, 0.01f } },  // camera, RGB LED
  { { 0.63f, 0.25f, 0.132f }, { -0.14f, 0.0f, 0.05f } },  // lab scanner
  { { 0.62f, 0.23f, 0.131f }, { -0.08f, 0.0f, 0.04f } },  // cinema scanner
};

static const dt_film_base_t *_usual_base(const dt_dev_pixelpipe_iop_t *const piece)
{
  int scan = 0;
  for(const GList *l = piece->pipe->nodes; l; l = g_list_next(l))
  {
    const dt_dev_pixelpipe_iop_t *const p = l->data;
    if(p == piece) break;
    if(!p->enabled || !dt_iop_module_is(p->module, "spektrafilm")) continue;
    // its data starts with its settings
    const int *const with = p->module->so->get_p(p->data, "scan_light");
    if(with) scan = *with;
  }
  return &_film_base[scan >= 0 && scan < (int)G_N_ELEMENTS(_film_base) ? scan : 0];
}

// the tint gives the light the color of the film next to it
static void _tint_setup(const dt_iop_filmholder_data_t *const d,
                        const dt_dev_pixelpipe_iop_t *const piece,
                        const dt_film_view_t *const w,
                        dt_film_shine_t *const s)
{
  const dt_film_base_t *const usual = _usual_base(piece);
  const float tint = d->light_tint / 100.0f;
  // black & white film has no color to change
  const float color = CLAMP(5.0f * log10f(w->clear[0] / w->clear[2]), 0.0f, 1.0f);
  for(int c = 0; c < 3; c++)
  {
    s->gain[c] = powf(w->clear[c] / w->clear[1], tint);
    s->bend[c] = usual->bend[c] * tint * color;
  }
  for(int c = 0; c < 3; c++)
  {
    s->film[c] = w->clear[c] / w->clear[1];
    s->film_bend[c] = usual->bend[c] * color;
  }
  s->film[3] = s->film_bend[3] = 0.0f;
  s->base = w->clear[1];
}

static size_t _view_setup(const dt_iop_filmholder_data_t *const d,
                          const dt_dev_pixelpipe_iop_t *const piece,
                          const dt_film_edge_grid_t *const m,
                          const dt_iop_roi_t *const roi_in,
                          dt_film_view_t *const w)
{
  w->amount = d->holder ? d->picture_light / 100.0f : 0.0f;
  w->plate = _plate_height(d);
  // for when there is no frame to measure
  const dt_film_base_t *const usual = _usual_base(piece);
  for(int c = 0; c < 4; c++) w->clear[c] = c < 3 ? usual->clear[c] : 1.0f;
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

  if(_picture_share(piece) > 0.999f) return;

  // film gate's frame: the outermost cells of the film
  const int ring = MAX(1, (int)roundf(0.003f / (m->to_l * w->cell)));
  const int right = (m->pw - 1) / (int)w->cell, bottom = (m->ph - 1) / (int)w->cell;
  const int x0 = (int)w->x0 / (int)w->cell, y0 = (int)w->y0 / (int)w->cell;
  float *const cells = malloc(sizeof(float) * w->width * w->height);
  if(!cells) return;
  float clear[3] = { 0.0f };
  for(int c = 0; c < 3; c++)
  {
    size_t n = 0;
    for(int j = 0; j < w->height; j++)
      for(int i = 0; i < w->width; i++)
        if(i + x0 < ring || j + y0 < ring || i + x0 > right - ring || j + y0 > bottom - ring)
          cells[n++] = view[((size_t)j * w->width + i) * 4 + c];
    if(n < 8) break;
    // flares and notches only make the film denser
    qsort(cells, n, sizeof(float), _compare);
    clear[c] = cells[n * 3 / 4];
    if(c == 2)
    {
      // slides, or no film simulation: the frame is black, and there is no
      // orange film either
      const gboolean black = clear[0] < 0.01f || clear[1] < 0.01f || clear[2] < 0.01f;
      const float gray = w->clear[1];
      for(int k = 0; k < 3; k++) w->clear[k] = black ? gray : clear[k];
    }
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

// where the wall starts that the settings are for. the edge of the lower plate
// comes before the gap
static inline float _wall_start(const dt_film_shine_t *const s)
{
  return s->gap + (s->type == DT_FILMHOLDER_FILED_CRISP ? 0.0f : s->second);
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
  const float start = _wall_start(s);
  const float up = CLAMP((dist - start) / fmaxf(s->width, 1e-6f), 0.0f, 1.2f);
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
  const float wall = CLAMP((dist - start) / fmaxf(0.2f * s->width, 1e-6f) + 0.5f, 0.0f, 1.0f);
  const float film = rough ? 0.07f + (0.8f - 0.07f) * wall
                           : s->type == DT_FILMHOLDER_MACHINED ? 1.0f : 0.02f + 0.98f * wall;
  const float hole = rough ? 0.44f * through * (1.0f - wall) + 5.0f * spill * spill * wall
                           : 2.5f * (through * (1.0f - wall) + spill * wall);
  for(int c = 0; c < 3; c++)
  {
    const float seen = light[c] / (VIEW_POINTS * usual * w->clear[c]);
    change[c] = powf(CLAMP((film * seen + hole) / (film + hole), 0.02f, 4.0f), w->amount);
  }
  if(s->type == DT_FILMHOLDER_MACHINED) return;

  // on scans of filed ones much of the color is lost: the light has been back
  // and forth between the plates. the lower one gets most of it straight from
  // the lamp
  const gboolean crisp = s->type == DT_FILMHOLDER_FILED_CRISP;
  const gboolean lower = crisp ? s->second <= 0.0f || dist < s->gap + s->width + 0.5f * s->second_gap
                               : s->second > 0.0f && dist < s->second + 0.5f * s->gap;
  const float gray = 0.25f * change[0] + 0.6f * change[1] + 0.15f * change[2];
  const float bright = powf(gray, lower ? 0.35f : 0.6f);
  for(int c = 0; c < 3; c++)
  {
    // film that only gets denser changes a little in color too, and prints gray
    const float dense = powf(gray, s->film_bend[c]);
    change[c] = bright * powf(bright, s->film_bend[c]) * powf(change[c] / (gray * dense), lower ? 0.12f : 0.22f);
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
  _flaws_setup(piece, l.seed, m.to_l, &f);
  dt_film_frame_t frame;
  _film_frame_setup(piece, roi_out->scale, &frame);

  const float *const in = (const float *)ivoid;
  float *const out = (float *)ovoid;
  const int ow = roi_out->width;
  const int oh = roi_out->height;

  // the light of the holes went straight up the wall before holders had a
  // thickness, and machined ones without one keep that
  const float fan = _fan_share(&l);

  dt_film_view_t w;
  const size_t cells = _view_setup(d, piece, &m, roi_in, &w);
  const gboolean looks = _needs_view(d);
  float *const view = looks ? dt_alloc_align_float(cells * 4) : NULL;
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
  _tint_setup(d, piece, &w, &l);
  const float edge_light = EDGE_LIGHT * l.base;
  const float shade_reach = _shade_reach(d), shade_in = _shade_in(shade_reach);

  DT_OMP_FOR()
  for(int j = 0; j < oh; j++)
  {
    const int py = roi_out->y + j - m.oy;  // row in the scaled picture
    const int row = py - roi_in->y;
    const float y = (py + 0.5f - m.cy) * m.to_l;
    float *const o = out + (size_t)j * ow * 4;
    for(int i = 0; i < ow; i++)
    {
      const int px = roi_out->x + i - m.ox;
      int ix = px - roi_in->x, iy = row;
      float *const op = o + (size_t)i * 4;
      const float x = (px + 0.5f - m.cx) * m.to_l;

      float hole = 0.0f, glow = 0.0f, line = 0.0f, cut = edge_light;
      float marks[3] = { 0.0f, 0.0f, 0.0f };
      if(h.on)
      {
        const dt_film_at_hole_t at = _at_hole(&h, x, y);
        hole = _fade(at.dist, h.soft);
        glow = _fade(at.dist, 0.0015f + h.soft + g.soft);
        line = _edge_line(&h, x, y, &at, &cut);
        _tooth_marks(&h, &at, marks);
      }

      const float dist = _edge_distance(&g, x, y);
      dt_film_shine_t here = l;
      // the corners, where the marks change sides, move with the lean
      here.ax -= _lean(g.lean[x > 0.0f ? 1 : 0], y, g.ay);
      here.ay -= _lean(g.lean[y > 0.0f ? 3 : 2], x, g.ax);
      if(dist > -0.05f) _look_at(&l, &g, x, y, &here);

      // right at the film the holder shows through the holes. on the wall it is
      // their light that falls on it
      const float high = (dist - _wall_start(&here)) / fmaxf(l.width, 1e-6f);
      // before the wall the film lies on the holder and is in focus
      glow = hole + (glow - hole) * CLAMP(10.0f * high + 1.0f, 0.0f, 1.0f);
      const float through = h.light * glow;
      // without holes the light comes from all around
      float bare = glow, spill = l.type == DT_FILMHOLDER_FILED_ROUGH ? 0.3f : 0.0f;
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
      gboolean inside = ix >= 0 && ix < roi_in->width && iy >= 0 && iy < roi_in->height;
      if(!inside && dist < g.soft && g.nicks > 0.0f)
      {
        // a nick shows some more of the film, which goes on like it ends here
        ix = CLAMP(ix < 0 ? -1 - ix : ix >= roi_in->width ? 2 * roi_in->width - 1 - ix : ix, 0, roi_in->width - 1);
        iy = CLAMP(iy < 0 ? -1 - iy : iy >= roi_in->height ? 2 * roi_in->height - 1 - iy : iy, 0, roi_in->height - 1);
        inside = TRUE;
      }
      const float a = inside ? _fade(dist, g.soft) : 0.0f;
      const float away = inside ? _to_picture(&frame, x, y) : 1.0f;
      const float off = CLAMP(away / 0.0025f, 0.0f, 1.0f);

      const float all = l.type == DT_FILMHOLDER_MACHINED ? _shine(&here, x, y, dist, spill)
                                                         : _shine_filed(&here, x, y, dist, _nick_at(&g, x, y),
                                                                        through, spill);
      float shine[3];
      _tint(&l, all, 1.0f - a, bare, shine);
      // the least light stays, or this could get below it
      const float least = LEAST_LIGHT * (1.0f - a);
      if(view && w.amount > 0.0f && all > 1.001f * least && a < 1.0f)
      {
        float change[3];
        _from_picture(&here, &g, &m, &w, view, x, y, dist, through, h.on ? spill : 0.0f, change);
        for(int c = 0; c < 3; c++) shine[c] *= 1.0f + (change[c] - 1.0f) * (1.0f - least / all);
      }
      if(l.lines > 0.0f)
      {
        const float lines = (1.0f - a) * _edge_lines(&here, x, y, dist);
        // the same wall gives the rest of the light, so that loses its yellow too
        const float gray = fminf(l.lines, 1.0f);
        for(int c = 0; c < 3; c++)
          shine[c] = shine[c] * powf(l.film[c] / l.gain[c], gray)
            + (lines > 0.0f ? lines * l.film[c] * powf(lines / l.base, l.film_bend[c]) : 0.0f);
      }

      float left[3] = { 1.0f, 1.0f, 1.0f };
      if(f.amount > 0.0f) _flawed(&f, x, y, a, left);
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
         && (off > 0.0f || !frame.drawn))
      {
        float back[3] = { 1.0f, 1.0f, 1.0f };
        if(view && w.amount > 0.0f)
        {
          float u, v, fx, fy;
          _facing(&g, x, y, &u, &v, &fx, &fy);
          const float to = _wall_start(&here) + 0.6f * here.width;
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
                         (1.0f - hole) * (frame.drawn ? off : 1.0f));
      }
      // the lamp does not reach the film next to the holder from all sides. the
      // open holes stay clear: on a real scan it is too short to get there
      const float shade = _shades(&g, x, y, shade_reach, shade_in, away);
      const float color = marks[1] > 0.0f || shade < 1.0f
        ? CLAMP(5.0f * log10f(fmaxf(ip[0], 1e-6f) / fmaxf(ip[2], 1e-6f)), 0.0f, 1.0f) : 0.0f;
      for(int c = 0; c < 3; c++)
      {
        // black & white film has no color to lose
        const float dye = marks[1] + (marks[c] - marks[1]) * color;
        const float here_film = ip[c] * film[c] * (dye > 0.0f ? exp2f(-3.3219281f * dye) : 1.0f);
        const float lit = c == 1 || shade >= 1.0f
          ? shade : powf(shade, 1.0f + ((c ? SHADE_BLUE : SHADE_RED) - 1.0f) * color);
        const float edge = (here_film + (cut - here_film) * line) * lit;
        op[c] = ((edge + (h.light - edge) * hole) * a + shine[c]) * left[c];
      }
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
  _flaws_setup(piece, l.seed, m.to_l, &f);
  dt_film_frame_t frame;
  _film_frame_setup(piece, roi_out->scale, &frame);

  const int ow = roi_out->width, oh = roi_out->height;
  const int iw = roi_in->width, ih = roi_in->height;
  const int dx = roi_out->x - m.ox, dy = roi_out->y - m.oy;
  const int ix0 = roi_in->x, iy0 = roi_in->y;
  const float fan = _fan_share(&l);
  const float shade_reach = _shade_reach(d), shade_in = _shade_in(shade_reach);
  const float clear = g.reach + g.corner + g.soft;
  const float nicks[2] = { g.nicks, g.nick_most };
  const float gate_clear = frame.gate.reach + frame.gate.corner + frame.gate.soft;

  const int devid = piece->pipe->devid;
  dt_film_view_t w;
  const size_t cells = _view_setup(d, piece, &m, roi_in, &w);
  const size_t first = (size_t)w.width * w.height * 4 * sizeof(float);
  const gboolean looks = _needs_view(d);
  const size_t all = looks ? cells * 4 * sizeof(float) : 4 * sizeof(float);
  cl_int err = DT_OPENCL_SYSMEM_ALLOCATION;
  cl_mem dev_view = NULL;
  float cut = 0.0f;
  float *const view = dt_calloc_align_float(all / sizeof(float));
  if(!view) goto error;
  if(looks)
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
  _tint_setup(d, piece, &w, &l);
  cut = EDGE_LIGHT * l.base;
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
     CLARRAY(4, g.lean), CLARRAY(4, g.corners), CLARG(g.soft), CLARG(clear), CLARG(g.seed),
     CLARG(l.type), CLARG(l.light), CLARG(l.width), CLARG(l.gap), CLARG(l.depth), CLARG(fan),
     CLARG(l.wear), CLARG(l.own), CLARG(l.second), CLARG(l.second_gap), CLARG(l.lines),
     CLARRAY(2, nicks), CLARRAY(4, l.film), CLARRAY(4, l.film_bend), CLARG(l.seed),
     CLARG(l.gain[0]), CLARG(l.gain[1]), CLARG(l.gain[2]),
     CLARG(l.bend[0]), CLARG(l.bend[1]), CLARG(l.bend[2]),
     CLARG(h.on), CLARG(h.along_x), CLARG(h.half), CLARG(h.end),
     CLARG(h.reach), CLARG(h.width), CLARG(h.depth), CLARG(h.pitch), CLARG(h.radius), CLARG(h.arc),
     CLARG(h.offset), CLARG(h.shift), CLARG(h.cs), CLARG(h.sn),
     CLARG(h.soft), CLARG(h.mm), CLARG(h.light), CLARG(h.rim),
     CLARG(h.rough), CLARRAY(2, h.marks), CLARRAY(2, h.look), CLARG(h.seed), CLARG(cut),
     CLARG(shade_reach), CLARG(shade_in),
     CLARG(dev_view), CLARG(w.amount), CLARG(w.plate), CLARG(w.cell), CLARG(w.x0), CLARG(w.y0),
     CLARG(w.width), CLARG(w.height), CLARG(w.levels), CLARRAY(4, w.clear),
     CLARG(f.amount), CLARG(f.seed), CLARG(frame.drawn), CLARG(frame.scale), CLARG(frame.dx), CLARG(frame.dy),
     CLARG(frame.gate.cs), CLARG(frame.gate.sn), CLARG(frame.gate.ax), CLARG(frame.gate.ay),
     CLARRAY(4, frame.gate.over), CLARG(frame.gate.wav), CLARG(frame.gate.rough), CLARG(frame.gate.bow),
     CLARRAY(4, frame.gate.corners), CLARG(frame.gate.soft), CLARG(gate_clear), CLARG(frame.gate.seed),
     CLARG(frame.gate.notch_edge), CLARG(frame.gate.notch_at), CLARG(frame.gate.notch_half),
     CLARG(frame.gate.notch_depth), CLARG(frame.gate.notch_gap), CLARG(frame.gate.long_edge),
     CLARRAY(2, frame.gate.flare), CLARRAY(2, frame.gate.flare_end));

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
    static const float start[][16] = {
      // light, width, gap, tint, wear, softness, corner, waviness, uneven corners,
      // skew, uneven sides, frame shadow, nicks, second edge, its distance, size
      { 7.0f, 0.5f, 0.0f, 0.0f, 50.0f, 0.12f, 1.5f, 0.15f, 0.0f, 0.0f, 0.3f, 15.0f, 50.0f, 0.0f, 0.8f, 0.8f },
      { 90.0f, 0.7f, 0.0f, 100.0f, 60.0f, 0.06f, 2.5f, 0.3f, 55.0f, 0.4f, 0.2f, 0.0f, 50.0f, 1.0f, 1.2f, 4.0f },
      { 100.0f, 1.6f, 0.9f, 100.0f, 60.0f, 0.04f, 2.5f, 0.3f, 55.0f, 0.0f, 0.8f, 0.0f, 50.0f, 0.0f, 0.8f, 4.0f },
      { 70.0f, 1.5f, 0.9f, 100.0f, 50.0f, 0.12f, 2.0f, 0.3f, 55.0f, 0.0f, 1.0f, 50.0f, 25.0f, 0.0f, 0.8f, 4.0f },
    };
    const float *const v = start[CLAMP(p->type, DT_FILMHOLDER_MACHINED, DT_FILMHOLDER_FILED_SOFT)];
    GtkWidget *const sliders[] = { g->light, g->light_width, g->gap, g->light_tint, g->wear, g->softness,
                                   g->corner, g->waviness, g->corner_uneven, g->skew, g->sides_uneven, g->shadow,
                                   g->nicks, g->second, g->second_gap, g->short_sides, g->long_sides };
    float *const values[] = { &p->light, &p->light_width, &p->gap, &p->light_tint, &p->wear, &p->softness,
                              &p->corner, &p->waviness, &p->corner_uneven, &p->skew, &p->sides_uneven, &p->shadow,
                              &p->nicks, &p->second, &p->second_gap, &p->short_sides, &p->long_sides };
    // all in one step of the history, together with the type
    DT_ENTER_GUI_UPDATE();
    for(size_t i = 0; i < G_N_ELEMENTS(sliders); i++)
    {
      *values[i] = v[MIN(i, 15)];
      dt_bauhaus_slider_set(sliders[i], *values[i]);
    }
    DT_LEAVE_GUI_UPDATE();
  }
  if(!w || w == g->type)
  {
    gtk_widget_set_visible(g->marks, p->type == DT_FILMHOLDER_MACHINED);
    gtk_widget_set_visible(g->lines, p->type == DT_FILMHOLDER_MACHINED);
    gtk_widget_set_visible(g->nicks, p->type != DT_FILMHOLDER_MACHINED);
    // the gap of the others is what lies between the edges
    gtk_widget_set_visible(g->second_gap, p->type == DT_FILMHOLDER_FILED_CRISP);
    gtk_widget_set_visible(g->specks, p->type == DT_FILMHOLDER_FILED_ROUGH);
  }
  if(!w || w == g->type || w == g->holder)
  {
    gtk_widget_set_sensitive(g->gap, p->holder && p->type != DT_FILMHOLDER_MACHINED);
    gtk_widget_set_sensitive(g->second, p->holder && p->type != DT_FILMHOLDER_MACHINED);
  }
  if(!w || w == g->holder || w == g->type || w == g->second)
    gtk_widget_set_sensitive(g->second_gap, p->holder && p->second > 0.0f);
  if(!w || w == g->holder)
  {
    // random placement, bow and variant also go for the holes
    GtkWidget *const widgets[] = { g->type, g->short_sides, g->long_sides, g->overlap, g->light,
                                   g->light_width, g->depth, g->picture_light, g->light_tint, g->wear,
                                   g->marks, g->lines, g->nicks, g->specks, g->shadow, g->rotation, g->corner,
                                   g->corner_uneven, g->skew, g->sides_uneven, g->softness,
                                   g->waviness, g->roughness };
    for(size_t i = 0; i < G_N_ELEMENTS(widgets); i++)
      gtk_widget_set_sensitive(widgets[i], p->holder);
  }
  if(!w || w == g->holder || w == g->overlap || w == g->softness || w == g->type)
  {
    // the holder moves within the overlap, and every side covers at least the
    // softness (see _film_edge_setup()), so it may have nowhere to go
    const gboolean room = p->holder && 2.0f * p->overlap > p->softness;
    gtk_widget_set_sensitive(g->shift_along, room);
    gtk_widget_set_sensitive(g->shift_across, room);
  }
  if(!w || w == g->holes || w == g->hole_shape)
  {
    GtkWidget *const widgets[] = { g->hole_shape, g->hole_softness, g->hole_count, g->hole_size,
                                   g->hole_reach, g->hole_offset, g->hole_shift, g->hole_tilt,
                                   g->hole_light, g->hole_rim, g->hole_rough, g->hole_marks };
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
  g->short_sides = _film_edge_slider(self, "short_sides", "%", 2, FALSE,
                                     _("width of the holder beside the short sides of the photo"));
  g->long_sides = _film_edge_slider(self, "long_sides", "%", 2, FALSE,
                                    _("width of the holder along the long sides of the photo.\n"
                                      "both turn with the camera on vertical photos"));
  g->overlap = _film_edge_slider(self, "overlap", "%", 2, TRUE,
                                 _("how far the holder covers the film"));
  g->gap = _film_edge_slider(self, "gap", "%", 2, TRUE,
                             _("white line between the film and the filed edge"));
  g->second = _film_edge_slider(self, "second", "%", 2, TRUE,
                                _("width of the edge of the other plate: crisp gets one\n"
                                  "further out, rough and soft one right at the film"));
  g->second_gap = _film_edge_slider(self, "second_gap", "%", 2, TRUE,
                                    _("white line between the two edges"));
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
                                _("the film gets darker towards the holder, which prints lighter.\n"
                                  "a raised holder has more of it. needs film gate, and never\n"
                                  "gets to the photo"));

  _start_section(self, page, &g->texture_section, "plugins/darkroom/filmholder/expand_texture",
                 C_("section", "texture"));
  g->wear = _film_edge_slider(self, "wear", "%", 0, FALSE,
                              _("lines, nicks and uneven light on the holder"));
  // only the one of the current type shows
  g->marks = _film_edge_slider(self, "marks", "%", 0, FALSE,
                               _("fine lines along the edge from how it was made"));
  g->nicks = _film_edge_slider(self, "nicks", "%", 0, FALSE,
                              _("where the file slipped, mostly near the corners.\n"
                                "more is deeper. edge variant picks another set"));
  g->lines = _film_edge_slider(self, "lines", "%", 0, FALSE,
                               _("gray strip and thin lines next to the film, like on\n"
                                 "a polished holder. 50% is like on real scans"));
  g->specks = _film_edge_slider(self, "specks", "%", 0, FALSE,
                                _("dull specks on the wall and how much they clump"));
  g->flaws = _film_edge_slider(self, "flaws", "%", 0, FALSE,
                               _("uneven light and a fine texture on the holder"));

  _start_section(self, page, &g->place_section, "plugins/darkroom/filmholder/expand_placement",
                 C_("section", "placement"));
  g->shift_along = _film_edge_slider(self, "shift_along", "%", 0, FALSE,
                                     _("moves the holder left or right, within the overlap.\n"
                                       "turns with the camera on vertical photos"));
  g->shift_across = _film_edge_slider(self, "shift_across", "%", 0, FALSE,
                                      _("moves the holder up or down, within the overlap.\n"
                                        "turns with the camera on vertical photos"));
  g->rotation = _film_edge_slider(self, "rotation", "°", 2, FALSE,
                                  _("tilts the holder"));
  g->jitter = _film_edge_slider(self, "jitter", "%", 0, FALSE,
                                _("different position and tilt for every image"));

  _start_section(self, page, &g->edge_section, "plugins/darkroom/filmholder/expand_edge",
                 C_("section", "edge"));
  g->skew = _film_edge_slider(self, "skew", "°", 2, FALSE,
                              _("the opening leans to one side, its corners are not quite square"));
  g->sides_uneven = _film_edge_slider(self, "sides_uneven", "°", 2, FALSE,
                                      _("every side has its own angle, like cut by hand. the short\n"
                                        "sides are up to this far off, the long ones less.\n"
                                        "they come in for it: a wider frame in film gate gives them\n"
                                        "room. edge variant picks another set"));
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
                                  _("thin line where the film was cut. 60% is like on real scans,\n"
                                    "above that it gets wider"));
  g->hole_rough = _film_edge_slider(self, "hole_rough", "%", 0, FALSE,
                                    _("bits of film along the edge, best seen zoomed in.\n"
                                      "50% is like on real scans"));
  g->hole_marks = _film_edge_slider(self, "hole_marks", "%", 0, FALSE,
                                    _("small creases at one corner of the holes, where the\n"
                                      "camera pulled at the film. 50% is like on real scans"));

  self->widget = GTK_WIDGET(g->notebook);
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
