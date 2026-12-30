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

// RCD + IGV: the brightness of RCD with the colors of IGV.
//
// RCD draws clean lines, but gives false colors in fine patterns. IGV gets the
// colors right, but leaves tiny squares at edges. IGV also makes small vivid
// things pale, like a red lamp. There the colors of RCD are stronger over an
// area of some pixels, where false colors would cancel out, and RCD is used.
//
// This is looked at in cells of 4x4 pixels. They stay at the same place on the
// sensor, so a part of the picture gives the same result as the whole.

#define IGV_CELL 4
#define IGV_BAND 1024
#define IGV_BAND_CL 512
#define IGV_EXTRA 40 // rows a pixel depends on above and below, rounded up
#define IGV_BLUR 2
#define IGV_START 0.12f
#define IGV_FULL 0.25f
#define IGV_NOISE 0.15f
#define IGV_FLOOR 1e-6f

typedef struct dt_igv_cells_t
{
  int width, height;
  int ox, oy;            // pixels missing in the first cell
  float noise_a[3];      // noise of a cell's color, for its brightness
  float noise_b[3];
} dt_igv_cells_t;

static void _igv_gauss(float *const w, const int radius, const float sigma)
{
  float sum = 0.0f;
  for(int k = 0; k <= radius; k++)
  {
    w[k] = expf(-0.5f * sqrf(k / sigma));
    sum += k ? 2.0f * w[k] : w[k];
  }
  for(int k = 0; k <= radius; k++) w[k] /= sum;
}

static dt_igv_cells_t _igv_prepare(const dt_iop_module_t *self,
                                   const dt_dev_pixelpipe_iop_t *const piece,
                                   const dt_iop_roi_t *const roi)
{
  const dt_iop_demosaic_data_t *const d = piece->data;
  const dt_iop_buffer_dsc_t *const dsc = &piece->pipe->dsc;
  dt_igv_cells_t m;
  m.ox = roi->x % IGV_CELL;
  m.oy = roi->y % IGV_CELL;
  m.width = (roi->width + m.ox + IGV_CELL - 1) / IGV_CELL;
  m.height = (roi->height + m.oy + IGV_CELL - 1) / IGV_CELL;
  for(int c = 0; c < 3; c++)
  {
    // white balance makes the noise of red and blue stronger too
    const float wb = dsc->temperature.enabled && dsc->temperature.coeffs[c] > 0.0f
      ? dsc->temperature.coeffs[c] : 1.0f;
    m.noise_a[c] = d->noise_a * wb;
    m.noise_b[c] = d->noise_b * wb * wb;
  }
  return m;
}

// the measured noise of the camera at this iso
static void _igv_noise(dt_iop_demosaic_data_t *const d, const dt_image_t *const img)
{
  const int iso = MAX(50, (int)img->exif_iso);
  // typical values, for cameras without a profile
  float a = 7e-9f * iso;
  float b = 1e-11f * iso;

  GList *profiles = dt_noiseprofile_get_matching(img);
  const dt_noiseprofile_t *last = NULL;
  for(GList *iter = profiles; iter; iter = g_list_next(iter))
  {
    const dt_noiseprofile_t *const current = iter->data;
    if(current->iso == iso || !last || (current->iso < iso))
    {
      a = current->a[1];
      b = current->b[1];
    }
    if(last && last->iso < iso && current->iso > iso)
    {
      dt_noiseprofile_t between = { .iso = iso };
      dt_noiseprofile_interpolate(last, current, &between);
      a = between.a[1];
      b = between.b[1];
    }
    last = current;
  }
  g_list_free_full(profiles, dt_noiseprofile_free);

  // the profiles are made from finished pixels, single photosites are noisier
  d->noise_a = 17.5f * MAX(0.0f, a);
  d->noise_b = 2.0f * MAX(0.0f, b);
}

// mean color of each cell
static void _igv_shrink(float *const restrict cells,
                        const float *const restrict rgb,
                        const dt_igv_cells_t *const m,
                        const int width,
                        const int height)
{
  DT_OMP_FOR()
  for(int cy = 0; cy < m->height; cy++)
  {
    const int y0 = MAX(0, cy * IGV_CELL - m->oy);
    const int y1 = MIN(height, (cy + 1) * IGV_CELL - m->oy);
    for(int cx = 0; cx < m->width; cx++)
    {
      const int x0 = MAX(0, cx * IGV_CELL - m->ox);
      const int x1 = MIN(width, (cx + 1) * IGV_CELL - m->ox);
      dt_aligned_pixel_t sum = { 0.0f, 0.0f, 0.0f, 0.0f };
      for(int y = y0; y < y1; y++)
      {
        for(int x = x0; x < x1; x++)
        {
          const float *const px = rgb + (size_t)4 * ((size_t)y * width + x);
          for_each_channel(c) sum[c] += px[c];
        }
      }
      const float norm = 1.0f / ((y1 - y0) * (x1 - x0));
      float *const cell = cells + (size_t)4 * ((size_t)cy * m->width + cx);
      for_three_channels(c) cell[c] = norm * sum[c];
      cell[3] = 0.0f;
    }
  }
}

