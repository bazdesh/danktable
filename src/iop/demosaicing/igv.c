/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.
    IGV: Copyright (C) 2007-2013 Luis Sanz Rodriguez, adapted to
    RawTherapee by Jacques Desmis and Ingo Weyrich.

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

// IGV demosaic by Luis Sanz Rodriguez, 2013, from RawTherapee.
//
// Works on overlapping tiles. The picture is mirrored at its edges, so there
// is no border left to fill in. The mirroring keeps the red, green and blue
// sites in their places.
//
// Where the lens shifts the colors a little, or at the edge between two
// colors, this alone leaves tiny squares. So only its colors are used, see
// rcd_igv_demosaic() in rcd_igv.c.

#define IGV_TILE 256
#define IGV_MARGIN 18 // how far a pixel looks to the sides, rounded up to even
#define IGV_VALID (IGV_TILE - 2 * IGV_MARGIN)
#define IGV_EPS 1e-5f

static inline int _igv_mirror(int i, const int size)
{
  while(i < 0 || i >= size) i = i < 0 ? -i : 2 * (size - 1) - i;
  return i;
}

static inline float _igv_median(const float a, const float b, const float c)
{
  return fmaxf(fminf(a, b), fminf(c, fmaxf(a, b)));
}

// how restless the color differences are along one direction
static inline float _igv_variance(const float *const v, const int s)
{
  const float a1 = v[-s] - v[0];
  const float a2 = v[-2 * s] - v[0];
  const float a3 = v[-3 * s] - v[0];
  const float b1 = v[s] - v[0];
  const float b2 = v[2 * s] - v[0];
  const float b3 = v[3 * s] - v[0];
  const float var = 69.0f * (sqrf(a1) + sqrf(b1)) + 51.0f * (sqrf(a2) + sqrf(b2)) + 21.0f * (sqrf(a3) + sqrf(b3))
                  - 6.0f * sqrf(a1 + b1) - 10.0f * (sqrf(a1 + a2) + sqrf(b1 + b2))
                  - 7.0f * (sqrf(a1 + a2 + a3) + sqrf(b1 + b2 + b3));
  return CLAMPF(IGV_EPS + var, IGV_EPS, 1.0f);
}

// green at a red or blue site, looking towards s
static inline float _igv_green(const float *const c, const int s)
{
  return fmaxf(0.0f, (23.0f * (c[s] + c[3 * s]) + c[5 * s] + c[-s]
                      + 40.0f * c[0] - 32.0f * c[2 * s] - 8.0f * c[4 * s]) / 48.0f);
}

static inline float _igv_gradient(const float *const c, const int s)
{
  return IGV_EPS + fabsf(c[s] - c[3 * s]) + fabsf(c[0] - c[2 * s]);
}

static inline float _igv_weight(const float *const v, const int s)
{
  return 1.0f / (IGV_EPS + fabsf(v[s] - v[3 * s]) + fabsf(v[-s] - v[3 * s]));
}

