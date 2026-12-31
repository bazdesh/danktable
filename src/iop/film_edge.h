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


// the uneven edge around a picture, shared by film gate and film holder:
// the canvas grows, and an opening with rounded corners is laid over what
// comes in. what happens outside the opening is up to the module

#pragma once

#include "bauhaus/bauhaus.h"
#include "develop/imageop.h"
#include "develop/imageop_gui.h"

// the sliders both modules have, sizes in percent of the long side
typedef struct dt_film_edge_params_t
{
  float short_sides, long_sides, overlap;
  float shift_along, shift_across, rotation, jitter;
  float corner, softness, waviness, roughness, bow;
  int variant;
  uint32_t salt;           // keeps the two modules from drawing the same edge
  gboolean shift_opening;  // shift moves the opening, not the canvas around it
  int notch;               // how many notches, 0 for none
  float notch_at;          // 0 to 100, along the side it is on
  float flare;
  float corner_uneven;     // how much the corners differ from each other
  gboolean turned_cw;      // which way the camera was turned for a vertical
  float skew;              // how far the short sides lean, in degrees
  float sides_uneven;      // angle of each side on its own, in degrees
  float nicks;             // where a file slipped, 1 is like on scans
} dt_film_edge_params_t;

// what film gate keeps for a pipe. film holder reads it to know where the
// picture ends
typedef struct dt_film_gate_data_t
{
  dt_film_edge_params_t edge;
  float fog;
} dt_film_gate_data_t;

// where the picture sits in the bigger canvas and how the opening is laid
// over it, worked out the same way for every pipe and every call
typedef struct dt_film_edge_t
{
  int bl, bt, br, bb;      // border in pixels of this pipe's full image
  float cs, sn;            // rotation of the opening
  float hx, hy;            // half size of the picture, in long sides
  float ax, ay;            // half size of the opening, in long sides
  float over[4];           // least cover left, right, top, bottom
  float wav, rough, corner, soft;  // in long sides, corner is the largest
  float corners[4];        // left and right at the top, then at the bottom
  float bow;
  float lean[4];           // slope of each side
  float nicks;             // 0 for none
  float nick_most;         // the furthest one may go out
  float blur;              // of the small bumps, in lengths of them
  int notch_edge;          // the side with the notch, -1 for none
  float notch_at, notch_half, notch_depth, notch_gap;
  int long_edge;           // the first of the two long sides
  float flare[2];          // of left and right, of top and bottom
  float flare_end[2];      // where these sides end in the flared corners
  float reach;             // the furthest the edge comes into the picture
  uint32_t seed;
  float phase;             // a random number per image, -1 to 1
} dt_film_edge_t;

// the picture on the pixel grid of one processing call
typedef struct dt_film_edge_grid_t
{
  int ox, oy, pw, ph;      // place and size of the scaled picture
  float to_l, cx, cy;      // from its pixels to long sides from its center
} dt_film_edge_grid_t;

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

// how much of a detail of size 1 is left after a blur
static inline float _in_focus(const float blur)
{
  return blur > 0.0f ? expf(-0.63f * blur * blur) : 1.0f;
}

// smooth random line between 0 and 1, a few layers from coarse to fine. a
// blur, in lengths of the coarsest, takes the finest away first
static inline float _wobble(const float t, const int layers, float blur, uint32_t seed)
{
  float sum = 0.0f, norm = 0.0f, amp = 1.0f, x = t;
  for(int k = 0; k < layers; k++)
  {
    const float f = floorf(x);
    const float r = x - f;
    const float w = r * r * (3.0f - 2.0f * r);
    const int i = (int)f;
    const float v = _cell(i, seed) + (_cell(i + 1, seed) - _cell(i, seed)) * w;
    sum += amp * (blur > 0.0f ? 0.5f + (v - 0.5f) * _in_focus(blur) : v);
    norm += amp;
    amp *= 0.5f;
    blur *= 2.0f;
    x *= 2.0f;
    seed += 0x632be5abU;
  }
  return sum / norm;
}

// wave lengths of the two kinds of unevenness, in long sides
#define FILM_EDGE_WAVE_LENGTH 0.08f
#define FILM_EDGE_ROUGH_LENGTH 0.004f

// how far a straight line at distance h from the center comes in at position
// t when it is bent like by a lens. it never goes out past where it was, so
// bent outwards the ends come in, bent inwards the middle does
static inline float _bow(const float bow, const float h, const float t, const float end)
{
  return bow * h * (bow < 0.0f ? t * t - end * end : t * t);
}

