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
#include "common/imagebuf.h"
#include "common/math.h"
#include "common/opencl.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"
#include "develop/tiling.h"
#include "gui/gtk.h"
#include "iop/iop_api.h"

#include <gtk/gtk.h>
#include <stdlib.h>

// Moire is false color in patterns too fine for the sensor, like fabric or
// tiles. It comes in bands. Over an area larger than a band the false colors
// cancel out and what is left is the real color.
//
// So every pixel keeps its brightness and gets the mean color of its
// surroundings. To not mix the colors of different things, only surroundings
// with about the same color and brightness count. What the same color is gets
// decided on a blurred picture, where the bands are gone, and once more on the
// result of that, where the edges between things are sharp again.
//
// Colors that are far off from their surroundings are no moire, but something
// real and small. They stay.
//
// The surroundings are looked at in cells of some pixels. The cells stay at
// the same place in the photo, so any view of it gives the same result.

DT_MODULE_INTROSPECTION(1, dt_iop_moire_params_t)

typedef struct dt_iop_moire_params_t
{
  float strength; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "strength"
  float size;     // $MIN: 8.0 $MAX: 200.0 $DEFAULT: 32.0 $DESCRIPTION: "size"
  float edges;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "keep edges"
} dt_iop_moire_params_t;

typedef dt_iop_moire_params_t dt_iop_moire_data_t;

typedef struct dt_iop_moire_gui_data_t
{
  GtkWidget *strength, *size, *edges;
} dt_iop_moire_gui_data_t;

typedef struct dt_iop_moire_global_data_t
{
  int kernel_shrink;
  int kernel_blur;
  int kernel_guide;
  int kernel_average;
  int kernel_blur_image;
  int kernel_apply;
} dt_iop_moire_global_data_t;

#define MOIRE_CELLS 6.0f     // cells per size
#define MOIRE_ROUNDS 2
#define MOIRE_WEIGHTS 13     // for the widest blur, that of the first guide
#define MOIRE_FINE 3         // radius of the slight blur of the picture
#define MOIRE_FLOOR 5e-4f    // colors darker than this say little

const char *name()
{
  return _("moire removal");
}

const char *aliases()
{
  return _("moiré|false color|fabric|pattern|color noise");
}

const char **description(dt_iop_module_t *self)
{
  return dt_iop_set_description
    (self,
     _("remove false colors from fine patterns like fabric or tiles"),
     _("corrective"), _("linear, raw, scene-referred"), _("linear, raw"),
     _("linear, raw, scene-referred"));
}

int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_SUPPORTS_BLENDING | IOP_FLAGS_ALLOW_TILING;
}

int default_group()
{
  return IOP_GROUP_CORRECT | IOP_GROUP_TECHNICAL;
}

dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

void commit_params(dt_iop_module_t *self,
                   dt_iop_params_t *p1,
                   dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  memcpy(piece->data, p1, self->params_size);
}

typedef struct dt_moire_t
{
  int cell;              // pixels per cell
  int width, height;     // in cells
  int ox, oy;            // pixels missing in the first cell
  int reach;             // how far the surroundings go, in cells
  float far;
  float edge_color, edge_light;
  float allowed;         // how far off a false color can be
  int wide_radius, slight_radius, fine_radius;
  float wide[MOIRE_WEIGHTS + 1];
  float slight[MOIRE_WEIGHTS + 1];
  float fine[MOIRE_FINE + 1];
} dt_moire_t;

static int _gauss(float *const w, const int most, const float sigma)
{
  const int radius = sigma < 0.3f ? 0 : MIN(most, (int)ceilf(2.5f * sigma));
  float sum = 0.0f;
  for(int k = 0; k <= most; k++)
  {
    w[k] = k > radius ? 0.0f : k ? expf(-0.5f * sqrf(k / sigma)) : 1.0f;
    sum += k ? 2.0f * w[k] : w[k];
  }
  for(int k = 0; k <= most; k++) w[k] /= sum;
  return radius;
}

// size of the bands in pixels of this view
static float _size(const dt_iop_moire_data_t *const d,
                   const dt_dev_pixelpipe_iop_t *const piece,
                   const float scale)
{
  return d->size * scale / piece->iscale;
}

