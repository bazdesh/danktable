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

// film damage: the tiny specks a scan of a negative always has, seen only when
// zoomed in. dust lies on the film while it is scanned and takes some of the
// light away, so it prints light: plain to see in an even sky, nearly lost in
// deep shadows and highlights, where a print has little contrast. it belongs
// between the film simulation and the module that inverts it, and under the
// film holder.
//
// the other way around there are spots where the emulsion is gone and the
// light comes through as it is.
//
// a second instance before the film simulation is dust that was on the film
// when the photo was taken: it keeps the light from the film.
//
// numbers and sizes were measured on real scans of 35 mm film
//
// the scratches are of two kinds. where the film rubbed along the rails of the
// camera before it was developed, that acted on its top layer like light: what
// is left is mostly yellow dye, which prints blue. a scratch on the back of the
// film scatters the light of the scanner and prints white. a scratch that takes
// dye away would print black, which does not show on a black frame.
// all of them keep to the frame of film gate and never touch the picture

#include "bauhaus/bauhaus.h"
#include "common/opencl.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "iop/film_edge.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(7, dt_iop_filmdust_params_t)

typedef struct dt_iop_filmdust_params_t
{
  float fine;      // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 25.0 $DESCRIPTION: "fine specks"
  float coarse;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 25.0 $DESCRIPTION: "coarse specks"
  float splinters; // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 25.0 $DESCRIPTION: "splinters"
  float flakes;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 10.0 $DESCRIPTION: "flakes"
  float fibers;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 10.0 $DESCRIPTION: "fibers"
  float spots;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "color spots"
  float border;    // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 3.0 $DESCRIPTION: "on the black frame"
  float density;   // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "density"
  float size;      // $MIN: 25.0 $MAX: 200.0 $DEFAULT: 100.0 $DESCRIPTION: "size"
  float softness;  // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "softness"
  float scratches; // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 25.0 $DESCRIPTION: "amount"
  float scratch_density;   // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "density"
  float scratch_color;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "color"
  float scratch_depth;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "depth"
  float scratch_thickness; // $MIN: 25.0 $MAX: 400.0 $DEFAULT: 25.0 $DESCRIPTION: "thickness"
  float scratch_length;    // $MIN: 25.0 $MAX: 400.0 $DEFAULT: 100.0 $DESCRIPTION: "length"
  float scratch_long;      // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 30.0 $DESCRIPTION: "long ones"
  float scratch_softness;  // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 20.0 $DESCRIPTION: "softness"
  int variant;     // $MIN: 0 $MAX: 999 $DEFAULT: 0 $DESCRIPTION: "variant"
} dt_iop_filmdust_params_t;

typedef dt_iop_filmdust_params_t dt_iop_filmdust_data_t;

typedef struct dt_iop_filmdust_global_data_t
{
  int kernel_filmdust;
} dt_iop_filmdust_global_data_t;

typedef struct dt_iop_filmdust_gui_data_t
{
  GtkNotebook *notebook;
  GtkWidget *fine, *coarse, *splinters, *flakes, *fibers, *spots, *border;
  GtkWidget *density, *size, *softness, *variant;
  GtkWidget *scratches, *scratch_density, *scratch_color, *scratch_depth, *scratch_thickness, *scratch_length;
  GtkWidget *scratch_long, *scratch_softness;
} dt_iop_filmdust_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v2 added the density at the end, v3 the scratches, v4 the settings for them,
  // v5 the long ones and the softness, v6 the color spots, v7 split the amount
  typedef struct dt_iop_filmdust_params_v6_t
  {
    float amount, size, pieces, softness;
    int variant;
    float density;
    float scratches, scratch_density, scratch_color, scratch_depth, scratch_thickness, scratch_length;
    float scratch_long, scratch_softness;
    float spots;
  } dt_iop_filmdust_params_v6_t;

  if(old_version < 1 || old_version > 6) return 1;
  dt_iop_filmdust_params_t *n = calloc(1, sizeof(dt_iop_filmdust_params_t));
  if(!n) return 1;
  dt_iop_filmdust_params_v6_t o = { .density = 50.0f,
                                    .scratch_density = 50.0f, .scratch_color = 50.0f, .scratch_depth = 50.0f,
                                    .scratch_thickness = 100.0f, .scratch_length = 100.0f,
                                    // there were no short ones before v5
                                    .scratch_long = 60.0f, .scratch_softness = 20.0f };
  memcpy(&o, old_params, old_version == 1 ? offsetof(dt_iop_filmdust_params_v6_t, density)
                       : old_version == 2 ? offsetof(dt_iop_filmdust_params_v6_t, scratches)
                       : old_version == 3 ? offsetof(dt_iop_filmdust_params_v6_t, scratch_density)
                       : old_version == 4 ? offsetof(dt_iop_filmdust_params_v6_t, scratch_long)
                       : old_version == 5 ? offsetof(dt_iop_filmdust_params_v6_t, spots)
                                          : sizeof(o));
  if(old_version == 3)
  {
    // it had only the blue ones, and one size for everything
    o.scratch_color = 100.0f;
    o.scratch_thickness = o.size;
  }
  n->fine = n->coarse = n->splinters = o.amount;
  // the same number as before, these sliders reach further
  n->flakes = n->fibers = o.pieces / 1.5f;
  n->spots = o.spots;
  n->border = 3.0f;
  n->density = o.density;
  n->size = o.size;
  n->softness = o.softness;
  n->scratches = o.scratches;
  n->scratch_density = o.scratch_density;
  n->scratch_color = o.scratch_color;
  n->scratch_depth = o.scratch_depth;
  n->scratch_thickness = o.scratch_thickness;
  n->scratch_length = o.scratch_length;
  n->scratch_long = o.scratch_long;
  n->scratch_softness = o.scratch_softness;
  n->variant = o.variant;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmdust_params_t);
  *new_version = 7;
  return 0;
}

const char *name()
{
  return _("film damage");
}

const char *aliases()
{
  return _("film dust|scratches|speck|particle|dirt|fiber|scan");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("tiny specks of dust on film, and scratches on its black frame.\n"
       "after a film simulation it is dust from the scan, before it\n"
       "dust from when the photo was taken"),
     _("creative"),
     _("linear, RGB"),
     _("linear, RGB"),
     _("linear, RGB"));
}

int default_group()
{
  return IOP_GROUP_EFFECT | IOP_GROUP_EFFECTS;
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_ALLOW_TILING;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  // input and output, one channel for the dust, and the scratches
  const dt_iop_filmdust_data_t *const d = piece->data;
  tiling->factor = tiling->factor_cl = d->scratches > 0.0f || d->spots > 0.0f ? 3.25f : 2.25f;
  tiling->maxbuf = 1.0f;
  tiling->maxbuf_cl = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = 0;
  tiling->align = 1;
}

