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
#include "iop/film_edge.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

DT_MODULE_INTROSPECTION(4, dt_iop_filmgate_params_t)

typedef enum dt_iop_filmgate_notch_t
{
  DT_FILMGATE_NOTCH_NONE = 0,   // $DESCRIPTION: "none"
  DT_FILMGATE_NOTCH_ROUND = 1,  // $DESCRIPTION: "round"
  DT_FILMGATE_NOTCH_V = 2,      // $DESCRIPTION: "double V"
} dt_iop_filmgate_notch_t;

typedef struct dt_iop_filmgate_params_t
{
  float short_sides;    // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 1.5 $DESCRIPTION: "short sides"
  float long_sides;     // $MIN: 0.0 $MAX: 10.0 $DEFAULT: 1.5 $DESCRIPTION: "long sides"
  float overlap;        // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.2 $DESCRIPTION: "overlap"
  float shift_along;    // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "shift along the film"
  float shift_across;   // $MIN: -100.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "shift across the film"
  float rotation;       // $MIN: -5.0 $MAX: 5.0 $DEFAULT: 0.0 $DESCRIPTION: "rotation"
  float jitter;         // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 20.0 $DESCRIPTION: "random placement"
  float corner;         // $MIN: 0.0 $MAX: 5.0 $DEFAULT: 0.3 $DESCRIPTION: "corner radius"
  float softness;       // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.04 $DESCRIPTION: "softness"
  float waviness;       // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 0.2 $DESCRIPTION: "waviness"
  float roughness;      // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.12 $DESCRIPTION: "roughness"
  float bow;            // $MIN: -2.0 $MAX: 2.0 $DEFAULT: 0.25 $DESCRIPTION: "bow"
  int variant;          // $MIN: 0 $MAX: 999 $DEFAULT: 0 $DESCRIPTION: "edge variant"
  float fog;            // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 0.0 $DESCRIPTION: "fog"
  dt_iop_filmgate_notch_t notch; // $DEFAULT: DT_FILMGATE_NOTCH_NONE $DESCRIPTION: "notch"
  float notch_position; // $MIN: 0.0 $MAX: 100.0 $DEFAULT: 94.5 $DESCRIPTION: "notch position"
  float flare;          // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "corner flare"
} dt_iop_filmgate_params_t;

typedef dt_film_gate_data_t dt_iop_filmgate_data_t;

typedef struct dt_iop_filmgate_global_data_t
{
  int kernel_filmgate;
} dt_iop_filmgate_global_data_t;

typedef struct dt_iop_filmgate_gui_data_t
{
  GtkWidget *short_sides, *long_sides, *overlap, *fog;
  GtkWidget *shift_along, *shift_across, *rotation, *jitter;
  GtkWidget *corner, *softness, *waviness, *roughness, *bow, *variant;
  GtkWidget *notch, *notch_position, *flare;
} dt_iop_filmgate_gui_data_t;

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v2 had a frame light at the end, which is film holder's job now
  typedef struct dt_iop_filmgate_params_v1_t
  {
    float short_sides, long_sides, overlap;
    float shift_along, shift_across, rotation, jitter;
    float corner, softness, waviness, roughness;
    int variant;
    float fog;
  } dt_iop_filmgate_params_v1_t;

  if(old_version < 1 || old_version > 3) return 1;
  dt_iop_filmgate_params_t *n = calloc(1, sizeof(dt_iop_filmgate_params_t));
  if(!n) return 1;
  if(old_version == 3)
    // the same up to the marks of the camera
    memcpy(n, old_params, offsetof(dt_iop_filmgate_params_t, notch));
  else
  {
    const dt_iop_filmgate_params_v1_t *const o = old_params;
    memcpy(n, o, offsetof(dt_iop_filmgate_params_v1_t, variant));
    n->bow = 0.0f;
    n->variant = o->variant;
    n->fog = o->fog;
  }
  n->notch = DT_FILMGATE_NOTCH_NONE;
  n->notch_position = 94.5f;
  n->flare = 0.0f;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filmgate_params_t);
  *new_version = 4;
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
     _("black frame around the image, like from a camera's film gate.\n"
       "place it before a film simulation"),
     _("creative"),
     _("linear, RGB, scene-referred"),
     _("linear, RGB"),
     _("linear, RGB, scene-referred"));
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
  const dt_iop_filmgate_data_t *const d = piece->data;
  _film_edge_setup(&d->edge, piece->pipe->image.id, width, height, scale, g);
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_filmgate_params_t *const p = (dt_iop_filmgate_params_t *)p1;
  dt_iop_filmgate_data_t *const d = piece->data;
  d->edge = (dt_film_edge_params_t) {
    .short_sides = p->short_sides, .long_sides = p->long_sides, .overlap = p->overlap,
    .shift_along = p->shift_along, .shift_across = p->shift_across,
    .rotation = p->rotation, .jitter = p->jitter,
    .corner = p->corner, .softness = p->softness,
    .waviness = p->waviness, .roughness = p->roughness, .bow = p->bow,
    .variant = p->variant, .salt = 0, .shift_opening = FALSE,
    .notch = p->notch, .notch_at = p->notch_position, .flare = p->flare,
    .turned_cw = dt_image_orientation(&pipe->image) == ORIENTATION_ROTATE_CW_90_DEG };
  d->fog = p->fog;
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

