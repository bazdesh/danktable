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

/* A depth mask as an element of a group: the parts of the picture between two
 * distances.
 *
 * The distances come from an AI model (common/ai/depth.c), which sees the
 * whole picture once and returns how near each pixel is. That map is kept in
 * the image's .dtdata sidecar, on the grid of the uncropped input image, so it
 * survives a later crop or rotation, and every depth mask of the image shares
 * it. The form itself holds the reference to the map and the range picked in
 * the panel. Moving the range does not run the model again.
 *
 * It has no shape to draw on the canvas. Instead the panel can show the map
 * itself there, black to white, with the picked range tinted. */

#include "common/colorspaces.h"
#include "common/darktable.h"
#include "common/debug.h"
#include "common/dtdata.h"
#include "common/mipmap_cache.h"
#include "control/control.h"
#include "control/jobs.h"
#include "develop/blend.h"
#include "develop/blend_gui_internal.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/masks.h"
#include "develop/pixelpipe_hb.h"
#include "imageio/imageio_common.h"
#ifdef HAVE_AI
#include "common/ai/depth.h"
#endif

#include <float.h>
#include <math.h>
#include <string.h>

// ---- the maps in memory ----

// maps are a few MB each; the last ones used are enough
#define DEPTH_CACHE_MAX 4
// how long a map that could not be read is left alone
#define DEPTH_RETRY_US (3 * G_USEC_PER_SEC)

typedef struct _depth_map_t
{
  char entry[DT_DTDATA_ENTRY_LEN];
  dt_imgid_t imgid;
  uint16_t *pixels; // NULL when it could not be read
  int width, height;
  int refs;         // the cache's own one included
  guint generation; // of the sidecars, when it could not be read
  gint64 read_at;
} _depth_map_t;

static GList *_maps = NULL;
G_LOCK_DEFINE_STATIC(maps);

// with the lock held
static void _map_unref(_depth_map_t *m)
{
  if(!m || --m->refs) return;
  dt_free_align(m->pixels);
  g_free(m);
}

static void _map_release(_depth_map_t *m)
{
  G_LOCK(maps);
  _map_unref(m);
  G_UNLOCK(maps);
}

// with the lock held. the caller owns a reference to what it gets
static _depth_map_t *_map_find(const dt_imgid_t imgid, const char *entry)
{
  for(GList *l = _maps; l; l = g_list_next(l))
  {
    _depth_map_t *m = l->data;
    if(m->imgid != imgid || strcmp(m->entry, entry)) continue;
    _maps = g_list_delete_link(_maps, l);
    if(!m->pixels
       && (m->generation != dt_dtdata_generation()
           || g_get_monotonic_time() - m->read_at > DEPTH_RETRY_US))
    {
      _map_unref(m);
      return NULL;
    }
    _maps = g_list_prepend(_maps, m);
    m->refs++;
    return m;
  }
  return NULL;
}

// the map a reference names, to be given back with _map_release(). NULL when
// it is missing or damaged
static _depth_map_t *_map_get(const dt_imgid_t imgid, const dt_dtdata_ref_t *ref)
{
  if(!ref || !ref->entry[0] || !dt_is_valid_imgid(imgid)) return NULL;

  G_LOCK(maps);
  _depth_map_t *m = _map_find(imgid, ref->entry);
  G_UNLOCK(maps);

  if(!m)
  {
    m = g_malloc0(sizeof(_depth_map_t));
    g_strlcpy(m->entry, ref->entry, sizeof(m->entry));
    m->imgid = imgid;
    m->generation = dt_dtdata_generation();
    m->read_at = g_get_monotonic_time();
    float *pixels = dt_dtdata_read_gray(imgid, ref, &m->width, &m->height);
    const size_t n = (size_t)MAX(m->width, 0) * MAX(m->height, 0);
    if(pixels && n) m->pixels = dt_alloc_aligned(n * sizeof(uint16_t));
    if(m->pixels)
      for(size_t k = 0; k < n; k++)
        m->pixels[k] = (uint16_t)(CLIP(pixels[k]) * 65535.0f + 0.5f);
    dt_free_align(pixels);

    G_LOCK(maps);
    m->refs = 2;
    _maps = g_list_prepend(_maps, m);
    while(g_list_length(_maps) > DEPTH_CACHE_MAX)
    {
      GList *last = g_list_last(_maps);
      _map_unref(last->data);
      _maps = g_list_delete_link(_maps, last);
    }
    G_UNLOCK(maps);
  }

  if(m->pixels) return m;
  _map_release(m);
  return NULL;
}

// ---- the range ----

gboolean dt_masks_depth_is_full_range(const float r[4])
{
  return r[1] <= 0.0f && r[2] >= 1.0f;
}

// how much of a pixel at depth v the range takes: all of it between the inner
// two values, fading to nothing at the outer two
static inline float _in_range(const float v, const dt_masks_depth_fade_t *const f)
{
  if(v >= f->r[1] && v <= f->r[2]) return 1.0f;
  const gboolean near = v > f->r[2];
  const float in = near ? f->r[2] : f->r[1], out = near ? f->r[3] : f->r[0];
  // 0 at the inner marker, 1 at the outer one
  const float t = in != out ? CLIP((v - in) / (out - in)) : 1.0f;
  float strong = f->inverted ? t : 1.0f - t;
  if(f->bend > 1.0f)
    strong = 1.0f - powf(1.0f - strong, f->bend);
  else if(f->bend < 1.0f)
    strong = powf(strong, 1.0f / f->bend);
  return f->inverted ? 1.0f - strong : strong;
}

float dt_masks_depth_taken(const dt_masks_depth_fade_t *fade, const float v)
{
  return _in_range(v, fade);
}

