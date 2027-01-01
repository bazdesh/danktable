/*
    This file is part of darktable,
    Copyright (C) 2024-2026 darktable developers.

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

/* Mirror of _process_pixel() in src/iop/filminversion.c -- the two must be
   kept in sync. Every per-frame quantity is solved on the host (see
   _frame_from_measurement) and arrives here as a scalar, so this kernel is
   pure per-pixel math with no reductions.

   The curve math and constants are adapted from NegPy
   (https://github.com/marcinz606/NegPy), GPLv3, reused here under GPLv3. */

#define FI_DENSITY_EPS 1e-10f

#define FI_MODE_C41 0
#define FI_MODE_BW 1
#define FI_MODE_POSITIVE 2
#define FI_MODE_BW_POSITIVE 3
// HD_POSITIVE_OFFSET in src/iop/filminversion.c
#define FI_POSITIVE_OFFSET 4.0f

// HD_ZONE_*, HD_SEP_DAMPING_* and HD_FILM_* in src/iop/filminversion.c
#define FI_ZONE_SHARPNESS 4.0f
#define FI_ZONE_SHADOW_OFFSET 0.75f
#define FI_ZONE_HIGHLIGHT_OFFSET -0.40f
#define FI_MIDTONE_WIDTH 0.6f
#define FI_SEP_DAMPING_REF 0.35f
#define FI_FILM_ENDS 1.05f
#define FI_FILM_GONE 1.3f
#define FI_SEP_DAMPING_MAX 3.0f
// HD_SKIN_* in src/iop/filminversion.c
#define FI_SKIN_CHROMA_FULL_SHARE (0.093f / 0.149f)
#define FI_SKIN_CHROMA_NOISE_LO 0.003f
#define FI_SKIN_CHROMA_NOISE_HI 0.012f
#define FI_SKIN_L_LO 0.15f
#define FI_SKIN_L_HI 0.95f
// HD_BLUE_* in src/iop/filminversion.c
#define FI_BLUE_HUE_FULL 30.0f
#define FI_BLUE_HUE_FADE 30.0f
#define FI_BLUE_FLOOR 0.5f
// what to do with the protection weights, as in process_cl()
#define FI_WEIGHTS_OWN 0
#define FI_WEIGHTS_WRITE 1
#define FI_WEIGHTS_READ 2
// HOLD_COLORS
#define FI_HOLD_COLORS 12
// what the kernel does with the edge effect, as in the module
#define FI_EDGE_OFF 0
#define FI_EDGE_WRITE 1
#define FI_EDGE_READ 2

static inline float fi_smoothstep01(const float t)
{
  const float x = clamp(t, 0.0f, 1.0f);
  return x * x * (3.0f - 2.0f * x);
}

// mirror of _apply_crosstalk()
static inline float4 fi_crosstalk(const float4 d_print, const float share, const float4 xt_r, const float4 xt_g,
                                  const float4 xt_b, const float paper_white)
{
  const float4 e = d_print - paper_white;
  const float4 mixed = paper_white + (float4)(dot(xt_r.xyz, e.xyz), dot(xt_g.xyz, e.xyz), dot(xt_b.xyz, e.xyz), e.w);
  return share < 1.0f ? d_print + share * (mixed - d_print) : mixed;
}

// mirror of _skin_weight(): print is linear, in the print's primaries
static inline float fi_skin_weight(const float4 print, const float hue, const float range, const float chroma_zero)
{
  const float l = cbrt(fmax(0.576470467f * print.x + 0.369889566f * print.y + 0.053639967f * print.z, 0.0f));
  const float m = cbrt(fmax(0.296350558f * print.x + 0.591667029f * print.y + 0.111982413f * print.z, 0.0f));
  const float s = cbrt(fmax(0.123509264f * print.x + 0.219525143f * print.y + 0.656965594f * print.z, 0.0f));
  const float L = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
  const float a = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
  const float b = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
  const float chroma = hypot(a, b);
  float dh = atan2(b, a) - hue;
  dh -= 2.0f * M_PI_F * rint(dh / (2.0f * M_PI_F));
  const float w_hue = exp(-0.5f * dh * dh / (range * range));
  const float chroma_full = FI_SKIN_CHROMA_FULL_SHARE * chroma_zero;
  const float w_chroma = (1.0f - fi_smoothstep01((chroma - chroma_full) / (chroma_zero - chroma_full)))
                       * fi_smoothstep01((chroma - FI_SKIN_CHROMA_NOISE_LO) / (FI_SKIN_CHROMA_NOISE_HI - FI_SKIN_CHROMA_NOISE_LO));
  const float w_light = fi_smoothstep01(L / FI_SKIN_L_LO) * (1.0f - fi_smoothstep01((L - FI_SKIN_L_HI) / (1.0f - FI_SKIN_L_HI)));
  return w_hue * w_chroma * w_light;
}

