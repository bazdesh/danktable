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

// film dust: the tiny specks a scan of a negative always has, seen only when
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

DT_MODULE_INTROSPECTION(2, dt_iop_filmdust_params_t)

typedef struct dt_iop_filmdust_params_t
{
  float amount;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 25.0 $DESCRIPTION: "amount"
  float size;      // $MIN: 25.0 $MAX: 200.0 $DEFAULT: 100.0 $DESCRIPTION: "size"
  float pieces;    // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 15.0 $DESCRIPTION: "larger bits"
  float softness;  // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 35.0 $DESCRIPTION: "softness"
  int variant;     // $MIN: 0 $MAX: 999 $DEFAULT: 0 $DESCRIPTION: "variant"
  float density;   // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 50.0 $DESCRIPTION: "density"
} dt_iop_filmdust_params_t;

typedef dt_iop_filmdust_params_t dt_iop_filmdust_data_t;

typedef struct dt_iop_filmdust_global_data_t
{
  int kernel_filmdust;
} dt_iop_filmdust_global_data_t;

typedef struct dt_iop_filmdust_gui_data_t
{
  GtkWidget *amount, *density, *size, *pieces, *softness, *variant;
} dt_iop_filmdust_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  if(old_version != 1) return 1;
  dt_iop_filmdust_params_t *n = calloc(1, sizeof(dt_iop_filmdust_params_t));
  if(!n) return 1;
  // v2 added the density at the end
  memcpy(n, old_params, offsetof(dt_iop_filmdust_params_t, density));
  n->density = 50.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmdust_params_t);
  *new_version = 2;
  return 0;
}

const char *name()
{
  return _("film dust");
}

const char *aliases()
{
  return _("speck|particle|dirt|fiber|scan");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("tiny specks of dust on film. after a film simulation it is\n"
       "dust from the scan, before it dust from when the photo was taken"),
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
  // input and output, and one channel for the dust
  tiling->factor = 2.25f;
  tiling->factor_cl = 2.25f;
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
  const float *const in = (const float *)ivoid;
  float *const out = (float *)ovoid;
  const size_t pixels = (size_t)roi_out->width * roi_out->height;
  DT_OMP_FOR()
  for(size_t k = 0; k < pixels; k++)
  {
    for(int c = 0; c < 3; c++)
      out[4 * k + c] = in[4 * k + c] * left[k] + (bare ? fmaxf(in[4 * k + c], 1.0f) * (1.0f - left[k]) : 0.0f);
    out[4 * k + 3] = in[4 * k + 3];
  }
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

  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  cl_mem dev_left = dt_opencl_copy_host_to_device_constant(devid, sizeof(float) * width * height, left);
  if(dev_left)
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_filmdust, width, height,
                                           CLARG(dev_in), CLARG(dev_out), CLARG(width), CLARG(height),
                                           CLARG(dev_left), CLARG(bare));
  dt_opencl_release_mem_object(dev_left);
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

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmdust_gui_data_t *g = IOP_GUI_ALLOC(filmdust);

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
  g->variant = dt_bauhaus_slider_from_params(self, "variant");
  gtk_widget_set_tooltip_text(g->variant, _("other dust. it also differs from image to image"));
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
