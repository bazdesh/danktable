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

DT_MODULE_INTROSPECTION(2, dt_iop_filmholder_params_t)

typedef enum dt_iop_filmholder_shape_t
{
  DT_FILMHOLDER_KS = 0,   // $DESCRIPTION: "photo film (KS)"
  DT_FILMHOLDER_BH = 1,   // $DESCRIPTION: "cine negative (BH)"
  DT_FILMHOLDER_DH = 2,   // $DESCRIPTION: "cine intermediate (DH)"
} dt_iop_filmholder_shape_t;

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
  float light;          // $MIN: 0.0 $MAX: 40.0 $DEFAULT: 7.0 $DESCRIPTION: "holder light"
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
} dt_iop_filmholder_params_t;

typedef dt_iop_filmholder_params_t dt_iop_filmholder_data_t;

typedef struct dt_iop_filmholder_global_data_t
{
  int kernel_filmholder;
} dt_iop_filmholder_global_data_t;

typedef struct dt_iop_filmholder_gui_data_t
{
  GtkNotebook *notebook;
  GtkWidget *holder, *sides, *top_bottom, *overlap, *light, *light_width, *wear;
  GtkWidget *shift_x, *shift_y, *rotation, *jitter;
  GtkWidget *corner, *softness, *waviness, *roughness, *bow, *variant;
  GtkWidget *holes, *hole_reach, *hole_shape, *hole_round, *hole_softness, *hole_count, *hole_size, *hole_offset, *hole_light, *hole_rim;
} dt_iop_filmholder_gui_data_t;

// the two rows of holes along the long sides, all sizes in long sides
typedef struct dt_film_holes_t
{
  int on, along_x;
  float arc;               // radius of the inner end, 0 for a straight one
  float half, end;         // from the center to a row's side and to its ends
  float reach, width, depth, pitch, radius, offset;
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
  if(old_version != 1) return 1;
  dt_iop_filmholder_params_t *n = calloc(1, sizeof(dt_iop_filmholder_params_t));
  if(!n) return 1;
  // v1 was the same without the size of the holes at the end
  memcpy(n, old_params, offsetof(dt_iop_filmholder_params_t, hole_size));
  n->hole_size = 100.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmholder_params_t);
  *new_version = 2;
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
    .waviness = d->waviness, .roughness = d->roughness, .bow = d->bow,
    .variant = d->variant, .salt = 0x51ed270bU, .shift_opening = TRUE };
  _film_edge_setup(&e, piece->pipe->image.id, width, height, scale, g);
  // without a holder the opening is far bigger than the film
  if(!d->holder) g->ax = g->ay = 100.0f;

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

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, 1.0f, &g);
  _film_edge_roi_in(&g, piece, roi_out, roi_in);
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
  float light, width, wear, pixel, soft;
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
  s->width = d->light_width / 100.0f;
  s->wear = d->wear / 100.0f;
  s->pixel = pixel;
  s->soft = g->soft;
  s->seed = g->seed ^ 0x3c6ef372U;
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
  if(s->width <= 0.0f || dist > 2.0f * s->width + s->soft + 2.0f * s->pixel)
    return LEAST_LIGHT;

  // what is too fine for this view averages out just like what is blurred
  const float blur = sqrtf(s->soft * s->soft + 2.25f * s->pixel * s->pixel);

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
  const float gaps = sqrtf(0.0625f * s->soft * s->soft + 2.25f * s->pixel * s->pixel);
  const float lines = 5.0f * s->wear * gone;
  const float light = s->light * exp2f(3.0f * s->wear * slow) * (1.0f + 2.5f * hole);

  float sum = 0.0f;
  for(int k = 0; k < BLUR_POINTS; k++)
  {
    const float at = dist + s->soft * _blur_point[k];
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

// distance to the nearest hole, negative inside
static inline float _hole_distance(const dt_film_holes_t *const h, const float x, const float y)
{
  const float t = h->along_x ? x : y;
  const float n = fabsf(h->along_x ? y : x);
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

  const float *const in = (const float *)ivoid;
  float *const out = (float *)ovoid;
  const int ow = roi_out->width;
  const int oh = roi_out->height;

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
        const float to_hole = _hole_distance(&h, x, y);
        hole = _fade(to_hole, h.soft);
        glow = _fade(to_hole, 0.0015f + h.soft + g.soft);
        // the cut edge of the film scatters some of the light away
        const float r = to_hole / h.rim_width;
        dim = 1.0f - h.rim * expf(-r * r);
      }

      const float dist = _edge_distance(&g, x, y);
      if(!row_in || ix < 0 || ix >= roi_in->width)
      {
        op[0] = op[1] = op[2] = _shine(&l, x, y, dist, glow);
        op[3] = 0.0f;
        continue;
      }
      const float *const ip = in + ((size_t)iy * roi_in->width + ix) * 4;
      const float a = _fade(dist, g.soft);
      const float shine = _shine(&l, x, y, dist, glow);
      for(int c = 0; c < 3; c++)
        op[c] = (ip[c] + (h.light - ip[c]) * hole) * dim * a + shine;
      op[3] = ip[3];
    }
  }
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

  const int ow = roi_out->width, oh = roi_out->height;
  const int iw = roi_in->width, ih = roi_in->height;
  const int dx = roi_out->x - m.ox, dy = roi_out->y - m.oy;
  const int ix0 = roi_in->x, iy0 = roi_in->y;
  const float clear = g.reach + g.corner + g.soft;

  return dt_opencl_enqueue_kernel_2d_args
    (piece->pipe->devid, gd->kernel_filmholder, ow, oh,
     CLARG(dev_in), CLARG(dev_out), CLARG(ow), CLARG(oh),
     CLARG(iw), CLARG(ih), CLARG(ix0), CLARG(iy0), CLARG(dx), CLARG(dy),
     CLARG(m.to_l), CLARG(m.cx), CLARG(m.cy),
     CLARG(g.cs), CLARG(g.sn), CLARG(g.ax), CLARG(g.ay),
     CLARRAY(4, g.over), CLARG(g.wav), CLARG(g.rough), CLARG(g.bow),
     CLARG(g.corner), CLARG(g.soft), CLARG(clear), CLARG(g.seed),
     CLARG(l.light), CLARG(l.width), CLARG(l.wear), CLARG(l.seed), CLARG(h.on), CLARG(h.along_x), CLARG(h.half), CLARG(h.end),
     CLARG(h.reach), CLARG(h.width), CLARG(h.depth), CLARG(h.pitch), CLARG(h.radius), CLARG(h.arc), CLARG(h.offset),
     CLARG(h.soft), CLARG(h.rim_width), CLARG(h.light), CLARG(h.rim));
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 203; // filmgate.cl, from programs.conf
  dt_iop_filmholder_global_data_t *gd = malloc(sizeof(dt_iop_filmholder_global_data_t));
  self->data = gd;
  gd->kernel_filmholder = dt_opencl_create_kernel(program, "filmholder");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_filmholder_global_data_t *gd = self->data;
  if(gd) dt_opencl_free_kernel(gd->kernel_filmholder);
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
  const dt_iop_filmholder_params_t *p = self->params;
  if(!w || w == g->holder)
  {
    // random placement, bow and variant also go for the holes
    GtkWidget *const widgets[] = { g->sides, g->top_bottom, g->overlap, g->light,
                                   g->light_width, g->wear, g->shift_x, g->shift_y,
                                   g->rotation, g->corner, g->softness, g->waviness,
                                   g->roughness };
    for(size_t i = 0; i < G_N_ELEMENTS(widgets); i++)
      gtk_widget_set_sensitive(widgets[i], p->holder);
  }
  if(!w || w == g->holes || w == g->hole_shape)
  {
    GtkWidget *const widgets[] = { g->hole_shape, g->hole_softness, g->hole_count, g->hole_size,
                                   g->hole_reach, g->hole_offset, g->hole_light, g->hole_rim };
    for(size_t i = 0; i < G_N_ELEMENTS(widgets); i++)
      gtk_widget_set_sensitive(widgets[i], p->holes);
    gtk_widget_set_sensitive(g->hole_round, p->holes && p->hole_shape != DT_FILMHOLDER_BH);
  }
}

