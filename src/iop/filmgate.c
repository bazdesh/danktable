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

// film gate: the black frame a camera's film gate leaves on a negative.
// the canvas grows like in enlarge canvas, and the gate's opening, with
// rounded corners and an uneven edge, covers the outer few pixels of the
// picture. everything outside the opening gets no light at all, so a film
// module after this one develops it as unexposed film.

#include "bauhaus/bauhaus.h"
#include "common/opencl.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(2, dt_iop_filmgate_params_t)

typedef struct dt_iop_filmgate_params_t
{
  float sides;        // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 1.5 $DESCRIPTION: "sides"
  float top_bottom;   // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 1.5 $DESCRIPTION: "top and bottom"
  float overlap;      // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.2 $DESCRIPTION: "overlap"
  float shift_x;      // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "horizontal shift"
  float shift_y;      // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "vertical shift"
  float rotation;     // $MIN: -5.0 $MAX: 5.0 $DEFAULT: 0.0 $DESCRIPTION: "rotation"
  float jitter;       // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 20.0 $DESCRIPTION: "random placement"
  float corner;       // $MIN: 0.0 $MAX: 5.0 $DEFAULT: 0.3 $DESCRIPTION: "corner radius"
  float softness;     // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.04 $DESCRIPTION: "softness"
  float waviness;     // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 0.2 $DESCRIPTION: "waviness"
  float roughness;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.12 $DESCRIPTION: "roughness"
  int variant;        // $MIN: 0 $MAX: 999 $DEFAULT: 0 $DESCRIPTION: "edge variant"
  float fog;          // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "fog"
  float light;        // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "frame light"
} dt_iop_filmgate_params_t;

typedef dt_iop_filmgate_params_t dt_iop_filmgate_data_t;

typedef struct dt_iop_filmgate_global_data_t
{
  int kernel_filmgate;
} dt_iop_filmgate_global_data_t;

typedef struct dt_iop_filmgate_gui_data_t
{
  GtkWidget *sides, *top_bottom, *overlap, *fog, *light;
  GtkWidget *shift_x, *shift_y, *rotation, *jitter;
  GtkWidget *corner, *softness, *waviness, *roughness, *variant;
} dt_iop_filmgate_gui_data_t;

// where the picture sits in the bigger canvas and how the opening is laid
// over it, worked out the same way for every pipe and every call
typedef struct _gate_t
{
  int bl, bt, br, bb;      // border in pixels of this pipe's full image
  float cs, sn;            // rotation of the opening
  float ax, ay;            // half size of the opening, in long sides
  float overlap, wav, rough, corner, soft;  // in long sides
  float reach;             // the furthest the edge comes into the picture
  uint32_t seed;
} _gate_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v2 added frame light, off for older edits
  if(old_version != 1) return 1;
  dt_iop_filmgate_params_t *n = calloc(1, sizeof(dt_iop_filmgate_params_t));
  if(!n) return 1;
  memcpy(n, old_params, offsetof(dt_iop_filmgate_params_t, light));
  n->light = 0.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmgate_params_t);
  *new_version = 2;
  return 0;
}

const char *name()
{
  return _("film gate");
}

const char *aliases()
{
  return _("frame|border|rebate|film edge");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("the black frame a camera's film gate leaves around the picture,\n"
       "with rounded corners and an uneven edge. place it before a film\n"
       "simulation so the frame is developed as unexposed film"),
     _("creative"),
     _("linear, RGB, scene-referred"),
     _("linear, RGB"),
     _("linear, RGB, scene-referred"));
}

int flags()
{
  // not tileable: the canvas grows, and darktable's tiling assumes a module
  // keeps the pixel count
  return IOP_FLAGS_INCLUDE_IN_STYLES;
}