// the light that gets through, 1 where the film is clean. all sizes below are
// in mm on the film, from its center
typedef struct dt_film_dust_t
{
  float *left;
  int x0, y0, width, height;   // the part of the picture this covers
  float cx, cy;                // center of the picture
  float pixel;                 // one pixel in mm
  float film;                  // long side of the picture in mm
  float solid;                 // how much denser than on real scans
} dt_film_dust_t;

// the pixels a square around (x, y) touches. FALSE if there are none
static gboolean _touched(const dt_film_dust_t *const m,
                         const float x0, const float y0, const float x1, const float y1,
                         int box[4])
{
  box[0] = MAX(0, (int)floorf(x0 / m->pixel + m->cx) - m->x0);
  box[1] = MAX(0, (int)floorf(y0 / m->pixel + m->cy) - m->y0);
  box[2] = MIN(m->width - 1, (int)ceilf(x1 / m->pixel + m->cx) - m->x0);
  box[3] = MIN(m->height - 1, (int)ceilf(y1 / m->pixel + m->cy) - m->y0);
  return box[0] <= box[2] && box[1] <= box[3];
}

// the light that share of a pixel loses to dust of this density. never all of
// it: that would be an endless density after the inversion
static inline float _lost(const float share, const float density)
{
  return share * (1.0f - exp2f(-3.3219281f * fminf(density, 3.0f)));
}

// smooth random values from 0 to 1
static inline float _smooth(const float x, const float y, const uint32_t seed)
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

// a speck or a flake: a small polygon, torn along its sides. a blur wider than the
// speck spreads the same loss of light over more area, so what is too small to
// see in this view still counts for as much
static void _speck(const dt_film_dust_t *const m,
                   const float x, const float y, const float radius, const float soft,
                   const float density, const float stretch, const float bend, const uint32_t seed)
{
  const float blur = sqrtf(soft * soft + 0.64f * m->pixel * m->pixel);
  const float angle = 2.0f * (float)M_PI * _cell(0, seed);
  const float ca = cosf(angle), sa = sinf(angle);
  const int sides = 5 + (int)(4.0f * _cell(2, seed));
  float nx[8], ny[8], out[8];
  for(int k = 0; k < sides; k++)
  {
    const float a = 2.0f * (float)M_PI * (k + 0.8f * _cell(8 + k, seed)) / sides;
    nx[k] = cosf(a);
    ny[k] = sinf(a);
    out[k] = radius * (0.65f + 0.6f * _cell(16 + k, seed));
  }

  // what is left of its darkness in the middle, for the fade that _fade() does
  const float q = radius / blur;
  const float spread = q >= 1.0f
    ? q * q + 0.2f
    : 0.75f * (0.13333f + 0.5f * q + 0.66667f * q * q + 0.33333f * q * q * q - 0.03333f * q * q * q * q * q);
  const float share = q * q / spread;

  const float far = 1.9f * stretch * radius + blur;
  int box[4];
  if(!_touched(m, x - far, y - far, x + far, y + far, box)) return;
  // no dust is cut clean, and none is equally thick all over. out of focus the
  // fine parts of that go first
  const float coarse = _in_focus(2.1f * blur / radius), fine = 0.6f * _in_focus(5.3f * blur / radius);
  // the ones that are big in this view get more than one look per pixel
  const int looks = radius > 1.5f * m->pixel ? 3 : 1;
  for(int j = box[1]; j <= box[3]; j++)
    for(int i = box[0]; i <= box[2]; i++)
    {
      float lost = 0.0f;
      for(int l = 0; l < looks * looks; l++)
      {
        const float dx = (i + m->x0 + (l % looks + 0.5f) / looks - m->cx) * m->pixel - x;
        const float dy = (j + m->y0 + (l / looks + 0.5f) / looks - m->cy) * m->pixel - y;
        const float u = (ca * dx + sa * dy) / stretch;
        const float v = (ca * dy - sa * dx) * stretch - bend * u * u / radius;
        float dist = -1e6f;
        for(int k = 0; k < sides; k++) dist = fmaxf(dist, u * nx[k] + v * ny[k] - out[k]);
        if(dist > blur + 0.4f * radius) continue;
        const float a = dx / radius, b = dy / radius;
        dist += 0.55f * radius * (coarse * (_smooth(2.1f * a, 2.1f * b, seed + 5U) - 0.5f)
                                  + fine * (_smooth(5.3f * a, 5.3f * b, seed + 6U) - 0.5f));
        const float thick = 0.45f + 1.1f * _smooth(1.4f * a + 9.0f, 1.4f * b, seed + 7U);
        if(dist < blur) lost += _lost(share * _fade(dist, blur), m->solid * density * thick);
      }
      m->left[(size_t)j * m->width + i] *= 1.0f - lost / (looks * looks);
    }
}

// two or three grains that stick together
static void _clump(const dt_film_dust_t *const m,
                   const float x, const float y, const float radius, const float soft,
                   const float density, const uint32_t seed)
{
  const int parts = 2 + (int)(2.0f * _cell(33, seed));
  float px = x, py = y;
  for(int k = 0; k < parts; k++)
  {
    const uint32_t s = _hash(seed + 0x1b873593U * (uint32_t)(k + 1));
    const float part = radius * (k ? 0.45f + 0.35f * _cell(20, s) : 0.8f);
    _speck(m, px, py, part, soft, density * (k ? 0.4f + 0.8f * _cell(21, s) : 1.0f),
           1.0f + 0.7f * _cell(22, s), 0.0f, s);
    const float a = 2.0f * (float)M_PI * _cell(23, s);
    px = x + (0.9f + 0.5f * _cell(24, s)) * radius * cosf(a);
    py = y + (0.9f + 0.5f * _cell(24, s)) * radius * sinf(a);
  }
}