// a range with even fades
static dt_masks_depth_fade_t _plain_fade(const float r[4])
{
  return (dt_masks_depth_fade_t){ .r = { r[0], r[1], r[2], r[3] }, .bend = 1.0f };
}

// what is taken at each of the distances a map can hold
static float *_fade_table(const dt_masks_depth_fade_t *const fade)
{
  float *table = dt_alloc_align_float(65536);
  if(table)
    for(int k = 0; k < 65536; k++) table[k] = _in_range(k / 65535.0f, fade);
  return table;
}

static gboolean _same_fade(const dt_masks_depth_fade_t *const a,
                           const dt_masks_depth_fade_t *const b)
{
  return !memcmp(a->r, b->r, sizeof(a->r)) && a->inverted == b->inverted && a->bend == b->bend;
}

// where a point of the input image, given as a fraction of it, sits among the
// map's pixels. FALSE off the image, or for a NaN. mu and mv allow a little
// beyond the edge, where the edge itself is read
static inline gboolean _map_position(const _depth_map_t *const m,
                                     const float u,
                                     const float v,
                                     const float mu,
                                     const float mv,
                                     float *x,
                                     float *y)
{
  if(!(u >= -mu && u <= 1.0f + mu && v >= -mv && v <= 1.0f + mv)) return FALSE;
  *x = CLAMPF(u * m->width - 0.5f, 0.0f, m->width - 1.0f);
  *y = CLAMPF(v * m->height - 0.5f, 0.0f, m->height - 1.0f);
  return TRUE;
}

// how much the five pixels around a position count, falling to nothing 2.5
// pixels away. Wide enough to blend the pixel steps of an almost level edge
static inline void _weights(const float t, float w[5])
{
  float sum = 0.0f;
  for(int k = 0; k < 5; k++)
  {
    const float d = (k - 2 - t) / 2.5f;
    const float a = MAX(0.0f, 1.0f - d * d);
    w[k] = a * a;
    sum += w[k];
  }
  for(int k = 0; k < 5; k++) w[k] /= sum;
}

// the range is applied to the map's own pixels and only its result is
// blended. The other way round, the edge of something near would pass through
// every distance behind it, and show up as an outline in a range back there
//
// `taken` is made by _fade_table(). `step` is how far apart the pixels read are, for a picture smaller than the
// map. `gray` gets the distance itself, for the view
static inline float _sample_range(const _depth_map_t *const m,
                                  const float x,
                                  const float y,
                                  const int step,
                                  const float *const taken,
                                  float *const gray)
{
  float wx[5], wy[5];
  const int cx = (int)(x + 0.5f), cy = (int)(y + 0.5f);
  _weights((x - cx) / step, wx);
  _weights((y - cy) / step, wy);
  float sum = 0.0f, mean = 0.0f;
  for(int j = 0; j < 5; j++)
  {
    const uint16_t *const row =
      m->pixels + (size_t)CLAMP(cy + (j - 2) * step, 0, m->height - 1) * m->width;
    for(int i = 0; i < 5; i++)
    {
      const uint16_t d = row[CLAMP(cx + (i - 2) * step, 0, m->width - 1)];
      const float part = wy[j] * wx[i];
      sum += part * taken[d];
      mean += part * d;
    }
  }
  if(gray) *gray = mean / 65535.0f;
  return CLIP(sum);
}

// the pixels to read for a picture that has `ratio` of the map's pixels to one
// of its own
static inline int _sample_step(const float ratio)
{
  return CLAMP((int)ceilf(ratio / 2.5f), 1, 64);
}

// ---- the form ----

static void _depth_set_form_name(dt_masks_form_t *const form, const size_t nb)
{
  // the prefix must match _kind_name in blend_gui.c, which strips it from the
  // name the row shows
  snprintf(form->name, sizeof(form->name), "%s #%d", _("depth mask"), (int)nb);
}

static GSList *_depth_setup_mouse_actions(const dt_masks_form_t *const form)
{
  // no canvas interaction: it is set up in the panel
  return NULL;
}

static void _depth_get_distance(const float x,
                                const float y,
                                const float as,
                                dt_masks_form_gui_t *const gui,
                                const int index,
                                const int num_points,
                                gboolean *const inside,
                                gboolean *const inside_border,
                                int *const near,
                                gboolean *const inside_source,
                                float *const dist)
{
  // never the closest form to the pointer
  if(inside) *inside = FALSE;
  if(inside_border) *inside_border = FALSE;
  if(near) *near = -1;
  if(inside_source) *inside_source = FALSE;
  if(dist) *dist = FLT_MAX;
}

static int _depth_get_points_border(dt_develop_t *const dev,
                                    dt_masks_form_t *const form,
                                    float **const points,
                                    int *const points_count,
                                    float **const border,
                                    int *const border_count,
                                    const int source,
                                    const dt_iop_module_t *const module)
{
  // no outline
  return 0;
}