static void _igv_blur(float *const restrict cells,
                      float *const restrict tmp,
                      const dt_igv_cells_t *const m,
                      const float *const weight,
                      const int radius)
{
  const int w = m->width;
  const int h = m->height;
  for(int pass = 0; pass < 2; pass++)
  {
    const float *const src = pass ? tmp : cells;
    float *const dst = pass ? cells : tmp;
    const int dx = pass ? 0 : 1;
    const int dy = pass ? 1 : 0;
    DT_OMP_FOR()
    for(int y = 0; y < h; y++)
    {
      for(int x = 0; x < w; x++)
      {
        dt_aligned_pixel_t sum = { 0.0f, 0.0f, 0.0f, 0.0f };
        for(int k = -radius; k <= radius; k++)
        {
          const float *const px = src + (size_t)4 * ((size_t)CLAMPS(y + k * dy, 0, h - 1) * w + CLAMPS(x + k * dx, 0, w - 1));
          for_each_channel(c) sum[c] += weight[abs(k)] * px[c];
        }
        float *const out = dst + (size_t)4 * ((size_t)y * w + x);
        for_each_channel(c) out[c] = sum[c];
      }
    }
  }
}

static inline float _igv_luma(const float *const px)
{
  return 0.25f * px[0] + 0.5f * px[1] + 0.25f * px[2];
}

// noise of the mean color of a cell, for its brightness
static inline float _igv_relnoise(const float *const px, const dt_igv_cells_t *const m)
{
  float noise = 0.0f;
  for(int c = 0; c < 3; c++)
  {
    const float level = fmaxf(px[c], IGV_FLOOR);
    noise = fmaxf(noise, sqrtf(m->noise_a[c] * level + m->noise_b[c]) / level);
  }
  return noise;
}