void gui_update(dt_iop_module_t *self)
{
  gui_changed(self, NULL, NULL);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmholder_gui_data_t *g = IOP_GUI_ALLOC(filmholder);

  static dt_action_def_t notebook_def = { };
  g->notebook = dt_ui_notebook_new(&notebook_def);
  dt_action_define_iop(self, NULL, N_("page"), GTK_WIDGET(g->notebook), &notebook_def);

  self->widget = dt_ui_notebook_page(g->notebook, N_("holder"),
                                     _("the holder around the film"));
  g->holder = dt_bauhaus_toggle_from_params(self, "holder");
  gtk_widget_set_tooltip_text(g->holder, _("off leaves only the sprocket holes"));
  g->sides = _film_edge_slider(self, "sides", "%", 2, FALSE,
                               _("width of the holder left and right"));
  g->top_bottom = _film_edge_slider(self, "top_bottom", "%", 2, FALSE,
                                    _("height of the holder above and below"));
  g->overlap = _film_edge_slider(self, "overlap", "%", 2, TRUE,
                                 _("how far the holder covers the film"));
  g->light = _film_edge_slider(self, "light", "%", 2, FALSE,
                               _("light on the edge of the holder: white, cream, yellow,\n"
                                 "then orange in the print. saturation in film lab adds to it"));
  dt_bauhaus_slider_set_curve(g->light, _light_curve);
  g->light_width = _film_edge_slider(self, "light_width", "%", 2, TRUE,
                                     _("how far the light reaches over the holder"));
  g->wear = _film_edge_slider(self, "wear", "%", 0, FALSE,
                              _("lines, nicks and uneven light on the holder"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "placement")));
  g->shift_x = _film_edge_slider(self, "shift_x", "%", 0, FALSE,
                                 _("moves the holder left or right"));
  g->shift_y = _film_edge_slider(self, "shift_y", "%", 0, FALSE,
                                 _("moves the holder up or down"));
  g->rotation = _film_edge_slider(self, "rotation", "°", 2, FALSE,
                                  _("tilts the holder"));
  g->jitter = _film_edge_slider(self, "jitter", "%", 0, FALSE,
                                _("different position and tilt for every image"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "edge")));
  g->corner = _film_edge_slider(self, "corner", "%", 2, TRUE,
                                _("roundness of the corners"));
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
  g->hole_light = _film_edge_slider(self, "hole_light", "%", 0, FALSE,
                                    _("light through the holes: more is darker in the print"));
  g->hole_rim = _film_edge_slider(self, "hole_rim", "%", 0, FALSE,
                                  _("thin light line around the holes"));

  self->widget = GTK_WIDGET(g->notebook);
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