static void igv_demosaic(float *const restrict out,
                         const float *const restrict in,
                         const int width,
                         const int height,
                         const uint32_t filters,
                         const float scaler)
{
  const float revscaler = 1.0f / scaler;
  const int num_vertical = (height + IGV_VALID - 1) / IGV_VALID;
  const int num_horizontal = (width + IGV_VALID - 1) / IGV_VALID;
  const int w = IGV_TILE;

  DT_OMP_PRAGMA(parallel num_threads(darktable.num_openmp_threads))
  {
    float *const cfa = dt_alloc_align_float((size_t)5 * IGV_TILE * IGV_TILE);
    float *const vdif = cfa + (size_t)IGV_TILE * IGV_TILE;
    float *const hdif = vdif + (size_t)IGV_TILE * IGV_TILE;
    float *const chroma[2] = { hdif + (size_t)IGV_TILE * IGV_TILE,
                               hdif + (size_t)2 * IGV_TILE * IGV_TILE };

    DT_OMP_PRAGMA(for schedule(dynamic) collapse(2))
    for(int tv = 0; tv < num_vertical; tv++)
    {
      for(int th = 0; th < num_horizontal; th++)
      {
        const int top = tv * IGV_VALID;
        const int left = th * IGV_VALID;
        const int rows = MIN(IGV_VALID, height - top) + 2 * IGV_MARGIN;
        const int cols = MIN(IGV_VALID, width - left) + 2 * IGV_MARGIN;

        for(int row = 0; row < rows; row++)
        {
          const float *const src = in + (size_t)width * _igv_mirror(top + row - IGV_MARGIN, height);
          float *const dst = cfa + row * w;
          for(int col = 0; col < cols; col++)
            dst[col] = fmaxf(0.0f, src[_igv_mirror(left + col - IGV_MARGIN, width)]) * revscaler;
        }

        // green minus red or blue at the red and blue sites, both ways
        for(int row = 5; row < rows - 5; row++)
        {
          for(int col = 5 + (FC(row, 5, filters) & 1); col < cols - 5; col += 2)
          {
            const int i = row * w + col;
            const float *const c = cfa + i;
            const float ng = _igv_gradient(c, -w);
            const float eg = _igv_gradient(c, 1);
            const float wg = _igv_gradient(c, -1);
            const float sg = _igv_gradient(c, w);
            vdif[i] = (sg * _igv_green(c, -w) + ng * _igv_green(c, w)) / (ng + sg) - c[0];
            hdif[i] = (wg * _igv_green(c, 1) + eg * _igv_green(c, -1)) / (eg + wg) - c[0];
          }
        }

        // the calmer direction counts more
        for(int row = 11; row < rows - 11; row++)
        {
          const int first = 11 + (FC(row, 11, filters) & 1);
          float *const chr = chroma[FC(row, first, filters) >> 1];
          for(int col = first; col < cols - 11; col += 2)
          {
            const int i = row * w + col;
            const float *const v = vdif + i;
            const float *const h = hdif + i;
            const float vvar = _igv_variance(v, 2 * w);
            const float hvar = _igv_variance(h, 2);
            const float vval = _igv_median(0.725f * v[0] + 0.1375f * (v[-2 * w] + v[2 * w]), v[-2 * w], v[2 * w]);
            const float hval = _igv_median(0.725f * h[0] + 0.1375f * (h[-2] + h[2]), h[-2], h[2]);
            chr[i] = (hvar * vval + vvar * hval) / (vvar + hvar);
          }
        }

        // red at the blue sites and blue at the red sites
        for(int row = 14; row < rows - 14; row++)
        {
          const int first = 14 + (FC(row, 14, filters) & 1);
          float *const chr = chroma[1 - (FC(row, first, filters) >> 1)];
          for(int col = first; col < cols - 14; col += 2)
          {
            float *const c = chr + row * w + col;
            const float nw = _igv_weight(c, -w - 1);
            const float ne = _igv_weight(c, -w + 1);
            const float sw = _igv_weight(c, w - 1);
            const float se = _igv_weight(c, w + 1);
            c[0] = (nw * _igv_median(c[-w - 1], c[-3 * w - 1], c[-w - 3])
                  + ne * _igv_median(c[-w + 1], c[-3 * w + 1], c[-w + 3])
                  + sw * _igv_median(c[w - 1], c[3 * w - 1], c[w - 3])
                  + se * _igv_median(c[w + 1], c[3 * w + 1], c[w + 3])) / (nw + ne + sw + se);
          }
        }

        // both at the green sites
        for(int row = 17; row < rows - 17; row++)
        {
          for(int k = 0; k < 2; k++)
          {
            for(int col = 17 + (~FC(row, 17, filters) & 1); col < cols - 17; col += 2)
            {
              float *const c = chroma[k] + row * w + col;
              const float ng = _igv_weight(c, -w);
              const float eg = _igv_weight(c, 1);
              const float wg = _igv_weight(c, -1);
              const float sg = _igv_weight(c, w);
              c[0] = (ng * c[-w] + eg * c[1] + wg * c[-1] + sg * c[w]) / (ng + eg + wg + sg);
            }
          }
        }

        for(int row = IGV_MARGIN; row < rows - IGV_MARGIN; row++)
        {
          float *dst = out + (size_t)4 * ((size_t)(top + row - IGV_MARGIN) * width + left);
          for(int col = IGV_MARGIN; col < cols - IGV_MARGIN; col++, dst += 4)
          {
            const int i = row * w + col;
            const int color = FC(row, col, filters);
            const float green = color == 1 ? cfa[i] : cfa[i] + chroma[color >> 1][i];
            dst[0] = scaler * fmaxf(0.0f, green - chroma[0][i]);
            dst[1] = scaler * fmaxf(0.0f, green);
            dst[2] = scaler * fmaxf(0.0f, green - chroma[1][i]);
            dst[3] = 0.0f;
          }
        }
      }
    }
    dt_free_align(cfa);
  }
}