// the cells at one pixel, going smoothly from one to the next
static inline void _igv_read(dt_aligned_pixel_t out,
                             const float *const cells,
                             const dt_igv_cells_t *const m,
                             const int row,
                             const int col)
{
  const float fy = (row + m->oy + 0.5f) / IGV_CELL - 0.5f;
  const float fx = (col + m->ox + 0.5f) / IGV_CELL - 0.5f;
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

static inline float _igv_colorfulness(const float *const px, const float floor)
{
  const float luma = _igv_luma(px);
  return sqrtf(sqrf(px[0] - luma) + sqrf(px[1] - luma) + sqrf(px[2] - luma)) / (luma + floor);
}

// how much of the color comes from RCD. Afterwards this is in c_rcd
static void _igv_share(float *const restrict c_rcd,
                       float *const restrict c_igv,
                       float *const restrict tmp,
                       const float *const restrict rcd,
                       const float *const restrict igv,
                       const dt_igv_cells_t *const m,
                       const int width,
                       const int rows,
                       const float scaler)
{
  float blur[IGV_BLUR + 1];
  _igv_gauss(blur, IGV_BLUR, 0.8f);
  _igv_shrink(c_rcd, rcd, m, width, rows);
  _igv_shrink(c_igv, igv, m, width, rows);
  _igv_blur(c_rcd, tmp, m, blur, IGV_BLUR);
  _igv_blur(c_igv, tmp, m, blur, IGV_BLUR);
  const float floor = 0.002f * scaler;
  DT_OMP_FOR()
  for(size_t k = 0; k < (size_t)4 * m->width * m->height; k += 4)
  {
    const float more = _igv_colorfulness(c_rcd + k, floor) - _igv_colorfulness(c_igv + k, floor)
                     - IGV_NOISE * _igv_relnoise(c_rcd + k, m);
    const float t = CLIP((more - IGV_START) / (IGV_FULL - IGV_START));
    c_rcd[k] = t * t * (3.0f - 2.0f * t);
    c_rcd[k + 1] = c_rcd[k + 2] = c_rcd[k + 3] = 0.0f;
  }
}

// the brightness of rcd with the colors of both
static void _igv_color(float *const out,
                       const float *const restrict rcd,
                       const float *const restrict igv,
                       const float *const restrict share,
                       const dt_igv_cells_t *const m,
                       const int width,
                       const int rows,
                       const int skip)  // rows on top that are left out
{
  DT_OMP_FOR()
  for(int row = 0; row < rows; row++)
  {
    for(int col = 0; col < width; col++)
    {
      const size_t o = 4 * ((size_t)row * width + col);
      const size_t k = o + (size_t)4 * skip * width;
      dt_aligned_pixel_t s;
      _igv_read(s, share, m, row + skip, col);
      const float l_rcd = _igv_luma(rcd + k);
      const float l_igv = _igv_luma(igv + k);
      for_three_channels(c)
        out[o + c] = fmaxf(0.0f, l_rcd + s[0] * (rcd[k + c] - l_rcd) + (1.0f - s[0]) * (igv[k + c] - l_igv));
      out[o + 3] = 0.0f;
    }
  }
}

static void rcd_igv_demosaic(const dt_iop_module_t *self,
                             const dt_dev_pixelpipe_iop_t *const piece,
                             float *const restrict out,
                             const float *const restrict in,
                             const dt_iop_roi_t *const roi,
                             const uint32_t filters,
                             const float scaler)
{
  const int width = roi->width;
  const int height = roi->height;
  const int bandrows = MIN(height, IGV_BAND + 2 * IGV_EXTRA);
  const size_t maxcells = (size_t)4 * (width / IGV_CELL + 2) * (bandrows / IGV_CELL + 2);
  float *const rcd = dt_iop_image_alloc(width, bandrows, 4);
  float *const igv = dt_iop_image_alloc(width, bandrows, 4);
  float *const c_rcd = dt_alloc_align_float(maxcells);
  float *const c_igv = dt_alloc_align_float(maxcells);
  float *const tmp = dt_alloc_align_float(maxcells);
  if(!rcd || !igv || !c_rcd || !c_igv || !tmp)
  {
    dt_print(DT_DEBUG_ALWAYS, "can't allocate the buffers for RCD + IGV, using RCD");
    rcd_demosaic(out, in, width, height, filters, scaler);
    goto finish;
  }

  for(int top = 0; top < height; top += IGV_BAND)
  {
    const int first = MAX(0, top - IGV_EXTRA);
    const int rows = MIN(height, top + IGV_BAND + IGV_EXTRA) - first;
    const dt_iop_roi_t part = { roi->x, roi->y + first, width, rows, 1.0f };
    const dt_igv_cells_t m = _igv_prepare(self, piece, &part);
    rcd_demosaic(rcd, in + (size_t)first * width, width, rows, filters, scaler);
    igv_demosaic(igv, in + (size_t)first * width, width, rows, filters, scaler);
    _igv_share(c_rcd, c_igv, tmp, rcd, igv, &m, width, rows, scaler);
    const int skip = top - first;
    _igv_color(out + (size_t)4 * top * width, rcd, igv, c_rcd, &m, width, MIN(IGV_BAND, height - top), skip);
  }

finish:
  dt_free_align(rcd);
  dt_free_align(igv);
  dt_free_align(c_rcd);
  dt_free_align(c_igv);
  dt_free_align(tmp);
}

#ifdef HAVE_OPENCL
static int _igv_blur_cl(const int devid,
                        const dt_iop_demosaic_global_data_t *const gd,
                        cl_mem *cells,
                        cl_mem *tmp,
                        const dt_igv_cells_t *const m,
                        cl_mem weight,
                        const int radius)
{
  for(int pass = 0; pass < 2; pass++)
  {
    const cl_int err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_blur, m->width, m->height,
            CLARG(*cells), CLARG(*tmp), CLARG(m->width), CLARG(m->height), CLARG(weight), CLARG(radius), CLARG(pass));
    if(err != CL_SUCCESS) return err;
    const cl_mem swap = *cells;
    *cells = *tmp;
    *tmp = swap;
  }
  return CL_SUCCESS;
}