int default_group()
{
  return IOP_GROUP_EFFECT | IOP_GROUP_EFFECTS;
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

// the same numbers come out of filmgate.cl
static inline uint32_t _hash(uint32_t x)
{
  x ^= x >> 16;
  x *= 0x7feb352dU;
  x ^= x >> 15;
  x *= 0x846ca68bU;
  x ^= x >> 16;
  return x;
}

static inline float _cell(const int i, const uint32_t seed)
{
  return (float)(_hash((uint32_t)i * 0x9e3779b1U ^ seed) >> 8) * (1.0f / 16777216.0f);
}

// smooth random line between 0 and 1, a few layers from coarse to fine
static inline float _wobble(const float t, const int layers, uint32_t seed)
{
  float sum = 0.0f, norm = 0.0f, amp = 1.0f, x = t;
  for(int k = 0; k < layers; k++)
  {
    const float f = floorf(x);
    const float r = x - f;
    const float w = r * r * (3.0f - 2.0f * r);
    const int i = (int)f;
    sum += amp * (_cell(i, seed) + (_cell(i + 1, seed) - _cell(i, seed)) * w);
    norm += amp;
    amp *= 0.5f;
    x *= 2.0f;
    seed += 0x632be5abU;
  }
  return sum / norm;
}

// wave lengths of the two kinds of unevenness, in long sides
#define GATE_WAVE_LENGTH 0.08f
#define GATE_ROUGH_LENGTH 0.004f

// how far the edge comes into the opening at position t along edge e
static inline float _edge(const _gate_t *const g, const int e, const float t)
{
  const uint32_t s = g->seed + 0x1000193U * (uint32_t)(e + 1);
  return g->overlap
    + g->wav * _wobble(t / GATE_WAVE_LENGTH, 2, s)
    + g->rough * _wobble(t / GATE_ROUGH_LENGTH, 3, s ^ 0x5bd1e995U);
}

// how much of the picture shows at (x, y), given in long sides from the
// picture's center: 1 inside the opening, 0 on the gate
static inline float _opening(const _gate_t *const g, const float x, const float y)
{
  const float u = g->cs * x + g->sn * y;
  const float v = -g->sn * x + g->cs * y;

  // far enough inside that no edge, corner or softness can reach
  const float clear = g->reach + g->corner + g->soft;
  if(fabsf(u) < g->ax - clear && fabsf(v) < g->ay - clear) return 1.0f;

  const float left = -g->ax + _edge(g, 0, v);
  const float right = g->ax - _edge(g, 1, v);
  const float top = -g->ay + _edge(g, 2, u);
  const float bottom = g->ay - _edge(g, 3, u);

  // distance to a rectangle with rounded corners, negative inside
  const float qx = fmaxf(left - u, u - right) + g->corner;
  const float qy = fmaxf(top - v, v - bottom) + g->corner;
  const float ox = fmaxf(qx, 0.0f), oy = fmaxf(qy, 0.0f);
  const float dist = sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0.0f) - g->corner;

  const float t = CLAMP(0.5f - dist / (2.0f * g->soft), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// the fog level: 100% is as much light as a middle gray
static inline float _fog_light(const dt_iop_filmgate_data_t *const d)
{
  return 0.1845f * d->fog / 100.0f;
}

// light on the covered area only, same scale as fog
static inline float _frame_light(const dt_iop_filmgate_data_t *const d)
{
  return 0.1845f * d->light / 100.0f;
}

// nothing gets darker than the fog: no light at all lands exactly on it,
// light well above it is left alone, and in between it bends smoothly,
// so the frame and the picture's deepest blacks meet at the same level
static inline float _fog_floor(const float x, const float fog)
{
  if(fog <= 0.0f) return x;
  const float v = fmaxf(x, 0.0f);
  return v + fog * expf(-v / fog);
}

// width and height are the full size of the picture in this pipe, scale is
// how many output pixels one full pixel makes (for the softness floor)
static void _setup(const dt_iop_filmgate_data_t *const d,
                   const dt_imgid_t imgid,
                   const int width,
                   const int height,
                   const float scale,
                   _gate_t *const g)
{
  const float L = (float)MAX(width, height);

  // the random placement changes with the image, the edge does not:
  // a camera's gate is the same on every frame, the scan is not
  const uint32_t pseed = _hash((uint32_t)imgid * 0x27d4eb2fU ^ _hash((uint32_t)d->variant + 77U));
  const float jx = 2.0f * _cell(1, pseed) - 1.0f;
  const float jy = 2.0f * _cell(2, pseed) - 1.0f;
  const float jr = 2.0f * _cell(3, pseed) - 1.0f;
  const float amount = d->jitter / 100.0f;

  const float sx = CLAMP(d->shift_x / 100.0f + amount * jx, -1.0f, 1.0f);
  const float sy = CLAMP(d->shift_y / 100.0f + amount * jy, -1.0f, 1.0f);
  const float side = L * d->sides / 100.0f;
  const float tb = L * d->top_bottom / 100.0f;

  g->bl = (int)roundf(side * (1.0f + sx));
  g->br = (int)roundf(side * (1.0f - sx));
  g->bt = (int)roundf(tb * (1.0f + sy));
  g->bb = (int)roundf(tb * (1.0f - sy));

  // one degree of tilt at full random placement
  const float angle = (d->rotation + amount * jr) * (float)M_PI / 180.0f;
  g->cs = cosf(angle);
  g->sn = sinf(angle);

  // a tilted opening is made a little smaller so it stays on the picture
  const float hx = 0.5f * width / L;
  const float hy = 0.5f * height / L;
  const float as = fabsf(g->sn), ac = fabsf(g->cs);
  const float fit = fminf(1.0f, fminf(hx / (hx * ac + hy * as), hy / (hx * as + hy * ac)));
  g->ax = hx * fit;
  g->ay = hy * fit;

  g->overlap = d->overlap / 100.0f;
  g->wav = d->waviness / 100.0f;
  g->rough = d->roughness / 100.0f;
  g->reach = g->overlap + g->wav + g->rough;
  g->corner = fminf(d->corner / 100.0f, 0.9f * fminf(g->ax, g->ay));
  // never sharper than about one screen pixel, so small views don't stair-step
  g->soft = fmaxf(d->softness / 100.0f, 0.8f / (L * fmaxf(scale, 1e-6f)));
  g->seed = _hash((uint32_t)d->variant * 0x85ebca6bU + 1U);
}

static void _borders(dt_dev_pixelpipe_iop_t *piece,
                     const int width,
                     const int height,
                     _gate_t *const g)
{
  _setup(piece->data, piece->pipe->image.id, width, height, 1.0f, g);
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, sizeof(dt_iop_filmgate_params_t));
}

void init_pipe(dt_iop_module_t *self,
               dt_dev_pixelpipe_t *pipe,
               dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = calloc(1, sizeof(dt_iop_filmgate_data_t));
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
  _gate_t g;
  _borders(piece, roi_in->width, roi_in->height, &g);
  roi_out->width = roi_in->width + g.bl + g.br;
  roi_out->height = roi_in->height + g.bt + g.bb;
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;
  _gate_t g;
  _borders(piece, piece->buf_in.width, piece->buf_in.height, &g);

  const float s = roi_out->scale;
  const int ox = (int)roundf(g.bl * s);
  const int oy = (int)roundf(g.bt * s);
  const int pw = MAX(1, (int)roundf(piece->buf_in.width * s));
  const int ph = MAX(1, (int)roundf(piece->buf_in.height * s));

  // only the part of the picture that shows in the requested area
  const int x0 = CLAMP(roi_out->x - ox, 0, pw - 1);
  const int y0 = CLAMP(roi_out->y - oy, 0, ph - 1);
  const int x1 = CLAMP(roi_out->x + roi_out->width - ox, 0, pw);
  const int y1 = CLAMP(roi_out->y + roi_out->height - oy, 0, ph);

  roi_in->x = x0;
  roi_in->y = y0;
  roi_in->width = MAX(1, x1 - x0);
  roi_in->height = MAX(1, y1 - y0);
}

int distort_transform(dt_iop_module_t *self,
                      dt_dev_pixelpipe_iop_t *piece,
                      float *points,
                      const size_t points_count)
{
  _gate_t g;
  _borders(piece, piece->buf_in.width, piece->buf_in.height, &g);
  float *const pts = DT_IS_ALIGNED(points);
  DT_OMP_FOR(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    pts[i] += g.bl;
    pts[i + 1] += g.bt;
  }
  return 1;
}

int distort_backtransform(dt_iop_module_t *self,
                          dt_dev_pixelpipe_iop_t *piece,
                          float *points,
                          size_t points_count)
{
  _gate_t g;
  _borders(piece, piece->buf_in.width, piece->buf_in.height, &g);
  float *const pts = DT_IS_ALIGNED(points);
  DT_OMP_FOR(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    pts[i] -= g.bl;
    pts[i + 1] -= g.bt;
  }
  return 1;
}

// shared by the picture and the mask: ch is 4 or 1, gate on or off
static void _place(dt_dev_pixelpipe_iop_t *piece,
                   const float *const in,
                   float *const out,
                   const int ch,
                   const gboolean gate,
                   const dt_iop_roi_t *const roi_in,
                   const dt_iop_roi_t *const roi_out)
{
  const int W = piece->buf_in.width;
  const int H = piece->buf_in.height;
  const float s = roi_out->scale;
  _gate_t g;
  _setup(piece->data, piece->pipe->image.id, W, H, s, &g);

  const float L = (float)MAX(W, H);
  const int ox = (int)roundf(g.bl * s);
  const int oy = (int)roundf(g.bt * s);
  const int pw = MAX(1, (int)roundf(W * s));
  const int ph = MAX(1, (int)roundf(H * s));
  // from a pixel of the scaled picture to long sides from its center
  const float to_l = 1.0f / (s * L);
  const float cx = 0.5f * W * s, cy = 0.5f * H * s;

  const int ow = roi_out->width;
  const int oh = roi_out->height;
  const float fog = _fog_light(piece->data);
  const float light = _frame_light(piece->data);

  DT_OMP_FOR()
  for(int j = 0; j < oh; j++)
  {
    const int py = roi_out->y + j - oy;  // row in the scaled picture
    const int iy = py - roi_in->y;
    const gboolean row_in = py >= 0 && py < ph && iy >= 0 && iy < roi_in->height;
    const float y = (py + 0.5f - cy) * to_l;
    float *const o = out + (size_t)j * ow * ch;
    for(int i = 0; i < ow; i++)
    {
      const int px = roi_out->x + i - ox;
      const int ix = px - roi_in->x;
      float *const op = o + (size_t)i * ch;
      if(!row_in || px < 0 || px >= pw || ix < 0 || ix >= roi_in->width)
      {
        for(int c = 0; c < ch; c++) op[c] = gate && c < 3 ? _fog_floor(light, fog) : 0.0f;
        continue;
      }
      const float *const ip = in + ((size_t)iy * roi_in->width + ix) * ch;
      const float a = gate ? _opening(&g, (px + 0.5f - cx) * to_l, y) : 1.0f;
      if(ch == 4)
      {
        const float l = light * (1.0f - a);
        op[0] = _fog_floor(ip[0] * a + l, fog);
        op[1] = _fog_floor(ip[1] * a + l, fog);
        op[2] = _fog_floor(ip[2] * a + l, fog);
        op[3] = ip[3];
      }
      else
        op[0] = ip[0];
    }
  }
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  _place(piece, in, out, 1, FALSE, roi_in, roi_out);
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  _place(piece, (const float *)ivoid, (float *)ovoid, 4, TRUE, roi_in, roi_out);
}

#ifdef HAVE_OPENCL
int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filmgate_global_data_t *const gd = self->global_data;
  const int devid = piece->pipe->devid;

  const int W = piece->buf_in.width;
  const int H = piece->buf_in.height;
  const float s = roi_out->scale;
  _gate_t g;
  _setup(piece->data, piece->pipe->image.id, W, H, s, &g);

  const float L = (float)MAX(W, H);
  const int ox = (int)roundf(g.bl * s);
  const int oy = (int)roundf(g.bt * s);
  const int pw = MAX(1, (int)roundf(W * s));
  const int ph = MAX(1, (int)roundf(H * s));
  const int dx = roi_out->x - ox;
  const int dy = roi_out->y - oy;
  const int iw = roi_in->width, ih = roi_in->height;
  const int ix0 = roi_in->x, iy0 = roi_in->y;
  const int ow = roi_out->width, oh = roi_out->height;
  const float to_l = 1.0f / (s * L);
  const float cx = 0.5f * W * s, cy = 0.5f * H * s;
  const float clear = g.reach + g.corner + g.soft;
  const uint32_t seed = g.seed;
  const float fog = _fog_light(piece->data);
  const float light = _frame_light(piece->data);

  return dt_opencl_enqueue_kernel_2d_args
    (devid, gd->kernel_filmgate, ow, oh,
     CLARG(dev_in), CLARG(dev_out), CLARG(ow), CLARG(oh),
     CLARG(iw), CLARG(ih), CLARG(ix0), CLARG(iy0),
     CLARG(dx), CLARG(dy), CLARG(pw), CLARG(ph),
     CLARG(to_l), CLARG(cx), CLARG(cy),
     CLARG(g.cs), CLARG(g.sn), CLARG(g.ax), CLARG(g.ay),
     CLARG(g.overlap), CLARG(g.wav), CLARG(g.rough),
     CLARG(g.corner), CLARG(g.soft), CLARG(clear), CLARG(seed), CLARG(fog), CLARG(light));
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 203; // filmgate.cl, from programs.conf
  dt_iop_filmgate_global_data_t *gd = malloc(sizeof(dt_iop_filmgate_global_data_t));
  self->data = gd;
  gd->kernel_filmgate = dt_opencl_create_kernel(program, "filmgate");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_filmgate_global_data_t *gd = self->data;
  if(gd) dt_opencl_free_kernel(gd->kernel_filmgate);
  free(self->data);
  self->data = NULL;
}