// mirror of _blue_weight()
static inline float fi_blue_weight(const float4 print, const float center, const float scale)
{
  const float l = cbrt(fmax(0.576470467f * print.x + 0.369889566f * print.y + 0.053639967f * print.z, 0.0f));
  const float m = cbrt(fmax(0.296350558f * print.x + 0.591667029f * print.y + 0.111982413f * print.z, 0.0f));
  const float s = cbrt(fmax(0.123509264f * print.x + 0.219525143f * print.y + 0.656965594f * print.z, 0.0f));
  const float a = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
  const float b = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
  const float chroma = hypot(a, b);
  float deg = atan2(b, a) * (180.0f / M_PI_F);
  if(deg < 0.0f) deg += 360.0f;
  float dist = fabs(deg - center);
  if(dist > 180.0f) dist = 360.0f - dist;
  const float w_hue = 1.0f - fi_smoothstep01((dist - scale * FI_BLUE_HUE_FULL) / (scale * FI_BLUE_HUE_FADE));
  return w_hue * fi_smoothstep01((chroma - FI_SKIN_CHROMA_NOISE_LO) / (FI_SKIN_CHROMA_NOISE_HI - FI_SKIN_CHROMA_NOISE_LO));
}

// mirror of _palette_shift(), with _palette_look's table
static inline float4 fi_palette_shift(const float L, const float chroma, const float hue, const float amount)
{
  const float look[9][4] = {
    {   0.0f,   8.0f, 1.00f, 0.00f }, {  28.0f,  40.0f, 1.00f, 0.00f }, {  60.0f,  14.0f, 1.00f, 0.00f },
    { 105.0f, -22.0f, 1.00f, 0.00f }, { 140.0f,   9.0f, 0.86f, 0.03f }, { 195.0f,   0.0f, 0.75f, 0.05f },
    { 265.0f,   0.0f, 1.05f, 0.03f }, { 330.0f,   0.0f, 1.00f, 0.00f }, { 360.0f,   8.0f, 1.00f, 0.00f } };
  float h = hue, c = chroma, l = L;
  if(amount > 0.0f)
  {
    const float deg = hue * (180.0f / M_PI_F);
    int k = 0;
    while(k < 7 && deg >= look[k + 1][0]) k++;
    const float s = (deg - look[k][0]) / (look[k + 1][0] - look[k][0]);
    const float w = amount * fi_smoothstep01((chroma - 0.02f) / 0.1f);
    h += w * (look[k][1] + s * (look[k + 1][1] - look[k][1])) * (M_PI_F / 180.0f);
    c *= 1.0f + w * (look[k][2] + s * (look[k + 1][2] - look[k][2]) - 1.0f);
    l -= w * (look[k][3] + s * (look[k + 1][3] - look[k][3]));
  }
  return (float4)(l, c * cos(h), c * sin(h), 0.0f);
}