static int _igv_share_cl(const int devid,
                         const dt_iop_demosaic_global_data_t *const gd,
                         cl_mem rcd,
                         cl_mem igv,
                         cl_mem *c_rcd,
                         cl_mem *c_igv,
                         cl_mem *tmp,
                         cl_mem blur,
                         const dt_igv_cells_t *const m,
                         const int width,
                         const int rows,
                         const float scaler)
{
  for(int k = 0; k < 2; k++)
  {
    const cl_mem img = k ? igv : rcd;
    cl_mem *cells = k ? c_igv : c_rcd;
    cl_int err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_shrink, m->width, m->height,
            CLARG(img), CLARG(*cells), CLARG(width), CLARG(rows), CLARG(m->width), CLARG(m->height),
            CLARG(m->ox), CLARG(m->oy));
    if(err != CL_SUCCESS) return err;
    err = _igv_blur_cl(devid, gd, cells, tmp, m, blur, IGV_BLUR);
    if(err != CL_SUCCESS) return err;
  }
  const float noise_a[4] = { m->noise_a[0], m->noise_a[1], m->noise_a[2], 0.0f };
  const float noise_b[4] = { m->noise_b[0], m->noise_b[1], m->noise_b[2], 0.0f };
  return dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_share, m->width, m->height,
          CLARG(*c_rcd), CLARG(*c_igv), CLARG(m->width), CLARG(m->height), CLARG(noise_a), CLARG(noise_b),
          CLARG(scaler));
}

static int process_rcd_igv_cl(dt_iop_module_t *self,
                              dt_dev_pixelpipe_iop_t *piece,
                              cl_mem dev_in,
                              cl_mem dev_out,
                              const dt_iop_roi_t *const roi,
                              const uint32_t filters)
{
  const dt_iop_demosaic_global_data_t *gd = self->global_data;
  const int devid = piece->pipe->devid;
  const int width = roi->width;
  const int height = roi->height;
  const int band = IGV_BAND_CL;
  const int bandrows = MIN(height, band + 2 * IGV_EXTRA);
  const float scaler = dt_iop_get_processed_maximum(piece);
  const size_t bsize = sizeof(float) * 4 * (width / IGV_CELL + 2) * (bandrows / IGV_CELL + 2);
  float weight[IGV_BLUR + 1];
  _igv_gauss(weight, IGV_BLUR, 0.8f);

  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  cl_mem blur = dt_opencl_copy_host_to_device_constant(devid, sizeof(weight), weight);
  cl_mem band_in = dt_opencl_alloc_device(devid, width, bandrows, sizeof(float));
  cl_mem rcd = dt_opencl_alloc_device(devid, width, bandrows, sizeof(float) * 4);
  cl_mem igv = dt_opencl_alloc_device(devid, width, bandrows, sizeof(float) * 4);
  cl_mem c_rcd = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem c_igv = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem tmp = dt_opencl_alloc_device_buffer(devid, bsize);
  if(!blur || !band_in || !rcd || !igv || !c_rcd || !c_igv || !tmp) goto error;

  for(int top = 0; top < height; top += band)
  {
    const int first = MAX(0, top - IGV_EXTRA);
    const int rows = MIN(height, top + band + IGV_EXTRA) - first;
    const dt_iop_roi_t part = { roi->x, roi->y + first, width, rows, 1.0f };
    const dt_igv_cells_t m = _igv_prepare(self, piece, &part);
    const size_t src[2] = { 0, first };
    const size_t area[2] = { width, rows };
    err = dt_opencl_enqueue_copy_image(devid, dev_in, band_in, src, CLIMG_ORIGIN, area);
    if(err != CL_SUCCESS) goto error;
    err = process_rcd_cl(self, piece, band_in, rcd, width, rows, filters);
    if(err != CL_SUCCESS) goto error;
    err = process_igv_cl(self, piece, band_in, igv, width, rows, filters);
    if(err != CL_SUCCESS) goto error;
    err = _igv_share_cl(devid, gd, rcd, igv, &c_rcd, &c_igv, &tmp, blur, &m, width, rows, scaler);
    if(err != CL_SUCCESS) goto error;
    const int out_rows = MIN(band, height - top);
    const int skip = top - first;
    err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_color, width, out_rows,
            CLARG(rcd), CLARG(igv), CLARG(c_rcd), CLARG(dev_out), CLARG(width), CLARG(out_rows),
            CLARG(skip), CLARG(top), CLARG(m.width), CLARG(m.height), CLARG(m.ox), CLARG(m.oy));
    if(err != CL_SUCCESS) goto error;
  }

error:
  dt_opencl_release_mem_object(blur);
  dt_opencl_release_mem_object(band_in);
  dt_opencl_release_mem_object(rcd);
  dt_opencl_release_mem_object(igv);
  dt_opencl_release_mem_object(c_rcd);
  dt_opencl_release_mem_object(c_igv);
  dt_opencl_release_mem_object(tmp);
  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL, "[opencl_demosaic] rcd + igv problem '%s'", cl_errstr(err));
  return err;
}
#endif

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