#ifdef HAVE_OPENCL
static int process_igv_cl(const dt_iop_module_t *self,
                          const dt_dev_pixelpipe_iop_t *piece,
                          cl_mem dev_in,
                          cl_mem dev_out,
                          const int width,
                          const int height,
                          const uint32_t filters)
{
  const dt_iop_demosaic_global_data_t *gd = self->global_data;
  const int devid = piece->pipe->devid;
  const int pw = width + 2 * IGV_MARGIN;
  const int ph = height + 2 * IGV_MARGIN;
  const size_t bsize = sizeof(float) * pw * ph;
  const float scaler = dt_iop_get_processed_maximum((dt_dev_pixelpipe_iop_t *)piece);
  const float revscaler = 1.0f / scaler;

  cl_int err = CL_MEM_OBJECT_ALLOCATION_FAILURE;
  cl_mem cfa = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem vdif = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem hdif = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem chr0 = dt_opencl_alloc_device_buffer(devid, bsize);
  cl_mem chr1 = dt_opencl_alloc_device_buffer(devid, bsize);
  if(!cfa || !vdif || !hdif || !chr0 || !chr1) goto error;

  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_init, pw, ph,
          CLARG(dev_in), CLARG(cfa), CLARG(width), CLARG(height), CLARG(pw), CLARG(ph), CLARG(revscaler));
  if(err != CL_SUCCESS) goto error;
  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_diff, pw, ph,
          CLARG(cfa), CLARG(vdif), CLARG(hdif), CLARG(pw), CLARG(ph), CLARG(filters));
  if(err != CL_SUCCESS) goto error;
  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_chroma, pw, ph,
          CLARG(vdif), CLARG(hdif), CLARG(chr0), CLARG(chr1), CLARG(pw), CLARG(ph), CLARG(filters));
  if(err != CL_SUCCESS) goto error;
  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_diagonal, pw, ph,
          CLARG(chr0), CLARG(chr1), CLARG(pw), CLARG(ph), CLARG(filters));
  if(err != CL_SUCCESS) goto error;
  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_cross, pw, ph,
          CLARG(chr0), CLARG(chr1), CLARG(pw), CLARG(ph), CLARG(filters));
  if(err != CL_SUCCESS) goto error;
  err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_igv_output, width, height,
          CLARG(cfa), CLARG(chr0), CLARG(chr1), CLARG(dev_out), CLARG(width), CLARG(height), CLARG(pw),
          CLARG(filters), CLARG(scaler));

error:
  dt_opencl_release_mem_object(cfa);
  dt_opencl_release_mem_object(vdif);
  dt_opencl_release_mem_object(hdif);
  dt_opencl_release_mem_object(chr0);
  dt_opencl_release_mem_object(chr1);
  if(err != CL_SUCCESS)
    dt_print(DT_DEBUG_OPENCL, "[opencl_demosaic] igv problem '%s'", cl_errstr(err));
  return err;
}
#endif

#undef IGV_TILE
#undef IGV_MARGIN
#undef IGV_VALID
#undef IGV_EPS

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