// a short thin fiber, more or less curled
#define FIBER_POINTS 17
static void _fiber(const dt_film_dust_t *const m,
                   const float x, const float y, const float length, const float half,
                   const float soft, const float density, const uint32_t seed)
{
  const float blur = sqrtf(soft * soft + 0.64f * m->pixel * m->pixel);
  float px[FIBER_POINTS], py[FIBER_POINTS];
  float angle = 2.0f * (float)M_PI * _cell(0, seed);
  // most are only a little bent, some curl up
  const float c = 2.0f * _cell(1, seed) - 1.0f;
  const float bend = 4.0f * c * fabsf(c);
  const float wave = 5.0f * _cell(2, seed), phase = 2.0f * (float)M_PI * _cell(3, seed);
  const float step = length / (FIBER_POINTS - 1);
  px[0] = x;
  py[0] = y;
  float x0 = x, y0 = y, x1 = x, y1 = y;
  for(int k = 1; k < FIBER_POINTS; k++)
  {
    const float t = (float)k / (FIBER_POINTS - 1);
    // never quite round: it has kinks
    const float kink = 2.0f * _cell(8 + k, seed) - 1.0f;
    angle += (bend + wave * sinf(5.0f * t + phase)) / (FIBER_POINTS - 1) + 0.55f * kink * kink * kink;
    px[k] = px[k - 1] + step * cosf(angle);
    py[k] = py[k - 1] + step * sinf(angle);
    x0 = fminf(x0, px[k]);
    y0 = fminf(y0, py[k]);
    x1 = fmaxf(x1, px[k]);
    y1 = fmaxf(y1, py[k]);
  }

  const float q = half / blur;
  const float share = q >= 1.0f
    ? 1.0f : q / (0.75f * (0.25f + 0.66667f * q + 0.5f * q * q - 0.08333f * q * q * q * q));

  const float far = half + blur;
  int box[4];
  if(!_touched(m, x0 - far, y0 - far, x1 + far, y1 + far, box)) return;
  for(int j = box[1]; j <= box[3]; j++)
    for(int i = box[0]; i <= box[2]; i++)
    {
      const float qx = (i + m->x0 + 0.5f - m->cx) * m->pixel;
      const float qy = (j + m->y0 + 0.5f - m->cy) * m->pixel;
      float best = 1e6f, at = 0.0f;
      for(int k = 0; k < FIBER_POINTS - 1; k++)
      {
        const float ax = px[k + 1] - px[k], ay = py[k + 1] - py[k];
        const float t = CLAMP(((qx - px[k]) * ax + (qy - py[k]) * ay) / (step * step), 0.0f, 1.0f);
        const float ex = qx - px[k] - t * ax, ey = qy - py[k] - t * ay;
        const float d = ex * ex + ey * ey;
        if(d < best)
        {
          best = d;
          at = k + t;
        }
      }
      const float dist = sqrtf(best) - half;
      if(dist < blur)
        m->left[(size_t)j * m->width + i] *= 1.0f - _lost(share * _fade(dist, blur),
                                                          m->solid * density
                                                          * (0.5f + _smooth(0.8f * at, 0.5f, seed + 5U)));
    }
}

// the film is divided into squares of this many mm, each with its own dust, so
// a view only has to look at the ones it shows
#define SQUARE_MM 2.0f

typedef enum dt_film_dust_kind_t
{
  DUST_FINE,
  DUST_COARSE,
  DUST_SPLINTER,
  DUST_FLAKE,
  DUST_FIBER,
  DUST_KINDS
} dt_film_dust_kind_t;

// how many per mm2 there are on a rather dusty scan, which is 50%, and half of
// their size in mm: the least, the most, and how fast they get rarer towards that.
// for the fibers it is the length
static const struct
{
  float many, least, most, rarer;
} _kinds[DUST_KINDS] = { [DUST_FINE] = { 3.4f, 0.007f, 0.012f, 2.8f },
                         [DUST_COARSE] = { 0.6f, 0.012f, 0.034f, 2.8f },
                         [DUST_SPLINTER] = { 0.4f, 0.011f, 0.030f, 2.8f },
                         [DUST_FLAKE] = { 0.054f, 0.019f, 0.060f, 1.5f },
                         [DUST_FIBER] = { 0.045f, 0.080f, 0.450f, 0.0f } };

// spots that light or pressure left in the film there, in groups
#define SPOTS 0.45f

// half way it is like on real scans, all the way even the thinnest is solid
static float _solid(const float density)
{
  const float s = 2.0f * fabsf(density);
  return s <= 1.0f ? s : powf(40.0f, s - 1.0f);
}

static void _one_piece(const dt_film_dust_t *const m, const dt_film_dust_kind_t kind,
                       const float x, const float y,
                       const float size, const float softness, const uint32_t s)
{
  // on the back of the film it is out of focus
  const float soft = softness * (_cell(1, s) < 0.4f ? 0.45f + 0.55f * _cell(2, s) : 0.35f);
  const float least = _kinds[kind].least, most = _kinds[kind].most;
  if(kind == DUST_FIBER)
  {
    _fiber(m, x, y, size * least * powf(most / least, _cell(8, s)), size * (0.0035f + 0.0035f * _cell(9, s)),
           soft, 0.15f + 0.45f * _cell(10, s), s + 2U);
    return;
  }

  // few are much bigger than the smallest
  const float half = size * fminf(least * powf(1.0f - _cell(0, s), -1.0f / _kinds[kind].rarer), most);
  // many are faint, some nearly solid. some flakes are thin enough to see through
  const float density = kind != DUST_FLAKE ? 0.45f * powf(6.0f, _cell(5, s))
                      : _cell(11, s) < 0.25f ? 0.05f + 0.1f * _cell(7, s) : 0.6f * powf(4.5f, _cell(7, s));
  const float shape = _cell(6, s), c = _cell(9, s);
  // splinters are long, about half of them bent, and so are some flakes
  if(kind == DUST_SPLINTER || (kind == DUST_FLAKE && shape < 0.35f))
  {
    const float stretch = 1.4f + 0.7f * c;
    const float bend = _cell(8, s) < 0.5f ? 0.0f : (_cell(10, s) < 0.5f ? -1.0f : 1.0f) * (0.15f + 0.3f * _cell(12, s));
    _speck(m, x, y, half, soft, density, stretch, bend * stretch * stretch, s + 1U);
  }
  else if(shape > (kind == DUST_FINE ? 0.85f : 0.65f))
    _clump(m, x, y, half, soft, density, s + 1U);
  else
    _speck(m, x, y, half, soft, density, 1.0f + 0.4f * c, 0.0f, s + 1U);
}

static dt_film_dust_t _film_map(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi,
                                float *const left)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  const float W = piece->buf_in.width, H = piece->buf_in.height;
  const float film = FRAME_MM / _picture_share(piece);
  return (dt_film_dust_t){ .left = left, .x0 = roi->x, .y0 = roi->y,
                           .width = roi->width, .height = roi->height,
                           .cx = 0.5f * W * roi->scale, .cy = 0.5f * H * roi->scale,
                           .pixel = film / (roi->scale * fmaxf(W, H)),
                           .film = film,
                           .solid = _solid(d->density / 100.0f) };
}