// small values need most of the travel
static float _square_curve(const float value, const dt_bauhaus_curve_t dir)
{
  return dir == DT_BAUHAUS_SET ? sqrtf(fmaxf(value, 0.0f)) : value * value;
}

static GtkWidget *_slider(dt_iop_module_t *self,
                          const char *param,
                          const char *format,
                          const int digits,
                          const gboolean square,
                          const char *tooltip)
{
  GtkWidget *w = dt_bauhaus_slider_from_params(self, param);
  if(format) dt_bauhaus_slider_set_format(w, format);
  // the values are already in percent; bauhaus would multiply small ranges by 100
  dt_bauhaus_slider_set_factor(w, 1.0f);
  dt_bauhaus_slider_set_digits(w, digits);
  if(square) dt_bauhaus_slider_set_curve(w, _square_curve);
  gtk_widget_set_tooltip_text(w, tooltip);
  return w;
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmgate_gui_data_t *g = IOP_GUI_ALLOC(filmgate);
  self->widget = dt_gui_vbox();

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "frame")));
  g->sides = _slider(self, "sides", "%", 2, FALSE,
                     _("width of the black frame left and right,\n"
                       "in percent of the picture's long side.\n"
                       "the canvas grows by this much, nothing is cut"));
  g->top_bottom = _slider(self, "top_bottom", "%", 2, FALSE,
                          _("height of the black frame above and below,\n"
                            "in percent of the picture's long side"));
  g->overlap = _slider(self, "overlap", "%", 2, TRUE,
                       _("how far the gate reaches over the picture at least,\n"
                         "in percent of the long side. the uneven edge and the\n"
                         "rounded corners come in further from there"));
  g->fog = _slider(self, "fog", "%", 2, TRUE,
                   _("lifts the frame and the darkest blacks of the picture to the\n"
                     "same level, so the frame never prints lighter than the\n"
                     "picture's blacks. light well above the level is left alone.\n"
                     "100% is as much light as a middle gray. 0 is fresh film:\n"
                     "the frame stays the deepest black"));
  g->light = _slider(self, "light", "%", 2, TRUE,
                     _("light on the covered area only, the picture is left alone.\n"
                       "on an instance between spektrafilm and film lab this is\n"
                       "the film holder as a camera scan sees it: a little light\n"
                       "on it prints as a cream band, more prints it darker.\n"
                       "100% is as much light as a middle gray"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "placement")));
  g->shift_x = _slider(self, "shift_x", "%", 0, FALSE,
                       _("moves the picture left or right inside the frame,\n"
                         "in percent of the side width: one side gets wider,\n"
                         "the other narrower"));
  g->shift_y = _slider(self, "shift_y", "%", 0, FALSE,
                       _("moves the picture up or down inside the frame,\n"
                         "in percent of the top and bottom height"));
  g->rotation = _slider(self, "rotation", "°", 2, FALSE,
                        _("tilts the gate's opening, as when the film sat\n"
                          "crooked in the scanner. the opening gets a little\n"
                          "smaller so it stays on the picture"));
  g->jitter = _slider(self, "jitter", "%", 0, FALSE,
                      _("a different shift and tilt for every image, so a set\n"
                        "edited with the same settings doesn't get identical\n"
                        "frames. at 100% the shifts vary by up to the whole\n"
                        "border and the tilt by up to one degree"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "edge")));
  g->corner = _slider(self, "corner", "%", 2, TRUE,
                      _("rounding of the opening's corners,\n"
                        "in percent of the long side"));
  g->softness = _slider(self, "softness", "%", 3, TRUE,
                        _("how soft the edge of the opening is,\n"
                          "in percent of the long side. a film simulation\n"
                          "after this module softens it further"));
  g->waviness = _slider(self, "waviness", "%", 2, TRUE,
                        _("slow bends along the edge,\n"
                          "in percent of the long side"));
  g->roughness = _slider(self, "roughness", "%", 3, TRUE,
                         _("small jagged bumps along the edge,\n"
                           "in percent of the long side"));
  g->variant = dt_bauhaus_slider_from_params(self, "variant");
  gtk_widget_set_tooltip_text(g->variant,
                              _("picks another random edge and another random placement.\n"
                                "the edge is the same on every image, like a camera's\n"
                                "gate on every frame of a roll"));
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