// how much a side has spread out at distance d from its end. measured on 6x7
// frames: a long side does it in one bend, a short one with a small step
static inline float _flare(const float d, const gboolean is_long)
{
  if(is_long)
  {
    const float n = CLAMP(1.0f - d / 0.022f, 0.0f, 1.0f);
    return n * n * (3.0f - 2.0f * n);
  }
  const float n = CLAMP(1.0f - (d - 0.012f) / 0.02f, 0.0f, 1.0f);
  return 0.75f * n * n + 0.25f * CLAMP((0.015f - d) / 0.003f, 0.0f, 1.0f);
}

// a round notch: an arc that runs out softly at its ends, d from its middle
static inline float _round_notch(const float d, const float half, const float depth)
{
  const float radius = 0.5f * (half * half + depth * depth) / depth;
  const float arc = sqrtf(fmaxf(radius * radius - d * d, 0.0f)) - radius + depth;
  const float ends = 0.67f * depth;
  const float n = fmaxf(arc + ends, 0.0f);
  return arc > ends ? arc : 0.25f * n * n / ends;
}

// marks a camera leaves on every frame, how far they go out at position t
// along edge e: a notch in the gate (one round or two V-shaped ones), and
// corners that flare where the film rails end before the rollers
static inline float _marks(const dt_film_edge_t *const g, const int e, const float t)
{
  float out = 0.0f;
  const int k = e >> 1;
  if(g->flare[k] > 0.0f)
    out += g->flare[k] * _flare(g->flare_end[k] - fabsf(t), (e & 2) == g->long_edge);
  if(e == g->notch_edge)
  {
    const float d = fabsf(fabsf(t - g->notch_at) - 0.5f * g->notch_gap);
    out += g->notch_gap > 0.0f ? g->notch_depth * fmaxf(1.0f - d / g->notch_half, 0.0f)
                               : _round_notch(d, g->notch_half, g->notch_depth);
  }
  return out;
}

// how far a side with this slope comes in at position t. like the bow it never
// goes out past where it was, so one end stays and the other one comes in
static inline float _lean(const float slope, const float t, const float end)
{
  return slope * t + fabsf(slope) * end;
}

// where a file slipped when someone cut the opening by hand, how far the edge
// goes out at position t along edge e, between -end and end. most of them are on
// the way into a corner, on scans at 3 to 9% of the long side from it. the
// corner itself is often not filed as far as the rest
static inline float _nicks(const uint32_t seed, const int e, const float t, const float end)
{
  float out = 0.0f, shelf = 0.0f;
  for(int k = 0; k < 4; k++)
  {
    const uint32_t s = _hash(seed + 0x2c1b3c6dU * (uint32_t)(4 * e + k + 1));
    if(_cell(0, s) > (k < 2 ? 0.8f : 0.6f)) continue;
    const float way = k == 0 ? -1.0f : 1.0f;
    const float at = k < 2 ? way * (end - 0.03f - 0.06f * _cell(1, s))
                           : (1.4f * _cell(1, s) - 0.7f) * end;
    const float wide = 0.008f + 0.016f * _cell(2, s) * _cell(3, s);
    const float deep = (k < 2 ? 1.0f : 0.5f) * (0.0012f + 0.0048f * _cell(4, s) * _cell(5, s));
    // one of its sides is steeper
    const float steep = 0.9f * _cell(6, s) - 0.45f;
    const float d = (t - at) / wide;
    const float n = CLAMP(1.25f * (1.0f - fabsf(d) / (d > 0.0f ? 1.0f + steep : 1.0f - steep)), 0.0f, 1.0f);
    out = fmaxf(out, deep * n * n * (3.0f - 2.0f * n));
    if(k < 2)
    {
      const float c = CLAMP((way * (t - at)) / 0.014f, 0.0f, 1.0f);
      shelf = fmaxf(shelf, 0.0025f * _cell(7, s) * c * c * (3.0f - 2.0f * c));
    }
  }
  return out - shelf;
}

