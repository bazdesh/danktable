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
#include "gui/gtk.h"
#include "iop/film_edge.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(4, dt_iop_filmdust_params_t)

typedef struct dt_iop_filmdust_params_t
{
  float amount;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 25.0 $DESCRIPTION: "amount"
  float size;      // $MIN: 25.0 $MAX: 200.0 $DEFAULT: 100.0 $DESCRIPTION: "size"
  float pieces;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 15.0 $DESCRIPTION: "larger bits"
  float softness;  // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 35.0 $DESCRIPTION: "softness"
  int variant;     // $MIN: 0 $MAX: 999 $DEFAULT: 0 $DESCRIPTION: "variant"
  float density;   // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "density"
  float scratches; // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "amount"
  float scratch_density;   // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "density"
  float scratch_color;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "color"
  float scratch_depth;     // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "depth"
  float scratch_thickness; // $MIN: 25.0 $MAX: 400.0 $DEFAULT: 100.0 $DESCRIPTION: "thickness"
  float scratch_length;    // $MIN: 25.0 $MAX: 400.0 $DEFAULT: 100.0 $DESCRIPTION: "length"
} dt_iop_filmdust_params_t;

typedef dt_iop_filmdust_params_t dt_iop_filmdust_data_t;

typedef struct dt_iop_filmdust_global_data_t
{
  int kernel_filmdust;
} dt_iop_filmdust_global_data_t;