static int _depth_range_roi(const dt_iop_module_t *const module,
                            const dt_dev_pixelpipe_iop_t *const piece,
                            const dt_masks_form_t *const form,
                            const dt_masks_depth_fade_t *const fade,
                            const dt_iop_roi_t *const roi,
                            float *const buffer)
{
  const dt_masks_point_depth_t p = *(dt_masks_point_depth_t *)form->points->data;

  _depth_map_t *m = _map_get(piece->pipe->image.id, &p.ref);
  if(!m)
  {
    // left out of its group rather than empty, or an inverted one would
    // apply the module everywhere
    if(dt_pipe_is_export(piece->pipe))
      dt_print(DT_DEBUG_ALWAYS, "[depth mask] %s: the depth map of '%s' is missing"
               " and the mask was left out", piece->pipe->image.filename, form->name);
    return 0;
  }

  const int w = roi->width, h = roi->height;
  const float iscale = 1.0f / roi->scale;
  // positions are worked out on a coarser grid and filled in between, as the
  // other masks do. The map is read for every pixel, so its edges stay clean
  const int grid = CLAMP((10.0f * roi->scale + 2.0f) / 3.0f, 1, 4);
  const int gw = (w + grid - 1) / grid + 1;
  const int gh = (h + grid - 1) / grid + 1;
  float *const points = dt_alloc_align_float((size_t)2 * gw * gh);
  float *const taken = _fade_table(fade);
  if(!points || !taken)
  {
    _map_release(m);
    dt_free_align(points);
    dt_free_align(taken);
    return 0;
  }

  DT_OMP_FOR(collapse(2))
  for(int j = 0; j < gh; j++)
    for(int i = 0; i < gw; i++)
    {
      const size_t k = (size_t)j * gw + i;
      points[k * 2] = (grid * i + roi->x) * iscale;
      points[k * 2 + 1] = (grid * j + roi->y) * iscale;
    }

  if(!dt_dev_distort_backtransform_plus(module->dev, piece->pipe, module->iop_order,
                                        DT_DEV_TRANSFORM_DIR_BACK_INCL, points,
                                        (size_t)gw * gh))
  {
    _map_release(m);
    dt_free_align(points);
    dt_free_align(taken);
    return 0;
  }

  const float wd = piece->pipe->iwidth, ht = piece->pipe->iheight;
  const float mu = grid * iscale / wd, mv = grid * iscale / ht;
  const float norm = 1.0f / (grid * grid);
  const int step = _sample_step(m->width * iscale / wd);

  DT_OMP_FOR()
  for(int j = 0; j < h; j++)
  {
    const int jj = j % grid, mj = j / grid;
    for(int i = 0; i < w; i++)
    {
      const int ii = i % grid, mi = i / grid;
      const float *const a = points + 2 * ((size_t)mj * gw + mi);
      const float *const b = a + 2 * (size_t)gw;
      const float w00 = (grid - ii) * (grid - jj) * norm, w10 = ii * (grid - jj) * norm;
      const float w01 = (grid - ii) * jj * norm, w11 = ii * jj * norm;
      const float x = a[0] * w00 + a[2] * w10 + b[0] * w01 + b[2] * w11;
      const float y = a[1] * w00 + a[3] * w10 + b[1] * w01 + b[3] * w11;
      float mx, my;
      buffer[(size_t)j * w + i] = _map_position(m, x / wd, y / ht, mu, mv, &mx, &my)
        ? _sample_range(m, mx, my, step, taken, NULL)
        : 0.0f;
    }
  }

  _map_release(m);
  dt_free_align(points);
  dt_free_align(taken);
  return 1;
}

// ---- the mask in its group ----

// the first depth mask in use in a group or the groups in it, or `wanted` if
// given, in use or not, and whether it is inverted in the end
static const dt_masks_form_t *_find_depth(GList *forms,
                                          const dt_masks_form_t *grp,
                                          const dt_masks_form_t *wanted,
                                          gboolean *inverted,
                                          const int level)
{
  if(!grp || level > 8) return NULL;
  const gboolean outer = *inverted;
  gboolean own = outer;
  for(const GList *l = grp->points; l; l = g_list_next(l))
  {
    const dt_masks_point_group_t *pt = l->data;
    if(dt_masks_point_is_marker(pt))
    {
      if(!wanted && (pt->state & (DT_MASKS_STATE_OP_DISABLE | DT_MASKS_STATE_DISABLE)))
        return NULL;
      if(pt->state & DT_MASKS_STATE_OP_INVERT) own = !own;
      continue;
    }
    if(!wanted && (pt->state & (DT_MASKS_STATE_HIDDEN | DT_MASKS_STATE_DISABLE))) continue;
    const dt_masks_form_t *form = dt_masks_get_from_id_ext(forms, pt->formid);
    if(!form || form == grp) continue;
    *inverted = (pt->state & DT_MASKS_STATE_INVERSE) ? !own : own;
    if((form->type & DT_MASKS_DEPTH) && form->points
       && (!wanted || form->formid == wanted->formid))
      return form;
    if(form->type & DT_MASKS_GROUP)
    {
      const dt_masks_form_t *found = _find_depth(forms, form, wanted, inverted, level + 1);
      if(found) return found;
    }
  }
  *inverted = outer;
  return NULL;
}

dt_masks_depth_fade_t dt_masks_depth_fade(const dt_iop_module_t *module,
                                          const dt_develop_blend_params_t *params,
                                          GList *forms,
                                          const dt_masks_form_t *grp,
                                          const dt_masks_form_t *form)
{
  const dt_masks_point_depth_t *const p = form->points->data;
  dt_masks_depth_fade_t f = _plain_fade(p->range);
  f.bend = exp2f(2.0f * CLAMP(p->falloff, -1.0f, 1.0f));
  if(!params) return f;
  gboolean inverted = (params->mask_combine & DEVELOP_COMBINE_INV) != 0;
  if(_find_depth(forms, grp, form, &inverted, 0)) f.inverted = inverted;
  if(!(module->flags() & IOP_FLAGS_MASK_SIDES)
     || !(params->mask_combine & DEVELOP_COMBINE_MASK_STRENGTH))
    return f;

  // the shorter fade grows towards the length of the longer one
  const float far = f.r[1] - f.r[0], near = f.r[3] - f.r[2];
  const float more = CLIP(p->extend) * fabsf(far - near);
  if(near < far)
    f.r[3] += more;
  else
    f.r[0] -= more;
  return f;
}