// how far the edge comes into the opening at position t along edge e
static inline float _edge(const dt_film_edge_t *const g, const int e, const float t)
{
  const uint32_t s = g->seed + 0x1000193U * (uint32_t)(e + 1);
  return g->over[e] - _marks(g, e, t)
    + g->wav * _wobble(t / FILM_EDGE_WAVE_LENGTH, 2, 0.0f, s)
    + g->rough * _wobble(t / FILM_EDGE_ROUGH_LENGTH, 3, g->blur, s ^ 0x5bd1e995U)
    + (e < 2 ? _bow(g->bow, g->ax, t, g->ay) : _bow(g->bow, g->ay, t, g->ax))
    + _lean(g->lean[e], t, e < 2 ? g->ay : g->ax);
}

// how much further out it is there because of nicks. near is how far the place
// is outside the edge: from well inside the opening none of them shows
static inline float _nick(const dt_film_edge_t *const g, const int e, const float t, const float near)
{
  if(g->nicks <= 0.0f || near < -0.07f) return 0.0f;
  return fminf(g->nicks * _nicks(g->seed, e, t, e < 2 ? g->ay : g->ax), g->nick_most);
}

// distance of (x, y) from the opening's edge, negative inside, all in long
// sides and from the picture's center
static inline float _edge_distance(const dt_film_edge_t *const g, const float x, const float y)
{
  const float u = g->cs * x + g->sn * y;
  const float v = -g->sn * x + g->cs * y;

  // far enough inside that no edge, corner or softness can reach
  const float clear = g->reach + g->corner + g->soft;
  if(fabsf(u) < g->ax - clear && fabsf(v) < g->ay - clear) return -1.0f;

  float left = _edge(g, 0, v) - g->ax - u;
  float right = _edge(g, 1, v) - g->ax + u;
  float top = _edge(g, 2, u) - g->ay - v;
  float bottom = _edge(g, 3, u) - g->ay + v;
  left -= _nick(g, 0, v, left);
  right -= _nick(g, 1, v, right);
  top -= _nick(g, 2, u, top);
  bottom -= _nick(g, 3, u, bottom);

  // a rectangle with rounded corners
  const float corner = g->corners[(v > 0.0f ? 2 : 0) + (u > 0.0f ? 1 : 0)];
  const float qx = fmaxf(left, right) + corner;
  const float qy = fmaxf(top, bottom) + corner;
  const float ox = fmaxf(qx, 0.0f), oy = fmaxf(qy, 0.0f);
  return sqrtf(ox * ox + oy * oy) + fminf(fmaxf(qx, qy), 0.0f) - corner;
}

