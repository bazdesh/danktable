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

// IGV demosaic (src/iop/demosaicing/igv.c) and RCD + IGV
// (src/iop/demosaicing/rcd_igv.c). The settings here have to match those files.

#include "common.h"
#pragma OPENCL FP_CONTRACT OFF

#define IGV_MARGIN 18
#define IGV_EPS 1e-5f

#ifndef sqrf
#define sqrf(x) ((x) * (x))
#endif

int _mirror(int i, const int size)
{
  while(i < 0 || i >= size) i = i < 0 ? -i : 2 * (size - 1) - i;
  return i;
}

bool _inside(const int col, const int row, const int m, const int pw, const int ph)
{
  return col >= m && col < pw - m && row >= m && row < ph - m;
}

float _median(const float a, const float b, const float c)
{
  return fmax(fmin(a, b), fmin(c, fmax(a, b)));
}

float _variance(global const float *v, const int s)
{
  const float v0 = v[0];
  const float a1 = v[-s] - v0;
  const float a2 = v[-2 * s] - v0;
  const float a3 = v[-3 * s] - v0;
  const float b1 = v[s] - v0;
  const float b2 = v[2 * s] - v0;
  const float b3 = v[3 * s] - v0;
  const float var = 69.0f * (sqrf(a1) + sqrf(b1)) + 51.0f * (sqrf(a2) + sqrf(b2)) + 21.0f * (sqrf(a3) + sqrf(b3))
                  - 6.0f * sqrf(a1 + b1) - 10.0f * (sqrf(a1 + a2) + sqrf(b1 + b2))
                  - 7.0f * (sqrf(a1 + a2 + a3) + sqrf(b1 + b2 + b3));
  return clamp(IGV_EPS + var, IGV_EPS, 1.0f);
}

float _green(global const float *c, const int s)
{
  return fmax(0.0f, fp32_div(23.0f * (c[s] + c[3 * s]) + c[5 * s] + c[-s]
                             + 40.0f * c[0] - 32.0f * c[2 * s] - 8.0f * c[4 * s], 48.0f));
}

float _gradient(global const float *c, const int s)
{
  return IGV_EPS + fabs(c[s] - c[3 * s]) + fabs(c[0] - c[2 * s]);
}

float _weight(global const float *v, const int s)
{
  return fp32_div(1.0f, IGV_EPS + fabs(v[s] - v[3 * s]) + fabs(v[-s] - v[3 * s]));
}

kernel void igv_init(read_only image2d_t in, global float *cfa,
                     const int width, const int height, const int pw, const int ph,
                     const float revscaler)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  if(col >= pw || row >= ph) return;
  cfa[row * pw + col] = fmax(0.0f, Areadsingle(in, _mirror(col - IGV_MARGIN, width),
                                                   _mirror(row - IGV_MARGIN, height))) * revscaler;
}

kernel void igv_diff(global const float *cfa, global float *vdif, global float *hdif,
                     const int pw, const int ph, const unsigned int filters)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  if(!_inside(col, row, 5, pw, ph) || (FC(row, col, filters) & 1)) return;
  const int i = row * pw + col;
  global const float *c = cfa + i;
  const float ng = _gradient(c, -pw);
  const float eg = _gradient(c, 1);
  const float wg = _gradient(c, -1);
  const float sg = _gradient(c, pw);
  vdif[i] = fp32_div(sg * _green(c, -pw) + ng * _green(c, pw), ng + sg) - c[0];
  hdif[i] = fp32_div(wg * _green(c, 1) + eg * _green(c, -1), eg + wg) - c[0];
}

kernel void igv_chroma(global const float *vdif, global const float *hdif,
                       global float *chr0, global float *chr1,
                       const int pw, const int ph, const unsigned int filters)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  const int color = FC(row, col, filters);
  if(!_inside(col, row, 11, pw, ph) || (color & 1)) return;
  const int i = row * pw + col;
  const int w2 = 2 * pw;
  global const float *v = vdif + i;
  global const float *h = hdif + i;
  const float vvar = _variance(v, w2);
  const float hvar = _variance(h, 2);
  const float vval = _median(0.725f * v[0] + 0.1375f * (v[-w2] + v[w2]), v[-w2], v[w2]);
  const float hval = _median(0.725f * h[0] + 0.1375f * (h[-2] + h[2]), h[-2], h[2]);
  const float chroma = fp32_div(hvar * vval + vvar * hval, vvar + hvar);
  if(color == 0) chr0[i] = chroma;
  else           chr1[i] = chroma;
}

kernel void igv_diagonal(global float *chr0, global float *chr1,
                         const int pw, const int ph, const unsigned int filters)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  const int color = FC(row, col, filters);
  if(!_inside(col, row, 14, pw, ph) || (color & 1)) return;
  global float *c = (color == 0 ? chr1 : chr0) + row * pw + col;
  const int w3 = 3 * pw;
  const float nw = _weight(c, -pw - 1);
  const float ne = _weight(c, -pw + 1);
  const float sw = _weight(c, pw - 1);
  const float se = _weight(c, pw + 1);
  c[0] = fp32_div(nw * _median(c[-pw - 1], c[-w3 - 1], c[-pw - 3])
                + ne * _median(c[-pw + 1], c[-w3 + 1], c[-pw + 3])
                + sw * _median(c[pw - 1], c[w3 - 1], c[pw - 3])
                + se * _median(c[pw + 1], c[w3 + 1], c[pw + 3]), nw + ne + sw + se);
}

float _cross(global const float *c, const int pw)
{
  const float ng = _weight(c, -pw);
  const float eg = _weight(c, 1);
  const float wg = _weight(c, -1);
  const float sg = _weight(c, pw);
  return fp32_div(ng * c[-pw] + eg * c[1] + wg * c[-1] + sg * c[pw], ng + eg + wg + sg);
}