// TRUE where something that reaches this far, in mm, stays off the picture
static inline gboolean _on_frame(const dt_film_frame_t *const f, const dt_film_dust_t *const m,
                                 const float x, const float y, const float reach)
{
  const float dist = _edge_distance(&f->gate, x / m->film * f->scale + f->dx, y / m->film * f->scale + f->dy);
  return (dist - f->gate.soft) * m->film / f->scale > reach;
}

static float *_dust(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  const size_t pixels = (size_t)roi->width * roi->height;
  float *const left = dt_alloc_align_float(pixels);
  if(!left) return NULL;
  DT_OMP_FOR_SIMD()
  for(size_t k = 0; k < pixels; k++) left[k] = 1.0f;

  const dt_film_dust_t m = _film_map(piece, roi, left);
  if(m.solid <= 0.0f) return left;

  // different for every image, and for every instance
  const uint32_t seed = _hash((uint32_t)piece->pipe->image.id * 0x27d4eb2fU
                              ^ _hash((uint32_t)d->variant + 0x3f84d5b5U
                                      + 1000U * (uint32_t)piece->module->multi_priority));
  const float size = d->size / 100.0f;
  const float soft = 0.08f * d->softness / 100.0f;
  const float area = SQUARE_MM * SQUARE_MM;
  const float amount[DUST_KINDS] = { d->fine, d->coarse, d->splinters, d->flakes, d->fibers };

  dt_film_frame_t f;
  _film_frame_setup(piece, roi->scale, &f);

  const float far = 0.55f * size + soft + 2.0f * m.pixel;
  const int i0 = (int)floorf(((m.x0 - m.cx) * m.pixel - far) / SQUARE_MM);
  const int j0 = (int)floorf(((m.y0 - m.cy) * m.pixel - far) / SQUARE_MM);
  const int i1 = (int)floorf(((m.x0 + m.width - m.cx) * m.pixel + far) / SQUARE_MM);
  const int j1 = (int)floorf(((m.y0 + m.height - m.cy) * m.pixel + far) / SQUARE_MM);
  for(int j = j0; j <= j1; j++)
    for(int i = i0; i <= i1; i++)
    {
      const uint32_t own = _hash((uint32_t)i * 0x9e3779b1U ^ _hash((uint32_t)j * 0x85ebca6bU ^ seed));
      // it comes in loose swarms, with cleaner film between them
      const float x = (i + 0.5f) * SQUARE_MM, y = (j + 0.5f) * SQUARE_MM;
      const float swarm = 0.8f * exp2f(3.0f * (_smooth(x / 7.0f, y / 7.0f, seed + 1U) - 0.5f)
                                       + 1.5f * (_smooth(x / 2.7f, y / 2.7f, seed + 2U) - 0.5f));

      // the edges of the film are touched the most
      const float swarm_frame = 0.6f + 0.4f * swarm;
      for(int kind = 0; kind < DUST_KINDS; kind++)
      {
        const float usual = area * _kinds[kind].many * 4.0f * amount[kind] * amount[kind] / 10000.0f;
        if(usual <= 0.0f) continue;
        const uint32_t kin = _hash(own + 0x9e3779b1U * (uint32_t)(kind + 1));
        // how far one of them can reach. none of the additional ones may touch
        // the picture
        const float reach = (kind == DUST_FIBER ? 1.1f : 5.0f) * _kinds[kind].most * size + soft + 2.0f * m.pixel;
        // more of it only adds to what is there
        const int n = (int)(usual * swarm * (0.7f + 0.6f * _cell(0, kin)) + _cell(1, kin));
        const int more = f.drawn ? (int)(usual * swarm_frame * fmaxf(d->border - 1.0f, 0.0f) + _cell(2, kin)) : 0;
        for(int k = 0; k < n + more; k++)
        {
          const gboolean added = k >= n;
          const uint32_t s = _hash((added ? kin ^ 0x2545f491U : kin) + 0x632be5abU * (uint32_t)(added ? k - n + 1 : k + 1));
          const float px = (i + _cell(3, s)) * SQUARE_MM, py = (j + _cell(4, s)) * SQUARE_MM;
          if(added && !_on_frame(&f, &m, px, py, reach)) continue;
          // below 1 the frame has less than the picture
          if(!added && f.drawn && _cell(13, s) >= d->border && _on_frame(&f, &m, px, py, reach)) continue;
          _one_piece(&m, kind, px, py, size, soft, s);
        }
      }
    }
  return left;
}

// round and soft, 1 in the middle to 0 at 1.7 times the size
static inline float _bump(const float dist2)
{
  const float b = fmaxf(1.0f - dist2 / (1.7f * 1.7f), 0.0f);
  return b * b * b;
}