static dt_moire_t _prepare(const dt_iop_moire_data_t *const d,
                           const dt_dev_pixelpipe_iop_t *const piece,
                           const dt_iop_roi_t *const roi)
{
  const float size = _size(d, piece, roi->scale);
  dt_moire_t m;
  m.cell = MAX(1, (int)ceilf(size / MOIRE_CELLS));
  m.ox = roi->x % m.cell;
  m.oy = roi->y % m.cell;
  m.width = (roi->width + m.ox + m.cell - 1) / m.cell;
  m.height = (roi->height + m.oy + m.cell - 1) / m.cell;

  const float cells = size / m.cell;
  m.reach = MAX(1, (int)ceilf(1.5f * cells));
  m.far = -0.5f / sqrf(MAX(0.3f, 0.7f * cells));
  const float edge = 0.1f * powf(4.0f, 1.0f - 2.0f * d->edges);
  m.edge_color = -0.5f / sqrf(edge);
  m.edge_light = -0.5f / sqrf(2.5f * edge);
  m.allowed = 2.0f * sqrf(d->strength);
  m.wide_radius = _gauss(m.wide, MOIRE_WEIGHTS, 0.5f * cells);
  m.slight_radius = _gauss(m.slight, MOIRE_WEIGHTS, 0.2f * cells);
  m.fine_radius = _gauss(m.fine, MOIRE_FINE, 1.2f * roi->scale / piece->iscale);
  return m;
}

// how far the result of a pixel depends on others
static int _extent(const dt_iop_moire_data_t *const d,
                   const dt_dev_pixelpipe_iop_t *const piece,
                   const float scale)
{
  const dt_iop_roi_t roi = { .scale = scale };
  const dt_moire_t m = _prepare(d, piece, &roi);
  return m.cell * (MOIRE_ROUNDS * m.reach + m.wide_radius + 2) + MOIRE_FINE;
}

void distort_mask(dt_iop_module_t *self,
                  dt_dev_pixelpipe_iop_t *piece,
                  const float *const in,
                  float *const out,
                  const dt_iop_roi_t *const roi_in,
                  const dt_iop_roi_t *const roi_out)
{
  dt_iop_copy_image_roi(out, in, 1, roi_in, roi_out);
}

void modify_roi_in(dt_iop_module_t *self,
                   dt_dev_pixelpipe_iop_t *piece,
                   const dt_iop_roi_t *roi_out,
                   dt_iop_roi_t *roi_in)
{
  *roi_in = *roi_out;
  const dt_iop_moire_data_t *const d = piece->data;
  if(!d) return;

  // the surroundings outside of the view count too
  const int pad = _extent(d, piece, roi_out->scale);
  const int width = (int)roundf(piece->buf_in.width * roi_out->scale);
  const int height = (int)roundf(piece->buf_in.height * roi_out->scale);
  // even, as demosaicing gives slightly different results from odd pixels
  const int x0 = MAX(roi_out->x - pad, 0) & ~1;
  const int y0 = MAX(roi_out->y - pad, 0) & ~1;
  const int x1 = MAX(MIN(roi_out->x + roi_out->width + pad, width), roi_out->x + roi_out->width);
  const int y1 = MAX(MIN(roi_out->y + roi_out->height + pad, height), roi_out->y + roi_out->height);
  roi_in->x = x0;
  roi_in->y = y0;
  roi_in->width = x1 - x0;
  roi_in->height = y1 - y0;
}

void tiling_callback(dt_iop_module_t *self,
                     dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in,
                     const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  // in, out, two for the slight blur and four with a value per cell
  const dt_moire_t m = _prepare(piece->data, piece, roi_in);
  tiling->factor = 4.0f + 4.0f / sqrf(m.cell);
  tiling->maxbuf = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = _extent(piece->data, piece, roi_in->scale);
  tiling->align = 1;
}

static inline float _luma(const float *const px)
{
  return 0.25f * px[0] + 0.5f * px[1] + 0.25f * px[2];
}