// mirror of _gather_hues()
static inline float4 fi_gather_hues(const float4 D, const float exponent, const float palette, const float8 hues,
                                    const float4 lab_r0, const float4 lab_r1, const float4 lab_r2,
                                    const float4 prt_r0, const float4 prt_r1, const float4 prt_r2)
{
  const float4 lin = (float4)(pow(10.0f, -D.x), pow(10.0f, -D.y), pow(10.0f, -D.z), 0.0f);
  const float l = cbrt(fmax(0.576470467f * lin.x + 0.369889566f * lin.y + 0.053639967f * lin.z, 0.0f));
  const float m = cbrt(fmax(0.296350558f * lin.x + 0.591667029f * lin.y + 0.111982413f * lin.z, 0.0f));
  const float s = cbrt(fmax(0.123509264f * lin.x + 0.219525143f * lin.y + 0.656965594f * lin.z, 0.0f));
  const float L = 0.2104542553f * l + 0.7936177850f * m - 0.0040720468f * s;
  const float a = 1.9779984951f * l - 2.4285922050f * m + 0.4505937099f * s;
  const float b = 0.0259040371f * l + 0.7827717662f * m - 0.8086757660f * s;
  const float chroma = hypot(a, b);
  if(chroma < 1e-5f) return D;
  const float tau = 2.0f * M_PI_F;
  float h = atan2(b, a);
  if(h < 0.0f) h += tau;
  const float hk[6] = { hues.s0, hues.s1, hues.s2, hues.s3, hues.s4, hues.s5 };
  int i = 5;
  for(int k = 0; k < 6; k++)
    if(hk[k] <= h) i = k;
  const float lo = hk[i], hi = i < 5 ? hk[i + 1] : hk[0] + tau;
  if(h < lo) h += tau;
  const float mid = 0.5f * (lo + hi);
  const float g = (h < mid ? lo + (mid - lo) * pow((h - lo) / (mid - lo), exponent)
                           : hi - (hi - mid) * pow((hi - h) / (hi - mid), exponent));
  const float4 nl = fi_palette_shift(L, chroma, g, palette);
  const float4 q = (float4)(dot(lab_r0.xyz, nl.xyz), dot(lab_r1.xyz, nl.xyz), dot(lab_r2.xyz, nl.xyz), 0.0f);
  const float4 lms = q * q * q;
  const float4 rgb = (float4)(dot(prt_r0.xyz, lms.xyz), dot(prt_r1.xyz, lms.xyz), dot(prt_r2.xyz, lms.xyz), 0.0f);
  return (float4)(-log10(fmax(rgb.x, 1e-6f)), -log10(fmax(rgb.y, 1e-6f)), -log10(fmax(rgb.z, 1e-6f)), D.w);
}

// Numerically stable softplus: log(1 + exp(x)), algebraically identical to
// the CPU _softplus() branch but written with log1p. The naive
// log(1 + exp(x)) form loses nearly all precision for large negative x,
// where the argument sits just above 1.0 -- that cancellation was the
// dominant source of CPU/GPU divergence, so this stays on the precise
// builtins rather than the native_ approximations.
static inline float4 fi_softplus(const float4 x)
{
  return fmax(x, 0.0f) + log1p(exp(-fabs(x)));
}

// 10^-D, mirroring the CPU's expf(-D * M_LN10)
static inline float4 fi_density_to_linear(const float4 density)
{
  return exp(-density * M_LN10_F);
}

// curve packs (a_sh, a_hl, d_min_eff, d_max_eff), shared by every channel
static inline float4 fi_hd_curve(const float4 v, const float4 curve)
{
  const float4 v1 = curve.z + fi_softplus(curve.y * (v - curve.z)) / curve.y;  // shoulder -> paper white
  // toe scaled to end at paper white, see _toe_scale()
  const float4 range = curve.w - curve.z;
  return curve.w - fi_softplus(curve.x * (curve.w - v1)) * range / fi_softplus(curve.x * range);
}

// the same with per-channel knee sharpness (the per-layer toe and shoulder
// trims), paper white and black from curve.z and curve.w
static inline float4 fi_hd_curve_layers(const float4 v, const float4 curve,
                                        const float4 a_sh, const float4 a_hl)
{
  const float4 v1 = curve.z + fi_softplus(a_hl * (v - curve.z)) / a_hl;
  const float4 range = curve.w - curve.z;
  return curve.w - fi_softplus(a_sh * (curve.w - v1)) * range / fi_softplus(a_sh * range);
}

// mirror of _dye_hue()
static inline float fi_dye_hue(const float4 D)
{
  const float turn = atan2(0.8660254f * (D.y - D.z), D.x - 0.5f * (D.y + D.z)) / (2.0f * M_PI_F);
  return (turn < 0.0f ? turn + 1.0f : turn) * FI_HOLD_COLORS;
}