// spots in the layers of the film, from before it was developed. the more, the
// deeper: the blue sensitive layer first, then green, then red, so they print
// blue, then cyan, and white in the middle
static void _spots(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi,
                   const dt_film_frame_t *const f, float *const left)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  const dt_film_dust_t m = _film_map(piece, roi, left);
  const gboolean along_x = piece->buf_in.width >= piece->buf_in.height;
  const uint32_t seed = _hash((uint32_t)piece->pipe->image.id * 0x27d4eb2fU
                              ^ _hash((uint32_t)d->variant + 0x5f356495U
                                      + 1000U * (uint32_t)piece->module->multi_priority));
  const float size = d->size / 100.0f;
  const float soft = 0.035f * d->softness / 100.0f;
  const float blur2 = soft * soft + 0.36f * m.pixel * m.pixel;
  const float groups = SQUARE_MM * SQUARE_MM * SPOTS * 4.0f * d->spots * d->spots / 10000.0f;
  const float largest = 4.0f * (0.11f * size + sqrtf(blur2)), far = 1.6f + largest;
  const int i0 = (int)floorf(((m.x0 - m.cx) * m.pixel - far) / SQUARE_MM);
  const int j0 = (int)floorf(((m.y0 - m.cy) * m.pixel - far) / SQUARE_MM);
  const int i1 = (int)floorf(((m.x0 + m.width - m.cx) * m.pixel + far) / SQUARE_MM);
  const int j1 = (int)floorf(((m.y0 + m.height - m.cy) * m.pixel + far) / SQUARE_MM);
  for(int j = j0; j <= j1; j++)
    for(int i = i0; i <= i1; i++)
    {
      const uint32_t own = _hash((uint32_t)i * 0x9e3779b1U ^ _hash((uint32_t)j * 0x85ebca6bU ^ seed));
      // much more in some places than in others
      const float some = 2.2f * _cell(0, own) * _cell(0, own) + 0.27f;
      const int n = (int)(groups * some + _cell(1, own));
      for(int k = 0; k < n; k++)
      {
        const uint32_t g = _hash(own + 0x632be5abU * (uint32_t)(k + 1));
        // alone, or a few in a row along the film
        const int row = _cell(0, g) < 0.6f ? 1 : 2 + (int)(5.0f * _cell(1, g));
        const gboolean pair = _cell(5, g) < 0.6f;
        const float strong = 0.5f * powf(20.0f, _cell(2, g));
        for(int q = 0; q < row; q++)
        {
          const uint32_t s = _hash(g + 0x1b873593U * (uint32_t)(q + 1));
          // rows often come in pairs
          const float twin = pair && q % 2 ? 0.11f + 0.05f * _cell(6, g) : 0.0f;
          const float on = 0.20f * (pair ? q / 2 : q) + 0.10f * (_cell(0, s) - 0.5f);
          const float beside = twin + 0.02f * (_cell(1, s) - 0.5f);
          const float x = (i + _cell(3, g)) * SQUARE_MM + (along_x ? on : beside);
          const float y = (j + _cell(4, g)) * SQUARE_MM + (along_x ? beside : on);
          if(!_on_frame(f, &m, x, y, largest)) continue;
          const float wide = size * (0.013f + 0.015f * _cell(2, s)), len = wide * (1.2f + 2.6f * _cell(3, s));
          const float w = sqrtf(wide * wide + blur2), l = sqrtf(len * len + blur2);
          const float much = strong * (0.35f + 1.2f * _cell(4, s)) * m.solid * wide * len / (w * l);
          const float turn = 0.35f * (_cell(5, s) - 0.5f), ca = cosf(turn), sa = sinf(turn);
          const float rough = _in_focus(sqrtf(blur2) / wide);
          const float tail = _cell(7, s) < 0.5f ? 1.3f : -1.3f, fainter = 0.55f * _cell(8, s);
          int box[4];
          if(!_touched(&m, x - 4.0f * l, y - 4.0f * l, x + 4.0f * l, y + 4.0f * l, box)) continue;
          for(int jj = box[1]; jj <= box[3]; jj++)
            for(int ii = box[0]; ii <= box[2]; ii++)
            {
              const float dx = (ii + m.x0 + 0.5f - m.cx) * m.pixel - x;
              const float dy = (jj + m.y0 + 0.5f - m.cy) * m.pixel - y;
              const float a = along_x ? dx : dy, b = along_x ? dy : dx;
              const float u = (ca * a + sa * b) / l, v = (ca * b - sa * a) / w;
              const float torn = 1.0f + 1.2f * rough * (_smooth(1.6f * u + 9.0f, 1.2f * v, s + 1U) - 0.5f);
              // most have a fainter tail to one side
              const float t = (u - tail) / 1.5f;
              const float light = much * (_bump((u * u + v * v) * torn) + fainter * _bump((t * t + v * v) * torn));
              if(light <= 0.0f) continue;
              float *const o = left + 4 * ((size_t)jj * m.width + ii);
              o[0] *= exp2f(-3.0f * (1.0f - exp2f(-0.30f * fmaxf(light - 1.2f, 0.0f))));
              o[1] *= exp2f(-3.3f * (1.0f - exp2f(-0.50f * fmaxf(light - 0.5f, 0.0f))));
              o[2] *= exp2f(-4.6f * (1.0f - exp2f(-0.70f * light)));
            }
        }
      }
    }
}

// lanes across the film and stretches along it, in mm. each lane has room for
// one stroke per stretch, which is at most this long to either side
#define LANE_MM 0.03f
#define STRETCH_MM 5.0f
// the same for the short scratches on the back of the film, for the long ones,
// and for the short smears
#define SHORT_LANE_MM 0.13f
#define SHORT_MM 1.2f
#define LONG_LANE_MM 0.058f
#define SMEAR_LANE_MM 0.11f
#define SMEAR_MM 0.45f

// how much of a line there is at this distance from its middle. thinner than
// the blur it is wider and leaves less
static inline float _line(const float off, const float half, const float blur2)
{
  const float shown = sqrtf(half * half + blur2);
  return _fade(fabsf(off) - shown, 0.5f * shown) * half / shown;
}

// no scratch is even, and some break up: 0 to about 1.6 along the film
static inline float _uneven(const float along, const float size, const int row, const float broken,
                            const uint32_t seed)
{
  const float n = 0.65f * _smooth(along / size, row + 0.5f, seed)
    + 0.35f * _smooth(3.1f * along / size, row + 0.5f, seed + 1U);
  return fmaxf(0.8f + (1.2f + 2.6f * broken) * (n - 0.5f) - 0.35f * broken, 0.0f);
}