typedef struct dt_iop_filmdust_gui_data_t
{
  dt_gui_collapsible_section_t dust_section, scratch_section;
  GtkWidget *amount, *density, *size, *pieces, *softness, *variant;
  GtkWidget *scratches, *scratch_density, *scratch_color, *scratch_depth, *scratch_thickness, *scratch_length;
} dt_iop_filmdust_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  if(old_version < 1 || old_version > 3) return 1;
  dt_iop_filmdust_params_t *n = calloc(1, sizeof(dt_iop_filmdust_params_t));
  if(!n) return 1;
  // v2 added the density at the end, v3 the scratches, v4 the settings for them
  memcpy(n, old_params, old_version == 1 ? offsetof(dt_iop_filmdust_params_t, density)
                      : old_version == 2 ? offsetof(dt_iop_filmdust_params_t, scratches)
                                         : offsetof(dt_iop_filmdust_params_t, scratch_density));
  if(old_version == 1) n->density = 50.0f;
  n->scratch_density = n->scratch_depth = 50.0f;
  // v3 had only the blue ones, and one size for everything
  n->scratch_color = old_version == 3 ? 100.0f : 50.0f;
  n->scratch_thickness = old_version == 3 ? n->size : 100.0f;
  n->scratch_length = 100.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmdust_params_t);
  *new_version = 4;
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
  tiling->factor = tiling->factor_cl = d->scratches > 0.0f ? 3.25f : 2.25f;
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
                   const float density, const uint32_t seed)
{
  const float blur = sqrtf(soft * soft + 0.64f * m->pixel * m->pixel);
  const float angle = 2.0f * (float)M_PI * _cell(0, seed);
  const float ca = cosf(angle), sa = sinf(angle);
  const float stretch = 1.0f + 0.7f * _cell(1, seed) * _cell(1, seed);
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
        const float u = (ca * dx + sa * dy) / stretch, v = (ca * dy - sa * dx) * stretch;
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
// specks per mm2 and larger bits per mm2 on a rather dusty scan, which is 50%
#define SPECKS 1.7f
#define BITS 0.04f
// half of a speck at least and at most, in mm
#define SPECK_LEAST 0.007f
#define SPECK_MOST 0.028f
#define FIBER_MOST 0.45f

// half way it is like on real scans, all the way even the thinnest is solid
static float _solid(const float density)
{
  const float s = 2.0f * fabsf(density);
  return s <= 1.0f ? s : powf(40.0f, s - 1.0f);
}

static float *_dust(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  const size_t pixels = (size_t)roi->width * roi->height;
  float *const left = dt_alloc_align_float(pixels);
  if(!left) return NULL;
  DT_OMP_FOR_SIMD()
  for(size_t k = 0; k < pixels; k++) left[k] = 1.0f;

  const float W = piece->buf_in.width, H = piece->buf_in.height;
  const float film = FRAME_MM / _picture_share(piece);
  const dt_film_dust_t m = { .left = left, .x0 = roi->x, .y0 = roi->y,
                             .width = roi->width, .height = roi->height,
                             .cx = 0.5f * W * roi->scale, .cy = 0.5f * H * roi->scale,
                             .pixel = film / (roi->scale * fmaxf(W, H)),
                             .solid = _solid(d->density / 100.0f) };
  if(m.solid <= 0.0f) return left;

  // different for every image, and for every instance
  const uint32_t seed = _hash((uint32_t)piece->pipe->image.id * 0x27d4eb2fU
                              ^ _hash((uint32_t)d->variant + 0x3f84d5b5U
                                      + 1000U * (uint32_t)piece->module->multi_priority));
  const float size = d->size / 100.0f;
  const float soft = 0.08f * d->softness / 100.0f;
  const float area = SQUARE_MM * SQUARE_MM;
  const float specks = area * SPECKS * 4.0f * d->amount * d->amount / 10000.0f;
  const float bits = area * BITS * 4.0f * d->pieces * d->pieces / 10000.0f;

  const float far = 1.2f * FIBER_MOST * size + soft + 2.0f * m.pixel;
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

      // more of it only adds to what is there
      const int n = (int)(specks * swarm * (0.7f + 0.6f * _cell(0, own)) + _cell(1, own));
      for(int k = 0; k < n; k++)
      {
        const uint32_t s = _hash(own + 0x632be5abU * (uint32_t)(k + 1));
        // few are much bigger than the smallest
        const float half = fminf(SPECK_LEAST * powf(1.0f - _cell(0, s), -1.0f / 3.5f), SPECK_MOST);
        // on the back of the film it is out of focus
        const float off = _cell(1, s) < 0.4f ? 0.45f + 0.55f * _cell(2, s) : 0.35f;
        _speck(&m, (i + _cell(3, s)) * SQUARE_MM, (j + _cell(4, s)) * SQUARE_MM,
               half * size, soft * off, 0.15f + 0.75f * _cell(5, s), s + 1U);
      }

      const int b = (int)(bits + _cell(2, own));
      for(int k = 0; k < b; k++)
      {
        const uint32_t s = _hash((own ^ 0x5bd1e995U) + 0x632be5abU * (uint32_t)(k + 1));
        const float px = (i + _cell(3, s)) * SQUARE_MM, py = (j + _cell(4, s)) * SQUARE_MM;
        const float off = soft * (_cell(1, s) < 0.4f ? 0.45f + 0.55f * _cell(2, s) : 0.35f);
        const float kind = _cell(5, s);
        // a flake, a fiber, or one that hangs on the other
        if(kind < 0.6f)
          _speck(&m, px, py, size * fminf(0.019f * powf(1.0f - _cell(6, s), -1.0f / 1.5f), 0.06f),
                 off, 0.5f + 0.9f * _cell(7, s), s + 1U);
        if(kind > 0.5f)
          _fiber(&m, px, py, size * 0.08f * powf(FIBER_MOST / 0.08f, _cell(8, s)),
                 size * (0.0035f + 0.0035f * _cell(9, s)), off, 0.15f + 0.45f * _cell(10, s), s + 2U);
      }
    }
  return left;
}

// lanes across the film and stretches along it, in mm. each lane has room for
// one stroke per stretch, which is at most this long to either side
#define LANE_MM 0.03f
#define STRETCH_MM 5.0f
// one scratch on the back of the film for every so many mm across it, at most
#define BACK_MM 0.058f