// the fog level: 100% is as much light as a middle gray
static inline float _fog_light(const dt_iop_filmgate_data_t *const d)
{
  return 0.1845f * d->fog / 100.0f;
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

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const ivoid,
             void *const ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filmgate_data_t *const d = piece->data;
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, roi_out->scale, &g);
  dt_film_edge_grid_t m;
  _film_edge_grid(&g, piece, roi_out->scale, &m);
  const float fog = _fog_light(d);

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
      if(!row_in || ix < 0 || ix >= roi_in->width)
      {
        op[0] = op[1] = op[2] = fog;
        op[3] = 0.0f;
        continue;
      }
      const float *const ip = in + ((size_t)iy * roi_in->width + ix) * 4;
      const float x = (px + 0.5f - m.cx) * m.to_l;
      const float a = _opening(&g, x, y);
      for(int c = 0; c < 3; c++) op[c] = _fog_floor(ip[c] * a, fog);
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
  const dt_iop_filmgate_data_t *const d = piece->data;
  const dt_iop_filmgate_global_data_t *const gd = self->global_data;
  dt_film_edge_t g;
  _setup(piece, piece->buf_in.width, piece->buf_in.height, roi_out->scale, &g);
  dt_film_edge_grid_t m;
  _film_edge_grid(&g, piece, roi_out->scale, &m);
  const float fog = _fog_light(d);

  const int ow = roi_out->width, oh = roi_out->height;
  const int iw = roi_in->width, ih = roi_in->height;
  const int dx = roi_out->x - m.ox, dy = roi_out->y - m.oy;
  const int ix0 = roi_in->x, iy0 = roi_in->y;
  const float clear = g.reach + g.corner + g.soft;

  return dt_opencl_enqueue_kernel_2d_args
    (piece->pipe->devid, gd->kernel_filmgate, ow, oh,
     CLARG(dev_in), CLARG(dev_out), CLARG(ow), CLARG(oh),
     CLARG(iw), CLARG(ih), CLARG(ix0), CLARG(iy0), CLARG(dx), CLARG(dy),
     CLARG(m.to_l), CLARG(m.cx), CLARG(m.cy),
     CLARG(g.cs), CLARG(g.sn), CLARG(g.ax), CLARG(g.ay),
     CLARRAY(4, g.over), CLARG(g.wav), CLARG(g.rough), CLARG(g.bow),
     CLARRAY(4, g.corners), CLARG(g.soft), CLARG(clear), CLARG(g.seed),
     CLARG(g.notch_edge), CLARG(g.notch_at), CLARG(g.notch_half), CLARG(g.notch_depth), CLARG(g.notch_gap),
     CLARG(g.long_edge), CLARRAY(2, g.flare), CLARRAY(2, g.flare_end), CLARG(fog));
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

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  dt_iop_filmgate_gui_data_t *g = self->gui_data;
  const dt_iop_filmgate_params_t *const p = self->params;
  if(w == g->notch && p->notch != DT_FILMGATE_NOTCH_NONE)
    dt_bauhaus_slider_set(g->notch_position, p->notch == DT_FILMGATE_NOTCH_V ? 50.0f : 94.5f);
  if(!w || w == g->notch)
    gtk_widget_set_sensitive(g->notch_position, p->notch != DT_FILMGATE_NOTCH_NONE);
}

void gui_update(dt_iop_module_t *self)
{
  gui_changed(self, NULL, NULL);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filmgate_gui_data_t *g = IOP_GUI_ALLOC(filmgate);
  self->widget = dt_gui_vbox();

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "frame")));
  g->short_sides = _film_edge_slider(self, "short_sides", "%", 2, FALSE,
                                     _("width of the frame beside the short sides of the photo"));
  g->long_sides = _film_edge_slider(self, "long_sides", "%", 2, FALSE,
                                    _("width of the frame along the long sides of the photo.\n"
                                      "both turn with the camera on vertical photos"));
  g->overlap = _film_edge_slider(self, "overlap", "%", 2, TRUE,
                                 _("how far the frame covers the image"));
  g->fog = _film_edge_slider(self, "fog", "%", 2, TRUE,
                             _("lifts the frame and the darkest blacks together"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "placement")));
  g->shift_along = _film_edge_slider(self, "shift_along", "%", 0, FALSE,
                                     _("moves the image left or right.\n"
                                       "turns with the camera on vertical photos"));
  g->shift_across = _film_edge_slider(self, "shift_across", "%", 0, FALSE,
                                      _("moves the image up or down.\n"
                                        "turns with the camera on vertical photos"));
  g->rotation = _film_edge_slider(self, "rotation", "°", 2, FALSE,
                                  _("tilts the frame"));
  g->jitter = _film_edge_slider(self, "jitter", "%", 0, FALSE,
                                _("different position and tilt for every image"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "edge")));
  g->corner = _film_edge_slider(self, "corner", "%", 2, TRUE,
                                _("roundness of the corners"));
  g->softness = _film_edge_slider(self, "softness", "%", 3, TRUE,
                                  _("softness of the edge"));
  g->waviness = _film_edge_slider(self, "waviness", "%", 2, TRUE,
                                  _("slow bends along the edge"));
  g->roughness = _film_edge_slider(self, "roughness", "%", 3, TRUE,
                                   _("small bumps along the edge"));
  g->bow = _film_edge_slider(self, "bow", "%", 2, FALSE,
                             _("bends the sides out, or in below 0"));
  g->variant = dt_bauhaus_slider_from_params(self, "variant");
  gtk_widget_set_tooltip_text(g->variant,
                              _("another random edge and position"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "camera")));
  g->notch = dt_bauhaus_combobox_from_params(self, "notch");
  gtk_widget_set_tooltip_text(g->notch,
                              _("mark some cameras leave on every frame.\n"
                                "turns with the camera on vertical photos"));
  g->notch_position = _film_edge_slider(self, "notch_position", "%", 1, FALSE,
                                        _("moves the notch along its side"));
  g->flare = _film_edge_slider(self, "flare", "%", 2, TRUE,
                               _("the image spreads out at the corners.\n"
                                 "about 0.75% on a real 6x7 frame"));
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