static int _depth_get_mask_roi(const dt_iop_module_t *const module,
                               const dt_dev_pixelpipe_iop_t *const piece,
                               dt_masks_form_t *const form,
                               const dt_iop_roi_t *const roi,
                               float *const buffer,
                               dt_masks_extent_t *const extent)
{
  if(!form->points) return 0;
  const dt_develop_blend_params_t *const d = piece->blendop_data;
  const dt_masks_form_t *grp = d
    ? dt_masks_get_from_id_ext(piece->pipe->forms, dt_develop_blend_mask_group_id(module, d))
    : NULL;
  const dt_masks_depth_fade_t fade =
    dt_masks_depth_fade(module, d, piece->pipe->forms, grp, form);
  return _depth_range_roi(module, piece, form, &fade, roi, buffer);
}

float *dt_masks_depth_in_front(const dt_iop_module_t *module,
                               const dt_dev_pixelpipe_iop_t *piece,
                               const dt_masks_form_t *grp,
                               const gboolean inverted,
                               const dt_iop_roi_t *roi)
{
  gboolean inv = inverted;
  const dt_masks_form_t *form = _find_depth(piece->pipe->forms, grp, NULL, &inv, 0);
  if(!form) return NULL;
  const float *const r = ((dt_masks_point_depth_t *)form->points->data)->range;

  // the distance in the middle of what the mask leaves out
  float middle = 2.0f;
  if(inv)
    middle = 0.5f * (r[1] + r[2]);
  else if(r[1] > 0.0f && r[2] >= 1.0f)
    middle = -1.0f; // only far things are left out: all else is in front
  if(middle > 1.0f) return NULL;

  float *front = dt_alloc_align_float((size_t)roi->width * roi->height);
  if(!front) return NULL;
  const dt_masks_depth_fade_t nearer = _plain_fade((float[4]){ middle, middle, 1.0f, 1.0f });
  if(_depth_range_roi(module, piece, form, &nearer, roi, front)) return front;
  dt_free_align(front);
  return NULL;
}

static int _compare_depth(const void *a, const void *b)
{
  return (int)*(const uint16_t *)a - (int)*(const uint16_t *)b;
}

gboolean dt_masks_depth_pick(const dt_imgid_t imgid,
                             const dt_masks_form_t *form,
                             const dt_pickerbox_t box,
                             float *farthest,
                             float *nearest)
{
  if(!form || !(form->type & DT_MASKS_DEPTH) || !form->points) return FALSE;
  _depth_map_t *m = _map_get(imgid, &((dt_masks_point_depth_t *)form->points->data)->ref);
  if(!m) return FALSE;

  float x0 = 1.0f, y0 = 1.0f, x1 = 0.0f, y1 = 0.0f;
  for(int k = 0; k < 8; k += 2)
  {
    x0 = MIN(x0, box[k]);
    x1 = MAX(x1, box[k]);
    y0 = MIN(y0, box[k + 1]);
    y1 = MAX(y1, box[k + 1]);
  }
  // a click makes a small box. It is meant for what is under the pointer, not for
  // what is next to it too
  const gboolean click =
    MAX((x1 - x0) * m->width, (y1 - y0) * m->height) < 0.045f * MAX(m->width, m->height);
  if(click)
  {
    const float dx = 0.4f * (x1 - x0), dy = 0.4f * (y1 - y0);
    x0 += dx;
    x1 -= dx;
    y0 += dy;
    y1 -= dy;
  }
  // the middles of 32 x 32 fields are plenty
  uint16_t v[32 * 32];
  int n = 0;
  for(int j = 0; j < 32; j++)
    for(int i = 0; i < 32; i++)
    {
      float x, y;
      if(_map_position(m, x0 + (x1 - x0) * (i + 0.5f) / 32, y0 + (y1 - y0) * (j + 0.5f) / 32,
                       0.0f, 0.0f, &x, &y))
        v[n++] = m->pixels[(size_t)(y + 0.5f) * m->width + (size_t)(x + 0.5f)];
    }
  _map_release(m);
  if(n == 0) return FALSE;
  qsort(v, n, sizeof(uint16_t), _compare_depth);
  const int cut = click ? n / 2 : n / 10;
  *farthest = v[cut] / 65535.0f;
  *nearest = v[MAX(cut, n - 1 - cut)] / 65535.0f;
  return TRUE;
}

// ---- the map shown on the canvas ----

// the form whose map the panel asked to see
static dt_mask_id_t _view_formid = INVALID_MASKID;

// the map in view, read as the mask reads it, so that its edges look as they are
// in the mask. Where each pixel of the screen lies in it is kept while the view
// and the geometry stay, so a drag of the range only paints it again. gui thread
// only
#define VIEW_GRID 8 // positions are worked out this far apart

typedef struct _view_place_t
{
  dt_hash_t geometry;
  int x, y, width, height; // on the screen, in its own pixels
  double scale, x0, y0;    // from the preview to there
} _view_place_t;

static struct
{
  char entry[DT_DTDATA_ENTRY_LEN];
  _view_place_t place;
  _depth_map_t *map;
  float *position; // in the map, two a pixel, negative off the picture
  int step;        // see _sample_range()
  // painted for these fades and this polarity
  dt_masks_depth_fade_t fade;
  gboolean inverted;
  cairo_surface_t *surface;
} _view;

void dt_masks_depth_view_set(const dt_mask_id_t formid)
{
  if(_view_formid == formid) return;
  _view_formid = formid;
  dt_control_queue_redraw_center();
}

dt_mask_id_t dt_masks_depth_view_get(void)
{
  return _view_formid;
}

static void _view_clear(void)
{
  if(_view.surface) cairo_surface_destroy(_view.surface);
  dt_free_align(_view.position);
  if(_view.map) _map_release(_view.map);
  memset(&_view, 0, sizeof(_view));
}