kernel void igv_cross(global float *chr0, global float *chr1,
                      const int pw, const int ph, const unsigned int filters)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  if(!_inside(col, row, 17, pw, ph) || !(FC(row, col, filters) & 1)) return;
  const int i = row * pw + col;
  chr0[i] = _cross(chr0 + i, pw);
  chr1[i] = _cross(chr1 + i, pw);
}

kernel void igv_output(global const float *cfa, global const float *chr0, global const float *chr1,
                       write_only image2d_t out,
                       const int width, const int height, const int pw,
                       const unsigned int filters, const float scaler)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  if(col >= width || row >= height) return;
  const int i = (row + IGV_MARGIN) * pw + col + IGV_MARGIN;
  const int color = FC(row, col, filters);
  const float green = cfa[i] + (color == 1 ? 0.0f : color == 0 ? chr0[i] : chr1[i]);
  const float4 rgb = { green - chr0[i], green, green - chr1[i], 0.0f };
  write_imagef(out, (int2)(col, row), scaler * fmax(0.0f, rgb));
}


#define IGV_CELL 4
#define IGV_FLOOR 1e-6f

float _luma(const float4 px)
{
  return 0.25f * px.x + 0.5f * px.y + 0.25f * px.z;
}

kernel void igv_shrink(read_only image2d_t in, global float4 *cells,
                         const int width, const int height, const int cw, const int rows,
                         const int ox, const int oy)
{
  const int cx = get_global_id(0);
  const int cy = get_global_id(1);
  if(cx >= cw || cy >= rows) return;
  const int y0 = max(0, cy * IGV_CELL - oy);
  const int y1 = min(height, (cy + 1) * IGV_CELL - oy);
  const int x0 = max(0, cx * IGV_CELL - ox);
  const int x1 = min(width, (cx + 1) * IGV_CELL - ox);
  float4 sum = 0.0f;
  for(int y = y0; y < y1; y++)
    for(int x = x0; x < x1; x++)
      sum += Areadpixel(in, x, y);
  sum *= fp32_div(1.0f, (float)((y1 - y0) * (x1 - x0)));
  sum.w = 0.0f;
  cells[cy * cw + cx] = sum;
}

kernel void igv_blur(global const float4 *in, global float4 *out,
                       const int w, const int h,
                       constant float *weight, const int radius, const int vertical)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  float4 sum = 0.0f;
  for(int k = -radius; k <= radius; k++)
  {
    const int i = vertical ? x : clamp(x + k, 0, w - 1);
    const int j = vertical ? clamp(y + k, 0, h - 1) : y;
    sum += weight[abs(k)] * in[j * w + i];
  }
  out[y * w + x] = sum;
}

#define IGV_START 0.12f
#define IGV_FULL 0.25f
#define IGV_NOISE 0.15f

float _colorfulness(const float4 px, const float floor_)
{
  const float4 d = px - _luma(px);
  return fp32_div(sqrt(d.x * d.x + d.y * d.y + d.z * d.z), _luma(px) + floor_);
}

// how much of the color comes from RCD
kernel void igv_share(global float4 *c_rcd, global const float4 *c_igv, const int w, const int h,
                      const float4 noise_a, const float4 noise_b, const float scaler)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= w || y >= h) return;
  const int k = y * w + x;
  const float floor_ = 0.002f * scaler;
  const float4 level = fmax(c_rcd[k], IGV_FLOOR);
  const float4 rel = fp32_div_4(sqrt(noise_a * level + noise_b), level);
  const float noise = fmax(rel.x, fmax(rel.y, rel.z));
  const float more = _colorfulness(c_rcd[k], floor_) - _colorfulness(c_igv[k], floor_) - IGV_NOISE * noise;
  const float t = clipf(fp32_div(more - IGV_START, IGV_FULL - IGV_START));
  c_rcd[k] = (float4)(t * t * (3.0f - 2.0f * t), 0.0f, 0.0f, 0.0f);
}

float4 _read_cells(global const float4 *cells, const int row, const int col,
                   const int w, const int h, const int ox, const int oy)
{
  const float fy = (row + oy + 0.5f) / IGV_CELL - 0.5f;
  const float fx = (col + ox + 0.5f) / IGV_CELL - 0.5f;
  const int y0 = clamp((int)floor(fy), 0, h - 1);
  const int x0 = clamp((int)floor(fx), 0, w - 1);
  const int y1 = min(y0 + 1, h - 1);
  const int x1 = min(x0 + 1, w - 1);
  const float ty = clipf(fy - y0);
  const float tx = clipf(fx - x0);
  return (1.0f - ty) * ((1.0f - tx) * cells[y0 * w + x0] + tx * cells[y0 * w + x1])
         + ty * ((1.0f - tx) * cells[y1 * w + x0] + tx * cells[y1 * w + x1]);
}

// the brightness of RCD with the colors of RCD and IGV
kernel void igv_color(read_only image2d_t rcd, read_only image2d_t igv,
                      global const float4 *share, write_only image2d_t out,
                      const int width, const int rows, const int skip, const int top,
                      const int w, const int h, const int ox, const int oy)
{
  const int col = get_global_id(0);
  const int row = get_global_id(1);
  if(col >= width || row >= rows) return;
  const float4 r = Areadpixel(rcd, col, row + skip);
  const float4 i = Areadpixel(igv, col, row + skip);
  const float s = _read_cells(share, row + skip, col, w, h, ox, oy).x;
  float4 color = fmax(0.0f, _luma(r) + s * (r - _luma(r)) + (1.0f - s) * (i - _luma(i)));
  color.w = 0.0f;
  write_imagef(out, (int2)(col, row + top), color);
}

// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