// brightness and color of a pixel, in a way that differences can be compared
static inline void _describe(float *const out,
                             const float *const px)
{
  const float r = logf(fmaxf(0.0f, px[0]) + MOIRE_FLOOR);
  const float g = logf(fmaxf(0.0f, px[1]) + MOIRE_FLOOR);
  const float b = logf(fmaxf(0.0f, px[2]) + MOIRE_FLOOR);
  out[0] = logf(fmaxf(0.0f, _luma(px)) + MOIRE_FLOOR);
  out[1] = r - g;
  out[2] = b - g;
  out[3] = 0.0f;
}

// mean color of each cell
static void _shrink(float *const restrict cells,
                    const float *const restrict in,
                    const dt_moire_t *const m,
                    const int width,
                    const int height)
{
  DT_OMP_FOR()
  for(int cy = 0; cy < m->height; cy++)
  {
    const int y0 = MAX(0, cy * m->cell - m->oy);
    const int y1 = MIN(height, (cy + 1) * m->cell - m->oy);
    for(int cx = 0; cx < m->width; cx++)
    {
      const int x0 = MAX(0, cx * m->cell - m->ox);
      const int x1 = MIN(width, (cx + 1) * m->cell - m->ox);
      dt_aligned_pixel_t sum = { 0.0f, 0.0f, 0.0f, 0.0f };
      for(int y = y0; y < y1; y++)
      {
        for(int x = x0; x < x1; x++)
        {
          const float *const px = in + (size_t)4 * ((size_t)y * width + x);
          for_each_channel(c) sum[c] += fmaxf(0.0f, px[c]);
        }
      }
      const float norm = 1.0f / ((y1 - y0) * (x1 - x0));
      float *const cell = cells + (size_t)4 * ((size_t)cy * m->width + cx);
      for_three_channels(c) cell[c] = norm * sum[c];
      cell[3] = 0.0f;
    }
  }
}

static void _blur(float *const restrict out,
                  const float *const restrict in,
                  float *const restrict tmp,
                  const int width,
                  const int height,
                  const float *const weight,
                  const int radius)
{
  for(int pass = 0; pass < 2; pass++)
  {
    const float *const src = pass ? tmp : in;
    float *const dst = pass ? out : tmp;
    const int dx = pass ? 0 : 1;
    const int dy = pass ? 1 : 0;
    DT_OMP_FOR()
    for(int y = 0; y < height; y++)
    {
      for(int x = 0; x < width; x++)
      {
        dt_aligned_pixel_t sum = { 0.0f, 0.0f, 0.0f, 0.0f };
        for(int k = -radius; k <= radius; k++)
        {
          const size_t i = CLAMPS(x + k * dx, 0, width - 1);
          const size_t j = CLAMPS(y + k * dy, 0, height - 1);
          const float *const px = src + 4 * (j * width + i);
          for_each_channel(c) sum[c] += weight[abs(k)] * px[c];
        }
        float *const px = dst + 4 * ((size_t)y * width + x);
        for_each_channel(c) px[c] = sum[c];
      }
    }
  }
}

// mean color of the surroundings, for a brightness of 1
static void _average(float *const restrict out,
                     const float *const restrict cells,
                     const float *const restrict guide,
                     const dt_moire_t *const m)
{
  const int w = m->width;
  const int h = m->height;
  DT_OMP_FOR()
  for(int y = 0; y < h; y++)
  {
    for(int x = 0; x < w; x++)
    {
      const size_t k = 4 * ((size_t)y * w + x);
      const float *const here = guide + k;
      dt_aligned_pixel_t sum = { 0.0f, 0.0f, 0.0f, 0.0f };
      for(int dy = -m->reach; dy <= m->reach; dy++)
      {
        if(y + dy < 0 || y + dy >= h) continue;
        for(int dx = -m->reach; dx <= m->reach; dx++)
        {
          const int dist = dx * dx + dy * dy;
          if(dist > m->reach * m->reach || x + dx < 0 || x + dx >= w) continue;
          const size_t n = 4 * ((size_t)(y + dy) * w + x + dx);
          const float weight = dt_fast_expf
            (fmaxf(-80.0f, m->far * dist
                           + m->edge_light * sqrf(guide[n] - here[0])
                           + m->edge_color * (sqrf(guide[n + 1] - here[1]) + sqrf(guide[n + 2] - here[2]))));
          for_each_channel(c) sum[c] += weight * cells[n + c];
        }
      }
      const float luma = _luma(sum);
      for_each_channel(c) out[k + c] = luma > 0.0f ? sum[c] / luma : 1.0f;
    }
  }
}