void dt_masks_depth_cleanup(void)
{
  _view_clear();
  G_LOCK(maps);
  for(GList *l = _maps; l; l = g_list_next(l)) _map_unref(l->data);
  g_list_free(_maps);
  _maps = NULL;
  G_UNLOCK(maps);
}

// changes with crop, rotation and the like, not with exposure or color
static dt_hash_t _geometry_hash(dt_develop_t *dev)
{
  dt_hash_t hash = DT_INITHASH;
  for(const GList *l = dev->iop; l; l = g_list_next(l))
  {
    const dt_iop_module_t *m = l->data;
    if(!m->enabled || !(m->operation_tags() & IOP_TAG_DISTORT)) continue;
    // the crop is lifted while its module is open
    const gboolean open = m == dev->gui_module;
    hash = dt_hash(hash, &m->iop_order, sizeof(m->iop_order));
    hash = dt_hash(hash, &open, sizeof(open));
    hash = dt_hash(hash, m->params, m->params_size);
  }
  return hash;
}

// where on the screen the picture shows. FALSE when none of it does
static gboolean _view_place(dt_develop_t *dev, cairo_t *cr, _view_place_t *p)
{
  // compared as a whole, padding included
  memset(p, 0, sizeof(*p));
  float wd, ht;
  dt_masks_get_image_size(&wd, &ht, NULL, NULL);
  double left, top, right, bottom, sx = 1.0, sy = 1.0;
  cairo_clip_extents(cr, &left, &top, &right, &bottom);
  left = MAX(left, 0.0);
  top = MAX(top, 0.0);
  right = MIN(right, wd);
  bottom = MIN(bottom, ht);
  if(right <= left || bottom <= top) return FALSE;
  cairo_matrix_t m;
  cairo_get_matrix(cr, &m);
  cairo_surface_get_device_scale(cairo_get_target(cr), &sx, &sy);
  p->geometry = _geometry_hash(dev);
  p->scale = m.xx * sx;
  p->x0 = m.x0 * sx;
  p->y0 = m.y0 * sx;
  p->x = (int)floor(left * p->scale + p->x0);
  p->y = (int)floor(top * p->scale + p->y0);
  p->width = (int)ceil(right * p->scale + p->x0) - p->x;
  p->height = (int)ceil(bottom * p->scale + p->y0) - p->y;
  return p->scale > 0.0 && p->width > 0 && p->height > 0
         && p->width < 32768 && p->height < 32768;
}

static gboolean _view_read(dt_develop_t *dev, cairo_t *cr, const dt_dtdata_ref_t *ref)
{
  _view_place_t p;
  if(!_view_place(dev, cr, &p)) return FALSE;
  if(_view.position && !memcmp(&_view.place, &p, sizeof(p)) && !strcmp(_view.entry, ref->entry))
    return TRUE;

  _view_clear();
  _depth_map_t *m = _map_get(dev->image_storage.id, ref);
  if(!m) return FALSE;
  float wd, ht;
  dt_masks_get_image_size(&wd, &ht, NULL, NULL);
  const int w = p.width, h = p.height;
  const int gw = w / VIEW_GRID + 2, gh = h / VIEW_GRID + 2;
  float *points = dt_alloc_align_float((size_t)2 * gw * gh);
  float *position = dt_alloc_align_float((size_t)2 * w * h);
  gboolean ok = points && position;
  if(ok)
  {
    DT_OMP_FOR(collapse(2))
    for(int y = 0; y < gh; y++)
      for(int x = 0; x < gw; x++)
      {
        const size_t k = (size_t)y * gw + x;
        points[k * 2] = (p.x + x * VIEW_GRID - p.x0) / p.scale;
        points[k * 2 + 1] = (p.y + y * VIEW_GRID - p.y0) / p.scale;
      }
    ok = dt_dev_distort_backtransform_plus(dev, dev->preview_pipe, 0,
                                           DT_DEV_TRANSFORM_DIR_ALL, points,
                                           (size_t)gw * gh);
  }
  const float iw = dev->preview_pipe->iwidth, ih = dev->preview_pipe->iheight;
  if(ok && iw > 0 && ih > 0)
  {
    DT_OMP_FOR()
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++)
      {
        float *const out = position + 2 * ((size_t)y * w + x);
        out[0] = out[1] = -1.0f;
        // off the picture, on the last pixels around it
        const double px = (p.x + x + 0.5 - p.x0) / p.scale;
        const double py = (p.y + y + 0.5 - p.y0) / p.scale;
        if(px < 0.0 || py < 0.0 || px >= wd || py >= ht) continue;
        const float *const a = points + 2 * ((size_t)(y / VIEW_GRID) * gw + x / VIEW_GRID);
        const float *const b = a + 2 * (size_t)gw;
        const float fx = (x % VIEW_GRID + 0.5f) / VIEW_GRID;
        const float fy = (y % VIEW_GRID + 0.5f) / VIEW_GRID;
        const float u = (a[0] * (1.0f - fx) + a[2] * fx) * (1.0f - fy)
                        + (b[0] * (1.0f - fx) + b[2] * fx) * fy;
        const float v = (a[1] * (1.0f - fx) + a[3] * fx) * (1.0f - fy)
                        + (b[1] * (1.0f - fx) + b[3] * fx) * fy;
        _map_position(m, u / iw, v / ih, 0.0f, 0.0f, &out[0], &out[1]);
      }
    _view.position = position;
    _view.map = m;
    _view.step = _sample_step(m->width / (iw * p.scale));
    _view.place = p;
    g_strlcpy(_view.entry, ref->entry, sizeof(_view.entry));
    position = NULL;
    m = NULL;
  }
  dt_free_align(points);
  dt_free_align(position);
  if(m) _map_release(m);
  return _view.position != NULL;
}