// mirror of _compress_color(). set is its knee, its brightness and the two
// ends of compress_dark
static inline float4 fi_compress_color(const float4 v, const float16 compress_from, const float4 set)
{
  float froms[16];
  vstore16(compress_from, 0, froms);
  const float room = set.w - set.z;
  const float4 seen = select(v, set.w - room * exp(-(v - set.z) / room), v > set.z);
  const float dense = fmax(seen.x, fmax(seen.y, seen.z));
  const float spread = dense - fmin(seen.x, fmin(seen.y, seen.z));
  const float at = fi_dye_hue(seen);
  const int i = (int)at % FI_HOLD_COLORS, j = (i + 1) % FI_HOLD_COLORS;
  const float w = at - floor(at);
  const float x = spread * (froms[i] + w * (froms[j] - froms[i]));
  if(x < 1e-3f) return v;
  const float k = pow(1.0f + pow(x, set.x), -1.0f / set.x);
  const float bright = 0.2974f * seen.x + 0.6273f * seen.y + 0.0753f * seen.z;
  const float deep = fi_smoothstep01((0.65f - (dense - bright) / spread) / 0.4f);
  float keep = bright + deep * (dense - bright);
  keep += set.y > 0.0f ? set.y * (dense - spread - keep) : -set.y * (dense - keep);
  return keep + k * (v - keep);
}

// mirror of _held_saturation()
static inline float fi_held_saturation(const float4 D, const float separation, const float16 hold_stop,
                                       const float16 hold_reach)
{
  float stops[16], reaches[16];
  vstore16(hold_stop, 0, stops);
  vstore16(hold_reach, 0, reaches);
  const float spread = fmax(D.x, fmax(D.y, D.z)) - fmin(D.x, fmin(D.y, D.z));
  const float at = fi_dye_hue(D);
  const int i = (int)at % FI_HOLD_COLORS, j = (i + 1) % FI_HOLD_COLORS;
  const float w = at - floor(at);
  const float stop = stops[i] + w * (stops[j] - stops[i]);
  const float reach = reaches[i] + w * (reaches[j] - reaches[i]);
  const float left = 1.0f - fmin(spread * reach, 1.0f);
  return stop + (separation - stop) * left * left;
}

/* frame_bw packs the luma-combined B&W equivalents as
     (floor_bw, ceil_bw, slope_bw, pivot_bw)
   out_scale is the mid-gray anchor_scale
   neutral is the neutral-point correction, zero for B&W
   out_r/out_g/out_b are the rows of the print-to-input-profile matrix,
     see _output_matrix()
   dye_separation and layer_density are the dye adjustment, see
     _adjust_dyes()
   layer_toe_k and layer_shoulder_k are the per-layer knee sharpness,
     frame->a_sh_c and a_hl_c; the other layer trims are already in
     frame_slope, frame_pivot and frame_curv
   sep_damping, v_mid and timing_* are the saturation damping and color
     timing, see _adjust_dyes() and _apply_timing()
   skin_protect, skin_hue, skin_range (radians) and skin_chroma are the skin
     protection, blue_protect, blue_hue (the band's center, degrees) and
     blue_scale (its width, 1 by default) the blue protection
   wmode is one of FI_WEIGHTS_*, weights the buffer of each pixel's skin
     and blue weights it writes or reads, two floats a pixel
   toning and tone_* are the B&W toning, as in the module's tuning
   drain_sh, drain_hl, simplify, palette and gather_hues are saturation by tone and
     color simplification, as in the module's tuning; lab_r* and prt_r* are
     the rows of its way back from Oklab to the print
   sat_negative applies the subtractive saturation to the layers' exposures
     before the paper's curve instead of to the print, see _process_print()
   emode is one of FI_EDGE_*, edge the buffer of each pixel's lightness it
     writes, or of what the edge effect adds to its exposure, which it reads
   hold, hold_stop and hold_reach are how the strongest colors are held, as
     in the module's frame, see _held_saturation()
   compress, compress_from and compress_set squeeze strong colors before the
     curve, see _compress_color()
   crosstalk, xt_r/g/b, xt_skin and paper_white are the dye crosstalk, see
     _apply_crosstalk()
   midtone_gamma and mid_c are the per-layer midtone gamma and its centers
     (frame->v_gamma),
     .w for B&W, see _midtone_gamma() */