// the cells at one pixel, going smoothly from one to the next
static inline void _read_cells(dt_aligned_pixel_t out,
                               const float *const restrict cells,
                               const dt_moire_t *const m,
                               const int row,
                               const int col)
{
  const float fy = (row + m->oy + 0.5f) / m->cell - 0.5f;
  const float fx = (col + m->ox + 0.5f) / m->cell - 0.5f;
  const int y0 = CLAMPS((int)floorf(fy), 0, m->height - 1);
  const int x0 = CLAMPS((int)floorf(fx), 0, m->width - 1);
  const int y1 = MIN(y0 + 1, m->height - 1);
  const int x1 = MIN(x0 + 1, m->width - 1);
  const float ty = CLIP(fy - y0);
  const float tx = CLIP(fx - x0);
  const float *const c00 = cells + 4 * ((size_t)y0 * m->width + x0);
  const float *const c01 = cells + 4 * ((size_t)y0 * m->width + x1);
  const float *const c10 = cells + 4 * ((size_t)y1 * m->width + x0);
  const float *const c11 = cells + 4 * ((size_t)y1 * m->width + x1);
  for_each_channel(c)
    out[c] = (1.0f - ty) * ((1.0f - tx) * c00[c] + tx * c01[c]) + ty * ((1.0f - tx) * c10[c] + tx * c11[c]);
}

void process(dt_iop_module_t *self,
             dt_dev_pixelpipe_iop_t *piece,
             const void *const restrict ivoid,
             void *const restrict ovoid,
             const dt_iop_roi_t *const roi_in,
             const dt_iop_roi_t *const roi_out)
{
  if(!dt_iop_have_required_input_format(4, self, piece->colors, ivoid, ovoid, roi_in, roi_out))
    return;

  const dt_iop_moire_data_t *const d = piece->data;
  const float *const restrict in = DT_IS_ALIGNED((const float *)ivoid);
  float *const restrict out = DT_IS_ALIGNED((float *)ovoid);
  dt_iop_copy_image_roi(out, in, 4, roi_in, roi_out);
  if(d->strength <= 0.0f) return;

  const int width = roi_in->width;
  const int height = roi_in->height;
  const dt_moire_t m = _prepare(d, piece, roi_in);
  const size_t ncells = (size_t)4 * m.width * m.height;

  float *const fine = dt_iop_image_alloc(width, height, 4);
  float *const tmp = dt_iop_image_alloc(width, height, 4);
  float *const cells = dt_alloc_align_float(ncells);
  float *const slight = dt_alloc_align_float(ncells);
  float *const color = dt_alloc_align_float(ncells);
  float *const guide = dt_alloc_align_float(ncells);
  if(!fine || !tmp || !cells || !slight || !color || !guide)
  {
    dt_print(DT_DEBUG_ALWAYS, "[moire] out of memory");
    goto finish;
  }

  _shrink(cells, in, &m, width, height);
  _blur(slight, cells, tmp, m.width, m.height, m.slight, m.slight_radius);
  _blur(color, cells, tmp, m.width, m.height, m.wide, m.wide_radius);

  for(int round = 0; round < MOIRE_ROUNDS; round++)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < ncells; k += 4)
    {
      dt_aligned_pixel_t light, px;
      _describe(light, slight + k);
      // same brightness as the cell, for the same floor
      const float norm = round ? _luma(slight + k) : 1.0f;
      for_each_channel(c) px[c] = norm * color[k + c];
      _describe(guide + k, px);
      guide[k] = light[0];
    }
    _average(color, cells, guide, &m);
  }

  _blur(fine, in, tmp, width, height, m.fine, m.fine_radius);

  const int ox = roi_out->x - roi_in->x;
  const int oy = roi_out->y - roi_in->y;
  DT_OMP_FOR()
  for(int row = 0; row < roi_out->height; row++)
  {
    for(int col = 0; col < roi_out->width; col++)
    {
      const float *const px = fine + 4 * ((size_t)(row + oy) * width + col + ox);
      dt_aligned_pixel_t mean, real, is, should;
      _read_cells(mean, color, &m, row + oy, col + ox);
      const float light = fmaxf(0.0f, _luma(px));
      for_each_channel(c) real[c] = light * mean[c];
      _describe(is, px);
      _describe(should, real);
      const float off = sqrtf(sqrf(is[1] - should[1]) + sqrf(is[2] - should[2]));
      const float t = CLIP(off / m.allowed - 1.0f);
      const float amount = 1.0f - t * t * (3.0f - 2.0f * t);
      float *const o = out + 4 * ((size_t)row * roi_out->width + col);
      const float luma = _luma(o);
      for_three_channels(c) o[c] += amount * (luma * mean[c] - o[c]);
    }
  }