// black (far) to white (near), with what the range takes tinted yellow, as
// darktable shows masks. The full range takes everything: no tint then,
// inverted or not. An inverted mask has the rest tinted
static void _view_paint(const dt_masks_depth_fade_t *const fade, const gboolean inverted)
{
  if(_view.surface && _view.inverted == inverted
     && _same_fade(&_view.fade, fade))
    return;
  const int width = _view.place.width, height = _view.place.height;
  if(!_view.surface)
    _view.surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  if(cairo_surface_status(_view.surface) != CAIRO_STATUS_SUCCESS) return;
  float *const taken = _fade_table(fade);
  if(!taken) return;
  _view.fade = *fade;
  _view.inverted = inverted;
  cairo_surface_flush(_view.surface);
  unsigned char *const data = cairo_image_surface_get_data(_view.surface);
  const int stride = cairo_image_surface_get_stride(_view.surface);
  const gboolean full = dt_masks_depth_is_full_range(fade->r);
  const _depth_map_t *const m = _view.map;
  const float *const position = _view.position;
  const int step = _view.step;

  DT_OMP_FOR()
  for(int y = 0; y < height; y++)
  {
    unsigned char *const row = data + (size_t)y * stride;
    for(int x = 0; x < width; x++)
    {
      const float *const at = position + 2 * ((size_t)y * width + x);
      float gray = 0.0f, tint = 0.0f, alpha = 0.0f;
      if(at[0] >= 0.0f)
      {
        const float in = _sample_range(m, at[0], at[1], step, taken, &gray);
        tint = full ? 0.0f : 0.6f * (inverted ? 1.0f - in : in);
        gray *= 1.0f - tint;
        alpha = 1.0f;
      }
      row[x * 4 + 0] = (unsigned char)(255.0f * gray + 0.5f);                  // B
      row[x * 4 + 1] = (unsigned char)(255.0f * (gray + 0.85f * tint) + 0.5f); // G
      row[x * 4 + 2] = (unsigned char)(255.0f * (gray + tint) + 0.5f);         // R
      row[x * 4 + 3] = (unsigned char)(255.0f * alpha);
    }
  }
  dt_free_align(taken);
  cairo_surface_mark_dirty(_view.surface);
}

void dt_masks_depth_view_expose(dt_iop_module_t *module, cairo_t *cr)
{
  if(!dt_is_valid_maskid(_view_formid) || !module || !module->blend_data) return;
  const dt_iop_gui_blend_data_t *bd = module->blend_data;
  if(bd->panel_selected_formid != _view_formid) return;
  dt_develop_t *dev = darktable.develop;
  const dt_masks_form_t *form = dt_masks_get_from_id(dev, _view_formid);
  if(!form || !(form->type & DT_MASKS_DEPTH) || !form->points) return;
  const dt_masks_point_depth_t *p = form->points->data;
  if(!_view_read(dev, cr, &p->ref)) return;
  dt_masks_form_t *grp = dt_masks_gui_module_mask_group(module);
  const dt_masks_point_group_t *pt = grp ? dt_masks_gui_group_point(grp, _view_formid) : NULL;
  const dt_masks_depth_fade_t fade =
    dt_masks_depth_fade(module, module->blend_params, dev->forms, grp, form);
  _view_paint(&fade, pt && (pt->state & DT_MASKS_STATE_INVERSE));

  // pixel for pixel, whatever the scale of the canvas
  double sx = 1.0, sy = 1.0;
  cairo_surface_get_device_scale(cairo_get_target(cr), &sx, &sy);
  cairo_surface_set_device_scale(_view.surface, sx, sy);
  cairo_save(cr);
  cairo_identity_matrix(cr);
  cairo_set_source_surface(cr, _view.surface, _view.place.x / sx, _view.place.y / sy);
  cairo_paint(cr);
  cairo_restore(cr);
}

// the group calls this for every member: nothing to draw, the map is shown
// by dt_masks_depth_view_expose()
static void _depth_post_expose(cairo_t *const cr,
                               const float zoom_scale,
                               dt_masks_form_gui_t *const gui,
                               const int index,
                               const int num_points)
{
}

const dt_masks_functions_t dt_masks_functions_depth = {
  .point_struct_size = sizeof(struct dt_masks_point_depth_t),
  .sanitize_config = NULL,
  .setup_mouse_actions = _depth_setup_mouse_actions,
  .set_form_name = _depth_set_form_name,
  .set_hint_message = NULL,
  .modify_property = NULL,
  .duplicate_points = dt_masks_pixel_duplicate_points,
  .initial_source_pos = NULL,
  .get_distance = _depth_get_distance,
  .get_points = NULL,
  .get_points_border = _depth_get_points_border,
  .get_mask = NULL,
  .get_mask_roi = _depth_get_mask_roi,
  .get_area = NULL,
  .get_source_area = NULL,
  .mouse_moved = NULL,
  .mouse_scrolled = NULL,
  .button_pressed = NULL,
  .button_released = NULL,
  .post_expose = _depth_post_expose
};

// ---- making a map: only where AI is compiled in ----

#ifdef HAVE_AI

typedef struct _depth_job_t
{
  dt_imgid_t imgid;
  int32_t history_end;
  dt_iop_module_t *module;
  // the instance the mask is made in, found again in the job's own copy of
  // the edit
  dt_dev_operation_t op;
  int multi_priority;
  dt_masks_depth_ready_t ready;
  dt_dtdata_ref_t ref;
  gboolean ok;
} _depth_job_t;

// one at a time: a second one would only compete for the same card
static gint _busy = FALSE;

gboolean dt_masks_depth_available(void)
{
  return dt_depth_available();
}

