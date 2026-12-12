/*
    This file is part of darktable,
    copyright (c) 2026 darktable developers.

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

#include "common.h"

// same numbers as dt_iop_upscale_method_t in src/iop/upscale.c
#define UPSCALE_BILINEAR 0
#define UPSCALE_BICUBIC  1
#define UPSCALE_LANCZOS2 2
#define UPSCALE_LANCZOS3 3

// the largest filter (lanczos3) uses 6 pixels per direction
#define UPSCALE_MAX_TAPS 6

// same filters as _filter_weight() in src/iop/upscale.c
static inline float _upscale_weight(const int method, const float t)
{
  const float a = fabs(t);

  switch(method)
  {
    case UPSCALE_BILINEAR:
      return a < 1.0f ? 1.0f - a : 0.0f;

    case UPSCALE_BICUBIC:
      if(a <= 1.0f) return ((3.0f * a - 5.0f) * a * a + 2.0f) * 0.5f;
      if(a < 2.0f)  return (a * ((5.0f - a) * a - 8.0f) + 4.0f) * 0.5f;
      return 0.0f;

    case UPSCALE_LANCZOS2:
    case UPSCALE_LANCZOS3:
    {
      const float w = method == UPSCALE_LANCZOS2 ? 2.0f : 3.0f;
      if(a >= w) return 0.0f;
      if(a < 1e-6f) return 1.0f;
      const float pt = M_PI_F * t;
      return w * sin(pt) * sin(pt / w) / (pt * pt);
    }
  }
  return 0.0f;
}

// output pixel x sits at input position x / scale, with the same pixels
// taken as the CPU code (_make_taps() in src/iop/upscale.c)
__kernel void
upscale(read_only image2d_t in,
        write_only image2d_t out,
        const int owidth,
        const int oheight,
        const int iwidth,
        const int iheight,
        const float scale,
        const int dx,
        const int dy,
        const int method,
        const int kwidth)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);

  if(x >= owidth || y >= oheight) return;

  const float fx = (float)(dx + x) / scale;
  const float fy = (float)(dy + y) / scale;
  const int x0 = (int)floor(fx) - kwidth + 1;
  const int y0 = (int)floor(fy) - kwidth + 1;
  const int taps = min(2 * kwidth, UPSCALE_MAX_TAPS);

  float wx[UPSCALE_MAX_TAPS];
  float wxsum = 0.0f;
  for(int i = 0; i < taps; i++)
  {
    wx[i] = _upscale_weight(method, (float)(x0 + i) - fx);
    wxsum += wx[i];
  }

  float4 acc = (float4)0.0f;
  float wysum = 0.0f;

  for(int j = 0; j < taps; j++)
  {
    const float wy = _upscale_weight(method, (float)(y0 + j) - fy);
    if(wy == 0.0f) continue;
    wysum += wy;

    const int row = clamp(y0 + j, 0, iheight - 1);
    float4 line = (float4)0.0f;
    for(int i = 0; i < taps; i++)
    {
      if(wx[i] == 0.0f) continue;
      const int col = clamp(x0 + i, 0, iwidth - 1);
      line += wx[i] * read_imagef(in, sampleri, (int2)(col, row));
    }
    acc += wy * line;
  }

  const float norm = wxsum * wysum;
  write_imagef(out, (int2)(x, y), norm != 0.0f ? acc / norm : acc);
}