// from 1 well inside to 0 well outside
static inline float _fade(const float dist, const float soft)
{
  const float t = CLAMP(0.5f - dist / (2.0f * soft), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// how much of the picture shows at (x, y)
static inline float _opening(const dt_film_edge_t *const g, const float x, const float y)
{
  return _fade(_edge_distance(g, x, y), g->soft);
}

// width and height are the full size of the picture in this pipe, scale is
// how many output pixels one full pixel makes (for the softness floor)
static inline void _film_edge_setup(const dt_film_edge_params_t *const d,
                                    const dt_imgid_t imgid,
                                    const int width,
                                    const int height,
                                    const float scale,
                                    dt_film_edge_t *const g)
{
  const float L = (float)MAX(width, height);

  // the random placement changes with the image, the edge does not:
  // a camera's gate is the same on every frame, the scan is not
  const uint32_t pseed = _hash((uint32_t)imgid * 0x27d4eb2fU
                               ^ _hash((uint32_t)d->variant + 77U + d->salt));
  const float jx = 2.0f * _cell(1, pseed) - 1.0f;
  const float jy = 2.0f * _cell(2, pseed) - 1.0f;
  const float jr = 2.0f * _cell(3, pseed) - 1.0f;
  const float amount = d->jitter / 100.0f;
  g->phase = amount * (2.0f * _cell(4, pseed) - 1.0f);

  // widths and shifts belong to the film, so they turn with the camera. turned
  // counterclockwise it has its bottom on the right and its right side on top
  const gboolean tall = height > width;
  const float turned = d->turned_cw ? -1.0f : 1.0f;
  const float mx = (tall ? turned * d->shift_across : d->shift_along) / 100.0f;
  const float my = (tall ? -turned * d->shift_along : d->shift_across) / 100.0f;
  const float sx = CLAMP(mx + amount * jx, -1.0f, 1.0f);
  const float sy = CLAMP(my + amount * jy, -1.0f, 1.0f);
  const float side = L * (tall ? d->long_sides : d->short_sides) / 100.0f;
  const float tb = L * (tall ? d->short_sides : d->long_sides) / 100.0f;
  const float cx = d->shift_opening ? 0.0f : sx;
  const float cy = d->shift_opening ? 0.0f : sy;

  g->bl = (int)roundf(side * (1.0f + cx));
  g->br = (int)roundf(side * (1.0f - cx));
  g->bt = (int)roundf(tb * (1.0f + cy));
  g->bb = (int)roundf(tb * (1.0f - cy));

  // one degree of tilt at full random placement
  const float angle = (d->rotation + amount * jr) * (float)M_PI / 180.0f;
  g->cs = cosf(angle);
  g->sn = sinf(angle);

  // a tilted opening is made a little smaller so it stays on the picture
  const float hx = 0.5f * width / L;
  const float hy = 0.5f * height / L;
  const float as = fabsf(g->sn), ac = fabsf(g->cs);
  const float fit = fminf(1.0f, fminf(hx / (hx * ac + hy * as), hy / (hx * as + hy * ac)));
  g->hx = hx;
  g->hy = hy;
  g->ax = hx * fit;
  g->ay = hy * fit;

  const float overlap = d->overlap / 100.0f;
  for(int e = 0; e < 4; e++) g->over[e] = overlap;
  if(d->shift_opening)
  {
    // what one side covers less the other covers more. the soft edge has to
    // end on the picture, there is nothing to fade from past it
    const float least = d->softness / 100.0f;
    g->over[0] = fmaxf(overlap * (1.0f + sx), least);
    g->over[1] = fmaxf(overlap * (1.0f - sx), least);
    g->over[2] = fmaxf(overlap * (1.0f + sy), least);
    g->over[3] = fmaxf(overlap * (1.0f - sy), least);
  }

  // the marks are part of the camera, so they turn with it too
  g->notch_edge = -1;
  if(d->notch > 0)
  {
    const float at = d->notch_at / 50.0f - 1.0f;
    if(d->notch == 1)
    {
      // measured on two 6x7 frames: at the bottom, near the right. on vertical
      // photos always on the right, whichever way the camera was turned
      g->notch_edge = tall ? 1 : 3;
      g->notch_at = tall ? -at * g->ay : at * g->ax;
      g->notch_half = 0.0098f;
      g->notch_depth = 0.0034f;
      g->notch_gap = 0.0f;
    }
    else
    {
      // the pair on 6x6 backs, about 4.8 mm apart, on the left
      g->notch_edge = !tall ? 0 : d->turned_cw ? 2 : 3;
      g->notch_at = !tall ? at * g->ay : d->turned_cw ? -at * g->ax : at * g->ax;
      g->notch_half = 0.008f;
      g->notch_depth = 0.008f;
      g->notch_gap = 0.085f;
    }
  }
  // the short sides spread out about two thirds as far
  g->long_edge = tall ? 0 : 2;
  g->flare[0] = d->flare / 100.0f * (tall ? 1.0f : 0.67f);
  g->flare[1] = d->flare / 100.0f * (tall ? 0.67f : 1.0f);
  // they go out from the edge, and there has to be picture for that
  for(int e = 0; e < 4; e++)
  {
    const float out = g->flare[e >> 1]
      + (e == g->notch_edge ? g->notch_depth : 0.0f);
    if(out > 0.0f) g->over[e] = fmaxf(g->over[e], out + d->softness / 100.0f);
  }

  // the slider is what the ends of a long side come in by; a lens bends the
  // short sides less, and _bow() works that out from their distance
  const float hl = fmaxf(hx, hy), hs = fminf(hx, hy);
  g->bow = d->bow / 100.0f / (hs * hl * hl);

  g->wav = d->waviness / 100.0f;
  g->rough = d->roughness / 100.0f;
  // the uneven edge comes in by half of its size on average
  const float uneven = 0.5f * (g->wav + g->rough);
  g->flare_end[0] = g->ay - fminf(g->over[2], g->over[3]) - uneven + g->flare[1];
  g->flare_end[1] = g->ax - fminf(g->over[0], g->over[1]) - uneven + g->flare[0];
  g->reach = fmaxf(fmaxf(g->over[0], g->over[1]), fmaxf(g->over[2], g->over[3]))
    + g->wav + g->rough + fabsf(d->bow) / 100.0f;
  g->seed = _hash((uint32_t)d->variant * 0x85ebca6bU + 1U + d->salt);

  // cut by hand along a line, a long side comes out straighter than a short
  // one: on scans of filed out holders 0.2 to 0.4 degrees against 1 to 2
  const float degrees = (float)M_PI / 180.0f;
  const float straighter = (hs * hs) / (hl * hl);
  float most = 0.0f;
  for(int e = 0; e < 4; e++)
  {
    const gboolean is_long = (e & 2) == g->long_edge;
    // never close to 0, or there would be nothing to see
    const float c = 2.0f * _cell(e, g->seed ^ 0x1b56c4e9U) - 1.0f;
    const float own = c < 0.0f ? 0.6f * c - 0.4f : 0.6f * c + 0.4f;
    // both short sides lean the same way, which is in on one and out on the other
    const float both = is_long ? 0.0f : tanf(d->skew * degrees) * (e & 1 ? -1.0f : 1.0f);
    g->lean[e] = both + tanf(d->sides_uneven * degrees) * own * (is_long ? straighter : 1.0f);
    most = fmaxf(most, 2.0f * fabsf(g->lean[e]) * (e < 2 ? g->ay : g->ax));
  }
  g->reach += most;
  g->nicks = d->nicks;
  g->nick_most = 1.0f;
  g->reach += 0.0025f * d->nicks;
  g->corner = 0.0f;
  for(int k = 0; k < 4; k++)
  {
    const float own = 1.0f + d->corner_uneven / 100.0f * (2.0f * _cell(k, g->seed ^ 0x2f0b4c47U) - 1.0f);
    g->corners[k] = fminf(own * d->corner / 100.0f, 0.9f * fminf(g->ax, g->ay));
    g->corner = fmaxf(g->corner, g->corners[k]);
  }
  // never sharper than about one screen pixel, so small views don't stair-step
  g->blur = 0.0f;
  g->soft = fmaxf(d->softness / 100.0f, 0.8f / (L * fmaxf(scale, 1e-6f)));
}

static inline void _film_edge_grid(const dt_film_edge_t *const g,
                                   const dt_dev_pixelpipe_iop_t *const piece,
                                   const float s,
                                   dt_film_edge_grid_t *const m)
{
  const int W = piece->buf_in.width;
  const int H = piece->buf_in.height;
  m->ox = (int)roundf(g->bl * s);
  m->oy = (int)roundf(g->bt * s);
  m->pw = MAX(1, (int)roundf(W * s));
  m->ph = MAX(1, (int)roundf(H * s));
  m->to_l = 1.0f / (s * MAX(W, H));
  m->cx = 0.5f * W * s;
  m->cy = 0.5f * H * s;
}

// only the part of the picture that shows in the requested area
static inline void _film_edge_roi_in(const dt_film_edge_t *const g,
                                     const dt_dev_pixelpipe_iop_t *const piece,
                                     const dt_iop_roi_t *const roi_out,
                                     dt_iop_roi_t *const roi_in)
{
  *roi_in = *roi_out;
  dt_film_edge_grid_t m;
  _film_edge_grid(g, piece, roi_out->scale, &m);

  const int x0 = CLAMP(roi_out->x - m.ox, 0, m.pw - 1);
  const int y0 = CLAMP(roi_out->y - m.oy, 0, m.ph - 1);
  const int x1 = CLAMP(roi_out->x + roi_out->width - m.ox, 0, m.pw);
  const int y1 = CLAMP(roi_out->y + roi_out->height - m.oy, 0, m.ph);

  roi_in->x = x0;
  roi_in->y = y0;
  roi_in->width = MAX(1, x1 - x0);
  roi_in->height = MAX(1, y1 - y0);
}

static inline void _film_edge_move(float *const points,
                                   const size_t points_count,
                                   const float dx,
                                   const float dy)
{
  float *const pts = DT_IS_ALIGNED(points);
  DT_OMP_FOR(if(points_count > 100))
  for(size_t i = 0; i < points_count * 2; i += 2)
  {
    pts[i] += dx;
    pts[i + 1] += dy;
  }
}

// a mask only moves along with the picture, the added canvas is empty
static inline void _film_edge_mask(const dt_film_edge_t *const g,
                                   const dt_dev_pixelpipe_iop_t *const piece,
                                   const float *const in,
                                   float *const out,
                                   const dt_iop_roi_t *const roi_in,
                                   const dt_iop_roi_t *const roi_out)
{
  dt_film_edge_grid_t m;
  _film_edge_grid(g, piece, roi_out->scale, &m);
  const int ow = roi_out->width;
  const int oh = roi_out->height;

  DT_OMP_FOR()
  for(int j = 0; j < oh; j++)
  {
    const int iy = roi_out->y + j - m.oy - roi_in->y;
    float *const o = out + (size_t)j * ow;
    for(int i = 0; i < ow; i++)
    {
      const int ix = roi_out->x + i - m.ox - roi_in->x;
      const gboolean inside = ix >= 0 && ix < roi_in->width && iy >= 0 && iy < roi_in->height;
      o[i] = inside ? in[(size_t)iy * roi_in->width + ix] : 0.0f;
    }
  }
}

// a frame of 35 mm film is this long
#define FRAME_MM 36.0f

// how much of the film's length is picture: what film gate got, compared to
// what it made of it
static inline float _picture_share(const dt_dev_pixelpipe_iop_t *const piece)
{
  for(const GList *l = piece->pipe->nodes; l; l = g_list_next(l))
  {
    const dt_dev_pixelpipe_iop_t *const p = l->data;
    if(p == piece) break;
    if(!p->enabled || !dt_iop_module_is(p->module, "filmgate")) continue;
    const gboolean wide = p->buf_in.width >= p->buf_in.height;
    const float in = wide ? p->buf_in.width : p->buf_in.height;
    const float out = wide ? p->buf_out.width : p->buf_out.height;
    if(in > 0.0f && out >= in) return in / out;
  }
  return 1.0f;
}

// the black frame that film gate drew earlier in the pipe, for the modules that
// have to keep off the picture inside it
typedef struct dt_film_frame_t
{
  gboolean drawn;
  dt_film_edge_t gate;
  float scale, dx, dy;     // from here to the picture that film gate got
} dt_film_frame_t;

static inline void _film_frame_setup(const dt_dev_pixelpipe_iop_t *const piece,
                                     const float scale,
                                     dt_film_frame_t *const f)
{
  memset(f, 0, sizeof(*f));
  for(const GList *l = piece->pipe->nodes; l; l = g_list_next(l))
  {
    const dt_dev_pixelpipe_iop_t *const p = l->data;
    if(p == piece) return;
    if(!p->enabled || !dt_iop_module_is(p->module, "filmgate")) continue;
    // something in between may have cut or turned it
    if(abs(p->buf_out.width - piece->buf_in.width) > 2
       || abs(p->buf_out.height - piece->buf_in.height) > 2) return;
    const dt_film_gate_data_t *const gate = p->data;
    const float side = MAX(p->buf_in.width, p->buf_in.height);
    _film_edge_setup(&gate->edge, piece->pipe->image.id, p->buf_in.width, p->buf_in.height, scale, &f->gate);
    f->scale = MAX(piece->buf_in.width, piece->buf_in.height) / side;
    f->dx = 0.5f * (f->gate.br - f->gate.bl) / side;
    f->dy = 0.5f * (f->gate.bb - f->gate.bt) / side;
    f->drawn = TRUE;
    return;
  }
}

// how far the picture is away, below 0 on it
static inline float _to_picture(const dt_film_frame_t *const f, const float x, const float y)
{
  return f->drawn
    ? _edge_distance(&f->gate, x * f->scale + f->dx, y * f->scale + f->dy) - f->gate.soft : 0.0f;
}

// from 0 on the picture to 1 on the frame around it
static inline float _off_picture(const dt_film_frame_t *const f, const float x, const float y)
{
  return CLAMP(_to_picture(f, x, y) / 0.0025f, 0.0f, 1.0f);
}

// small values need most of the travel
static float _square_curve(const float value, const dt_bauhaus_curve_t dir)
{
  return dir == DT_BAUHAUS_SET ? sqrtf(fmaxf(value, 0.0f)) : value * value;
}

static inline GtkWidget *_film_edge_slider(dt_iop_module_t *self,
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

// new widgets go into the section from here on. each one gets a box of its own,
// as sections put into the same box end up in reverse order
static inline void _start_section(dt_iop_module_t *self,
                                  GtkWidget *const page,
                                  dt_gui_collapsible_section_t *const section,
                                  const char *const confname,
                                  const char *const label)
{
  GtkWidget *const box = dt_gui_vbox();
  dt_gui_box_add(page, box);
  dt_gui_new_collapsible_section(section, confname, label, GTK_BOX(box), DT_ACTION(self));
  self->widget = GTK_WIDGET(section->container);
}

// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.sh
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