// the model is shown the picture as edited, but whole and without anything
// added around it: a map of a crop would miss the rest once the crop is
// opened again, and a frame is no part of the scene
static gboolean _hide_from_model(const dt_iop_module_t *m)
{
  static const char *const keep[] = { "rawprepare", "flip", "rotatepixels", "scalepixels" };
  static const char *const drop[] = { "watermark", "overlay", "filmgate", "filmdust", "filmholder",
                                      "vignette" };
  for(size_t i = 0; i < G_N_ELEMENTS(drop); i++)
    if(dt_iop_module_is(m, drop[i])) return TRUE;
  for(size_t i = 0; i < G_N_ELEMENTS(keep); i++)
    if(dt_iop_module_is(m, keep[i])) return FALSE;
  return (m->operation_tags() & IOP_TAG_DISTORT) != 0;
}

// the map brought back to the grid of the input image, through the pipe the
// picture was rendered with
static float *_to_input(dt_develop_t *dev,
                        dt_dev_pixelpipe_t *pipe,
                        const float *const map,
                        const int mw,
                        const int mh,
                        int *width,
                        int *height)
{
  const float iw = pipe->iwidth, ih = pipe->iheight;
  const float wd = pipe->processed_width, ht = pipe->processed_height;
  if(iw <= 0.0f || ih <= 0.0f || wd <= 0.0f || ht <= 0.0f) return NULL;
  const float density = fminf(1.0f, fmaxf(mw / wd, mh / ht));
  const int w = MAX(1, (int)ceilf(iw * density)), h = MAX(1, (int)ceilf(ih * density));
  const size_t n = (size_t)w * h;
  float *points = dt_alloc_align_float(2 * n);
  float *out = dt_alloc_align_float(n);
  if(points && out)
  {
    DT_OMP_FOR(collapse(2))
    for(int y = 0; y < h; y++)
      for(int x = 0; x < w; x++)
      {
        const size_t k = (size_t)y * w + x;
        points[k * 2] = (x + 0.5f) * iw / w;
        points[k * 2 + 1] = (y + 0.5f) * ih / h;
      }
    if(dt_dev_distort_transform_plus(dev, pipe, 0, DT_DEV_TRANSFORM_DIR_ALL, points, n))
    {
      DT_OMP_FOR()
      for(size_t k = 0; k < n; k++)
      {
        // the nearest pixel: blending would put fades back into the edges
        const int x = CLAMP((int)(points[k * 2] * mw / wd), 0, mw - 1);
        const int y = CLAMP((int)(points[k * 2 + 1] * mh / ht), 0, mh - 1);
        // 12 bits are plenty, and pack much smaller than 16
        out[k] = roundf(map[(size_t)y * mw + x] * 4095.0f) / 4095.0f;
      }
      *width = w;
      *height = h;
      dt_free_align(points);
      return out;
    }
  }
  dt_free_align(points);
  dt_free_align(out);
  return NULL;
}

// the model sees what goes into the module the mask is made in: that module
// and everything after it are left out, or a blur, a glow or a film's grain
// and halation would end up in the map of its own mask. Only what turns the
// picture into RGB for the model stays on
static gboolean _after_job_module(const dt_iop_module_t *const m, const int cut)
{
  static const char *const output[] = { "rawprepare", "demosaic", "colorin", "colorout",
                                        "gamma", "finalscale" };
  if(m->iop_order < cut) return FALSE;
  for(size_t i = 0; i < G_N_ELEMENTS(output); i++)
    if(dt_iop_module_is(m, output[i])) return FALSE;
  return TRUE;
}