// what the scratches leave of the light, for red, green and blue. NULL if there
// are none here
static float *_scratches(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi)
{
  const dt_iop_filmdust_data_t *const d = piece->data;
  if(d->scratches <= 0.0f) return NULL;
  dt_film_frame_t f;
  _film_frame_setup(piece, roi->scale, &f);
  if(!f.drawn) return NULL;
  float *const left = dt_alloc_align_float((size_t)4 * roi->width * roi->height);
  if(!left) return NULL;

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
  const float longer = d->scratch_length / 100.0f;
  const float stretch_mm = STRETCH_MM * longer;
  const float size = d->scratch_thickness / 100.0f;
  const uint32_t seed = _hash((uint32_t)piece->pipe->image.id * 0x27d4eb2fU
                              ^ _hash((uint32_t)d->variant + 0x71c9e3a7U
                                      + 1000U * (uint32_t)piece->module->multi_priority));
  const float widest = 1.5f * sqrtf(0.026f * 0.026f * size * size + 0.36f * pixel * pixel);
  const int lanes = 1 + (int)ceilf(widest / LANE_MM), backs = 1 + (int)ceilf(widest / BACK_MM);
  DT_OMP_FOR()
  for(int j = 0; j < roi->height; j++)
    for(int i = 0; i < roi->width; i++)
    {
      float *const l = left + 4 * ((size_t)j * roi->width + i);
      for(int c = 0; c < 4; c++) l[c] = 1.0f;
      const float x = (i + roi->x + 0.5f - 0.5f * W * roi->scale) * to_l;
      const float y = (j + roi->y + 0.5f - 0.5f * H * roi->scale) * to_l;
      const float gx = x * f.scale + f.dx, gy = y * f.scale + f.dy;
      const float u = f.gate.cs * gx + f.gate.sn * gy, v = f.gate.cs * gy - f.gate.sn * gx;
      // from the long side of the picture outward. beside its short sides they
      // would have to go on over it
      const float over = along_x ? fminf(f.gate.over[2], f.gate.over[3]) : fminf(f.gate.over[0], f.gate.over[1]);
      const float out = FRAME_MM * (along_x ? fabsf(v) - f.gate.ay + over : fabsf(u) - f.gate.ax + over);
      if(out <= 0.0f) continue;
      const float here = fminf(out / 0.07f, 1.0f) * _off_picture(&f, x, y);
      if(here <= 0.0f) continue;

      // each side of the film runs over its own rail
      const uint32_t own = _hash(seed + ((along_x ? v : u) > 0.0f ? 1U : 2U));
      const float side = 0.45f + 0.55f * _cell(0, own);
      const float along = FRAME_MM * (along_x ? u : v);
      // the film moves a little to the side on its way, and all of them with it
      const float across = out + 0.22f * (_smooth(along / 14.0f, 0.5f, own + 1U) - 0.5f);
      const int lane = (int)floorf(across / LANE_MM), stretch = (int)floorf(along / stretch_mm);
      float dye[3] = { 0.0f, 0.0f, 0.0f };
      for(int k = lane - lanes; k <= lane + lanes; k++)
      {
        // most are where the rails press, some further out between the holes
        const float at = (k + 0.5f) * LANE_MM;
        const float a = (at - 0.37f) / 0.13f, b = (at - 1.05f) / 0.12f;
        const float often = blue * many * side * (1.10f * exp2f(-a * a) + 0.45f * exp2f(-b * b) + 0.05f);
        for(int n = stretch - 1; n <= stretch + 1; n++)
        {
          const uint32_t s = _hash((uint32_t)n * 0x9e3779b1U ^ _hash((uint32_t)k * 0x85ebca6bU ^ own));
          // more of them only add to the ones that are there
          if(_cell(0, s) >= often) continue;
          const float half_way = stretch_mm * powf(0.14f, _cell(1, s));
          const float t = (along - (n + _cell(2, s)) * stretch_mm) / half_way;
          if(fabsf(t) >= 1.0f) continue;
          const float middle = (k + _cell(3, s)) * LANE_MM + 0.012f * (_cell(4, s) - 0.5f) * t * fminf(half_way, STRETCH_MM);
          // few press hard. those are wider, and get to the layers below, which
          // turns blue to violet
          const float hard = _cell(5, s) * _cell(5, s);
          // thinner than a pixel it is wider and leaves less
          const float half = size * (0.005f + 0.008f * _cell(6, s) + 0.013f * hard);
          const float shown = sqrtf(half * half + 0.36f * pixel * pixel);
          const float share = _fade(fabsf(across - middle) - shown, 0.5f * shown) * half / shown;
          if(share <= 0.0f) continue;
          const float ends = 1.0f - t * t;
          const float much = share * dense * ends * press * (0.15f + 0.95f * hard) * (0.6f + 0.8f * _smooth(along / 0.9f, k, own + 2U));
          const float deep = ends * (hard * _cell(7, s) * (1.0f - deeper) + (0.5f + 0.5f * _cell(7, s)) * deeper);
          // all layers in the shares that print about white, at the very end
          dye[0] += much * (0.04f + 0.04f * depth + deep * (0.28f * shallow * shallow + 0.14f * deeper));
          dye[1] += much * (0.05f + 0.04f * depth + 0.55f * deep * deeper);
          dye[2] += much;
        }
      }
      // on the back they are anywhere, and most of them are long
      float back = 0.0f;
      const float straight = (along_x ? v : u) * FRAME_MM;
      const int row = (int)floorf(straight / BACK_MM);
      for(int k = row - backs; white > 0.0f && k <= row + backs; k++)
      {
        if(_cell(k, seed + 3U) >= 0.45f * white * many) continue;
        const float half_way = FRAME_MM * longer * (0.10f + 0.40f * _cell(k, seed + 4U));
        const float before_end = half_way - fabsf(along - FRAME_MM * (_cell(k, seed + 5U) - 0.5f));
        if(before_end <= 0.0f) continue;
        const float middle = (k + _cell(k, seed + 6U)) * BACK_MM + 0.0015f * (_cell(k, seed + 7U) - 0.5f) * along;
        const float half = size * (0.0045f + 0.0055f * _cell(k, seed + 8U));
        const float shown = sqrtf(half * half + 0.36f * pixel * pixel);
        back += _fade(fabsf(straight - middle) - shown, 0.5f * shown) * half / shown
                * dense * (0.20f + 0.32f * _cell(k, seed + 9U))
                * fminf(before_end / (1.8f * fminf(longer, 1.0f)), 1.0f);
      }
      // there is only so much dye in a layer. the others stop with it, or the
      // color would change
      const float full = dye[2] > 1.4f ? 1.4f / dye[2] : 1.0f;
      for(int c = 0; c < 3; c++) l[c] = exp2f(-3.3219281f * here * fminf(dye[c] * full + back, 3.0f));
    }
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
  float *const rubbed = _scratches(piece, roi_out);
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

  float *const rubbed = _scratches(piece, roi_out);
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
  dt_iop_filmdust_gui_data_t *g = self->gui_data;
  gui_changed(self, NULL, NULL);
  dt_gui_update_collapsible_section(&g->dust_section);
  dt_gui_update_collapsible_section(&g->scratch_section);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmdust_gui_data_t *g = IOP_GUI_ALLOC(filmdust);

  GtkWidget *const page = self->widget = dt_gui_vbox();
  _start_section(self, page, &g->dust_section, "plugins/darkroom/filmdust/expand_dust",
                 C_("section", "dust"));
  g->amount = _film_edge_slider(self, "amount", "%", 0, FALSE,
                                _("how many tiny specks. 50% is a rather dusty scan"));
  g->density = _film_edge_slider(self, "density", "%", 0, FALSE,
                                 _("above 0 the dust takes light away. 50% is like on real scans,\n"
                                   "100% is solid. white in a print from a negative, black on a slide.\n"
                                   "below 0 the film is bare there and lets all light through,\n"
                                   "which prints the other way around"));
  g->size = _film_edge_slider(self, "size", "%", 0, FALSE,
                              _("100% is like on 35 mm film. smaller for larger film"));
  g->pieces = _film_edge_slider(self, "pieces", "%", 0, FALSE,
                                _("flakes and short fibers. 0% leaves only specks"));
  g->softness = _film_edge_slider(self, "softness", "%", 0, FALSE,
                                  _("how far the dust is out of focus,\n"
                                    "more so on the back of the film"));
  _start_section(self, page, &g->scratch_section, "plugins/darkroom/filmdust/expand_scratches",
                 C_("section", "scratches"));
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
                                        _("100% is like on real scans: the blue ones up to 10 mm,\n"
                                          "the white ones up to the whole frame"));

  self->widget = page;
  g->variant = dt_bauhaus_slider_from_params(self, "variant");
  gtk_widget_set_tooltip_text(g->variant, _("other dust and scratches. they also differ from image to image"));
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