// what the scratches leave of the light, for red, green and blue
static void _scratches(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi,
                       const dt_film_frame_t *const frame, float *const left)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  const dt_film_frame_t f = *frame;

  const float W = piece->buf_in.width, H = piece->buf_in.height;
  const gboolean along_x = W >= H;
  const float to_l = 1.0f / (roi->scale * fmaxf(W, H));
  const float pixel = FRAME_MM * f.scale * to_l;
  const float many = d->scratches / 50.0f;
  const float press = 0.55f + 0.45f * fminf(many, 1.5f);
  // half way they are like on real scans
  const float times = d->scratch_density / 50.0f;
  const float dense = times <= 1.0f ? times : powf(6.0f, times - 1.0f);
  const float depth = d->scratch_depth / 50.0f, shallow = fminf(depth, 1.0f), deeper = depth - shallow;
  // half way all of both kinds are there
  const float blue = fminf(d->scratch_color / 50.0f, 1.0f), white = fminf(2.0f - d->scratch_color / 50.0f, 1.0f);
  // the more long ones, the fewer short ones
  const float longs = d->scratch_long / 100.0f, shorts = fminf(1.4f * (1.0f - longs), 1.0f);
  const float longer = d->scratch_length / 100.0f;
  const float stretch_mm = STRETCH_MM * longer, short_mm = SHORT_MM * longer, smear_mm = SMEAR_MM * longer;
  const float size = d->scratch_thickness / 100.0f;
  const float off_focus = 0.04f * d->scratch_softness / 100.0f;
  const float blur2 = off_focus * off_focus + 0.36f * pixel * pixel;
  const uint32_t seed = _hash((uint32_t)piece->pipe->image.id * 0x27d4eb2fU
                              ^ _hash((uint32_t)d->variant + 0x71c9e3a7U
                                      + 1000U * (uint32_t)piece->module->multi_priority));
  const float widest = 1.5f * sqrtf(0.026f * 0.026f * size * size + blur2);
  const int lanes = 1 + (int)ceilf(widest / LANE_MM), backs = 1 + (int)ceilf(widest / LONG_LANE_MM);
  // short ones lean and bend, and have others beside them
  const int short_lanes = (int)ceilf((widest + 0.035f + fmaxf(0.19f, 0.065f * short_mm) + 0.01f * short_mm * short_mm)
                                     / SHORT_LANE_MM);
  const int smear_lanes = 1 + (int)ceilf(widest / SMEAR_LANE_MM);
  // further out than this no notch or flared corner of the picture can reach
  const float beyond = FRAME_MM * (0.0025f + f.gate.soft + fmaxf(f.gate.flare[0], f.gate.flare[1])
                                   + (f.gate.notch_edge < 0 ? 0.0f : f.gate.notch_depth));
  DT_OMP_FOR()
  for(int j = 0; j < roi->height; j++)
    for(int i = 0; i < roi->width; i++)
    {
      float *const l = left + 4 * ((size_t)j * roi->width + i);
      const float x = (i + roi->x + 0.5f - 0.5f * W * roi->scale) * to_l;
      const float y = (j + roi->y + 0.5f - 0.5f * H * roi->scale) * to_l;
      const float gx = x * f.scale + f.dx, gy = y * f.scale + f.dy;
      const float u = f.gate.cs * gx + f.gate.sn * gy, v = f.gate.cs * gy - f.gate.sn * gx;
      // from the long side of the picture outward. beside its short sides they
      // would have to go on over it
      const float over = along_x ? fminf(f.gate.over[2], f.gate.over[3]) : fminf(f.gate.over[0], f.gate.over[1]);
      const float out = FRAME_MM * (along_x ? fabsf(v) - f.gate.ay + over : fabsf(u) - f.gate.ax + over);
      if(out <= 0.0f) continue;
      const float here = fminf(out / 0.07f, 1.0f) * (out > beyond ? 1.0f : _off_picture(&f, x, y));
      if(here <= 0.0f) continue;

      // each side of the film runs over its own rail
      const uint32_t own = _hash(seed + ((along_x ? v : u) > 0.0f ? 1U : 2U));
      const float side = 0.45f + 0.55f * _cell(0, own);
      const float along = FRAME_MM * (along_x ? u : v);
      // the film moves a little to the side on its way, and all of them with it
      const float across = out + 0.22f * (_smooth(along / 14.0f, 0.5f, own + 1U) - 0.5f);
      const int lane = (int)floorf(across / LANE_MM), stretch = (int)floorf(along / stretch_mm);
      float dye[3] = { 0.0f, 0.0f, 0.0f };
      for(int k = lane - lanes; blue > 0.0f && k <= lane + lanes; k++)
      {
        // most are where the rails press, some further out between the holes
        const float at = (k + 0.5f) * LANE_MM;
        const float a = (at - 0.37f) / 0.13f, b = (at - 1.05f) / 0.12f;
        const float often = blue * many * side * fminf(3.4f * longs, 1.6f)
          * (1.10f * exp2f(-a * a) + 0.45f * exp2f(-b * b) + 0.05f);
        for(int n = stretch - 1; n <= stretch + 1; n++)
        {
          const uint32_t s = _hash((uint32_t)n * 0x9e3779b1U ^ _hash((uint32_t)k * 0x85ebca6bU ^ own));
          // more of them only add to the ones that are there
          if(_cell(0, s) >= often) continue;
          const float half_way = stretch_mm * powf(0.10f, _cell(1, s));
          const float t = (along - (n + _cell(2, s)) * stretch_mm) / half_way;
          if(fabsf(t) >= 1.0f) continue;
          const float middle = (k + _cell(3, s)) * LANE_MM + 0.012f * (_cell(4, s) - 0.5f) * t * fminf(half_way, STRETCH_MM);
          // few press hard. those are wider, and get to the layers below, which
          // turns blue to violet
          const float hard = _cell(5, s) * _cell(5, s);
          const float share = _line(across - middle, size * (0.003f + 0.005f * _cell(6, s) + 0.007f * hard), blur2);
          if(share <= 0.0f) continue;
          const float ends = 1.0f - t * t;
          const float much = share * dense * ends * press * (0.15f + 0.95f * hard)
            * _uneven(along, 0.45f, k, _cell(8, s), own + 2U);
          const float deep = ends * (hard * _cell(7, s) * (1.0f - deeper) + (0.5f + 0.5f * _cell(7, s)) * deeper);
          // all layers in the shares that print about white, at the very end
          dye[0] += much * (0.04f + 0.04f * depth + deep * (0.28f * shallow * shallow + 0.14f * deeper));
          dye[1] += much * (0.05f + 0.04f * depth + 0.55f * deep * deeper);
          dye[2] += much;
        }
      }

      const float straight = (along_x ? v : u) * FRAME_MM;
      // short smears, a few of them in a row
      const int smear = (int)floorf(straight / SMEAR_LANE_MM), spot = (int)floorf(along / smear_mm);
      for(int k = smear - smear_lanes; blue * shorts > 0.0f && k <= smear + smear_lanes; k++)
      {
        const float rows = _smooth(along / 1.8f, 3.7f * k, seed + 11U);
        const float some = CLAMP((rows - 0.80f + 0.10f * fminf(many, 2.0f) * blue * shorts) / 0.05f, 0.0f, 1.0f);
        if(some <= 0.0f) continue;
        for(int n = spot - 1; n <= spot + 1; n++)
        {
          const uint32_t s = _hash((uint32_t)n * 0x9e3779b1U ^ _hash((uint32_t)k * 0x85ebca6bU ^ (seed + 12U)));
          if(_cell(0, s) >= 0.6f) continue;
          const float half_way = smear_mm * (0.10f + 0.45f * _cell(1, s) * _cell(1, s));
          const float t = (along - (n + _cell(2, s)) * smear_mm) / half_way;
          if(fabsf(t) >= 1.0f) continue;
          const float middle = (k + 0.5f + 0.25f * (_cell(3, s) - 0.5f)) * SMEAR_LANE_MM + 0.02f * (_cell(4, s) - 0.5f) * t
            + 0.016f * (_smooth(along / 0.05f, 0.5f, s + 1U) - 0.5f);
          // thin at both ends and ragged between them
          const float ends = (1.0f - t * t) * (0.15f + 1.5f * _smooth(along / 0.05f, 0.5f, s + 2U));
          const float share = some * _line(straight - middle, size * ends * (0.006f + 0.015f * _cell(5, s)), blur2)
            * fminf(0.35f + 1.3f * _smooth(along / 0.045f, straight / 0.02f, s + 3U), 1.3f);
          if(share <= 0.0f) continue;
          const float hard = _cell(6, s) * _cell(6, s);
          const float much = share * dense * (0.10f + 0.55f * hard);
          dye[0] += much * (0.10f + 0.05f * depth);
          dye[1] += much * (0.12f + 0.30f * hard * depth);
          dye[2] += much;
        }
      }

      // the back of the film rubs at anything: many short and fine ones
      float back = 0.0f;
      const int row = (int)floorf(straight / SHORT_LANE_MM), bit = (int)floorf(along / short_mm);
      for(int k = row - short_lanes; white * shorts > 0.0f && k <= row + short_lanes; k++)
        for(int n = bit - 1; n <= bit + 1; n++)
        {
          const uint32_t s = _hash((uint32_t)n * 0x9e3779b1U ^ _hash((uint32_t)k * 0x85ebca6bU ^ (seed + 21U)));
          if(_cell(0, s) >= 0.55f * white * shorts * many) continue;
          // with the ones beside it, it stays within one stretch to each side
          const float half_way = short_mm * 0.08f * powf(10.0f, _cell(1, s));
          const float from = along - (n + _cell(2, s)) * short_mm;
          if(fabsf(from) >= 1.25f * half_way) continue;
          // along the film, more or less
          const float c = 2.0f * _cell(3, s) - 1.0f;
          const float bend = 0.02f * (_cell(4, s) - 0.5f) * from * from;
          // a few go their own way
          const float lean = _cell(19, s) < 0.12f
            ? CLAMP(0.3f * c, -0.15f / half_way, 0.15f / half_way)
            : 0.065f * c * c * c;
          const float off = straight - (k + _cell(5, s)) * SHORT_LANE_MM - lean * from - bend;
          const float half = size * (0.0028f + 0.0035f * _cell(6, s));
          const float strong = 0.075f * powf(6.0f, _cell(7, s) * _cell(7, s));
          // what made it can have more than one tip
          const int tips = _cell(8, s) < 0.3f ? 2 + (int)(2.0f * _cell(9, s)) : 1;
          for(int m = 0; m < tips; m++)
          {
            const float at = m ? 0.065f * (_cell(10 + m, s) - 0.5f) : 0.0f;
            const float t = (from - (m ? 0.5f * half_way * (_cell(14 + m, s) - 0.5f) : 0.0f)) / half_way;
            if(fabsf(t) >= 1.0f) continue;
            const float share = _line(off - at, half, blur2);
            if(share > 0.0f)
              back += share * dense * strong * (m ? 0.6f : 1.0f) * fminf(4.0f * (1.0f - fabsf(t)), 1.0f)
                * _uneven(along + 7.0f * m, 0.22f, k, _cell(18, s), seed + 22U);
          }
        }

      // and a few long ones that went deeper
      const float drift = straight + 0.05f * (_smooth(along / 11.0f, 0.5f, seed + 31U) - 0.5f);
      const int long_row = (int)floorf(drift / LONG_LANE_MM);
      for(int k = long_row - backs; white * longs > 0.0f && k <= long_row + backs; k++)
      {
        if(_cell(k, seed + 3U) >= 0.5f * white * longs * many) continue;
        // most are far from as long as the frame
        const float c = _cell(k, seed + 4U);
        const float half_way = FRAME_MM * longer * (0.04f + 0.46f * c * c);
        const float before_end = half_way - fabsf(along - FRAME_MM * (_cell(k, seed + 5U) - 0.5f));
        if(before_end <= 0.0f) continue;
        const float middle = (k + _cell(k, seed + 6U)) * LONG_LANE_MM + 0.004f * (_cell(k, seed + 7U) - 0.5f) * along;
        const float share = _line(drift - middle, size * (0.003f + 0.0055f * _cell(k, seed + 8U)), blur2);
        if(share > 0.0f)
          back += share * dense * (0.10f + 0.40f * _cell(k, seed + 9U) * _cell(k, seed + 9U))
            * fminf(before_end / (1.8f * fminf(longer, 1.0f)), 1.0f)
            * _uneven(along, 1.1f, k, _cell(k, seed + 10U), seed + 32U);
      }
      // there is only so much dye in a layer. the others stop with it, or the
      // color would change
      const float full = dye[2] > 1.4f ? 1.4f / dye[2] : 1.0f;
      for(int c = 0; c < 3; c++) l[c] = exp2f(-3.3219281f * here * fminf(dye[c] * full + back, 3.0f));
    }
}