// render the picture, run the model on it and store the map in the sidecar
static gboolean _make_map(_depth_job_t *j)
{
  dt_develop_t dev;
  dt_dev_init(&dev, FALSE);
  dt_dev_load_image(&dev, j->imgid);
  // the darkroom may be ahead of the database
  if(j->history_end > dev.history_end) dev.history_end = j->history_end;
  // the job's own copy of the module the mask is made in
  int cut = INT_MAX;
  for(GList *l = dev.iop; l; l = g_list_next(l))
  {
    const dt_iop_module_t *m = l->data;
    if(j->op[0] && dt_iop_module_is(m, j->op) && m->multi_priority == j->multi_priority)
      cut = m->iop_order;
  }
  for(GList *l = dev.iop; l; l = g_list_next(l))
  {
    dt_iop_module_t *m = l->data;
    if(_hide_from_model(m) || _after_job_module(m, cut)) m->enabled = m->default_enabled = FALSE;
  }
  for(GList *l = dev.history; l; l = g_list_next(l))
  {
    dt_dev_history_item_t *hist = l->data;
    if(hist->module && (_hide_from_model(hist->module) || _after_job_module(hist->module, cut)))
      hist->enabled = FALSE;
  }

  gboolean ok = FALSE;
  dt_mipmap_buffer_t buf;
  dt_mipmap_cache_get(&buf, j->imgid, DT_MIPMAP_FULL, DT_MIPMAP_BLOCKING, 'r');
  dt_dev_pixelpipe_t pipe;
  if(buf.buf && buf.width && buf.height
     && dt_dev_pixelpipe_init_export(&pipe, dev.image_storage.width, dev.image_storage.height,
                                     IMAGEIO_RGB | IMAGEIO_INT8, FALSE))
  {
    dt_dev_pixelpipe_set_icc(&pipe, DT_COLORSPACE_SRGB, NULL, DT_INTENT_PERCEPTUAL);
    dt_dev_pixelpipe_set_input(&pipe, &dev, (float *)buf.buf, buf.width, buf.height, buf.iscale);
    dt_dev_pixelpipe_create_nodes(&pipe, &dev);
    dt_dev_pixelpipe_synch_all(&pipe, &dev);
    dt_dev_pixelpipe_get_dimensions(&pipe, &dev, pipe.iwidth, pipe.iheight,
                                    &pipe.processed_width, &pipe.processed_height);

    const int pw = pipe.processed_width, ph = pipe.processed_height;
    const double scale = pw > 0 && ph > 0
      ? fmin(1.0, (double)DT_MASKS_PIXEL_MAX_STORED / MAX(pw, ph)) : 0.0;
    const int w = (int)(pw * scale), h = (int)(ph * scale);
    uint8_t *rgb = NULL;
    if(w > 0 && h > 0)
    {
      dt_dev_pixelpipe_process_no_gamma(&pipe, &dev, 0, 0, w, h, scale);
      const float *const in = (const float *)pipe.backbuf;
      rgb = in ? g_try_malloc((size_t)w * h * 3) : NULL;
      if(rgb)
      {
        DT_OMP_FOR()
        for(size_t k = 0; k < (size_t)w * h; k++)
          for(int c = 0; c < 3; c++)
            rgb[k * 3 + c] = (uint8_t)(CLIP(in[k * 4 + c]) * 255.0f + 0.5f);
      }
    }
    dt_print(DT_DEBUG_AI, "[depth mask] picture rendered at %dx%d%s", w, h,
             rgb ? "" : ": failed");

    int sw = 0, sh = 0;
    char producer[DT_DTDATA_PRODUCER_LEN] = { 0 };
    float *map = rgb ? dt_depth_run(rgb, w, h, producer, sizeof(producer)) : NULL;
    float *stored = map ? _to_input(&dev, &pipe, map, w, h, &sw, &sh) : NULL;
    ok = stored
         && dt_dtdata_write_gray(j->imgid, DT_DTDATA_KIND_DEPTH, DT_DTDATA_ORIGIN_REGENERABLE,
                                 producer, stored, sw, sh, 16, &j->ref);
    dt_free_align(stored);
    g_free(map);
    g_free(rgb);
    dt_dev_pixelpipe_cleanup(&pipe);
  }
  dt_mipmap_cache_release(&buf);
  dt_dev_cleanup(&dev);
  return ok;
}

// back on the gui thread. The image or the module can be gone by now: the map
// is then left unused, and the sidecar's cleanup removes it
static gboolean _map_ready(gpointer data)
{
  _depth_job_t *j = data;
  g_atomic_int_set(&_busy, FALSE);
  dt_develop_t *dev = darktable.develop;
  if(!j->ok)
    dt_control_log(_("the depth of the picture could not be worked out"));
  else if(dev && dev->gui_attached && dev->image_storage.id == j->imgid
          && g_list_find(dev->iop, j->module))
    j->ready(j->module, &j->ref);
  g_free(j);
  return G_SOURCE_REMOVE;
}

static int32_t _depth_job_run(dt_job_t *job)
{
  _depth_job_t *j = dt_control_job_get_params(job);
  j->ok = _make_map(j);
  // the job system frees its own
  _depth_job_t *result = g_malloc(sizeof(_depth_job_t));
  *result = *j;
  g_idle_add(_map_ready, result);
  return 0;
}

gboolean dt_masks_depth_request(dt_iop_module_t *module, dt_masks_depth_ready_t ready)
{
  dt_develop_t *dev = darktable.develop;
  if(!dt_masks_depth_available())
  {
    dt_control_log(_("no depth model is installed. see preferences > AI"));
    return FALSE;
  }
  if(!dt_dtdata_enabled())
  {
    dt_control_log(_("depth masks need sidecar files, allow them in the preferences"));
    return FALSE;
  }
  if(!g_atomic_int_compare_and_exchange(&_busy, FALSE, TRUE))
  {
    dt_control_log(_("still working on the depth of the picture"));
    return FALSE;
  }

  _depth_job_t *j = g_malloc0(sizeof(_depth_job_t));
  j->imgid = dev->image_storage.id;
  j->history_end = dev->history_end;
  j->module = module;
  if(module)
  {
    g_strlcpy(j->op, module->op, sizeof(j->op));
    j->multi_priority = module->multi_priority;
  }
  j->ready = ready;
  dt_job_t *job = dt_control_job_create(&_depth_job_run, "depth map");
  if(!job)
  {
    g_free(j);
    g_atomic_int_set(&_busy, FALSE);
    return FALSE;
  }
  dt_control_job_set_params_with_size(job, j, sizeof(*j), g_free);
  dt_control_job_add_progress(job, _("working out the depth of the picture"), FALSE);
  dt_control_add_job(DT_JOB_QUEUE_USER_BG, job);
  return TRUE;
}

#endif // HAVE_AI

// the map another depth mask of this image already uses, if it can be read
gboolean dt_masks_depth_find_map(const dt_develop_t *dev, dt_dtdata_ref_t *ref)
{
  for(const GList *l = dev->forms; l; l = g_list_next(l))
  {
    const dt_masks_form_t *f = l->data;
    if(!(f->type & DT_MASKS_DEPTH) || !f->points) continue;
    const dt_masks_point_depth_t *p = f->points->data;
    _depth_map_t *m = _map_get(dev->image_storage.id, &p->ref);
    if(!m) continue;
    _map_release(m);
    *ref = p->ref;
    return TRUE;
  }
  return FALSE;
}

gboolean dt_masks_depth_readable(const dt_imgid_t imgid, const dt_masks_form_t *form)
{
  if(!form || !(form->type & DT_MASKS_DEPTH) || !form->points) return FALSE;
  _depth_map_t *m = _map_get(imgid, &((dt_masks_point_depth_t *)form->points->data)->ref);
  if(m) _map_release(m);
  return m != NULL;
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