finish:
  dt_free_align(fine);
  dt_free_align(tmp);
  dt_free_align(cells);
  dt_free_align(slight);
  dt_free_align(color);
  dt_free_align(guide);
}

#ifdef HAVE_OPENCL
static int _blur_cells_cl(const int devid,
                          const dt_iop_moire_global_data_t *const gd,
                          cl_mem in,
                          cl_mem out,
                          cl_mem tmp,
                          const dt_moire_t *const m,
                          cl_mem weight,
                          const int radius)
{
  cl_int err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_blur, m->width, m->height,
                                                CLARG(in), CLARG(tmp), CLARG(m->width), CLARG(m->height),
                                                CLARG(weight), CLARG(radius), CLARGINT(0));
  if(err != CL_SUCCESS) return err;
  return dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_blur, m->width, m->height,
                                          CLARG(tmp), CLARG(out), CLARG(m->width), CLARG(m->height),
                                          CLARG(weight), CLARG(radius), CLARGINT(1));
}

int process_cl(dt_iop_module_t *self,
               dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in,
               cl_mem dev_out,
               const dt_iop_roi_t *const roi_in,
               const dt_iop_roi_t *const roi_out)
{
  const dt_iop_moire_data_t *const d = piece->data;
  const dt_iop_moire_global_data_t *const gd = self->global_data;
  const int devid = piece->pipe->devid;
  const int width = roi_in->width;
  const int height = roi_in->height;
  const int ox = roi_out->x - roi_in->x;
  const int oy = roi_out->y - roi_in->y;

  if(d->strength <= 0.0f)
  {
    const size_t from[] = { ox, oy, 0 };
    const size_t to[] = { 0, 0, 0 };
    const size_t region[] = { roi_out->width, roi_out->height, 1 };
    return dt_opencl_enqueue_copy_image(devid, dev_in, dev_out, from, to, region);
  }

  const dt_moire_t m = _prepare(d, piece, roi_in);
  const size_t bsize = sizeof(float) * 4 * m.width * m.height;

  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  cl_mem w_wide = dt_opencl_copy_host_to_device_constant(devid, sizeof(m.wide), (void *)m.wide);
  cl_mem w_slight = dt_opencl_copy_host_to_device_constant(devid, sizeof(m.slight), (void *)m.slight);
  cl_mem w_fine = dt_opencl_copy_host_to_device_constant(devid, sizeof(m.fine), (void *)m.fine);
  cl_mem cells = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem slight = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem color = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem guide = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem fine = dt_opencl_alloc_device(devid, width, height, sizeof(float) * 4);
  cl_mem tmp = dt_opencl_alloc_device(devid, width, height, sizeof(float) * 4);
  if(!w_wide || !w_slight || !w_fine || !cells || !slight || !color || !guide || !fine || !tmp)
    goto finish;

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_shrink, m.width, m.height,
                                         CLARG(dev_in), CLARG(cells), CLARG(width), CLARG(height),
                                         CLARG(m.width), CLARG(m.height), CLARG(m.cell),
                                         CLARG(m.ox), CLARG(m.oy));
  if(err != CL_SUCCESS) goto finish;
  err = _blur_cells_cl(devid, gd, cells, slight, guide, &m, w_slight, m.slight_radius);
  if(err != CL_SUCCESS) goto finish;
  err = _blur_cells_cl(devid, gd, cells, color, guide, &m, w_wide, m.wide_radius);
  if(err != CL_SUCCESS) goto finish;

  for(int round = 0; round < MOIRE_ROUNDS; round++)
  {
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_guide, m.width, m.height,
                                           CLARG(slight), CLARG(color), CLARG(guide),
                                           CLARG(m.width), CLARG(m.height), CLARG(round));
    if(err != CL_SUCCESS) goto finish;
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_average, m.width, m.height,
                                           CLARG(cells), CLARG(guide), CLARG(color),
                                           CLARG(m.width), CLARG(m.height), CLARG(m.reach),
                                           CLARG(m.far), CLARG(m.edge_color), CLARG(m.edge_light));
    if(err != CL_SUCCESS) goto finish;
  }

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_blur_image, width, height,
                                         CLARG(dev_in), CLARG(tmp), CLARG(width), CLARG(height),
                                         CLARG(w_fine), CLARG(m.fine_radius), CLARGINT(0));
  if(err != CL_SUCCESS) goto finish;
  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_blur_image, width, height,
                                         CLARG(tmp), CLARG(fine), CLARG(width), CLARG(height),
                                         CLARG(w_fine), CLARG(m.fine_radius), CLARGINT(1));
  if(err != CL_SUCCESS) goto finish;

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_apply, roi_out->width, roi_out->height,
                                         CLARG(dev_in), CLARG(fine), CLARG(color), CLARG(dev_out),
                                         CLARG(roi_out->width), CLARG(roi_out->height), CLARG(ox), CLARG(oy),
                                         CLARG(m.width), CLARG(m.height), CLARG(m.cell),
                                         CLARG(m.ox), CLARG(m.oy), CLARG(m.allowed));