// scratches and spots together. NULL if there are none here
static float *_damage(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  if(d->scratches <= 0.0f && d->spots <= 0.0f) return NULL;
  dt_film_frame_t f;
  _film_frame_setup(piece, roi->scale, &f);
  if(!f.drawn) return NULL;
  const size_t values = (size_t)4 * roi->width * roi->height;
  float *const left = dt_alloc_align_float(values);
  if(!left) return NULL;
  DT_OMP_FOR_SIMD()
  for(size_t k = 0; k < values; k++) left[k] = 1.0f;
  if(d->scratches > 0.0f) _scratches(piece, roi, &f, left);
  if(d->spots > 0.0f) _spots(piece, roi, &f, left);
  return left;
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  const gboolean bare = d->density < 0.0f;
  float *const left = _dust(piece, roi_out);
  if(!left)
  {
    dt_iop_copy_image_roi(ovoid, ivoid, piece->colors, roi_in, roi_out);
    return;
  }
  float *const rubbed = _damage(piece, roi_out);
  const float *const in = (const float *)ivoid;
  float *const out = (float *)ovoid;
  const size_t pixels = (size_t)roi_out->width * roi_out->height;
  DT_OMP_FOR()
  for(size_t k = 0; k < pixels; k++)
  {
    for(int c = 0; c < 3; c++)
      out[4 * k + c] = in[4 * k + c] * left[k] + (bare ? fmaxf(in[4 * k + c], 1.0f) * (1.0f - left[k]) : 0.0f);
    if(rubbed)
      for(int c = 0; c < 3; c++) out[4 * k + c] *= rubbed[4 * k + c];
    out[4 * k + 3] = in[4 * k + 3];
  }
  dt_free_align(rubbed);
  dt_free_align(left);
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filmdust_global_data_t *const gd = self->global_data;
  const dt_iop_filmdust_data_t *const d = piece->data;
  const int bare = d->density < 0.0f;
  const int devid = piece->pipe->devid;
  const int width = roi_out->width, height = roi_out->height;
  float *const left = _dust(piece, roi_out);
  if(!left) return DT_OPENCL_SYSMEM_ALLOCATION;

  float *const rubbed = _damage(piece, roi_out);
  const int scratched = rubbed != NULL;
  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  // without scratches the kernel does not look at them
  const float none[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
  cl_mem dev_rubbed = rubbed
    ? dt_opencl_copy_host_to_device_constant(devid, sizeof(float) * 4 * width * height, rubbed)
    : dt_opencl_copy_host_to_device_constant(devid, sizeof(none), (void *)none);
  cl_mem dev_left = dt_opencl_copy_host_to_device_constant(devid, sizeof(float) * width * height, left);
  if(dev_left && dev_rubbed)
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_filmdust, width, height,
                                           CLARG(dev_in), CLARG(dev_out), CLARG(width), CLARG(height),
                                           CLARG(dev_left), CLARG(bare),
                                           CLARG(dev_rubbed), CLARG(scratched));
  dt_opencl_release_mem_object(dev_left);
  dt_opencl_release_mem_object(dev_rubbed);
  dt_free_align(rubbed);
  dt_free_align(left);
  return err;
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 203; // filmgate.cl, from programs.conf
  dt_iop_filmdust_global_data_t *gd = malloc(sizeof(dt_iop_filmdust_global_data_t));
  self->data = gd;
  gd->kernel_filmdust = dt_opencl_create_kernel(program, "filmdust");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_filmdust_global_data_t *gd = self->data;
  if(gd) dt_opencl_free_kernel(gd->kernel_filmdust);
  free(self->data);
  self->data = NULL;
}

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  const dt_iop_filmdust_gui_data_t *const g = self->gui_data;
  const dt_iop_filmdust_params_t *const p = self->params;
  gtk_widget_set_sensitive(g->scratch_depth, p->scratch_color > 0.0f);
}