kernel void
filminversion(read_only image2d_t in, write_only image2d_t out,
              const int width, const int height, const int mode,
              const float4 frame_floor, const float4 frame_ceil,
              const float4 frame_slope, const float4 frame_pivot,
              const float4 frame_curv, const float4 frame_bw, const float4 curve,
              const float bpc_black, const float out_scale, const float4 neutral,
              const float4 out_r, const float4 out_g, const float4 out_b,
              const float dye_separation, const float4 layer_density,
              const float4 layer_toe_k, const float4 layer_shoulder_k,
              const float sep_damping, const float v_mid,
              const float4 timing_shadows, const float4 timing_midtones,
              const float4 timing_highlights,
              const float skin_protect, const float skin_hue, const float skin_range, const float skin_chroma,
              const float blue_protect, const float blue_hue, const float blue_scale,
              const int crosstalk, const float4 xt_r, const float4 xt_g, const float4 xt_b,
              const float xt_skin, const float paper_white, const float4 midtone_gamma, const float4 mid_c,
              const int wmode, global float2 *weights,
              const int toning, const float4 tone_hl, const float4 tone_sh,
              const float4 tone_img, const float4 tone_paper,
              const float tone_split, const float tone_softness,
              const float4 drain_sh, const float4 drain_hl,
              const float simplify, const float palette, const float8 gather_hues,
              const float4 lab_r0, const float4 lab_r1, const float4 lab_r2,
              const float4 prt_r0, const float4 prt_r1, const float4 prt_r2,
              const int sat_negative, const float film_end, const int emode, global float *edge,
              const int hold, const float16 hold_stop, const float16 hold_reach,
              const int compress, const float16 compress_from, const float4 compress_set)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  // the color path below has a float x of its own
  const int pos = mad24(y, width, x);

  const float4 pix = readpixel(in, x, y);

  float4 res;
  // a positive is read the other way round, the brighter the denser, see
  // _input_density()
  const int positive = mode == FI_MODE_POSITIVE || mode == FI_MODE_BW_POSITIVE;
  const float sign = positive ? 1.0f : -1.0f;
  const float offset = positive ? FI_POSITIVE_OFFSET : 0.0f;

  if(mode == FI_MODE_BW || mode == FI_MODE_BW_POSITIVE)
  {
    // B&W: one luminance density, no mask neutralization
    const float luma = fmax(0.2126f * pix.x + 0.7152f * pix.y + 0.0722f * pix.z, FI_DENSITY_EPS);
    const float density = sign * log10(luma) + offset;
    const float range = fmax(frame_bw.y - frame_bw.x, 1e-3f);
    const float normalized = (density - frame_bw.x) / range;
    // invert sign for the log-exposure axis; v_star is already baked into
    // pivot_bw, so no separate "+ v_star" here
    float vb = frame_bw.z * -(normalized - frame_bw.w);
    if(midtone_gamma.w != 0.0f)
      vb += midtone_gamma.w * FI_MIDTONE_WIDTH * tanh((vb - mid_c.w) / FI_MIDTONE_WIDTH);
    if(emode == FI_EDGE_WRITE)
    {
      edge[pos] = vb;
      return;
    }
    if(emode == FI_EDGE_READ) vb += edge[pos];
    const float4 v = (float4)(vb);
    float4 d_print = fi_hd_curve(v, curve);
    if(toning)
    {
      // see the B&W toning in _process_print()
      const float silver = fmax(d_print.x - curve.z, 0.0f);
      const float pos = silver / fmax(curve.w - curve.z, 1e-3f);
      const float w = fi_smoothstep01((pos - tone_split) / tone_softness + 0.5f);
      const float4 t = tone_img + (1.0f - w) * tone_hl + w * tone_sh;
      d_print = fmin(fmin(d_print + silver * t, curve.w) + tone_paper, curve.w);
    }
    const float4 o = out_scale * (fi_density_to_linear(d_print) - bpc_black) / (1.0f - bpc_black);
    res = (float4)(o.x, o.y, o.z, pix.w);
  }
  else
  {
    const float4 density = sign * (float4)(log10(fmax(pix.x, FI_DENSITY_EPS)),
                                     log10(fmax(pix.y, FI_DENSITY_EPS)),
                                     log10(fmax(pix.z, FI_DENSITY_EPS)),
                                     0.0f) + (float4)(offset, offset, offset, 0.0f);

    // the measured per-channel normalization IS the mask neutralization
    const float4 range = fmax(frame_ceil - frame_floor, (float4)1e-3f);
    const float4 normalized = (density - frame_floor) / range + neutral;

    // negative: invert the log-exposure axis. frame_pivot already bakes in
    // v_star; frame_curv is 0 unless Cast Removal found a highlight reference.
    // mirror of _film_bend()
    const float film_width = FI_FILM_GONE - FI_FILM_ENDS;
    const float4 in_film = fmin(normalized, (float4)FI_FILM_ENDS);
    const float4 past = clamp(normalized - FI_FILM_ENDS, 0.0f, film_width);
    const float4 bend = in_film * in_film + FI_FILM_ENDS * past * (2.0f - past / film_width);
    float4 v = frame_slope * -(normalized - frame_pivot) + frame_curv * bend;
    // mirror of _midtone_gamma(); a zero gamma adds nothing
    v += midtone_gamma * FI_MIDTONE_WIDTH * tanh((v - mid_c) / FI_MIDTONE_WIDTH);

    // mirror of _apply_timing()
    const float x = (v.x + v.y + v.z) / 3.0f - v_mid;
    const float w_sh = 1.0f / (1.0f + exp(-FI_ZONE_SHARPNESS * (x - FI_ZONE_SHADOW_OFFSET)));
    const float w_hl = 1.0f - 1.0f / (1.0f + exp(-FI_ZONE_SHARPNESS * (x - FI_ZONE_HIGHLIGHT_OFFSET)));
    const float w_mid = 1.0f - w_sh - w_hl;
    v += w_sh * timing_shadows + w_mid * timing_midtones + w_hl * timing_highlights;
    if(compress) v = fi_compress_color(v, compress_from, compress_set);
    if(emode == FI_EDGE_WRITE)
    {
      edge[pos] = (v.x + v.y + v.z) / 3.0f;
      return;
    }
    if(emode == FI_EDGE_READ) v += (float4)(edge[pos], edge[pos], edge[pos], 0.0f);

    float4 d_print = fi_hd_curve_layers(v, curve, layer_toe_k, layer_shoulder_k);

    // the skin weight is read before the crosstalk, see _process_print()
    float skin = 0.0f;
    if(wmode == FI_WEIGHTS_READ)
      skin = weights[pos].x;
    else if(wmode == FI_WEIGHTS_WRITE || skin_protect > 0.0f || (crosstalk && xt_skin > 0.0f))
    {
      const float4 pre = out_scale * (fi_density_to_linear(d_print) - bpc_black) / (1.0f - bpc_black);
      skin = fi_skin_weight(pre, skin_hue, skin_range, skin_chroma);
    }
    const float xt_share = 1.0f - xt_skin * skin;
    if(crosstalk) d_print = fi_crosstalk(d_print, xt_share, xt_r, xt_g, xt_b, paper_white);

    const float protect = skin_protect * skin;
    float blue = 0.0f;
    if(wmode == FI_WEIGHTS_READ)
      blue = blue_protect * weights[pos].y;
    else if(wmode == FI_WEIGHTS_WRITE || blue_protect > 0.0f)
    {
      const float4 pre = out_scale * (fi_density_to_linear(d_print) - bpc_black) / (1.0f - bpc_black);
      const float w = fi_blue_weight(pre, blue_hue, blue_scale);
      if(wmode == FI_WEIGHTS_WRITE)
      {
        weights[pos] = (float2)(skin, w);
        return;
      }
      blue = blue_protect * w;
    }

    // mirror of _tone_drain()
    const float tpos = clamp(((d_print.x + d_print.y + d_print.z) / 3.0f - curve.z)
                             / fmax(curve.w - curve.z, 1e-3f), 0.0f, 1.0f);
    float drain = 0.0f;
    if(drain_sh.x > 0.0f)
      drain += drain_sh.x * pow(fi_smoothstep01((tpos - drain_sh.y) / drain_sh.z), drain_sh.w);
    if(drain_hl.x > 0.0f)
      drain += drain_hl.x * pow(fi_smoothstep01((drain_hl.y - tpos) / drain_hl.z), drain_hl.w);
    drain = fmin(drain, 1.0f);

    const float separation = hold ? fi_held_saturation(d_print, dye_separation, hold_stop, hold_reach)
                                  : dye_separation;

    // mirror of _adjust_dyes()
    const float lightest = fmin(d_print.x, fmin(d_print.y, d_print.z));
    float k = separation;
    if(sep_damping > 0.0f)
    {
      const float d01 = d_print.x - d_print.y, d12 = d_print.y - d_print.z, d02 = d_print.x - d_print.z;
      const float spread = sqrt((d01 * d01 + d12 * d12 + d02 * d02) / 3.0f);
      const float h = (FI_SEP_DAMPING_REF - spread) / (FI_SEP_DAMPING_REF + spread);
      k = separation > 0.0f
        ? fmin(pow(separation, (1.0f - sep_damping) + sep_damping * h), FI_SEP_DAMPING_MAX)
        : 0.0f;
    }
    if(protect > 0.0f) k = 1.0f + (k - 1.0f) * (1.0f - protect);
    if(blue > 0.0f)
      k = blue <= 1.0f ? 1.0f + (k - 1.0f) * (1.0f - blue) : 1.0f - (1.0f - FI_BLUE_FLOOR) * (blue - 1.0f);
    float4 adjusted;
    if(sat_negative && k != 1.0f)
    {
      // see the saturation in the film in _process_print()
      const float from = fmax(fmin(v.x, fmin(v.y, v.z)), film_end);
      const float4 vs = select(v, (float4)(from) + k * (v - (float4)(from)), isgreater(v, (float4)(from)));
      d_print = fi_hd_curve_layers(vs, curve, layer_toe_k, layer_shoulder_k);
      if(crosstalk) d_print = fi_crosstalk(d_print, xt_share, xt_r, xt_g, xt_b, paper_white);
      adjusted = d_print;
    }
    else
      adjusted = d_print + (k - 1.0f) * (d_print - (float4)(lightest));
    if(simplify > 1.0f || palette > 0.0f)
      adjusted = fi_gather_hues(adjusted, simplify, palette, gather_hues, lab_r0, lab_r1, lab_r2, prt_r0, prt_r1, prt_r2);
    if(drain > 0.0f)
    {
      const float mean = (adjusted.x + adjusted.y + adjusted.z) / 3.0f;
      adjusted = (float4)(mean) + (adjusted - (float4)(mean)) * (1.0f - drain);
    }
    adjusted += layer_density;
    // paper black, whose transmittance bpc_black is: see _adjust_dyes()
    d_print = fmin(fmax(adjusted, fmin(d_print, 0.0f)), -log10(bpc_black));

    res = out_scale * (fi_density_to_linear(d_print) - bpc_black) / (1.0f - bpc_black);
    res.w = pix.w;
  }

  const float4 p = res;
  res.x = dot(out_r.xyz, p.xyz);
  res.y = dot(out_g.xyz, p.xyz);
  res.z = dot(out_b.xyz, p.xyz);

  write_imagef(out, (int2)(x, y), res);
}

// mirror of _edge_delta(): light holds each pixel's lightness, edge the
// same blurred, which is replaced by what each pixel's exposure gains
kernel void
filminversion_edge(global const float *light, global float *edge, const int width, const int height,
                   const float amount, const float threshold, const float halo)
{
  const int x = get_global_id(0);
  const int y = get_global_id(1);
  if(x >= width || y >= height) return;
  const int i = mad24(y, width, x);
  const float e = light[i];
  const float diff = e - edge[i];
  const float detail = threshold > 0.0f ? diff - threshold * tanh(diff / threshold) : diff;
  const float sharp = e + amount * detail;
  float lo = e, hi = e;
  for(int dy = -1; dy <= 1; dy++)
    for(int dx = -1; dx <= 1; dx++)
    {
      const int yy = clamp(y + dy, 0, height - 1), xx = clamp(x + dx, 0, width - 1);
      const float n = light[mad24(yy, width, xx)];
      lo = fmin(lo, n);
      hi = fmax(hi, n);
    }
  const float held = sharp + halo * (clamp(sharp, lo, hi) - sharp);
  edge[i] = held - e;
}