finish:
  dt_opencl_release_mem_object(w_wide);
  dt_opencl_release_mem_object(w_slight);
  dt_opencl_release_mem_object(w_fine);
  dt_opencl_release_mem_object(cells);
  dt_opencl_release_mem_object(slight);
  dt_opencl_release_mem_object(color);
  dt_opencl_release_mem_object(guide);
  dt_opencl_release_mem_object(fine);
  dt_opencl_release_mem_object(tmp);
  return err;
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 55; // moire.cl, from programs.conf
  dt_iop_moire_global_data_t *gd = malloc(sizeof(dt_iop_moire_global_data_t));
  self->data = gd;
  gd->kernel_shrink = dt_opencl_create_kernel(program, "moire_shrink");
  gd->kernel_blur = dt_opencl_create_kernel(program, "moire_blur");
  gd->kernel_guide = dt_opencl_create_kernel(program, "moire_guide");
  gd->kernel_average = dt_opencl_create_kernel(program, "moire_average");
  gd->kernel_blur_image = dt_opencl_create_kernel(program, "moire_blur_image");
  gd->kernel_apply = dt_opencl_create_kernel(program, "moire_apply");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_moire_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_shrink);
  dt_opencl_free_kernel(gd->kernel_blur);
  dt_opencl_free_kernel(gd->kernel_guide);
  dt_opencl_free_kernel(gd->kernel_average);
  dt_opencl_free_kernel(gd->kernel_blur_image);
  dt_opencl_free_kernel(gd->kernel_apply);
  free(self->data);
  self->data = NULL;
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_moire_gui_data_t *g = IOP_GUI_ALLOC(moire);
  self->widget = dt_gui_vbox();

  g->strength = dt_bauhaus_slider_from_params(self, "strength");
  dt_bauhaus_slider_set_format(g->strength, "%");
  dt_bauhaus_slider_set_digits(g->strength, 0);
  gtk_widget_set_tooltip_text
    (g->strength,
     _("higher removes stronger colors, but small real ones too"));

  g->size = dt_bauhaus_slider_from_params(self, "size");
  dt_bauhaus_slider_set_format(g->size, _(" px"));
  dt_bauhaus_slider_set_digits(g->size, 0);
  gtk_widget_set_tooltip_text
    (g->size,
     _("width of the bands of color, in pixels of the full photo"));

  g->edges = dt_bauhaus_slider_from_params(self, "edges");
  dt_bauhaus_slider_set_format(g->edges, "%");
  dt_bauhaus_slider_set_digits(g->edges, 0);
  gtk_widget_set_tooltip_text
    (g->edges,
     _("higher keeps the colors of different things apart,\nlower makes the color more even"));
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