void gui_update(dt_iop_module_t *self)
{
  gui_changed(self, NULL, NULL);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmdust_gui_data_t *g = IOP_GUI_ALLOC(filmdust);

  GtkWidget *const page = dt_gui_vbox();
  static dt_action_def_t notebook_def = { };
  g->notebook = dt_ui_notebook_new(&notebook_def);
  dt_action_define_iop(self, NULL, N_("page"), GTK_WIDGET(g->notebook), &notebook_def);
  dt_gui_box_add(page, GTK_WIDGET(g->notebook));

  self->widget = dt_ui_notebook_page(g->notebook, N_("dust"), _("dust on the film, and spots in it"));
  g->fine = _film_edge_slider(self, "fine", "%", 0, FALSE,
                              _("tiny grains. for all kinds 50% is like on a rather dusty scan"));
  g->coarse = _film_edge_slider(self, "coarse", "%", 0, FALSE,
                                _("bigger grains, some of them stuck together"));
  g->splinters = _film_edge_slider(self, "splinters", "%", 0, FALSE,
                                   _("long pieces, straight or bent"));
  g->flakes = _film_edge_slider(self, "flakes", "%", 0, FALSE,
                                _("the biggest pieces, some thin enough to see through"));
  g->fibers = _film_edge_slider(self, "fibers", "%", 0, FALSE,
                                _("short thin hairs"));
  g->spots = _film_edge_slider(self, "spots", "%", 0, FALSE,
                               _("blue, cyan and white spots on the black frame, where the film\n"
                                 "was rubbed or pressed before it was developed"));
  g->border = _film_edge_slider(self, "border", "x", 1, FALSE,
                                _("how much more dust there is on the black frame from film gate.\n"
                                  "3 is like on a real scan, 1 is the same as on the photo,\n"
                                  "0 is none. the color spots have their own slider"));
  g->density = _film_edge_slider(self, "density", "%", 0, FALSE,
                                 _("above 0 the dust takes light away. 50% is like on real scans,\n"
                                   "100% is solid. white in a print from a negative, black on a slide.\n"
                                   "below 0 the film is bare there and lets all light through,\n"
                                   "which prints the other way around"));
  g->size = _film_edge_slider(self, "size", "%", 0, FALSE,
                              _("100% is like on 35 mm film. smaller for larger film"));
  g->softness = _film_edge_slider(self, "softness", "%", 0, FALSE,
                                  _("how far the dust is out of focus,\n"
                                    "more so on the back of the film"));

  self->widget = dt_ui_notebook_page(g->notebook, N_("scratches"), _("scratches on the black frame"));
  dt_iop_module_t *const scratch = DT_IOP_SECTION_FOR_PARAMS(self, N_("scratches"));
  g->scratches = _film_edge_slider(scratch, "scratches", "%", 0, FALSE,
                                   _("how many. they are only on the black frame from film gate,\n"
                                     "never on the photo. 50% is like on well used film"));
  g->scratch_density = _film_edge_slider(scratch, "scratch_density", "%", 0, FALSE,
                                         _("how strong they are. 50% is like on real scans"));
  g->scratch_color = _film_edge_slider(scratch, "scratch_color", "%", 0, FALSE,
                                       _("0% is only white ones, from the back of the film.\n"
                                         "100% is only blue ones, where the film rubbed along the\n"
                                         "camera before it was developed. in between there are both"));
  g->scratch_depth = _film_edge_slider(scratch, "scratch_depth", "%", 0, FALSE,
                                       _("how deep the blue ones go into the layers of the film:\n"
                                         "blue first, then violet, almost white at the end"));
  g->scratch_thickness = _film_edge_slider(scratch, "scratch_thickness", "%", 0, FALSE,
                                           _("100% is like on 35 mm film. smaller for larger film"));
  g->scratch_length = _film_edge_slider(scratch, "scratch_length", "%", 0, FALSE,
                                        _("100% is like on real scans"));
  g->scratch_long = _film_edge_slider(scratch, "scratch_long", "%", 0, FALSE,
                                      _("long and deeper ones among the short, fine ones.\n"
                                        "0% leaves only the short ones"));
  g->scratch_softness = _film_edge_slider(scratch, "scratch_softness", "%", 0, FALSE,
                                          _("how far they are out of focus. softer ones are fainter too"));

  self->widget = page;
  g->variant = dt_bauhaus_slider_from_params(self, "variant");
  gtk_widget_set_tooltip_text(g->variant, _("other dust and scratches. they also differ from image to image"));
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
