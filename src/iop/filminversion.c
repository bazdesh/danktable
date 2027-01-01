/*
    This file is part of darktable,
    Copyright (C) 2020-2024 darktable developers.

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
#include "common/color_picker.h"
#include "common/darktable.h"
#include "common/gaussian.h"
#include "common/matrices.h"
#include "common/iop_profile.h"
#include "control/control.h"
#include "develop/develop.h"
#include "develop/imageop.h"
#include "develop/imageop_math.h"
#include "develop/imageop_gui.h"
#include "develop/openmp_maths.h"
#include "develop/pixelpipe_cache.h"
#include "develop/pixelpipe_hb.h"
#include "develop/tiling.h"
#include "dtgtk/paint.h"
#include "gui/accelerators.h"
#include "gui/gtk.h"
#include "gui/presets.h"
#include "gui/color_picker_proxy.h"
#include "iop/iop_api.h"
#include "libs/colorpicker.h"
#include "libs/lib.h"

#include <glib.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** Turns a color or black and white film negative into a print.
 *
 * The module first measures the negative: how dense the bare film is, how
 * dense the densest parts get and where the middle of the picture sits. It
 * does this once, when it is first switched on, after a reset or when the
 * measure area picker is used, and keeps the result, so cropping or changing
 * earlier modules does not change it.
 *
 * It then prints the negative the way photographic paper would, rolling off
 * softly into paper white and paper black, so the result is already finished
 * and needs no tone mapper after it. The contrast, layer curves, saturation,
 * color timing and crosstalk controls all work on the densities of the
 * negative and the print, the way film and paper behave.
 *
 * It can also print a positive, a slide or a digital picture, onto the same
 * paper: then it reads the picture's light the way it would read a
 * negative's density, the brighter the denser, so everything after that
 * works as it does for a negative. There is no film base to remove, and
 * the measurement sets the exposure and the contrast.
 *
 * Its default place is before exposure, for scanned negatives; it also works
 * later in the pipe, after the input color profile.
 *
 * The print model and most of its numbers are adapted from NegPy
 * (https://github.com/marcinz606/NegPy), Copyright the NegPy authors,
 * licensed GPLv3, reused here under GPLv3.
 **/

#define DENSITY_EPS 1e-10f
#define HD_D_MIN 0.06f                 // paper white floor (NegPy default)
#define HD_D_MAX 2.3f                  // physical paper black ceiling (NegPy default)
#define HD_TOE_SHARPNESS_BASE 4.0f     // NegPy toe_sharpness_base
#define HD_SHOULDER_SHARPNESS_BASE 3.0f// NegPy shoulder_sharpness_base
#define HD_TOESHOULDER_WIDTH_REF 2.5f  // NegPy toeshoulder_width_ref
#define HD_TOE_HEIGHT 0.90f            // NegPy toe_height
#define HD_SHOULDER_HEIGHT 0.35f       // NegPy shoulder_height
#define HD_GRADE_CONTRAST_SCALE 2.2f   // NegPy grade_contrast_scale

// the print curve's fixed settings, at what used to be the sliders' defaults
#define HD_GRADE 127.5f                // ISO-R paper grade
#define HD_DENSITY 0.5f                // density shift before the curve
#define HD_CAST_REMOVAL_STRENGTH 0.5f  // NegPy's own Cast Removal default

// Grade-coupled toe/shoulder: hard grades (high slope) physically have
// snappier toes and more compressed shoulders. slope_norm runs 0 (softest
// grade) to 1 (hardest); applied unconditionally, matching NegPy
// (grade_coupled_shape has no on/off toggle either).
#define HD_TOE_GRADE_STRENGTH (0.15f * 0.35f / 0.90f) // NegPy toe_grade_strength
#define HD_SHOULDER_GRADE_STRENGTH 0.12f               // NegPy shoulder_grade_strength

// Print density the pivot is solved onto, independent of grade/toe/shoulder
// (NegPy anchor_target_density). A fixed density deep in the straight-line
// region keeps density/exposure predictable instead of drifting into the
// shoulder knee. See _solve_v_star().
#define HD_ANCHOR_TARGET_DENSITY 0.75f

// Section 3B (per-channel floor/ceiling normalization): reduces the
// measured area to a coarse block-median grid, then measures three things
// from it -- the floor/ceiling normalization range (see _measure_bounds()),
// its luma-weighted spread (floor_ceil_range), and the tighter P10-P90
// "textural" range. The latter two feed HD_AUTO_GRADE_*'s damping formula,
// which is what sets the slope-scaling density_range, NOT either raw
// measurement directly.
#define HD_GRID_TARGET 1024        // NegPy analysis_grid
// Fraction of width/height trimmed off each edge of the whole-frame
// measurement (NegPy analysis_buffer default), so uncropped scan borders
// (rebate, sprocket holes) don't pollute the statistics. A picked area is
// taken as drawn, as NegPy does with its analysis_rect.
#define HD_ANALYSIS_EDGE_MARGIN 0.05f
// Scans routinely include far more than that: the film rebate, the holder,
// or plain negative space around the frame. Such regions are optically flat
// and sit at one extreme of the density range, so they drag the floor and
// ceiling percentiles -- and with them the neutral axis -- away from the
// picture. A grid cell is discarded when it carries no texture, is reachable
// from the frame border, and is either clearly thinner than the textured
// content or so dense that it can only be a holder. A sky is just as smooth
// and bright, and reaches the border too, but film never gets that dense.
#define HD_REBATE_FLATNESS 0.010f   // mean |neighbour delta| in log10 density
#define HD_REBATE_SEPARATION 0.15f  // log10 density away from the content median
#define HD_HOLDER_DENSITY 1.5f      // log10 density above the picture's thin end
#define HD_REBATE_MIN_KEEP 0.20f    // never discard more than 80% of the grid
#define HD_REBATE_MIN_CELLS 64      // nor leave fewer cells than this to measure
// What is white, how contrasty and how bright the picture is, and its cast
// are read only where there is detail, as NegPy's meters do: a sky, a wall or
// a dark background says little about them, and a blue sky is not white.
// Squares of 2x2 blocks count when their blocks differ enough.
#define HD_DETAIL_BLOCK 8           // NegPy activity_block
#define HD_DETAIL_DENSITY 0.05f     // NegPy activity_gate_density, log10 density
#define HD_DETAIL_MIN_SHARE 0.05f   // NegPy activity_min_fraction, below it all cells count
#define HD_DETAIL_MIN_CELLS 6000    // fewer are not enough to find white in

// NegPy's bounds pass (normalization.py analyze_log_exposure_bounds_from_log
// and negpy_core bounds.rs same_pixel_color_floor_refs), see _measure_bounds().
// Percentiles, not fractions.
#define HD_BOUNDS_LUMA_CLIP 0.01         // NegPy base_luma_clip
#define HD_BOUNDS_COLOR_CLIP 1.0         // NegPy base_color_clip
#define HD_BOUNDS_BAND_WIDTH 4.0         // NegPy color_bounds_band_width
#define HD_BOUNDS_CHROMA_QUANTILE 0.30   // NegPy neutral_axis_chroma_quantile
#define HD_BOUNDS_CHROMA_CAP 0.29        // NegPy neutral_axis_chroma_cap
#define HD_BOUNDS_FIRST_PASS_CAP 0.55    // NegPy neutral_axis_first_pass_cap
#define HD_BOUNDS_MIN_CELLS 64           // NegPy neutral_axis_min_pixels
// NegPy's luma weights for the bounds pass only (negpy/domain/types.py); the
// rest of this file still weights by Rec.709
#define HD_BOUNDS_LUMA_R 0.2974
#define HD_BOUNDS_LUMA_G 0.6273
#define HD_BOUNDS_LUMA_B 0.0753
// NegPy's to_log_density clamps transmittance to [1e-6, 1]
#define HD_BOUNDS_MAX_DENSITY 6.0f
// how the three layers' ranges compare to each other on color negative film:
// the average of 16 stocks, each scanned in four kinds of light (red was
// 0.83 to 1.24 of green, blue 0.95 to 1.38)
#define HD_FILM_RANGE_R 0.9
#define HD_FILM_RANGE_B 1.1
// a measured range is believed up to the first difference between the layers
// (natural log, film taken out) and not at all from the second
#define HD_FILM_RANGE_TRUST 0.45
#define HD_FILM_RANGE_DOUBT 0.8
// the same for how colored the brightest parts are at their most neutral:
// 0.01 to 0.15 on ordinary photos, above 0.3 under colored stage lights
#define HD_FILM_CHROMA_TRUST 0.18
#define HD_FILM_CHROMA_DOUBT 0.30
// the hardest grade range then, about what a contrasty photo gets: the tones
// of colored light say little about the picture's contrast
#define HD_FILM_RANGE_GRADE 1.6f

#define HD_TEXTURAL_LO_PERCENTILE 10.0f  // NegPy textural_range_clip=10.0
#define HD_TEXTURAL_HI_PERCENTILE 90.0f
#define HD_TEXTURAL_RANGE_MIN 0.3f
#define HD_TEXTURAL_RANGE_MAX 3.5f
// Deliberately lower than NegPy's slope_min=2.0: with HD_GRADE_CONTRAST_SCALE
// lowered from NegPy's 2.9 for a softer baseline look, base_slope sits right
// around 2.0 for a nominal image, and a 2.0 floor would pin it there.
#define HD_SLOPE_MIN 1.0f          // NegPy slope_min = 2.0
#define HD_SLOPE_MAX 10.0f         // NegPy slope_max

// Holds printed midtone contrast partially constant by damping the
// floor_ceil/textural ratio toward a canonical "normal negative" ratio, so
// an unusually flat or contrasty frame doesn't swing the slope as hard as
// its raw measured range would.
#define HD_AUTO_GRADE_TARGET 0.6f
#define HD_AUTO_GRADE_STRENGTH 0.5f
#define HD_AUTO_GRADE_NOMINAL_RATIO 2.0f

// The reference tone (a typical negative's normalized median) the pivot is
// centered on, and how strongly the density shift moves it.
#define HD_ASSUMED_ANCHOR 0.46f
#define HD_DENSITY_MULTIPLIER 0.2f

// Auto exposure anchor: HD_ASSUMED_ANCHOR is a generic guess, so a fixed
// anchor alone leaves a systematic bias on scans whose midtone differs.
// Blend in a clamped fraction of the frame's own median luma to correct it
// without letting one unusual frame swing exposure too far.
#define HD_ANCHOR_METER_PERCENTILE 50.0f
#define HD_ANCHOR_METER_STRENGTH 0.2f
#define HD_ANCHOR_METER_BAND 0.12f

// toe/shoulder are scaled by this before use (the d_max_eff/d_min_eff lift)
#define HD_TOE_SHOULDER_STRENGTH 0.85f

// Cast Removal (section 3C): per-channel slope/pivot/curvature fit so red
// and blue match green's curve at near-neutral reference points in the
// shadow/mid/highlight bands, C41 only.
//
// Band-direction note: NegPy's shadow/highlight band constants use its
// internal normalized convention, which is the OPPOSITE of ours (here:
// floor/low-density = shadow). The ranges below are NegPy's numbers with
// the shadow/highlight LABELS swapped so they land on the correct tones.
#define HD_CAST_SHADOW_BAND_LO 0.10f
#define HD_CAST_SHADOW_BAND_HI 0.30f
#define HD_CAST_MID_BAND_LO 0.40f
#define HD_CAST_MID_BAND_HI 0.60f
#define HD_CAST_HIGHLIGHT_BAND_LO 0.72f
#define HD_CAST_HIGHLIGHT_BAND_HI 0.92f
#define HD_CAST_CHROMA_QUANTILE 0.30f   // lowest-chroma fraction of each band kept
#define HD_CAST_FIRST_PASS_CAP 0.55f    // pass-1 (pre-correction) chroma ceiling
#define HD_CAST_CHROMA_CAP 0.29f        // pass-2 (corrected) chroma ceiling
#define HD_CAST_MIN_CELLS 64            // min grid cells for a band to be usable
#define HD_CAST_CONFIDENCE_N0 256.0f    // confidence sample-size half-point
#define HD_CAST_AGREEMENT_DEADZONE 0.10f
#define HD_CAST_AGREEMENT_SCALE 0.20f
#define HD_CAST_MIDTONE_MAX_OFFSET 0.2f // clamp on each channel's ref deviation from green
#define HD_CAST_CURV_MAX_RATIO 0.45f    // curvature clamp, fraction of slope
#define HD_CAST_SHADOW_TIE_PERCENTILE 2.0f  // 1-point fallback ref, on our floor side
#define HD_CAST_MAX_OFFSET 0.1f         // 1-point fallback tilt clamp

// Color timing zones, in log exposure around the tone that prints middle gray
// (NegPy zone_density_* constants): shadows centered 0.75 denser, highlights
// 0.40 lighter, midtones what is left between them.
#define HD_ZONE_SHARPNESS 4.0f
#define HD_ZONE_SHADOW_OFFSET 0.75f
#define HD_ZONE_HIGHLIGHT_OFFSET -0.40f
// midtone gamma: NegPy's default paper_gamma_width, in v (density) units,
// and the cap that keeps the curve monotonic
#define HD_MIDTONE_WIDTH 0.6f
#define HD_MIDTONE_GAMMA_MAX 0.9f

// Separation damping (NegPy separation_damping_ref_spread): the color spread,
// in density, that keeps exactly the set saturation.
#define HD_SEP_DAMPING_REF 0.35f
#define HD_SEP_DAMPING_MAX 3.0f
// how dense it gets on the film, as a share of its measured range, and from
// where on it cannot be film any more
#define HD_FILM_ENDS 1.05f
#define HD_FILM_GONE 1.3f

// Skin protection, NegPy's skin_weight() moved to Oklab of the print: full
// protection up to the chroma of ordinary skin, none from that of vivid
// color (CIELab chroma 35 and 60 at skin hue), nothing for near-grays
// whose hue is noise, and fading out towards black and paper white.
// full protection up to this share of the skin saturation limit (NegPy's
// window: full to 0.093, none from 0.149, the default limit)
#define HD_SKIN_CHROMA_FULL_SHARE (0.093f / 0.149f)
#define HD_SKIN_CHROMA_NOISE_LO 0.003f
#define HD_SKIN_CHROMA_NOISE_HI 0.012f
#define HD_SKIN_L_LO 0.15f
#define HD_SKIN_L_HI 0.95f

// Blue protection: the band of Oklab hues it acts on, full from blue to
// violet and fading out towards cyan and magenta, in degrees. Saturation
// pushes these hues out of gamut first, and the blue layer is the noisiest.
// Centered on the blue hue, 280 degrees by default, full for 30 degrees
// each side and fading out over 30 more: 220 to 340 at the default blue
// hue and range. The range slider
// scales both widths by 1 + HD_BLUE_RANGE_STEP x its value, from 0.4 to 1.6
// times, so at its widest the band takes in cyan skies and reaches into
// magenta.
#define HD_BLUE_HUE_FULL 30.0f
#define HD_BLUE_HUE_FADE 30.0f
#define HD_BLUE_RANGE_STEP 0.6f
// what's left of the original saturation of blues at 200% blue protection
#define HD_BLUE_FLOOR 0.5f


DT_MODULE_INTROSPECTION(38, dt_iop_filminversion_params_t)


typedef enum dt_iop_filminversion_mode_t
{
  DT_FILMINVERSION_C41 = 0, // $DESCRIPTION: "color negative (C-41)"
  DT_FILMINVERSION_BW = 1,  // $DESCRIPTION: "black & white negative"
  DT_FILMINVERSION_POSITIVE = 2,    // $DESCRIPTION: "color positive (slide or digital)"
  DT_FILMINVERSION_BW_POSITIVE = 3, // $DESCRIPTION: "black & white positive"
} dt_iop_filminversion_mode_t;

static inline gboolean _is_bw(const dt_iop_filminversion_mode_t mode)
{
  return mode == DT_FILMINVERSION_BW || mode == DT_FILMINVERSION_BW_POSITIVE;
}

static inline gboolean _is_positive(const dt_iop_filminversion_mode_t mode)
{
  return mode == DT_FILMINVERSION_POSITIVE || mode == DT_FILMINVERSION_BW_POSITIVE;
}


typedef struct dt_iop_filminversion_params_t
{
  dt_iop_filminversion_mode_t mode; /* $DEFAULT: DT_FILMINVERSION_C41 $DESCRIPTION: "film type" */

  /* the stored mask-neutralization measurement, no widgets: written by the
     first preview run and by the picker, see _store_measurement(). FALSE
     makes the next preview run measure the whole frame. */
  gboolean measured;      /* $DEFAULT: FALSE */
  float floor[4];         // $MIN: 0.0 $MAX: 6.0 $DEFAULT: 0.0 $DESCRIPTION: "film base density"
  float ceil[4];          // $MIN: 0.0 $MAX: 6.0 $DEFAULT: 0.0 $DESCRIPTION: "maximum density"
  float density_range;    // damped spread driving the slope scaling
  float anchor;           // $MIN: -1.0 $MAX: 2.0 $DEFAULT: 0.0 $DESCRIPTION: "exposure anchor"
  float shadow_tie[4];    // Cast Removal one-point fallback reference
  gboolean axis_valid;    /* $DEFAULT: FALSE */
  gboolean axis_has_highlight; /* $DEFAULT: FALSE */
  float axis_confidence;
  float axis_mid_ref[4];
  float axis_shadow_ref[4];
  float axis_highlight_ref[4];

  /* the neutral-point picker's correction: per-channel offset added to the
     normalized density, so the picked patch prints neutral. Cleared by every
     new measurement, which it is relative to; see _solve_neutral(). */
  float neutral[4];       // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "neutral correction"

  /* the print model's settings. They used to be fixed constants and now
     default to those same values, so an untouched module prints as before. */
  float grade;              // $MIN: 50.0 $MAX: 250.0 $DEFAULT: 127.5 $DESCRIPTION: "paper grade"
  float density;            // $MIN: -1.5 $MAX: 2.5 $DEFAULT: 0.5 $DESCRIPTION: "print density"
  float cast_removal;       // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "cast removal"
  float paper_white;        // $MIN: 0.0 $MAX: 0.5 $DEFAULT: 0.06 $DESCRIPTION: "paper white density"
  float paper_black;        // $MIN: 1.0 $MAX: 4.0 $DEFAULT: 2.3 $DESCRIPTION: "paper black density"
  float toe_sharpness;      // $MIN: 0.2 $MAX: 10.0 $DEFAULT: 4.0 $DESCRIPTION: "toe sharpness"
  float shoulder_sharpness; // $MIN: 0.2 $MAX: 10.0 $DEFAULT: 3.0 $DESCRIPTION: "shoulder sharpness"
  // the print's three dye layers, cyan, magenta and yellow (they absorb red,
  // green and blue). Both default to doing nothing.
  float dye_separation;     // $MIN: 1.0 $MAX: 3.0 $DEFAULT: 1.0 $DESCRIPTION: "subtractive saturation"
  float layer_density[4];   // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "layer density"
  // per-layer trims of the print curve, for color crossover. Each layer
  // keeps printing the tone that prints middle gray at the same density, so
  // they bend shadows and highlights apart and leave the midtones neutral.
  // Contrast scales the layer's slope by 1 + trim; toe and shoulder scale
  // its knee sharpness by a power of two, signed so that positive adds dye.
  float layer_contrast[4];  // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "layer contrast"
  float layer_toe[4];       // $MIN: -2.0 $MAX: 2.0 $DEFAULT: 0.0 $DESCRIPTION: "layer toe"
  float layer_shoulder[4];  // $MIN: -2.0 $MAX: 2.0 $DEFAULT: 0.0 $DESCRIPTION: "layer shoulder"
  // tapers the subtractive saturation by each pixel's own color spread:
  // muted colors take it fully, vivid ones less. Nothing at saturation 1.
  float separation_damping; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "saturation damping"
  // per-layer color timing by tone, added to the log exposure before the
  // print curve, so the toe and shoulder ease it out towards paper black
  // and white. Positive adds dye.
  float timing_shadows[4];    // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "shadows timing"
  float timing_midtones[4];   // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "midtones timing"
  float timing_highlights[4]; // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "highlights timing"
  // prints as if saturation, damping and all color timing were at their
  // defaults, keeping their values, for comparing
  gboolean bypass_timing;       // $DEFAULT: FALSE $DESCRIPTION: "bypass color timing"
  // less subtractive saturation on skin-colored pixels: the hue of the
  // print in Oklab, and how far from it still counts as skin
  float skin_protect;         // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "skin protection"
  float skin_hue;             // $MIN: 0.0 $MAX: 360.0 $DEFAULT: 50.0 $DESCRIPTION: "skin hue"
  float skin_range;           // $MIN: 5.0 $MAX: 60.0 $DEFAULT: 20.0 $DESCRIPTION: "skin range"
  // scales the print so paper white comes out at 1.0, as a print is shown
  // relative to the display's white; off, paper white keeps its own
  // brightness (about 0.87 at the default paper white density)
  gboolean paper_white_at_one; // $DEFAULT: TRUE $DESCRIPTION: "normalize to paper white"
  // dye crosstalk (NegPy's unwanted absorptions): how much each dye also
  // absorbs the two colors that are not its own. Each layer's own share is
  // what is left, so grays stay gray
  float xt_cyan_green;      // $MIN: -0.2 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "cyan absorbs green"
  float xt_cyan_blue;       // $MIN: -0.2 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "cyan absorbs blue"
  float xt_magenta_red;     // $MIN: -0.2 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "magenta absorbs red"
  float xt_magenta_blue;    // $MIN: -0.2 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "magenta absorbs blue"
  float xt_yellow_red;      // $MIN: -0.2 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "yellow absorbs red"
  float xt_yellow_green;    // $MIN: -0.2 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "yellow absorbs green"
  float xt_strength;        // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 1.0 $DESCRIPTION: "crosstalk strength"
  gboolean bypass_crosstalk; // $DEFAULT: FALSE $DESCRIPTION: "bypass crosstalk"
  // midtone gamma (NegPy's variable-gamma paper): extra contrast around the
  // tone that prints middle gray, easing out towards paper white and black.
  // The layer trims add to it per dye layer, for midtone crossover
  float midtone_gamma;       // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "midtone contrast"
  float layer_midtones[4];   // $MIN: -0.5 $MAX: 0.5 $DEFAULT: 0.0 $DESCRIPTION: "layer midtone contrast"
  // prints as if every layer curve trim were 0, keeping the stored values
  gboolean bypass_layer_curves; // $DEFAULT: FALSE $DESCRIPTION: "bypass layer curves"
  // Oklab chroma of the print above which a color no longer counts as skin;
  // the protection is full up to HD_SKIN_CHROMA_FULL_SHARE of it
  float skin_chroma;          // $MIN: 0.05 $MAX: 0.4 $DEFAULT: 0.149 $DESCRIPTION: "skin saturation limit"
  // less subtractive saturation on blues and violets: at 1 they keep their
  // original saturation, above 1 they get less of it than they had
  float blue_protect;         // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 0.0 $DESCRIPTION: "blue protection"
  // softens the skin and blue protection masks, in percent of the image's
  // shorter side, so grain and noise don't break them into speckles
  float protect_smooth;       // $MIN: 0.0 $MAX: 0.25 $DEFAULT: 0.2 $DESCRIPTION: "protection smoothing"
  // how wide the blue protection's band of hues is: 0 is blue to violet,
  // -1 tighter, 1 wider
  float blue_range;           // $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "blue range"
  // the Oklab hue the blue protection's band is centered on, from the cyan
  // side of blue to the purple side
  float blue_hue;             // $MIN: 230.0 $MAX: 330.0 $DEFAULT: 280.0 $DESCRIPTION: "blue hue"
  // toning of black & white prints, see _tone_vector(): two toners, one
  // taking the light end of the print and one the dense end, handing over
  // at the split point; hues are Oklab degrees
  float tone_hl_hue;          // $MIN: 0.0 $MAX: 360.0 $DEFAULT: 80.0 $DESCRIPTION: "highlight toner hue"
  float tone_hl_amount;       // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 0.0 $DESCRIPTION: "highlight toner strength"
  float tone_sh_hue;          // $MIN: 0.0 $MAX: 360.0 $DEFAULT: 15.0 $DESCRIPTION: "shadow toner hue"
  float tone_sh_amount;       // $MIN: 0.0 $MAX: 2.0 $DEFAULT: 0.0 $DESCRIPTION: "shadow toner strength"
  float tone_split;           // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "split point"
  float tone_softness;        // $MIN: 0.05 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "split softness"
  float image_tone;           // $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "image tone"
  float paper_tint;           // $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "paper tint"
  gboolean bypass_toning;     // $DEFAULT: FALSE $DESCRIPTION: "bypass toning"
  // saturation by tone: how much color drains toward neutral at the dense
  // and at the light end of the print, over how much of its range, and how
  // the drain is spread over that range, see _tone_drain()
  float sat_shadow;           // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "shadow desaturation"
  float sat_shadow_reach;     // $MIN: 0.05 $MAX: 1.0 $DEFAULT: 0.35 $DESCRIPTION: "shadow reach"
  float sat_shadow_falloff;   // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "shadow falloff"
  float sat_highlight;        // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "highlight desaturation"
  float sat_highlight_reach;  // $MIN: 0.05 $MAX: 1.0 $DEFAULT: 0.35 $DESCRIPTION: "highlight reach"
  float sat_highlight_falloff; // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "highlight falloff"
  // gathers the print's hues toward six chosen ones, see
  // _gather_hues(); the chrome palette moves each hue its own way, see
  // _palette_shift()
  float simplify;             // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "color simplification"
  float palette_shift;        // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "chrome palette"
  // turns off the chrome group, saturation by tone and the palette, to compare
  gboolean bypass_chrome;     // $DEFAULT: FALSE $DESCRIPTION: "bypass chrome"
  // subtractive saturation in the film (negative or slide), before the
  // print curve, see _process_print()
  gboolean sat_negative;      // $DEFAULT: FALSE $DESCRIPTION: "saturate in the film"
  // the edge effect of development, sharpening the negative, see
  // _edge_delta()
  float edge_amount;          // $MIN: 0.0 $MAX: 3.0 $DEFAULT: 0.0 $DESCRIPTION: "edge sharpening"
  float edge_radius;          // $MIN: 0.3 $MAX: 5.0 $DEFAULT: 1.0 $DESCRIPTION: "edge radius"
  float edge_threshold;       // $MIN: 0.0 $MAX: 0.05 $DEFAULT: 0.0 $DESCRIPTION: "edge threshold"
  float edge_halo;            // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "halo limit"
  // stops the picture's strongest colors at the sRGB limit as subtractive
  // saturation goes up, see _held_saturation()
  gboolean sat_hold;          // $DEFAULT: FALSE $DESCRIPTION: "keep color detail"
  // the picture's strongest colors, read once like the measurement above
  // and stored so that every view and the export hold the same ones:
  // linear input RGB, one for each range of hues, all 0 where there is none
  gboolean hold_measured;     // $DEFAULT: FALSE
  float hold_colors[36];      // $DEFAULT: 0.0
  // the image they were read from, see _image_key(): a style or a pasted
  // edit brings them to another one, which has to be read itself
  int hold_image;             // $DEFAULT: 0
  // squeezes strong colors before the paper's curve, see _compress_color()
  float color_compression;    // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "color compression"
  float compression_softness;   // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.5 $DESCRIPTION: "softness"
  float compression_brightness; // $MIN: -1.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "brightness"
  float xt_skin;              // $MIN: 0.0 $MAX: 1.0 $DEFAULT: 0.0 $DESCRIPTION: "spare skin"
} dt_iop_filminversion_params_t;

// how many colors hold_colors has room for
#define HOLD_COLORS 12


// Cast Removal neutral-axis measurement result, see _measure_neutral_axis().
typedef struct dt_iop_filminversion_neutral_axis_t
{
  gboolean valid;                    // mid+shadow bands both found
  gboolean has_highlight;            // highlight band also found (enables curvature)
  float confidence;                  // 0..1, scales the cast removal strength
  dt_aligned_pixel_t mid_ref;        // per-channel raw log density at the midtone ref
  dt_aligned_pixel_t shadow_ref;     // per-channel raw log density at the shadow ref
  dt_aligned_pixel_t highlight_ref;  // per-channel raw log density at the highlight ref
} dt_iop_filminversion_neutral_axis_t;

// Everything _measure() derives from the input buffer. Depends only on the
// pixels, never on this module's params.
typedef struct dt_iop_filminversion_measurement_t
{
  dt_aligned_pixel_t floor;       // per-channel measured density floor
  dt_aligned_pixel_t ceil;        // per-channel measured density ceiling
  dt_aligned_pixel_t shadow_tie;  // Cast Removal one-point fallback reference
  float density_range;            // damped spread driving the slope scaling
  float anchor;                   // auto exposure anchor
  dt_iop_filminversion_neutral_axis_t na;
} dt_iop_filminversion_measurement_t;

// the print model's settings, as the pipe uses them
typedef struct dt_iop_filminversion_tuning_t
{
  float grade;
  float density;
  float cast_removal;
  float paper_white;
  float paper_black;
  float toe_sharpness;
  float shoulder_sharpness;
  float dye_separation;
  gboolean sat_negative;
  float color_compression, compression_softness, compression_brightness;
  float edge_amount, edge_radius, edge_threshold, edge_halo;
  float layer_density[4];
  float layer_contrast[4];
  float layer_toe[4];
  float layer_shoulder[4];
  float separation_damping;
  dt_aligned_pixel_t timing_shadows;
  dt_aligned_pixel_t timing_midtones;
  dt_aligned_pixel_t timing_highlights;
  float skin_protect;
  float skin_hue;   // radians
  float skin_range; // radians
  float skin_chroma; // Oklab chroma where the protection reaches 0
  float blue_protect;
  float blue_scale; // band width, 1 at the default blue range
  float blue_hue;   // band center, Oklab degrees
  float protect_smooth; // percent of the image's shorter side
  gboolean paper_white_at_one;
  gboolean crosstalk;   // xt is not the identity
  float xt_skin;        // how far skin is left out of it
  float xt[3][4];       // rows: red, green, blue density; columns: cyan, magenta, yellow dye
  dt_aligned_pixel_t midtone_gamma; // per layer, global plus trim; [3] is the global one, for B&W
  // B&W toning: density per unit of silver density each toner adds to each
  // channel (amount included), and the paper's own density per channel
  gboolean toning;
  dt_aligned_pixel_t tone_hl, tone_sh, tone_img, tone_paper;
  float tone_split, tone_softness;
  // saturation by tone: amount, where the drain starts along the print (0
  // paper white, 1 paper black), its reach and the falloff's exponent
  dt_aligned_pixel_t drain_sh, drain_hl;
  // color simplification: the pull's exponent (1 is off), the palette
  // shift in Oklab radians, the six hues it gathers toward, ascending, and
  // the way back from Oklab
  float simplify, palette;
  float gather_hues[8];
  float lab_to_lms[9], lms_to_print[9];
} dt_iop_filminversion_tuning_t;

// which mask the center view shows over the image, one at a time
#define FI_MASK_NONE 0
#define FI_MASK_SKIN 1
#define FI_MASK_SHADOWS 2
#define FI_MASK_HIGHLIGHTS 3

typedef struct dt_iop_filminversion_data_t
{
  dt_iop_filminversion_mode_t mode;
  dt_iop_filminversion_tuning_t tune;
  dt_aligned_pixel_t neutral;
  gboolean measured;
  dt_iop_filminversion_measurement_t m;
  int mask; // the FI_MASK_* this pipe shows instead of the print
  gboolean hold; // hold the strongest colors
  gboolean hold_measured;
  float hold_colors[3 * HOLD_COLORS];
} dt_iop_filminversion_data_t;

// Per-frame quantities, recomputed once per process() call from the
// measurement. Separate from dt_iop_filminversion_data_t because these
// depend on the measurement, which an unmeasured instance takes from the
// pixels.
typedef struct dt_iop_filminversion_frame_t
{
  dt_iop_filminversion_tuning_t tune; // the print model's settings
  dt_aligned_pixel_t floor;          // per-channel measured density floor
  dt_aligned_pixel_t ceil;           // per-channel measured density ceiling
  dt_aligned_pixel_t slope;          // per-channel clamped slope (C41)
  dt_aligned_pixel_t pivot;          // per-channel pivot (NegPy compute_pivot)
  dt_aligned_pixel_t curv;           // per-channel Cast Removal curvature (0 unless active)
  float floor_bw, ceil_bw;           // luma-combined equivalents for B&W mode
  float slope_bw, pivot_bw;

  // curve shape (see _compute_curve_shape()), shared by every channel
  float a_sh;            // toe knee sharpness
  float a_hl;            // shoulder knee sharpness
  dt_aligned_pixel_t a_sh_c; // per-layer toe sharpness, a_sh with the layer trim (C41)
  dt_aligned_pixel_t a_hl_c; // per-layer shoulder sharpness, a_hl with the layer trim (C41)
  float d_min_eff;       // shoulder-adjusted paper white
  float d_max_eff;       // toe-adjusted paper black
  float bpc_black;       // black point compensation clip
  float v_star;          // pivot value solved to hit HD_ANCHOR_TARGET_DENSITY
  float v_mid;           // v where green prints the exposure anchor's tone (C41)
  dt_aligned_pixel_t v_gamma; // per layer, the v that prints the reference density (middle gray),
                              // where the midtone gamma turns; [3] for B&W
  float film_end;        // the exposure where the film ends, see _film_end()
  float anchor_scale;    // normalizes the curve pivot to 18% mid-gray
  // holding the strongest colors, see _held_saturation(): around the hue
  // circle, the saturation that takes the strongest color to the limit and
  // 1 / its dye spread, 0 where nothing is held
  gboolean hold;
  float hold_stop[HOLD_COLORS], hold_reach[HOLD_COLORS];
  // squeezing strong colors before the curve, see _compress_color(): around
  // the hue circle 1 / the most a color may spread its layers
  gboolean compress;
  float compress_from[HOLD_COLORS];
  float compress_knee;       // the higher, the longer weak colors are left alone
  float compress_brightness; // -1 to 1, as on the slider
  float compress_dark[2];    // where the paper starts to run out of black, and its black
} dt_iop_filminversion_frame_t;


typedef struct dt_iop_filminversion_gui_data_t
{
  GtkWidget *mode;
  GtkNotebook *notebook;
  GtkWidget *color_page;      // the color tab, hidden in B&W
  GtkWidget *layer_curves;    // the per-layer trims on the tone tab, hidden in B&W
  dt_gui_collapsible_section_t curves_section, timing_section, protect_section, compress_section, chrome_section;
  GtkWidget *bypass_layer_curves, *curves_box; // curves_box: what that bypass turns off
  GtkWidget *picker;          // measure area
  GtkWidget *neutral_picker;  // neutral point
  GtkWidget *neutral_row;
  GtkWidget *balance_box;     // color balance on the base tab, hidden in B&W
  GtkWidget *range_box;       // film base and maximum density, hidden for positives
  GtkWidget *floor[3], *ceil[3], *anchor, *neutral[3];
  GtkWidget *grade, *density, *cast_removal, *paper_white, *paper_black, *paper_white_at_one;
  GtkWidget *toe_sharpness, *shoulder_sharpness;
  GtkWidget *color_compression, *compression_softness, *compression_brightness;
  GtkWidget *dye_separation, *sat_negative, *sat_hold, *layer_view, *layer_density[3];
  GtkWidget *curve_view;      // same setting as layer_view, shown on the tone tab
  GtkWidget *layer_heading[3], *layer_contrast[3], *layer_toe[3], *layer_shoulder[3];
  GtkWidget *midtone_gamma, *layer_midtones[3];
  GtkWidget *separation_damping;
  GtkWidget *bypass_timing, *timing_box; // timing_box: what the bypass turns off
  GtkWidget *blue_protect, *blue_hue, *blue_range, *protect_smooth, *skin_protect;
  // what counts as skin, in the color tab and again next to "spare skin":
  // the same settings, kept in step by gui_changed()
  GtkWidget *skin_hue[2], *skin_range[2], *skin_chroma[2], *skin_picker[2];
  GtkWidget *xt_page, *bypass_crosstalk, *xt_reference, *xt_strength, *xt_skin, *xt_skin_box, *xt_box;
  GtkWidget *xt_part; // the crosstalk half of the development tab, color only
  GtkWidget *edge_amount, *edge_radius, *edge_threshold, *edge_halo;
  GtkWidget *xt_heading[3], *xt[6];
  GtkWidget *timing_heading[3], *timing_shadows[3], *timing_midtones[3], *timing_highlights[3];

  // Measurements handed from the preview pipe to the GUI thread, which is
  // the only one allowed to write params. Guarded by the module's gui lock.
  //  - auto: the whole-frame pass of an unmeasured instance, committed by
  //    _preview_pipe_finished_callback(). Non-preview pipes render with it
  //    meanwhile, so a zoomed full pipe doesn't measure its viewport.
  //  - picked: the picker area, committed by color_picker_apply().
  gboolean auto_valid;
  dt_imgid_t auto_imgid;
  dt_iop_filminversion_measurement_t auto_m;
  gboolean picked_valid;
  dt_pickerbox_t picked_box; // where picked_m was measured
  dt_pickerbox_t stored_box; // the same for the measurement in use, GUI thread only
  // the strongest colors, handed over in the same way as auto_m
  gboolean hold_valid;
  dt_imgid_t hold_imgid;
  float hold_colors[3 * HOLD_COLORS];
  // what the skin picker found in its area, for color_picker_apply()
  gboolean skin_pick_valid;
  dt_imgid_t skin_pick_imgid;
  float skin_pick_hue, skin_pick_range; // degrees
  float skin_pick_chroma;
  int mask; // the FI_MASK_* shown in the center view
  // the toning tab, shown for black & white only; menu[0] and the others
  // ending in [0] are the highlight toner's, [1] the shadow toner's
  GtkWidget *toning_page, *toner_menu[2], *toner_hue[2], *toner_amount[2];
  GtkWidget *tone_split, *tone_softness, *image_tone, *paper_tint;
  GtkWidget *bypass_toning, *tone_box, *tone_look;
  GtkWidget *bypass_chrome, *chrome_box; // chrome_box: what the bypass turns off
  GtkWidget *simplify, *palette_shift;
  GtkWidget *tone_sat[2][3]; // [shadows, highlights][amount, reach, falloff]
  dt_imgid_t picked_imgid;
  dt_iop_filminversion_measurement_t picked_m;
} dt_iop_filminversion_gui_data_t;

typedef struct dt_iop_filminversion_global_data_t
{
  int kernel_filminversion;
  int kernel_filminversion_edge;
} dt_iop_filminversion_global_data_t;


const char *name()
{
  return _("film lab");
}

const char *aliases()
{
  return _("film inversion|film|invert|negative|positive|slide|scan|print|paper|scene-referred");
}

const char **description(dt_iop_module_t *self)
{
  // the output is the light a print reflects: middle gray at 0.18 as in
  // scene-referred data, but bounded by paper white, so display-referred
  return dt_iop_set_description(self, _("turn a film negative, or a positive, into a print: the\n"
                                        "paper's curve maps it to the range between paper black\n"
                                        "and paper white"),
                                      _("corrective and creative"),
                                      _("linear, RGB, scene-referred"),
                                      _("linear, RGB"),
                                      _("linear, RGB, display-referred"));
}

// No tiling: an unmeasured instance measures whole-frame statistics, so
// per-tile buffers would give each tile its own floor/ceiling and produce
// seams.
int flags()
{
  return IOP_FLAGS_INCLUDE_IN_STYLES | IOP_FLAGS_ONE_INSTANCE;
}


int default_group()
{
  return IOP_GROUP_BASIC | IOP_GROUP_TECHNICAL;
}


dt_iop_colorspace_type_t default_colorspace(dt_iop_module_t *self,
                                            dt_dev_pixelpipe_t *pipe,
                                            dt_dev_pixelpipe_iop_t *piece)
{
  return IOP_CS_RGB;
}

// Copies the first `size` bytes of this layout from an older one (v24 and
// before), which had the two toe and shoulder lift floats just before
// dye_separation.
static void _copy_without_lifts(dt_iop_filminversion_params_t *const n, const void *const old,
                                const size_t size)
{
  const size_t cut = offsetof(dt_iop_filminversion_params_t, dye_separation);
  if(size <= cut)
    memcpy(n, old, size);
  else
  {
    memcpy(n, old, cut);
    memcpy((char *)n + cut, (const char *)old + cut + 2 * sizeof(float), size - cut);
  }
}

int legacy_params(dt_iop_module_t *self,
                  const void *const old_params,
                  const int old_version,
                  void **new_params,
                  int32_t *new_params_size,
                  int *new_version)
{
  // v10 is the v11 layout without the trailing neutral[4], v11 is this
  // layout without the print model's settings, v12 is this layout without
  // the dye settings, v13 without the per-layer curve trims, v14 without
  // the saturation damping and color timing, v15 without the bypass, v16
  // without the skin protection, v17 without the paper white normalization,
  // v18 without the dye crosstalk, v19 without the midtone gamma, v20
  // without the layer curves bypass, v21 without the skin saturation limit
  // (its default is the limit those versions had built in), v22 without
  // the blue protection, v23 without the protection smoothing, v24 and v25
  // without the blue range, v26 without the blue hue (their defaults are
  // the band those had), v27 without the toning, v28 without its bypass,
  // v29 without saturation by tone and color simplification; all of those
  // load doing nothing, so older
  // edits keep their look. v12 to v24 also hold the toe and shoulder lifts,
  // since fixed at their defaults, which are dropped: an edit that had
  // moved them prints a little differently. Nothing older is carried
  // over: such an edit keeps the module on with default params, which
  // re-measures the frame.
  dt_iop_filminversion_params_t *n = calloc(1, sizeof(dt_iop_filminversion_params_t));
  if(!n) return 1;
  memcpy(n, self->default_params, sizeof(dt_iop_filminversion_params_t));
  if(old_version == 10)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, neutral));
  else if(old_version == 11)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, grade));
  else if(old_version == 12)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, dye_separation));
  else if(old_version == 13)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, layer_contrast));
  else if(old_version == 14)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, separation_damping));
  else if(old_version == 15)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, bypass_timing));
  else if(old_version == 16)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, skin_protect));
  else if(old_version == 17)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, paper_white_at_one));
  else if(old_version == 18)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, xt_cyan_green));
  else if(old_version == 19)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, midtone_gamma));
  else if(old_version == 20)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, bypass_layer_curves));
  else if(old_version == 21)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, skin_chroma));
  else if(old_version == 22)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, blue_protect));
  else if(old_version == 23)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, protect_smooth));
  else if(old_version == 24)
    _copy_without_lifts(n, old_params, offsetof(dt_iop_filminversion_params_t, blue_range));
  else if(old_version == 25)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, blue_range));
  else if(old_version == 26)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, blue_hue));
  else if(old_version == 27)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, tone_hl_hue));
  else if(old_version == 28)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, bypass_toning));
  else if(old_version == 29)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, sat_shadow));
  else if(old_version == 30)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, bypass_chrome));
  else if(old_version == 31)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, sat_negative));
  else if(old_version == 32)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, edge_amount));
  else if(old_version == 33)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, sat_hold));
  else if(old_version == 34)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, hold_image));
  else if(old_version == 35)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, color_compression));
  else if(old_version == 36)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, compression_softness));
  else if(old_version == 37)
    memcpy(n, old_params, offsetof(dt_iop_filminversion_params_t, xt_skin));
  // on by default for new edits only, so older ones keep their look
  if(old_version < 24) n->protect_smooth = 0.0f;
  // on by default for new edits only; v18 had it already
  if(old_version < 18) n->paper_white_at_one = FALSE;
  *new_params = n;
  *new_params_size = sizeof(dt_iop_filminversion_params_t);
  *new_version = 38;
  return 0;
}

// Numerically stable softplus: log(1 + exp(x))
static inline float _softplus(float x)
{
  return x > 0.0f ? x + logf(1.0f + expf(-x)) : logf(1.0f + expf(x));
}

// 10^-D, as expf (markedly cheaper than powf in the per-pixel loop).
// The density the module reads a channel's value as. A negative's is its
// density as such. A positive is read the other way round, the brighter the
// denser, since a bright part of the scene is a dense part of a negative:
// from there on the two are printed alike. It is lifted by
// HD_POSITIVE_OFFSET so that it lands where a negative's densities do: the
// measurement only counts densities from 0 to HD_BOUNDS_MAX_DENSITY, which
// then covers 1/10000 to 100 times the white of the picture.
#define HD_POSITIVE_OFFSET 4.0f
static inline float _input_density(const float value, const gboolean positive)
{
  const float l = log10f(fmaxf(value, DENSITY_EPS));
  return positive ? l + HD_POSITIVE_OFFSET : -l;
}

static inline float _density_to_linear(float density)
{
  return expf(-density * (float)M_LN10);
}

// Black point compensation: remaps the paper's physical black transmittance
// (bpc_black, see _compute_curve_shape()) up to true 0, rescaling so paper
// white stays near 1 -- an ICC relative-colorimetric-style remap. Applied
// unconditionally, matching NegPy's own default (bpc = not paper_black,
// paper_black defaults to off).
static inline float _apply_bpc(float linear, float bpc_black)
{
  return (linear - bpc_black) / (1.0f - bpc_black);
}

// v is k * x_adj (slope-scaled log exposure, pivot at v=0); returns print
// density, not yet converted back to linear.
// The toe's softplus never quite flattens, so a soft toe (low a_sh) would
// reach past the white end and print whiter than the paper: 111% of paper
// white at sharpness 0.5, 370% at 0.2. Scaling it by R / softplus(a R)
// instead of 1 / a makes it end exactly at paper white; for the usual
// sharpness (a R above 15 or so) the two agree to float rounding.
static inline float _toe_scale(float a_sh, float d_min_eff, float d_max_eff)
{
  const float range = d_max_eff - d_min_eff;
  return range / _softplus(a_sh * range);
}

static inline float _hd_curve(float v, float a_sh, float a_hl, float d_min_eff, float d_max_eff)
{
  const float v1 = d_min_eff + _softplus(a_hl * (v - d_min_eff)) / a_hl;  // shoulder -> paper white
  return d_max_eff - _softplus(a_sh * (d_max_eff - v1))                    // toe -> paper black
                     * _toe_scale(a_sh, d_min_eff, d_max_eff);
}

// Numerically stable log(exp(y) - 1), for y > 0.
static inline float _inv_softplus(float y)
{
  return y > 20.0f ? y : logf(expm1f(fmaxf(y, 1e-6f)));
}

// Closed-form inverse of _hd_curve() (double inverse-softplus): the v where
// the curve prints `target` density.
static inline float _hd_curve_inverse(float target, float a_sh, float a_hl, float d_min_eff, float d_max_eff)
{
  const float v1 = d_max_eff - _inv_softplus((d_max_eff - target) / _toe_scale(a_sh, d_min_eff, d_max_eff)) / a_sh;
  return d_min_eff + _inv_softplus(a_hl * (v1 - d_min_eff)) / a_hl;
}

// the v_star where _hd_curve() == HD_ANCHOR_TARGET_DENSITY, independent of
// grade/toe/shoulder
static inline float _solve_v_star(float a_sh, float a_hl, float d_min_eff, float d_max_eff)
{
  return _hd_curve_inverse(HD_ANCHOR_TARGET_DENSITY, a_sh, a_hl, d_min_eff, d_max_eff);
}

static void _measurement_from_params(const dt_iop_filminversion_params_t *const p,
                                     dt_iop_filminversion_measurement_t *const m)
{
  for(int c = 0; c < 4; c++)
  {
    m->floor[c] = p->floor[c];
    m->ceil[c] = p->ceil[c];
    m->shadow_tie[c] = p->shadow_tie[c];
    m->na.mid_ref[c] = p->axis_mid_ref[c];
    m->na.shadow_ref[c] = p->axis_shadow_ref[c];
    m->na.highlight_ref[c] = p->axis_highlight_ref[c];
  }
  m->density_range = p->density_range;
  m->anchor = p->anchor;
  m->na.valid = p->axis_valid;
  m->na.has_highlight = p->axis_has_highlight;
  m->na.confidence = p->axis_confidence;
}

static void _store_measurement(dt_iop_filminversion_params_t *const p,
                               const dt_iop_filminversion_measurement_t *const m)
{
  for(int c = 0; c < 4; c++)
  {
    p->floor[c] = m->floor[c];
    p->ceil[c] = m->ceil[c];
    p->shadow_tie[c] = m->shadow_tie[c];
    p->axis_mid_ref[c] = m->na.mid_ref[c];
    p->axis_shadow_ref[c] = m->na.shadow_ref[c];
    p->axis_highlight_ref[c] = m->na.highlight_ref[c];
  }
  p->density_range = m->density_range;
  p->anchor = m->anchor;
  p->axis_valid = m->na.valid;
  p->axis_has_highlight = m->na.has_highlight;
  p->axis_confidence = m->na.confidence;
  p->measured = TRUE;
  for(int c = 0; c < 4; c++) p->neutral[c] = 0.0f;
}

static void _tone_vector(const float hue, const float chroma, float out[3]);
static void _gather_targets(float hues[8], float lab_to_lms[9], float lms_to_print[9]);

// Toner and paper strengths: the Oklab chroma a toner at 100% gives middle
// gray (about 0.75 of silver density above the paper), the chroma of the
// image tone at its ends, and the chroma the paper tint adds to paper white
#define HD_TONER_CHROMA 0.055f
#define HD_IMAGE_TONE_CHROMA 0.02f
#define HD_PAPER_TINT_CHROMA 0.03f
// the hues the image tone and the paper tint lean to, Oklab degrees
#define HD_WARM_HUE 75.0f
#define HD_COOL_HUE 255.0f
#define HD_CREAM_HUE 95.0f

static void _tuning_from_params(const dt_iop_filminversion_params_t *const p,
                                dt_iop_filminversion_tuning_t *const t)
{
  t->grade = p->grade;
  t->density = p->density;
  t->cast_removal = p->cast_removal;
  t->paper_white = p->paper_white;
  t->paper_black = p->paper_black;
  t->toe_sharpness = p->toe_sharpness;
  t->shoulder_sharpness = p->shoulder_sharpness;
  t->dye_separation = p->dye_separation;
  t->sat_negative = p->sat_negative;
  t->color_compression = _is_bw(p->mode) ? 0.0f : p->color_compression;
  t->compression_softness = p->compression_softness;
  t->compression_brightness = p->compression_brightness;
  t->edge_amount = p->edge_amount;
  t->edge_radius = p->edge_radius;
  t->edge_threshold = p->edge_threshold;
  t->edge_halo = p->edge_halo;
  for(int c = 0; c < 4; c++)
  {
    t->layer_density[c] = p->layer_density[c];
    t->layer_contrast[c] = p->layer_contrast[c];
    t->layer_toe[c] = p->layer_toe[c];
    t->layer_shoulder[c] = p->layer_shoulder[c];
    t->timing_shadows[c] = c < 3 ? p->timing_shadows[c] : 0.0f;
    t->timing_midtones[c] = c < 3 ? p->timing_midtones[c] : 0.0f;
    t->timing_highlights[c] = c < 3 ? p->timing_highlights[c] : 0.0f;
  }
  t->separation_damping = p->separation_damping;
  t->skin_protect = p->skin_protect;
  t->skin_hue = p->skin_hue * (float)(M_PI / 180.0);
  t->skin_range = p->skin_range * (float)(M_PI / 180.0);
  t->skin_chroma = p->skin_chroma;
  t->blue_protect = p->blue_protect;
  t->blue_scale = 1.0f + HD_BLUE_RANGE_STEP * p->blue_range;
  t->blue_hue = p->blue_hue;
  t->protect_smooth = p->protect_smooth;
  t->paper_white_at_one = p->paper_white_at_one;

  t->toning = !p->bypass_toning
              && (p->tone_hl_amount > 0.0f || p->tone_sh_amount > 0.0f || p->image_tone != 0.0f
                  || p->paper_tint != 0.0f);
  float hl[3], sh[3], img[3], paper[3];
  _tone_vector(p->tone_hl_hue, HD_TONER_CHROMA, hl);
  _tone_vector(p->tone_sh_hue, HD_TONER_CHROMA, sh);
  _tone_vector(p->image_tone >= 0.0f ? HD_WARM_HUE : HD_COOL_HUE, HD_IMAGE_TONE_CHROMA, img);
  _tone_vector(p->paper_tint >= 0.0f ? HD_CREAM_HUE : HD_COOL_HUE, HD_PAPER_TINT_CHROMA, paper);
  // the paper's color is a dye in its base: it can only absorb
  const float paper_min = fminf(paper[0], fminf(paper[1], paper[2]));
  for(int c = 0; c < 3; c++)
  {
    t->tone_hl[c] = p->tone_hl_amount * hl[c];
    t->tone_sh[c] = p->tone_sh_amount * sh[c];
    t->tone_img[c] = fabsf(p->image_tone) * img[c];
    t->tone_paper[c] = fabsf(p->paper_tint) * (paper[c] - paper_min);
  }
  t->tone_hl[3] = t->tone_sh[3] = t->tone_img[3] = t->tone_paper[3] = 0.0f;
  t->tone_split = p->tone_split;
  t->tone_softness = p->tone_softness;

  // the falloff exponent: 0.25 spreads the drain over the whole reach, 4
  // keeps it to the very end of the print, 1 is a straight ramp
  t->drain_sh[0] = p->sat_shadow;
  t->drain_sh[1] = 1.0f - p->sat_shadow_reach;
  t->drain_sh[2] = p->sat_shadow_reach;
  t->drain_sh[3] = exp2f(4.0f * (p->sat_shadow_falloff - 0.5f));
  t->drain_hl[0] = p->sat_highlight;
  t->drain_hl[1] = p->sat_highlight_reach;
  t->drain_hl[2] = p->sat_highlight_reach;
  t->drain_hl[3] = exp2f(4.0f * (p->sat_highlight_falloff - 0.5f));
  // at 100% the hues close in on the six as the cube of their distance
  t->simplify = 1.0f + 3.0f * p->simplify;
  t->palette = CLAMP(p->palette_shift, 0.0f, 1.0f);
  if(p->bypass_chrome)
  {
    t->drain_sh[0] = t->drain_hl[0] = 0.0f;
    t->simplify = 1.0f;
    t->palette = 0.0f;
  }
  _gather_targets(t->gather_hues, t->lab_to_lms, t->lms_to_print);
  // below 1 the curve keeps rising everywhere (its slope is at least
  // 1 - |gamma|); global plus trim can reach 1, so cap it short of that
  for(int c = 0; c < 4; c++)
    t->midtone_gamma[c] = CLAMP(p->midtone_gamma + (c < 3 ? p->layer_midtones[c] : 0.0f),
                                -HD_MIDTONE_GAMMA_MAX, HD_MIDTONE_GAMMA_MAX);

  // crosstalk: off-diagonal shares scaled by the strength, each row's own
  // share is what is left, so a row sums to 1 and grays stay gray
  const float k = p->bypass_crosstalk ? 0.0f : p->xt_strength;
  const float off[3][3] = { { 0.0f, p->xt_magenta_red, p->xt_yellow_red },
                            { p->xt_cyan_green, 0.0f, p->xt_yellow_green },
                            { p->xt_cyan_blue, p->xt_magenta_blue, 0.0f } };
  t->crosstalk = FALSE;
  t->xt_skin = p->xt_skin;
  for(int r = 0; r < 3; r++)
  {
    float own = 1.0f;
    for(int c = 0; c < 3; c++)
    {
      t->xt[r][c] = k * off[r][c];
      own -= t->xt[r][c];
      if(t->xt[r][c] != 0.0f) t->crosstalk = TRUE;
    }
    t->xt[r][r] = own;
    t->xt[r][3] = 0.0f;
  }

  if(p->bypass_timing)
    for(int c = 0; c < 4; c++)
      t->layer_density[c] = t->timing_shadows[c] = t->timing_midtones[c] = t->timing_highlights[c] = 0.0f;

  // the overall midtone contrast is part of the print curve and stays
  if(p->bypass_layer_curves)
    for(int c = 0; c < 4; c++)
    {
      t->layer_contrast[c] = t->layer_toe[c] = t->layer_shoulder[c] = 0.0f;
      t->midtone_gamma[c] = CLAMP(p->midtone_gamma, -HD_MIDTONE_GAMMA_MAX, HD_MIDTONE_GAMMA_MAX);
    }
}

// the strongest colors are only held while saturation is being added
static gboolean _holds_color(const dt_iop_filminversion_params_t *const p)
{
  return p->sat_hold && p->dye_separation > 1.0f && !_is_bw(p->mode);
}

// Tells images apart by file name and capture time. The database id would
// not do: it differs between computers, and the colors would be read and
// stored again each time an edit moves from one to the other. Never 0,
// which stands for an image that isn't known.
static int _image_key(const dt_image_t *const img)
{
  dt_hash_t hash = dt_hash(DT_INITHASH, img->filename, strlen(img->filename));
  hash = dt_hash(hash, &img->exif_datetime_taken, sizeof(img->exif_datetime_taken));
  return (int)(hash & 0x7fffffff) | 1;
}

// whether the stored strongest colors are those of this image
static gboolean _hold_is_stored(const dt_iop_filminversion_params_t *const p, const dt_image_t *const img)
{
  return p->hold_measured && p->hold_image == _image_key(img);
}

void commit_params(dt_iop_module_t *self, dt_iop_params_t *p1, dt_dev_pixelpipe_t *pipe,
                   dt_dev_pixelpipe_iop_t *piece)
{
  const dt_iop_filminversion_params_t *const p = (dt_iop_filminversion_params_t *)p1;
  dt_iop_filminversion_data_t *const d = piece->data;

  d->mode = p->mode;
  _tuning_from_params(p, &d->tune);
  for(int c = 0; c < 4; c++) d->neutral[c] = _is_bw(p->mode) ? 0.0f : p->neutral[c];

  // the masks are drawn by the CPU path only, as color zones does
  int mask = FI_MASK_NONE;
  if(self->dev->gui_attached && self->gui_data && dt_pipe_is_full(pipe))
  {
    dt_iop_filminversion_gui_data_t *const g = self->gui_data;
    dt_iop_gui_enter_critical_section(self);
    mask = g->mask;
    dt_iop_gui_leave_critical_section(self);
  }
  d->mask = _is_bw(p->mode) ? FI_MASK_NONE : mask;
  piece->process_cl_ready = d->mask == FI_MASK_NONE;

  d->hold = _holds_color(p);
  d->hold_measured = _hold_is_stored(p, &self->dev->image_storage);
  memcpy(d->hold_colors, p->hold_colors, sizeof(d->hold_colors));

  d->measured = p->measured;
  if(p->measured) _measurement_from_params(p, &d->m);

  // measuring is a side effect of process(), which the pipe skips when it
  // has cached output for the same params. A reset returns to exactly the
  // defaults, so after the first one the preview would reuse its earlier
  // unmeasured output, store nothing, and leave the full pipe rendering
  // with its own viewport measurement. Only a module that is switched on
  // needs this: when darktable reloads the whole edit it first gives every
  // module its defaults, and doing it then made the whole image render
  // again after every such reload, even with the module off.
  if(piece->enabled && (!p->measured || (d->hold && !d->hold_measured)))
    dt_dev_pixelpipe_cache_invalidate_later(pipe, self->iop_order, "filminversion measures: ");
}

// Toe/shoulder curve shape on the neutral paper: both start at zero, and
// only the grade coupling (NegPy grade_coupled_shape) lifts them, so the
// softer-knee branches NegPy uses for negative toe/shoulder never apply.
// v_star/anchor_scale come from the same shape.
static void _compute_curve_shape(const float base_slope, dt_iop_filminversion_frame_t *const frame)
{
  const float slope_norm = fmaxf(0.0f, fminf(1.0f, (base_slope - HD_SLOPE_MIN) / (HD_SLOPE_MAX - HD_SLOPE_MIN)));
  const float toe = HD_TOE_GRADE_STRENGTH * slope_norm * HD_TOE_SHOULDER_STRENGTH;
  const float shoulder = HD_SHOULDER_GRADE_STRENGTH * slope_norm * HD_TOE_SHOULDER_STRENGTH;

  // toe lifts the paper-black ceiling, shoulder the paper-white floor
  const dt_iop_filminversion_tuning_t *const t = &frame->tune;
  frame->d_max_eff = t->paper_black - toe * HD_TOE_HEIGHT;
  frame->a_sh = t->toe_sharpness * HD_TOESHOULDER_WIDTH_REF;
  frame->d_min_eff = t->paper_white + shoulder * HD_SHOULDER_HEIGHT;
  frame->a_hl = t->shoulder_sharpness * HD_TOESHOULDER_WIDTH_REF;
  if(frame->d_max_eff < frame->d_min_eff + 0.1f) frame->d_max_eff = frame->d_min_eff + 0.1f;
  for(int c = 0; c < 4; c++)
  {
    frame->a_sh_c[c] = frame->a_sh;
    frame->a_hl_c[c] = frame->a_hl;
  }

  // Black point compensation clip point (NegPy bpc_black): references the
  // *physical* d_max, not d_max_eff, so the toe's lifted black still gets
  // remapped to true black.
  frame->bpc_black = _density_to_linear(t->paper_black);

  // Pivot solved onto HD_ANCHOR_TARGET_DENSITY, then that fixed density
  // anchored to 18% mid-gray -- so anchor_scale never drifts with grade.
  frame->v_star = _solve_v_star(frame->a_sh, frame->a_hl, frame->d_min_eff, frame->d_max_eff);
  frame->anchor_scale = 0.18f / _density_to_linear(HD_ANCHOR_TARGET_DENSITY);

  // normalized to paper white: the white end of the black point compensation, so
  // the lightest the paper prints maps to 1 as paper black maps to 0. That
  // is d_min_eff, where the curve's shoulder ends, not the paper white
  // setting: harder grades end the shoulder a little denser, and scaling to
  // the setting left the whitest print at 0.92 to 0.99. A plain scale, so
  // the middle gray rises with it (to about 0.2 at the default paper white)
  if(t->paper_white_at_one)
    frame->anchor_scale = (1.0f - frame->bpc_black)
                          / fmaxf(_density_to_linear(frame->d_min_eff) - frame->bpc_black, 1e-6f);
}

// In-place quickselect (Lomuto, iterative, median-of-three): returns the
// k-th smallest of arr[0..n), leaving arr partitioned but not sorted. The
// measurements below only need order statistics, so this is O(n) average
// instead of a full O(n log n) sort of a grid with many thousands of cells.
static float _quickselect_float(float *arr, size_t n, size_t k)
{
  size_t left = 0, right = n - 1;
  while(left < right)
  {
    const size_t mid = left + (right - left) / 2;
    if(arr[mid] < arr[left]) { const float t = arr[left]; arr[left] = arr[mid]; arr[mid] = t; }
    if(arr[right] < arr[left]) { const float t = arr[left]; arr[left] = arr[right]; arr[right] = t; }
    if(arr[right] < arr[mid]) { const float t = arr[mid]; arr[mid] = arr[right]; arr[right] = t; }
    const float pivot = arr[mid];

    // Three-way (Dutch national flag) partition around `pivot`: [left,lo) < pivot,
    // [lo,hi] == pivot, (hi,right] > pivot. A plain two-way partition (as this used
    // to be) only ever peels the single pivot value off per pass when many elements
    // are equal to it, degrading to O(n^2) -- exactly what a flat, low-texture scan's
    // density grid triggers (long runs of identical/near-identical values). Grouping
    // the equal band restores real, guaranteed progress every pass regardless of how
    // many duplicates there are.
    size_t lo = left, hi = right, i = left;
    while(i <= hi)
    {
      if(arr[i] < pivot)
      {
        const float t = arr[i]; arr[i] = arr[lo]; arr[lo] = t;
        lo++; i++;
      }
      else if(arr[i] > pivot)
      {
        const float t = arr[i]; arr[i] = arr[hi]; arr[hi] = t;
        if(hi == left) break; // would underflow; nothing left below to scan
        hi--;
      }
      else i++;
    }

    if(k >= lo && k <= hi) return pivot;
    else if(k < lo) right = (lo == 0) ? 0 : lo - 1;
    else left = hi + 1;
  }
  return arr[left];
}

// Marks the unexposed surround in `reject` and returns how many cells are
// left. `luma` is the grid's density.
//
// A cell qualifies only if all three hold: it has no local texture, it is
// reachable from the frame border through other such cells, and its density
// is not one of the picture: far below the median of the textured cells, or
// far above it and denser than a picture gets on film. Taking the reference
// from textured cells alone keeps that test honest even when the surround
// covers much of the frame. On a positive nothing is too dense.
//
// Bails out with nothing marked whenever the outcome would be
// untrustworthy, so a frame with no surround, or one flat throughout, is
// left exactly as it was.
static size_t _reject_unexposed_border(const float *const luma, const int gw, const int gh,
                                       const gboolean positive, uint8_t *const reject)
{
  const size_t ncells = (size_t)gw * (size_t)gh;
  if(gw < 3 || gh < 3 || ncells < (size_t)HD_REBATE_MIN_CELLS) return ncells;

  float *const detail = malloc(sizeof(float) * ncells);
  if(!detail) return ncells;

  // Local texture as the mean absolute difference to the 4-neighbourhood.
  // Taken across the grid rather than within a block so it stays meaningful
  // when blocks are a single pixel wide, as they are on the preview pipe.
  DT_OMP_FOR()
  for(int gy = 0; gy < gh; gy++)
  {
    for(int gx = 0; gx < gw; gx++)
    {
      const size_t i = (size_t)gy * gw + gx;
      float acc = 0.0f;
      int n = 0;
      if(gx > 0)      { acc += fabsf(luma[i] - luma[i - 1]);  n++; }
      if(gx < gw - 1) { acc += fabsf(luma[i] - luma[i + 1]);  n++; }
      if(gy > 0)      { acc += fabsf(luma[i] - luma[i - gw]); n++; }
      if(gy < gh - 1) { acc += fabsf(luma[i] - luma[i + gw]); n++; }
      detail[i] = n ? acc / (float)n : 0.0f;
    }
  }

  float *const tex = malloc(sizeof(float) * ncells);
  if(!tex) { free(detail); return ncells; }

  size_t ntex = 0;
  for(size_t i = 0; i < ncells; i++)
    if(detail[i] >= HD_REBATE_FLATNESS) tex[ntex++] = luma[i];

  if(ntex < (size_t)HD_REBATE_MIN_CELLS)
  {
    free(tex); free(detail); return ncells;
  }
  const float content = _quickselect_float(tex, ntex, ntex / 2);
  free(tex);

  float *const all = malloc(sizeof(float) * ncells);
  if(!all) { free(detail); return ncells; }
  memcpy(all, luma, sizeof(float) * ncells);
  const float thin = _quickselect_float(all, ncells, ncells / 100);
  free(all);

  const float below = content - HD_REBATE_SEPARATION;
  const float above = positive ? INFINITY : thin + HD_HOLDER_DENSITY;

  uint32_t *const stack = malloc(sizeof(uint32_t) * ncells);
  if(!stack) { free(detail); return ncells; }

  size_t top = 0;
  for(int gy = 0; gy < gh; gy++)
  {
    const gboolean edge_row = (gy == 0 || gy == gh - 1);
    for(int gx = 0; gx < gw; gx++)
    {
      if(!edge_row && gx != 0 && gx != gw - 1) continue;
      const size_t i = (size_t)gy * gw + gx;
      if(detail[i] < HD_REBATE_FLATNESS && (luma[i] < below || luma[i] > above))
      {
        reject[i] = 1;
        stack[top++] = (uint32_t)i;
      }
    }
  }

  while(top)
  {
    const size_t i = stack[--top];
    const int gx = (int)(i % (size_t)gw);
    const int gy = (int)(i / (size_t)gw);
    const int nx[4] = { gx - 1, gx + 1, gx, gx };
    const int ny[4] = { gy, gy, gy - 1, gy + 1 };
    for(int k = 0; k < 4; k++)
    {
      if(nx[k] < 0 || nx[k] >= gw || ny[k] < 0 || ny[k] >= gh) continue;
      const size_t j = (size_t)ny[k] * gw + nx[k];
      if(reject[j]) continue;
      if(luma[j] >= below && luma[j] <= above) continue;
      if(detail[j] >= HD_REBATE_FLATNESS)
      {
        // a cell on the step out of the surround reads as textured, but one
        // with the surround's own density is still surround: left in, a line
        // of them is dense and neutral enough to set the maximum density.
        // Only cells on a real step, and the fill goes no further from them,
        // so it cannot creep into grainy picture content
        if(detail[j] >= HD_REBATE_SEPARATION && fabsf(luma[j] - luma[i]) < HD_REBATE_FLATNESS)
          reject[j] = 1;
        continue;
      }
      reject[j] = 1;
      stack[top++] = (uint32_t)j;
    }
  }

  size_t kept = 0;
  for(size_t i = 0; i < ncells; i++) if(!reject[i]) kept++;
  if(kept < (size_t)HD_REBATE_MIN_CELLS || (float)kept < HD_REBATE_MIN_KEEP * (float)ncells)
  {
    // too little would survive to measure from -- keep it all
    memset(reject, 0, ncells);
    kept = ncells;
  }

  free(stack);
  free(detail);
  return kept;
}

// Drops the unexposed surround from the grid if asked to and puts the cells
// with detail first. Returns how many cells are left; `detailed` is how many
// of them have detail, or all when there are too few.
static size_t _sort_grid(float *const grid[3], const int gw, const int gh, const gboolean reject_border,
                         const gboolean positive, size_t *const detailed)
{
  const size_t ncells = (size_t)gw * (size_t)gh;
  *detailed = ncells;
  float *const luma = malloc(sizeof(float) * ncells);
  uint8_t *const reject = calloc(ncells, sizeof(uint8_t));
  uint8_t *const detail = calloc(ncells, sizeof(uint8_t));
  size_t kept = ncells;
  if(!luma || !reject || !detail) goto done;

  for(size_t i = 0; i < ncells; i++)
    luma[i] = 0.2126f * grid[0][i] + 0.7152f * grid[1][i] + 0.0722f * grid[2][i];
  if(reject_border) kept = _reject_unexposed_border(luma, gw, gh, positive, reject);

  const int block = HD_DETAIL_BLOCK, side = 2 * block;
  size_t ndetail = 0;
  for(int sy = 0; sy + side <= gh; sy += side)
    for(int sx = 0; sx + side <= gw; sx += side)
    {
      float lo = INFINITY, hi = -INFINITY;
      for(int k = 0; k < 4; k++)
      {
        float sum = 0.0f;
        int n = 0;
        for(int y = sy + (k / 2) * block; y < sy + (k / 2 + 1) * block; y++)
          for(int x = sx + (k % 2) * block; x < sx + (k % 2 + 1) * block; x++)
          {
            const size_t i = (size_t)y * gw + x;
            if(reject[i]) continue;
            sum += luma[i];
            n++;
          }
        if(!n) continue;
        lo = fminf(lo, sum / n);
        hi = fmaxf(hi, sum / n);
      }
      if(hi <= lo + HD_DETAIL_DENSITY) continue;
      for(int y = sy; y < sy + side; y++)
        for(int x = sx; x < sx + side; x++)
        {
          const size_t i = (size_t)y * gw + x;
          if(reject[i]) continue;
          detail[i] = 1;
          ndetail++;
        }
    }

  for(int c = 0; c < 3; c++)
  {
    float *const sorted = luma; // not needed anymore
    size_t n = 0;
    for(size_t i = 0; i < ncells; i++) if(detail[i]) sorted[n++] = grid[c][i];
    for(size_t i = 0; i < ncells; i++) if(!detail[i] && !reject[i]) sorted[n++] = grid[c][i];
    memcpy(grid[c], sorted, sizeof(float) * n);
  }
  *detailed = ndetail < HD_DETAIL_MIN_CELLS || (float)ndetail < HD_DETAIL_MIN_SHARE * (float)ncells ? kept : ndetail;

done:
  free(detail);
  free(reject);
  free(luma);
  return kept;
}

// Block-median density grid shared by the bounds, textural-range and
// neutral-axis measurements, over [ax0,ax1) x [ay0,ay1) of a buffer `width`
// pixels wide. The per-block median of a small fixed sample is what makes
// the statistics robust to dust specks and grain. With reject_border, the
// unexposed surround is dropped before returning, so the count returned may
// be lower than the grid dimensions imply. The first `detailed` cells are
// those with detail, see _sort_grid(). Caller frees grid_out[0..2] via
// dt_free_align().
static size_t _build_density_grid(const float *const restrict in, const int width,
                                  const int ax0, const int ay0, const int ax1, const int ay1,
                                  const gboolean reject_border, const gboolean positive,
                                  float *grid_out[3], size_t *const detailed)
{
  const int aw = ax1 - ax0;
  const int ah = ay1 - ay0;

  const int longer = aw > ah ? aw : ah;
  int block = longer / HD_GRID_TARGET;
  if(block < 1) block = 1;
  const int gw = aw / block < 1 ? 1 : aw / block;
  const int gh = ah / block < 1 ? 1 : ah / block;
  const size_t ncells = (size_t)gw * (size_t)gh;

  for(int c = 0; c < 3; c++) grid_out[c] = dt_alloc_align_float(ncells);

  DT_OMP_FOR()
  for(int gy = 0; gy < gh; gy++)
  {
    for(int gx = 0; gx < gw; gx++)
    {
      const int x0 = ax0 + gx * block;
      const int y0 = ay0 + gy * block;
      const int x1 = (x0 + block < ax1) ? x0 + block : ax1;
      const int y1 = (y0 + block < ay1) ? y0 + block : ay1;

      // fixed 5x5 sample per block -> cheap approximate median
      float sample[3][25];
      int nsamp = 0;
      for(int sy = 0; sy < 5 && nsamp < 25; sy++)
      {
        const int py = y0 + (sy * (y1 - y0)) / 5;
        for(int sx = 0; sx < 5 && nsamp < 25; sx++)
        {
          const int px = x0 + (sx * (x1 - x0)) / 5;
          const float *const pix = in + ((size_t)py * width + (size_t)px) * 4;
          for(int c = 0; c < 3; c++)
            sample[c][nsamp] = _input_density(pix[c], positive);
          nsamp++;
        }
      }

      for(int c = 0; c < 3; c++)
      {
        for(int i = 1; i < nsamp; i++)  // insertion sort, nsamp <= 25
        {
          const float key = sample[c][i];
          int j = i - 1;
          while(j >= 0 && sample[c][j] > key) { sample[c][j + 1] = sample[c][j]; j--; }
          sample[c][j + 1] = key;
        }
        grid_out[c][(size_t)gy * gw + gx] = sample[c][nsamp / 2];
      }
    }
  }
  return _sort_grid(grid_out, gw, gh, reject_border, positive, detailed);
}

static int _cmp_float(const void *a, const void *b)
{
  const float x = *(const float *)a, y = *(const float *)b;
  return (x > y) - (x < y);
}

static int _cmp_double(const void *a, const void *b)
{
  const double x = *(const double *)a, y = *(const double *)b;
  return (x > y) - (x < y);
}

// np.percentile's default linear interpolation, on an ascending array
static double _percentile_sorted_f(const float *const s, const size_t n, const double q)
{
  if(n == 0) return 0.0;
  const double idx = (double)(n - 1) * (q / 100.0);
  const size_t lo = MIN((size_t)fmax(floor(idx), 0.0), n - 1);
  const size_t hi = MIN(lo + 1, n - 1);
  return (double)s[lo] + (idx - (double)lo) * ((double)s[hi] - (double)s[lo]);
}

static double _percentile_sorted_d(const double *const s, const size_t n, const double q)
{
  if(n == 0) return 0.0;
  const double idx = (double)(n - 1) * (q / 100.0);
  const size_t lo = MIN((size_t)fmax(floor(idx), 0.0), n - 1);
  const size_t hi = MIN(lo + 1, n - 1);
  return s[lo] + (idx - (double)lo) * (s[hi] - s[lo]);
}

// sorts v in place
static inline double _percentile_d(double *const v, const size_t n, const double q)
{
  qsort(v, n, sizeof(double), _cmp_double);
  return _percentile_sorted_d(v, n, q);
}

static inline float _smoothstep01(const float t);

// The lowest-chroma HD_BOUNDS_CHROMA_QUANTILE of a band, with chroma read
// on each channel's offset divided by `gamma` (its provisional span). Fills
// sel with the selected row indices and returns their median chroma, or a
// negative value when too few rows survive. scratch holds n doubles.
static double _bounds_chroma_select(const double (*const d)[3], const size_t n, const double gamma[3],
                                    size_t *const sel, size_t *const nsel, double *const chroma,
                                    double *const scratch)
{
  double g[3];
  for(int c = 0; c < 3; c++) g[c] = fabs(gamma[c]) < 1e-6 ? 1e-6 : gamma[c];

  for(size_t i = 0; i < n; i++)
  {
    const double r = d[i][0] / g[0], gg = d[i][1] / g[1], b = d[i][2] / g[2];
    chroma[i] = sqrt(((r - gg) * (r - gg) + (gg - b) * (gg - b) + (r - b) * (r - b)) / 3.0);
  }
  memcpy(scratch, chroma, sizeof(double) * n);
  const double thr = _percentile_d(scratch, n, HD_BOUNDS_CHROMA_QUANTILE * 100.0);

  size_t k = 0;
  for(size_t i = 0; i < n; i++)
    if(chroma[i] <= thr) sel[k++] = i;
  *nsel = k;
  if(k < HD_BOUNDS_MIN_CELLS) return -1.0;

  for(size_t i = 0; i < k; i++) scratch[i] = chroma[sel[i]];
  return _percentile_d(scratch, k, 50.0);
}

static void _bounds_column_medians(const double (*const d)[3], const size_t *const sel, const size_t nsel,
                                   double *const scratch, double out[3])
{
  for(int c = 0; c < 3; c++)
  {
    for(size_t i = 0; i < nsel; i++) scratch[i] = d[sel[i]][c];
    out[c] = _percentile_d(scratch, nsel, 50.0);
  }
}

// NegPy same_pixel_color_floor_refs, in its log10-transmittance domain: the
// dense-end per-channel refs read off ONE shared set of grid cells, the
// lowest-chroma part of the luma-extreme band, instead of an independent
// percentile per channel. Separate percentiles land on a different scene
// object per channel, so colored highlight content passes for film cast; a
// shared chroma-gated set cannot. FALSE when that set is too small or too
// chromatic, and the caller keeps the percentile refs.
static gboolean _bounds_dense_refs(float *const L[3], const size_t n,
                                   const double luma_floors[3], const double luma_ceils[3],
                                   const double base[3], double out[3], double *const chroma_out)
{
  double denom[3];
  for(int c = 0; c < 3; c++)
  {
    const double dd = luma_ceils[c] - luma_floors[c];
    denom[c] = fabs(dd) < 1e-6 ? (dd >= 0.0 ? 1e-6 : -1e-6) : dd;
  }

  // calloc: every element is written below, but GCC 13 cannot see that and
  // warns about the memcpy that follows (maybe-uninitialized)
  float *const luma = calloc(n, sizeof(float));
  float *const sorted = malloc(sizeof(float) * n);
  double (*const d)[3] = malloc(sizeof(double) * 3 * n);
  size_t *const sel = malloc(sizeof(size_t) * n);
  double *const chroma = malloc(sizeof(double) * n);
  double *const scratch = malloc(sizeof(double) * n);
  gboolean found = FALSE;
  if(!luma || !sorted || !d || !sel || !chroma || !scratch) goto done;

  for(size_t i = 0; i < n; i++)
    luma[i] = (float)(HD_BOUNDS_LUMA_R * (L[0][i] - luma_floors[0]) / denom[0]
                    + HD_BOUNDS_LUMA_G * (L[1][i] - luma_floors[1]) / denom[1]
                    + HD_BOUNDS_LUMA_B * (L[2][i] - luma_floors[2]) / denom[2]);
  memcpy(sorted, luma, sizeof(float) * n);
  qsort(sorted, n, sizeof(float), _cmp_float);
  const double clip = fmax(0.00001, fmin(50.0 - HD_BOUNDS_BAND_WIDTH, HD_BOUNDS_COLOR_CLIP));
  const double lo = _percentile_sorted_f(sorted, n, clip);
  const double hi = _percentile_sorted_f(sorted, n, clip + HD_BOUNDS_BAND_WIDTH);

  size_t nb = 0;
  for(size_t i = 0; i < n; i++)
  {
    if(luma[i] < lo || luma[i] > hi) continue;
    for(int c = 0; c < 3; c++) d[nb][c] = L[c][i] - base[c];
    nb++;
  }
  if(nb < HD_BOUNDS_MIN_CELLS) goto done;

  double spans[3];
  for(int c = 0; c < 3; c++) spans[c] = luma_floors[c] - base[c];
  size_t nsel = 0;
  const double first_chroma = _bounds_chroma_select((const double (*)[3])d, nb, spans, sel, &nsel, chroma, scratch);
  *chroma_out = first_chroma;
  // a loose first cap: pass 2 would self-normalize a homogeneous colored
  // cluster to zero chroma and read it as neutral
  if(first_chroma < 0.0 || first_chroma > HD_BOUNDS_FIRST_PASS_CAP) goto done;

  double provisional[3];
  _bounds_column_medians((const double (*)[3])d, sel, nsel, scratch, provisional);
  if(fabs(provisional[0]) < 1e-6 || fabs(provisional[1]) < 1e-6 || fabs(provisional[2]) < 1e-6) goto done;

  const double second_chroma = _bounds_chroma_select((const double (*)[3])d, nb, provisional, sel, &nsel, chroma, scratch);
  if(second_chroma < 0.0 || second_chroma > HD_BOUNDS_CHROMA_CAP) goto done;

  double m[3];
  _bounds_column_medians((const double (*)[3])d, sel, nsel, scratch, m);
  for(int c = 0; c < 3; c++) out[c] = base[c] + m[c];
  found = TRUE;

done:
  free(scratch);
  free(chroma);
  free(sel);
  free(d);
  free(sorted);
  free(luma);
  return found;
}

// This IS the mask neutralization: the per-channel density window that
// absorbs the orange mask's offset. A port of NegPy's
// analyze_log_exposure_bounds_from_log at its default clips.
//
// Two passes are recombined. The luma pass (gentle HD_BOUNDS_LUMA_CLIP)
// sets how far the window reaches, i.e. the dynamic range. The color pass
// (HD_BOUNDS_COLOR_CLIP) sets each channel's position, i.e. the cast: its
// thin end from per-channel percentiles (density on film is bounded below
// by base, so those are trustworthy), its dense end from the shared
// chroma-gated set of _bounds_dense_refs().
//
// NegPy works in log10 transmittance, where the dense end is the low
// "floor"; ours is density, where the thin end is. Hence L = -D going in,
// and floor = -ceil, ceil = -floor coming out.
//
// Under colored stage lights nothing in the picture is white. Whatever passes
// for it then, say a shirt in cyan light, leaves one layer a fraction of its
// range, and that color blows out in the print. No film does that, so such a
// range is replaced with one that has the proportions of film. A drawn area in
// nothing but red light doesn't show red's film base either, so that is then
// taken from `base`, the whole picture's thin end, if there is one. Returns
// how far the picture's own white was believed, 0 to 1.
//
// The range comes from all cells, white only from the first `detailed` ones.
static float _measure_bounds(float *const grid[3], const size_t ncells, const size_t detailed,
                             const gboolean positive, const double *const base,
                             dt_aligned_pixel_t floor_out, dt_aligned_pixel_t ceil_out)
{
  float *L[3];
  float *sorted[3];
  for(int c = 0; c < 3; c++)
  {
    L[c] = malloc(sizeof(float) * ncells);
    sorted[c] = malloc(sizeof(float) * ncells);
  }

  double lf[3], lc[3], cf[3], cc[3];
  for(int c = 0; c < 3; c++)
  {
    for(size_t i = 0; i < ncells; i++)
      L[c][i] = -fmaxf(0.0f, fminf(HD_BOUNDS_MAX_DENSITY, grid[c][i]));
    memcpy(sorted[c], L[c], sizeof(float) * ncells);
    qsort(sorted[c], ncells, sizeof(float), _cmp_float);
    lf[c] = _percentile_sorted_f(sorted[c], ncells, HD_BOUNDS_LUMA_CLIP);
    lc[c] = _percentile_sorted_f(sorted[c], ncells, 100.0 - HD_BOUNDS_LUMA_CLIP);
    cf[c] = _percentile_sorted_f(sorted[c], ncells, HD_BOUNDS_COLOR_CLIP);
    cc[c] = _percentile_sorted_f(sorted[c], ncells, 100.0 - HD_BOUNDS_COLOR_CLIP);
  }

  double white[3], white_chroma = 0.0;
  const gboolean found = _bounds_dense_refs(L, detailed, lf, lc, cc, white, &white_chroma);
  double trust = 1.0, wider = 1.0;
  if(!positive)
  {
    static const double film[3] = { HD_FILM_RANGE_R, 1.0, HD_FILM_RANGE_B };
    trust = 0.0;
    if(found)
    {
      double lo = INFINITY, hi = 0.0;
      for(int c = 0; c < 3; c++)
      {
        const double range = (cc[c] - white[c]) / film[c];
        lo = fmin(lo, range);
        hi = fmax(hi, range);
      }
      if(lo > 0.0)
        trust = 1.0 - _smoothstep01((log(hi / lo) - HD_FILM_RANGE_TRUST)
                                    / (HD_FILM_RANGE_DOUBT - HD_FILM_RANGE_TRUST));
      trust *= 1.0 - _smoothstep01((white_chroma - HD_FILM_CHROMA_TRUST)
                                   / (HD_FILM_CHROMA_DOUBT - HD_FILM_CHROMA_TRUST));
    }
    if(base)
      for(int c = 0; c < 3; c++)
      {
        const double shift = (1.0 - trust) * (base[c] - cc[c]);
        cc[c] += shift;
        lc[c] += shift;
      }
    // as long as the strongest layer needs, so that the light's own color fits
    double range = 0.0, mean = 0.0;
    for(int c = 0; c < 3; c++)
    {
      range = fmax(range, (cc[c] - cf[c]) / film[c]);
      mean += (cc[c] - cf[c]) / 3.0;
    }
    if(mean > 1e-6) wider = trust + (1.0 - trust) * range / mean;
    for(int c = 0; c < 3; c++)
    {
      const double like_film = cc[c] - range * film[c];
      cf[c] = found ? like_film + trust * (white[c] - like_film) : like_film;
    }
  }
  else if(found)
    for(int c = 0; c < 3; c++) cf[c] = white[c];

  double floors[3], ceils[3];
  const double spans[3] = { cf[0] - cc[0], cf[1] - cc[1], cf[2] - cc[2] };
  const double total = spans[0] + spans[1] + spans[2];
  if(spans[0] * total > 0.0 && spans[1] * total > 0.0 && spans[2] * total > 0.0)
  {
    // the luma window reaches past the color refs by one shared fraction of
    // each channel's own span: a reach in log units would tint a film whose
    // channels differ in density range
    const double whole = (lf[0] - cc[0]) + (lf[1] - cc[1]) + (lf[2] - cc[2]);
    const double reach_f = (whole * wider - total) / total;
    const double reach_c = ((lc[0] - cc[0]) + (lc[1] - cc[1]) + (lc[2] - cc[2])) / total;
    for(int c = 0; c < 3; c++)
    {
      floors[c] = cf[c] + reach_f * spans[c];
      ceils[c] = cc[c] + reach_c * spans[c];
    }
  }
  else
  {
    const double mean_lf = (lf[0] + lf[1] + lf[2]) / 3.0, mean_lc = (lc[0] + lc[1] + lc[2]) / 3.0;
    const double mean_cf = (cf[0] + cf[1] + cf[2]) / 3.0, mean_cc = (cc[0] + cc[1] + cc[2]) / 3.0;
    for(int c = 0; c < 3; c++)
    {
      floors[c] = mean_lf + (cf[c] - mean_cf);
      ceils[c] = mean_lc + (cc[c] - mean_cc);
    }
  }

  for(int c = 0; c < 3; c++)
  {
    floor_out[c] = (float)-ceils[c];
    ceil_out[c] = (float)-floors[c];
    if(ceil_out[c] - floor_out[c] < 1e-3f) ceil_out[c] = floor_out[c] + 1e-3f;
    free(sorted[c]);
    free(L[c]);
  }
  floor_out[3] = 0.0f;
  ceil_out[3] = 1.0f;
  return trust;
}

// the thin end of each layer over a whole picture, as _measure_bounds() has it
static void _measure_base(float *const grid[3], const size_t ncells, double base[3])
{
  for(int c = 0; c < 3; c++)
  {
    qsort(grid[c], ncells, sizeof(float), _cmp_float);
    base[c] = -CLAMP(_percentile_sorted_f(grid[c], ncells, HD_BOUNDS_COLOR_CLIP), 0.0, HD_BOUNDS_MAX_DENSITY);
  }
}

// P10-P90 spread of the RAW (not floor/ceiling-normalized) luma-weighted
// log-density grid, in absolute log10 units. Clamping happens later, in
// _effective_grade_range().
static float _measure_textural_range(float *const grid[3], size_t ncells)
{
  float *const lum = malloc(sizeof(float) * ncells);
  for(size_t i = 0; i < ncells; i++)
    lum[i] = 0.2126f * grid[0][i] + 0.7152f * grid[1][i] + 0.0722f * grid[2][i];
  const size_t idx_lo = (size_t)(HD_TEXTURAL_LO_PERCENTILE / 100.0f * (ncells - 1));
  const size_t idx_hi = (size_t)(HD_TEXTURAL_HI_PERCENTILE / 100.0f * (ncells - 1));
  const float v_lo = _quickselect_float(lum, ncells, idx_lo);
  const float v_hi = _quickselect_float(lum, ncells, idx_hi);
  const float rng = fabsf(v_hi - v_lo);
  free(lum);
  return rng;
}

// Luma-weighted per-channel floor-to-ceiling spread, in absolute log10
// units -- the other input to _effective_grade_range() below.
static inline float _floor_ceil_range(const dt_aligned_pixel_t floor, const dt_aligned_pixel_t ceil)
{
  return 0.2126f * fabsf(ceil[0] - floor[0]) + 0.7152f * fabsf(ceil[1] - floor[1]) + 0.0722f * fabsf(ceil[2] - floor[2]);
}

// Damps the floor_ceil/textural ratio toward a canonical "normal negative"
// ratio, rather than feeding either measured range straight into the slope
// calibration. Always applied (no toggle), see HD_AUTO_GRADE_*.
static float _effective_grade_range(float floor_ceil_range, float textural_range)
{
  if(textural_range < 1e-6f) return HD_TEXTURAL_RANGE_MAX; // degenerate (near-flat) frame
  const float ratio = fabsf(floor_ceil_range) / textural_range;
  return HD_AUTO_GRADE_TARGET * (HD_AUTO_GRADE_NOMINAL_RATIO + HD_AUTO_GRADE_STRENGTH * (ratio - HD_AUTO_GRADE_NOMINAL_RATIO));
}

// The frame's own median luma-weighted normalized value, blended a clamped
// fraction into HD_ASSUMED_ANCHOR.
static float _measure_anchor(float *const grid[3], size_t ncells,
                             const dt_aligned_pixel_t floor, const dt_aligned_pixel_t ceil)
{
  float *const lum = malloc(sizeof(float) * ncells);
  for(size_t i = 0; i < ncells; i++)
  {
    float norm[3];
    for(int c = 0; c < 3; c++)
    {
      const float range = fmaxf(ceil[c] - floor[c], 1e-3f);
      norm[c] = (grid[c][i] - floor[c]) / range;
    }
    lum[i] = 0.2126f * norm[0] + 0.7152f * norm[1] + 0.0722f * norm[2];
  }
  const size_t idx = (size_t)(HD_ANCHOR_METER_PERCENTILE / 100.0f * (ncells - 1));
  const float measured = _quickselect_float(lum, ncells, idx);
  free(lum);

  const float anchor = HD_ASSUMED_ANCHOR + HD_ANCHOR_METER_STRENGTH * (measured - HD_ASSUMED_ANCHOR);
  return fmaxf(HD_ASSUMED_ANCHOR - HD_ANCHOR_METER_BAND, fminf(HD_ASSUMED_ANCHOR + HD_ANCHOR_METER_BAND, anchor));
}

// For a positive's picker: the drawn area's median tone within the frame's
// stored range, taken as the exposure anchor as it is, so that the area
// prints as middle gray. The range itself is left alone, so only the
// exposure moves.
static float _meter_positive(const float *const restrict in, const int width, const int *const box,
                             const dt_aligned_pixel_t floor, const dt_aligned_pixel_t ceil)
{
  float *grid[3];
  size_t detailed;
  const size_t ncells = _build_density_grid(in, width, box[0], box[1], box[2], box[3], FALSE, TRUE, grid, &detailed);
  float *const lum = malloc(sizeof(float) * MAX(ncells, 1));
  for(size_t i = 0; i < ncells; i++)
  {
    float norm[3];
    for(int c = 0; c < 3; c++)
      norm[c] = (grid[c][i] - floor[c]) / fmaxf(ceil[c] - floor[c], 1e-3f);
    lum[i] = 0.2126f * norm[0] + 0.7152f * norm[1] + 0.0722f * norm[2];
  }
  const float anchor = ncells ? _quickselect_float(lum, ncells, (ncells - 1) / 2) : HD_ASSUMED_ANCHOR;
  free(lum);
  for(int c = 0; c < 3; c++) dt_free_align(grid[c]);
  return anchor;
}

// Normalizes a raw log-density reference into the curve's [0,1]-ish domain.
static inline void _normalize_ref(const dt_aligned_pixel_t ref, const dt_aligned_pixel_t floor,
                                  const dt_aligned_pixel_t ceil, dt_aligned_pixel_t out)
{
  for(int c = 0; c < 3; c++)
  {
    const float range = fmaxf(ceil[c] - floor[c], 1e-3f);
    out[c] = (ref[c] - floor[c]) / range;
  }
}

// Rotation-symmetric chroma distance from the neutral axis.
static inline float _rms_chroma3(float r, float g, float b)
{
  const float rg = r - g, gb = g - b, rb = r - b;
  return sqrtf((rg * rg + gb * gb + rb * rb) / 3.0f);
}

typedef struct
{
  gboolean found;
  dt_aligned_pixel_t refs; // per-channel median RAW log density of the selected set
  float chroma;            // median chroma of the selected set
  int count;
} _band_result_t;

typedef struct { float chroma; size_t idx; } _chroma_idx_t;

// _quickselect_float, partitioning by .chroma.
static float _quickselect_chroma(_chroma_idx_t *arr, size_t n, size_t k)
{
  size_t left = 0, right = n - 1;
  while(left < right)
  {
    const size_t mid = left + (right - left) / 2;
    if(arr[mid].chroma < arr[left].chroma) { const _chroma_idx_t t = arr[left]; arr[left] = arr[mid]; arr[mid] = t; }
    if(arr[right].chroma < arr[left].chroma) { const _chroma_idx_t t = arr[left]; arr[left] = arr[right]; arr[right] = t; }
    if(arr[right].chroma < arr[mid].chroma) { const _chroma_idx_t t = arr[mid]; arr[mid] = arr[right]; arr[right] = t; }
    const float pivot = arr[mid].chroma;

    // See _quickselect_float(): three-way partition so long runs of equal
    // chroma values (common once a lot of grid cells pass the near-neutral
    // filter) don't degrade this to O(n^2).
    size_t lo = left, hi = right, i = left;
    while(i <= hi)
    {
      if(arr[i].chroma < pivot)
      {
        const _chroma_idx_t t = arr[i]; arr[i] = arr[lo]; arr[lo] = t;
        lo++; i++;
      }
      else if(arr[i].chroma > pivot)
      {
        const _chroma_idx_t t = arr[i]; arr[i] = arr[hi]; arr[hi] = t;
        if(hi == left) break; // would underflow; nothing left below to scan
        hi--;
      }
      else i++;
    }

    if(k >= lo && k <= hi) return pivot;
    else if(k < lo) right = (lo == 0) ? 0 : lo - 1;
    else left = hi + 1;
  }
  return arr[left].chroma;
}

// Among grid cells whose luma is in [lo, hi], keeps the lowest-chroma
// HD_CAST_CHROMA_QUANTILE fraction as the near-neutral set (rejecting the
// band if that set is too small or still too chromatic under `cap`), and
// returns its per-channel median raw log density.
static _band_result_t _band_refs(float *const grid[3], const float *const luma,
                                 const float *const chroma, size_t ncells,
                                 float lo, float hi, float cap)
{
  _band_result_t res = { .found = FALSE, .chroma = 1.0f, .count = 0 };

  _chroma_idx_t *const pairs = malloc(sizeof(_chroma_idx_t) * ncells);
  size_t nband = 0;
  for(size_t i = 0; i < ncells; i++)
  {
    if(luma[i] >= lo && luma[i] <= hi)
    {
      pairs[nband].chroma = chroma[i];
      pairs[nband].idx = i;
      nband++;
    }
  }

  if(nband < HD_CAST_MIN_CELLS) { free(pairs); return res; }

  const size_t nsel = (size_t)(HD_CAST_CHROMA_QUANTILE * (float)nband);
  if(nsel < HD_CAST_MIN_CELLS) { free(pairs); return res; }

  // partition the nsel smallest-chroma pairs into [0, nsel), then take their
  // median -- two O(n) selects instead of one O(n log n) sort.
  _quickselect_chroma(pairs, nband, nsel - 1);
  const float median_chroma = _quickselect_chroma(pairs, nsel, nsel / 2);
  if(median_chroma > cap) { free(pairs); return res; }

  float *const tmp = malloc(sizeof(float) * nsel);
  for(int c = 0; c < 3; c++)
  {
    for(size_t i = 0; i < nsel; i++) tmp[i] = grid[c][pairs[i].idx];
    res.refs[c] = _quickselect_float(tmp, nsel, nsel / 2);
  }
  free(tmp);
  free(pairs);

  res.chroma = median_chroma;
  res.count = (int)nsel;
  res.found = TRUE;
  return res;
}

// Two-pass chroma-gated selection of near-neutral references in the shadow/
// mid/highlight bands. Pass 1 (loose cap, mid+shadow) gives a rough R/B->G
// affine correction; pass 2 re-selects under the strict cap using that
// corrected chroma, plus an optional highlight band enabling the curvature
// fit. See HD_CAST_*_BAND for the band-direction swap vs NegPy.
static dt_iop_filminversion_neutral_axis_t _measure_neutral_axis(
    float *const grid[3], size_t ncells, const dt_aligned_pixel_t floor, const dt_aligned_pixel_t ceil)
{
  dt_iop_filminversion_neutral_axis_t out = { .valid = FALSE, .has_highlight = FALSE, .confidence = 0.0f };

  float *const luma = malloc(sizeof(float) * ncells);
  float *const chroma1 = malloc(sizeof(float) * ncells);
  float *norm[3];
  for(int c = 0; c < 3; c++) norm[c] = malloc(sizeof(float) * ncells);

  for(size_t i = 0; i < ncells; i++)
  {
    for(int c = 0; c < 3; c++)
    {
      const float range = fmaxf(ceil[c] - floor[c], 1e-3f);
      norm[c][i] = (grid[c][i] - floor[c]) / range;
    }
    luma[i] = 0.2126f * norm[0][i] + 0.7152f * norm[1][i] + 0.0722f * norm[2][i];
    chroma1[i] = _rms_chroma3(norm[0][i], norm[1][i], norm[2][i]);
  }

  const _band_result_t mid1 = _band_refs(grid, luma, chroma1, ncells,
                                         HD_CAST_MID_BAND_LO, HD_CAST_MID_BAND_HI, HD_CAST_FIRST_PASS_CAP);
  const _band_result_t sh1 = _band_refs(grid, luma, chroma1, ncells,
                                        HD_CAST_SHADOW_BAND_LO, HD_CAST_SHADOW_BAND_HI, HD_CAST_FIRST_PASS_CAP);

  if(!mid1.found || !sh1.found) goto done;

  dt_aligned_pixel_t nm, ns;
  _normalize_ref(mid1.refs, floor, ceil, nm);
  _normalize_ref(sh1.refs, floor, ceil, ns);

  float a[4] = { 1.0f, 1.0f, 1.0f, 1.0f }, b[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
  for(int ch = 0; ch < 3; ch++)
  {
    if(ch == 1) continue; // green unchanged
    const float du = nm[ch] - ns[ch];
    if(fabsf(du) < 1e-6f) { a[ch] = 1.0f; b[ch] = nm[1] - nm[ch]; }
    else { a[ch] = (nm[1] - ns[1]) / du; b[ch] = nm[1] - a[ch] * nm[ch]; }
  }

  float *const chroma2 = malloc(sizeof(float) * ncells);
  for(size_t i = 0; i < ncells; i++)
  {
    const float cr = a[0] * norm[0][i] + b[0];
    const float cg = norm[1][i];
    const float cb = a[2] * norm[2][i] + b[2];
    chroma2[i] = _rms_chroma3(cr, cg, cb);
  }

  const _band_result_t mid2 = _band_refs(grid, luma, chroma2, ncells,
                                         HD_CAST_MID_BAND_LO, HD_CAST_MID_BAND_HI, HD_CAST_CHROMA_CAP);
  const _band_result_t sh2 = _band_refs(grid, luma, chroma2, ncells,
                                        HD_CAST_SHADOW_BAND_LO, HD_CAST_SHADOW_BAND_HI, HD_CAST_CHROMA_CAP);

  if(!mid2.found || !sh2.found) { free(chroma2); goto done; }

  const _band_result_t hl2 = _band_refs(grid, luma, chroma2, ncells,
                                        HD_CAST_HIGHLIGHT_BAND_LO, HD_CAST_HIGHLIGHT_BAND_HI, HD_CAST_CHROMA_CAP);

  for(int c = 0; c < 3; c++) { out.mid_ref[c] = mid2.refs[c]; out.shadow_ref[c] = sh2.refs[c]; }
  out.valid = TRUE;
  out.has_highlight = hl2.found;
  if(hl2.found) for(int c = 0; c < 3; c++) out.highlight_ref[c] = hl2.refs[c];

  {
    const float tight = fmaxf(0.0f, fminf(1.0f, 1.0f - fmaxf(mid2.chroma, sh2.chroma) / HD_CAST_CHROMA_CAP));
    const float size_term = (float)mid2.count / ((float)mid2.count + HD_CAST_CONFIDENCE_N0);
    dt_aligned_pixel_t dm, ds;
    _normalize_ref(mid2.refs, floor, ceil, dm);
    _normalize_ref(sh2.refs, floor, ceil, ds);
    float spread = 0.0f;
    for(int ch = 0; ch < 3; ch++)
    {
      if(ch == 1) continue;
      const float s = fabsf((dm[ch] - dm[1]) - (ds[ch] - ds[1]));
      if(s > spread) spread = s;
    }
    const float agree = 1.0f - fmaxf(0.0f, fminf(1.0f, (spread - HD_CAST_AGREEMENT_DEADZONE) / HD_CAST_AGREEMENT_SCALE));
    out.confidence = fmaxf(0.0f, fminf(1.0f, tight * size_term * agree));
  }

  free(chroma2);

done:
  for(int c = 0; c < 3; c++) free(norm[c]);
  free(luma);
  free(chroma1);
  return out;
}

// Percentile-based per-channel reference on our "shadow" (floor) side,
// unfiltered by chroma. Always available, unlike the chroma-gated neutral
// axis, so it serves as the one-point fallback.
static void _measure_shadow_tie_ref(float *const grid[3], size_t ncells, dt_aligned_pixel_t ref_out)
{
  float *const tmp = malloc(sizeof(float) * ncells);
  for(int c = 0; c < 3; c++)
  {
    memcpy(tmp, grid[c], sizeof(float) * ncells);
    const size_t idx = (size_t)(HD_CAST_SHADOW_TIE_PERCENTILE / 100.0f * (ncells - 1));
    ref_out[c] = _quickselect_float(tmp, ncells, idx);
  }
  free(tmp);
}

// Fits R/B's slope, pivot and curvature so they match green's curve at the
// near-neutral reference points, overwriting frame->slope/pivot/curv for
// R/B. Targets are built from our own green slope/pivot, keeping the solve
// self-consistent with this module's sign convention.
static void _solve_cast_removal(const dt_iop_filminversion_neutral_axis_t *const na,
                                float confidence, float invert_sign,
                                const dt_aligned_pixel_t floor, const dt_aligned_pixel_t ceil,
                                dt_iop_filminversion_frame_t *const frame)
{
  const float strength = frame->tune.cast_removal * confidence;
  // NegPy (per_channel_curve_params(), logic.py) only ever applies this
  // correction for strength > 0.
  if(strength <= 0.0f) return;

  dt_aligned_pixel_t nm, ns, nh;
  _normalize_ref(na->mid_ref, floor, ceil, nm);
  _normalize_ref(na->shadow_ref, floor, ceil, ns);
  const gboolean have_h = na->has_highlight;
  if(have_h) _normalize_ref(na->highlight_ref, floor, ceil, nh);

  const float m_g = nm[1], s_g = ns[1];
  const float slope_g = frame->slope[1];
  const float pivot_g = frame->pivot[1];
  const float t_m = slope_g * invert_sign * (m_g - pivot_g);
  const float t_s = slope_g * invert_sign * (s_g - pivot_g);
  const float h_g = have_h ? nh[1] : 0.0f;
  const float t_h = have_h ? slope_g * invert_sign * (h_g - pivot_g) : 0.0f;

  for(int ch = 0; ch < 3; ch++)
  {
    if(ch == 1) continue; // green untouched

    // Fit position interpolates from green's own reference (strength->0+)
    // to this channel's own native reference (strength=1, matches NegPy's
    // clamp_dev()).
    float dev_m = strength * (nm[ch] - m_g);
    dev_m = fmaxf(-HD_CAST_MIDTONE_MAX_OFFSET, fminf(HD_CAST_MIDTONE_MAX_OFFSET, dev_m));
    const float u_m = m_g + dev_m;

    float dev_s = strength * (ns[ch] - s_g);
    dev_s = fmaxf(-HD_CAST_MIDTONE_MAX_OFFSET, fminf(HD_CAST_MIDTONE_MAX_OFFSET, dev_s));
    const float u_s = s_g + dev_s;

    float curv = 0.0f;
    if(have_h)
    {
      float dev_h = strength * (nh[ch] - h_g);
      dev_h = fmaxf(-HD_CAST_MIDTONE_MAX_OFFSET, fminf(HD_CAST_MIDTONE_MAX_OFFSET, dev_h));
      const float u_h = h_g + dev_h;

      // curvature coefficient of the quadratic through (u_h,t_h), (u_m,t_m),
      // (u_s,t_s), via Cramer's rule
      const float m00 = 1.0f, m01 = u_h, m02 = u_h * u_h;
      const float m10 = 1.0f, m11 = u_m, m12 = u_m * u_m;
      const float m20 = 1.0f, m21 = u_s, m22 = u_s * u_s;
      const float det = m00 * (m11 * m22 - m12 * m21) - m01 * (m10 * m22 - m12 * m20) + m02 * (m10 * m21 - m11 * m20);
      if(fabsf(det) > 1e-9f)
      {
        const float det2 = m00 * (m11 * t_s - t_m * m21) - m01 * (m10 * t_s - t_m * m20) + t_h * (m10 * m21 - m11 * m20);
        curv = det2 / det;
      }
      const float curv_limit = HD_CAST_CURV_MAX_RATIO * slope_g;
      curv = fmaxf(-curv_limit, fminf(curv_limit, curv));
    }

    const float du = u_m - u_s;
    // t_m/t_s carry one factor of invert_sign (from their own definition
    // above, matching how a real v-value is computed elsewhere), which
    // divides out unevenly against du (a plain, sign-free position
    // difference). Left uncorrected, the solved slope comes out negative for
    // C41 and the always-positive [HD_SLOPE_MIN, HD_SLOPE_MAX] clamp below
    // floors it to the wrong value entirely. Re-multiplying by invert_sign
    // cancels it back out to a true, always-positive magnitude.
    float slope_ch = (fabsf(du) < 1e-6f) ? slope_g : invert_sign * ((t_m - t_s) - curv * (u_m * u_m - u_s * u_s)) / du;
    slope_ch = fmaxf(HD_SLOPE_MIN, fminf(HD_SLOPE_MAX, slope_ch));

    // pivot re-pin so the channel's curve passes exactly through (u_m, t_m):
    // slope_ch*invert*(u_m-pivot_ch) + curv*u_m^2 = t_m
    float pivot_ch = pivot_g;
    if(fabsf(slope_ch) > 1e-6f)
      pivot_ch = u_m - invert_sign * (t_m - curv * u_m * u_m) / slope_ch;

    frame->slope[ch] = slope_ch;
    frame->pivot[ch] = pivot_ch;
    frame->curv[ch] = curv;
  }
}

// One-point fallback: tilts each channel's slope so its shadow-side
// reference lands on green's, pinned through the pivot's reference tone.
// Used when the neutral-axis measurement above isn't available.
static void _solve_cast_removal_fallback(const dt_aligned_pixel_t shadow_tie_ref, float invert_sign,
                                         float anchor,
                                         const dt_aligned_pixel_t floor, const dt_aligned_pixel_t ceil,
                                         dt_iop_filminversion_frame_t *const frame)
{
  const float strength = frame->tune.cast_removal;

  dt_aligned_pixel_t r_norm;
  _normalize_ref(shadow_tie_ref, floor, ceil, r_norm);
  const float r_green = r_norm[1];
  const float numer = anchor - r_green;

  for(int ch = 0; ch < 3; ch++)
  {
    if(ch == 1) continue;

    float cast = strength * (r_green - r_norm[ch]);
    cast = fmaxf(-HD_CAST_MAX_OFFSET, fminf(HD_CAST_MAX_OFFSET, cast));
    const float denom = anchor - (r_green - cast);

    float slope_ch = frame->slope[ch];
    if(fabsf(denom) > 1e-6f)
      slope_ch = fmaxf(HD_SLOPE_MIN, fminf(HD_SLOPE_MAX, frame->slope[1] * numer / denom));

    frame->slope[ch] = slope_ch;
    frame->pivot[ch] = anchor
                      - invert_sign * (frame->v_star / slope_ch + frame->tune.density * HD_DENSITY_MULTIPLIER);
    frame->curv[ch] = 0.0f;
  }
}

// Per-layer curve trims, after cast removal, which would otherwise refit red
// and blue over them. Everything stays a change to each channel's slope,
// pivot, curvature and knee sharpness, so _process_print() and the kernel
// need no extra step. The pivot of every trim is v_mid, where green prints
// the tone the exposure anchor names: every layer keeps printing that v at
// the same density, so a gray that prints near middle gray stays gray.
static void _apply_layer_trims(dt_iop_filminversion_frame_t *const frame)
{
  const dt_iop_filminversion_tuning_t *const t = &frame->tune;
  const float v_mid = frame->v_mid;
  const float d_mid = _hd_curve(v_mid, frame->a_sh, frame->a_hl, frame->d_min_eff, frame->d_max_eff);

  for(int c = 0; c < 3; c++)
  {
    // contrast: v' = v_mid + g * (v - v_mid). v is linear plus quadratic in
    // the normalized density, so the slope and curvature scale by g and the
    // pivot moves to keep v_mid in place.
    const float g = fmaxf(1.0f + t->layer_contrast[c], 0.05f);
    if(g != 1.0f)
    {
      frame->pivot[c] -= (g - 1.0f) * v_mid / (g * frame->slope[c]);
      frame->slope[c] *= g;
      frame->curv[c] *= g;
    }

    // toe and shoulder: a sharper toe hugs the straight line deeper into the
    // shadows, which is denser; a sharper shoulder is lighter in the
    // highlights. The v shift puts this layer's curve back through d_mid.
    if(t->layer_toe[c] == 0.0f && t->layer_shoulder[c] == 0.0f) continue;
    frame->a_sh_c[c] = frame->a_sh * exp2f(t->layer_toe[c]);
    frame->a_hl_c[c] = frame->a_hl * exp2f(-t->layer_shoulder[c]);
    const float v_c = _hd_curve_inverse(d_mid, frame->a_sh_c[c], frame->a_hl_c[c],
                                        frame->d_min_eff, frame->d_max_eff);
    frame->pivot[c] += (v_c - v_mid) / frame->slope[c];
  }
}

// Adobe RGB (the print's primaries) to Oklab, NegPy's matrices
static const float _print_to_lms[3][3] = {
  { 0.576470467f, 0.369889566f, 0.053639967f },
  { 0.296350558f, 0.591667029f, 0.111982413f },
  { 0.123509264f, 0.219525143f, 0.656965594f },
};
static const float _lms_to_oklab[3][3] = {
  { 0.2104542553f, 0.7936177850f, -0.0040720468f },
  { 1.9779984951f, -2.4285922050f, 0.4505937099f },
  { 0.0259040371f, 0.7827717662f, -0.8086757660f },
};

static inline float _smoothstep01(const float t)
{
  const float x = fminf(fmaxf(t, 0.0f), 1.0f);
  return x * x * (3.0f - 2.0f * x);
}

static inline void _print_to_oklab(const float print[3], float lab[3])
{
  float lms[3];
  for(int r = 0; r < 3; r++)
    lms[r] = cbrtf(fmaxf(_print_to_lms[r][0] * print[0] + _print_to_lms[r][1] * print[1]
                         + _print_to_lms[r][2] * print[2], 0.0f));
  for(int r = 0; r < 3; r++)
    lab[r] = _lms_to_oklab[r][0] * lms[0] + _lms_to_oklab[r][1] * lms[1] + _lms_to_oklab[r][2] * lms[2];
}

// The density a toner of this Oklab hue adds per unit of silver density, per
// channel, so that middle gray, carrying about 0.75 of silver, turns that
// hue at about the given chroma. Its luminance-weighted sum is 0, so toning
// leaves the print's lightness where it was.
static void _tone_vector(const float hue, const float chroma, float out[3])
{
  // Adobe RGB luminance weights, the print's primaries
  const float Y[3] = { 0.2974f, 0.6273f, 0.0753f };
  const float gray[3] = { 0.18f, 0.18f, 0.18f };
  float lab[3];
  _print_to_oklab(gray, lab);
  const float h = hue * (float)(M_PI / 180.0);
  lab[1] = chroma * cosf(h);
  lab[2] = chroma * sinf(h);

  float to_lms[9], from_lms[9], lab_inv[9], print_inv[9];
  for(int r = 0; r < 3; r++)
    for(int k = 0; k < 3; k++)
    {
      to_lms[3 * r + k] = _lms_to_oklab[r][k];
      from_lms[3 * r + k] = _print_to_lms[r][k];
    }
  mat3inv(lab_inv, to_lms);
  mat3inv(print_inv, from_lms);
  float lms[3], rgb[3];
  for(int r = 0; r < 3; r++)
  {
    const float l = lab_inv[3 * r] * lab[0] + lab_inv[3 * r + 1] * lab[1] + lab_inv[3 * r + 2] * lab[2];
    lms[r] = l * l * l;
  }
  float mean = 0.0f;
  for(int r = 0; r < 3; r++)
  {
    rgb[r] = print_inv[3 * r] * lms[0] + print_inv[3 * r + 1] * lms[1] + print_inv[3 * r + 2] * lms[2];
    // as density, relative to the gray
    out[r] = -log10f(fmaxf(rgb[r], 1e-4f) / 0.18f);
    mean += Y[r] * out[r];
  }
  // per unit of silver: middle gray holds about 0.75 of it
  for(int r = 0; r < 3; r++) out[r] = (out[r] - mean) / 0.75f;
}

// The six hues color simplification gathers toward, Oklab degrees in
// ascending order. Chosen by eye after slide film rather than taken from
// the dyes: the dyes' own blue is a violet and their yellow a lemon, which
// pulled skies to violet and golden leaves to green. These are a warm red,
// a golden yellow, a leaf green, a cyan, a sky blue and a magenta; the red,
// yellow and blue are near where Kodachrome prints gather theirs.
static const float _gather_look[6] = { 30.0f, 85.0f, 145.0f, 200.0f, 255.0f, 330.0f };

// The six hues above in radians, and the matrices back from Oklab to the
// print's primaries
static void _gather_targets(float hues[8], float lab_to_lms[9], float lms_to_print[9])
{
  float to_lms[9], from_lms[9];
  for(int r = 0; r < 3; r++)
    for(int k = 0; k < 3; k++)
    {
      to_lms[3 * r + k] = _lms_to_oklab[r][k];
      from_lms[3 * r + k] = _print_to_lms[r][k];
    }
  mat3inv(lab_to_lms, to_lms);
  mat3inv(lms_to_print, from_lms);
  for(int k = 0; k < 6; k++) hues[k] = _gather_look[k] * (float)(M_PI / 180.0);
  hues[6] = hues[7] = 0.0f;
}

// How much a print color (linear, print primaries) is skin, 0 to 1: a
// gaussian around the skin hue, times windows on chroma and lightness.
static inline float _skin_weight(const float print[3], const float hue, const float range,
                                 const float chroma_zero)
{
  float lab[3];
  _print_to_oklab(print, lab);
  const float chroma = hypotf(lab[1], lab[2]);
  float dh = atan2f(lab[2], lab[1]) - hue;
  dh -= 2.0f * (float)M_PI * rintf(dh / (2.0f * (float)M_PI));
  const float w_hue = expf(-0.5f * dh * dh / (range * range));
  const float chroma_full = HD_SKIN_CHROMA_FULL_SHARE * chroma_zero;
  const float w_chroma = (1.0f - _smoothstep01((chroma - chroma_full) / (chroma_zero - chroma_full)))
                       * _smoothstep01((chroma - HD_SKIN_CHROMA_NOISE_LO) / (HD_SKIN_CHROMA_NOISE_HI - HD_SKIN_CHROMA_NOISE_LO));
  const float w_light = _smoothstep01(lab[0] / HD_SKIN_L_LO)
                      * (1.0f - _smoothstep01((lab[0] - HD_SKIN_L_HI) / (1.0f - HD_SKIN_L_HI)));
  return w_hue * w_chroma * w_light;
}

// whether anything asks for the skin weight
static inline gboolean _needs_skin(const dt_iop_filminversion_data_t *const d)
{
  return d->tune.skin_protect > 0.0f || (d->tune.crosstalk && d->tune.xt_skin > 0.0f);
}

// How much a print color is blue or violet, 0 to 1, by its hue only: the
// vivid ones are the ones that need it most. Near-grays, whose hue is noise,
// get nothing.
static inline float _blue_weight(const float print[3], const float center, const float scale)
{
  float lab[3];
  _print_to_oklab(print, lab);
  const float chroma = hypotf(lab[1], lab[2]);
  float deg = atan2f(lab[2], lab[1]) * (float)(180.0 / M_PI);
  if(deg < 0.0f) deg += 360.0f;
  float dist = fabsf(deg - center);
  if(dist > 180.0f) dist = 360.0f - dist;
  const float w_hue = 1.0f - _smoothstep01((dist - scale * HD_BLUE_HUE_FULL) / (scale * HD_BLUE_HUE_FADE));
  return w_hue * _smoothstep01((chroma - HD_SKIN_CHROMA_NOISE_LO) / (HD_SKIN_CHROMA_NOISE_HI - HD_SKIN_CHROMA_NOISE_LO));
}

// Oklab hue of a print color, in degrees 0 to 360, for the skin picker
static float _print_hue_degrees(const float print[3])
{
  float lab[3];
  _print_to_oklab(print, lab);
  const float deg = atan2f(lab[2], lab[1]) * (float)(180.0 / M_PI);
  return deg < 0.0f ? deg + 360.0f : deg;
}

static inline float _sigmoid(const float x)
{
  return 1.0f / (1.0f + expf(-x));
}

// Midtone gamma, NegPy's variable-gamma paper: v moves away from the layer's
// middle-gray v by up to gamma * width, most steeply at the center, so the
// midtones gain (or lose) contrast and the far ends only shift a little,
// which the toe and shoulder absorb. The center itself stays put.
static inline float _midtone_gamma(const float v, const float gamma, const float center)
{
  return gamma != 0.0f ? v + gamma * HD_MIDTONE_WIDTH * tanhf((v - center) / HD_MIDTONE_WIDTH) : v;
}

// Color timing: one tone per pixel, the mean of its three log exposures, so
// every layer of a pixel is in the same zone. The three weights add up to 1.
static inline void _apply_timing(float v[3], const dt_iop_filminversion_frame_t *const frame)
{
  const dt_iop_filminversion_tuning_t *const t = &frame->tune;
  const float x = (v[0] + v[1] + v[2]) / 3.0f - frame->v_mid;
  const float w_sh = _sigmoid(HD_ZONE_SHARPNESS * (x - HD_ZONE_SHADOW_OFFSET));
  const float w_hl = 1.0f - _sigmoid(HD_ZONE_SHARPNESS * (x - HD_ZONE_HIGHLIGHT_OFFSET));
  const float w_mid = 1.0f - w_sh - w_hl;
  for(int c = 0; c < 3; c++)
    v[c] += w_sh * t->timing_shadows[c] + w_mid * t->timing_midtones[c] + w_hl * t->timing_highlights[c];
}

// Subtractive saturation and per-layer density, on the three dye densities
// the print is made of. Separation scales how far each layer's density is
// from the pixel's lightest layer, so raising it only adds dye and colors
// get deeper as they get stronger, as on a print with more dye. Measuring
// from the mean instead (NegPy's dye separation) takes dye away from the
// light layer as it adds to the others, which leaves yellows and oranges
// lighter rather than deeper. A gray has equal densities, so it stays gray
// for any separation; 1 is unchanged. The layer densities add dye to one
// layer: cyan absorbs red, magenta green, yellow blue. Nothing gets lighter
// than the paper, which is the lowest density the curve gave, or denser
// than paper black.
//
// Damping makes the separation per pixel, NegPy's separation_damping_gain():
// h runs from 1 for a gray to -1 for a very wide spread, so at damping 1 a
// muted color gets k, the reference spread 1 and a vivid one 1/k.
//
// protect (0 to 1) scales the change of separation down on skin, see
// _skin_weight(). blue (0 to 2) does the same on blues and violets up to 1,
// and above it takes them below their original saturation, see
// _blue_weight().
// How much of a pixel's color drains toward neutral for its place along
// the print, pos from 0 at paper white to 1 at paper black: each end
// drains its amount at the very end, nothing beyond its reach, and the
// falloff exponent shapes the way in between. Real dyes run thin near the
// paper and all reach their maximum in the deepest shadows, which is where
// prints such as Kodachrome's lose their color.
static inline float _tone_drain(const float pos, const float sh[4], const float hl[4])
{
  float drain = 0.0f;
  if(sh[0] > 0.0f)
  {
    const float t = _smoothstep01((pos - sh[1]) / sh[2]);
    drain += sh[0] * powf(t, sh[3]);
  }
  if(hl[0] > 0.0f)
  {
    const float t = _smoothstep01((hl[1] - pos) / hl[2]);
    drain += hl[0] * powf(t, hl[3]);
  }
  return fminf(drain, 1.0f);
}

// The chrome palette's look at 100%, after slide films such as Kodachrome:
// for a hue in Oklab degrees, how far it turns, how much of its color it
// keeps and how much darker it gets. Strong reds turn well toward orange,
// yellows go golden, greens turn a little colder, deeper and calmer,
// blues keep their hue but get a little deeper. Between these hues the changes run in
// straight lines: a smooth blend would turn the reds past the oranges
// where the turn drops quickly. No turn falls faster than one degree per
// degree of hue, so no hue passes its neighbors. The same table is in
// filminversion.cl, fi_palette_shift().
static const float _palette_look[9][4] = {
  // hue, turn, color (1 keeps it), darker
  {   0.0f,   8.0f, 1.00f, 0.00f }, // crimson
  {  28.0f,  40.0f, 1.00f, 0.00f }, // red
  {  60.0f,  14.0f, 1.00f, 0.00f }, // orange
  { 105.0f, -22.0f, 1.00f, 0.00f }, // yellow
  { 140.0f,   9.0f, 0.86f, 0.03f }, // green
  { 195.0f,   0.0f, 0.75f, 0.05f }, // cyan
  { 265.0f,   0.0f, 1.05f, 0.03f }, // blue
  { 330.0f,   0.0f, 1.00f, 0.00f }, // magenta
  { 360.0f,   8.0f, 1.00f, 0.00f }, // crimson again, to close the circle
};

// Oklab lightness, chroma and hue (radians, 0 to 2 pi) in, Oklab out,
// moved toward the look above by amount. Weak colors move less, so the
// near grays stay put and it is the strongest reds that go orange.
static inline void _palette_shift(const float L, const float chroma, const float hue, const float amount,
                                  float lab[3])
{
  float h = hue, c = chroma, l = L;
  if(amount > 0.0f)
  {
    const float deg = hue * (float)(180.0 / M_PI);
    int k = 0;
    while(k < 7 && deg >= _palette_look[k + 1][0]) k++;
    const float *const a = _palette_look[k], *const b = _palette_look[k + 1];
    const float s = (deg - a[0]) / (b[0] - a[0]);
    const float w = amount * _smoothstep01((chroma - 0.02f) / 0.1f);
    h += w * (a[1] + s * (b[1] - a[1])) * (float)(M_PI / 180.0);
    c *= 1.0f + w * (a[2] + s * (b[2] - a[2]) - 1.0f);
    l -= w * (a[3] + s * (b[3] - a[3]));
  }
  lab[0] = l;
  lab[1] = c * cosf(h);
  lab[2] = c * sinf(h);
}

// Turns each pixel's hue toward the nearest of the six in _gather_look.
// The pull eases off toward the hues half
// way between two of the six, so nothing jumps. Then the chrome palette
// moves each hue its own way, see _palette_shift(). Both work in Oklab, so
// the angles are as the eye sees them. Lightness and the strength of the
// color stay, but for the greens the chrome palette darkens and mutes.
// exponent is t->simplify: 1 leaves the hues to the chrome palette alone.
static inline void _gather_hues(dt_aligned_pixel_t D, const float exponent, const float palette,
                                const float hues[8], const float lab_to_lms[9], const float lms_to_print[9])
{
  float lin[3], lab[3];
  for(int c = 0; c < 3; c++) lin[c] = powf(10.0f, -D[c]);
  _print_to_oklab(lin, lab);
  const float chroma = hypotf(lab[1], lab[2]);
  if(chroma < 1e-5f) return;
  const float tau = 2.0f * (float)M_PI;
  float h = atan2f(lab[2], lab[1]);
  if(h < 0.0f) h += tau;
  // the two of the six on either side, the second one round past 2 pi
  int i = 5;
  for(int k = 0; k < 6; k++)
    if(hues[k] <= h) i = k;
  float lo = hues[i], hi = i < 5 ? hues[i + 1] : hues[0] + tau;
  if(h < lo) h += tau;
  const float mid = 0.5f * (lo + hi);
  const float g = (h < mid ? lo + (mid - lo) * powf((h - lo) / (mid - lo), exponent)
                          : hi - (hi - mid) * powf((hi - h) / (hi - mid), exponent));
  float nl[3];
  _palette_shift(lab[0], chroma, g, palette, nl);
  float lms[3];
  for(int r = 0; r < 3; r++)
  {
    const float l = lab_to_lms[3 * r] * nl[0] + lab_to_lms[3 * r + 1] * nl[1] + lab_to_lms[3 * r + 2] * nl[2];
    lms[r] = l * l * l;
  }
  for(int c = 0; c < 3; c++)
  {
    const float rgb = lms_to_print[3 * c] * lms[0] + lms_to_print[3 * c + 1] * lms[1] + lms_to_print[3 * c + 2] * lms[2];
    // a hue turned past what the dyes can print is held at their limit
    D[c] = -log10f(fmaxf(rgb, 1e-6f));
  }
}

// How strongly subtractive saturation acts on this pixel: the slider's
// amount, eased off by damping on strong colors and by the protections.
// D is the print before saturation; 1 leaves the pixel alone.
static inline float _saturation_factor(const dt_aligned_pixel_t D, const float separation,
                                       const float damping, const float protect, const float blue)
{
  float k = separation;
  if(damping > 0.0f)
  {
    const float d01 = D[0] - D[1], d12 = D[1] - D[2], d02 = D[0] - D[2];
    const float spread = sqrtf((d01 * d01 + d12 * d12 + d02 * d02) / 3.0f);
    const float h = (HD_SEP_DAMPING_REF - spread) / (HD_SEP_DAMPING_REF + spread);
    k = separation > 0.0f
      ? fminf(powf(separation, (1.0f - damping) + damping * h), HD_SEP_DAMPING_MAX)
      : 0.0f;
  }
  if(protect > 0.0f) k = 1.0f + (k - 1.0f) * (1.0f - protect);
  if(blue > 0.0f)
    k = blue <= 1.0f ? 1.0f + (k - 1.0f) * (1.0f - blue) : 1.0f - (1.0f - HD_BLUE_FLOOR) * (blue - 1.0f);
  return k;
}

static inline void _adjust_dyes(dt_aligned_pixel_t D, const float k, const float layer[4],
                                const float paper_black, const float drain,
                                const dt_iop_filminversion_tuning_t *const t)
{
  const float lightest = fminf(D[0], fminf(D[1], D[2]));
  dt_aligned_pixel_t adjusted = { 0.0f, 0.0f, 0.0f, 0.0f };
  for(int c = 0; c < 3; c++) adjusted[c] = D[c] + (k - 1.0f) * (D[c] - lightest);
  // after the saturation, so a color it pushes to the dyes' limits is
  // still turned before the limits flatten it
  if(t->simplify > 1.0f || t->palette > 0.0f)
    _gather_hues(adjusted, t->simplify, t->palette, t->gather_hues, t->lab_to_lms, t->lms_to_print);
  if(drain > 0.0f)
  {
    // toward the mean, so the tone keeps its lightness as it loses color
    const float mean = (adjusted[0] + adjusted[1] + adjusted[2]) / 3.0f;
    for(int c = 0; c < 3; c++) adjusted[c] = mean + (adjusted[c] - mean) * (1.0f - drain);
  }
  for(int c = 0; c < 3; c++)
  {
    // no lighter than the paper and no denser than paper black, which the
    // black point compensation maps to 0: beyond it the print went negative
    D[c] = fminf(fmaxf(adjusted[c] + layer[c], fminf(D[c], 0.0f)), paper_black);
  }
}

// n * n for the bend of the cast removal, up to where the film ends. it is
// fitted to the film, and a parabola turns around further out: the white of a
// film holder came back into view in cyan. so from there it goes on straight
static inline float _film_bend(const float n)
{
  const float width = HD_FILM_GONE - HD_FILM_ENDS;
  const float in = fminf(n, HD_FILM_ENDS);
  const float past = CLAMP(n - HD_FILM_ENDS, 0.0f, width);
  return in * in + HD_FILM_ENDS * past * (2.0f - past / width);
}

// a channel's density in the measured range of the film, 0 to 1
static inline float _normalized_density(const float value, const int c,
                                        const dt_iop_filminversion_data_t *const d,
                                        const dt_iop_filminversion_frame_t *const frame)
{
  const float density = _input_density(value, _is_positive(d->mode));
  const float range = fmaxf(frame->ceil[c] - frame->floor[c], 1e-3f);
  return (density - frame->floor[c]) / range + d->neutral[c];
}

// Where a color sits on the circle of dye hues, in steps of HOLD_COLORS to
// the turn, and in *spread how far apart its densest and lightest dye are
static inline float _dye_hue(const float D[3], float *const spread)
{
  *spread = fmaxf(D[0], fmaxf(D[1], D[2])) - fminf(D[0], fminf(D[1], D[2]));
  const float turn = atan2f(0.8660254f * (D[1] - D[2]), D[0] - 0.5f * (D[1] + D[2])) / (2.0f * (float)M_PI);
  return (turn < 0.0f ? turn + 1.0f : turn) * HOLD_COLORS;
}

// Squeezes colors that are too strong for the paper before its curve. Past
// it their light layers would all print as paper white and their dense ones
// as black, with no shading left. No color gets its layers further apart than
// the limit of its hue, those well below it stay as they are.
//
// Yellows, oranges and greens keep their brightness. Reds, blues and
// magentas are dark by nature: they move toward their densest layer, which
// makes them deeper instead of pale. The brightness slider shifts that
// toward the lightest or the densest layer.
//
// All this looks at the layers as the paper shows them. Around a bright red
// lamp two of them go far beyond its black, and moving toward them there
// printed the lamp darker than what it shines on.
static inline float _seen_exposure(const float v, const float dark[2])
{
  const float room = dark[1] - dark[0];
  return v > dark[0] ? dark[1] - room * expf(-(v - dark[0]) / room) : v;
}

static inline void _compress_color(float v[3], const dt_iop_filminversion_frame_t *const frame)
{
  float seen[3], spread;
  for(int c = 0; c < 3; c++) seen[c] = _seen_exposure(v[c], frame->compress_dark);
  const float at = _dye_hue(seen, &spread);
  const int i = (int)at % HOLD_COLORS, j = (i + 1) % HOLD_COLORS;
  const float w = at - floorf(at);
  const float x = spread * (frame->compress_from[i] + w * (frame->compress_from[j] - frame->compress_from[i]));
  if(x < 1e-3f) return;
  const float k = powf(1.0f + powf(x, frame->compress_knee), -1.0f / frame->compress_knee);
  const float dense = fmaxf(seen[0], fmaxf(seen[1], seen[2]));
  const float bright = 0.2974f * seen[0] + 0.6273f * seen[1] + 0.0753f * seen[2];
  const float deep = _smoothstep01((0.65f - (dense - bright) / spread) / 0.4f);
  float keep = bright + deep * (dense - bright);
  const float shift = frame->compress_brightness;
  keep += shift > 0.0f ? shift * (dense - spread - keep) : -shift * (dense - keep);
  for(int c = 0; c < 3; c++) v[c] = keep + k * (v[c] - keep);
}

// The color path up to the dye adjustment: each layer's print density
// Each layer's exposure on the paper: the negative's density, normalized,
// flipped and timed
static inline void _layer_exposures(const dt_aligned_pixel_t pix_in, float v[3],
                                    const dt_iop_filminversion_data_t *const d,
                                    const dt_iop_filminversion_frame_t *const frame)
{
  for(int c = 0; c < 3; c++)
  {
    const float normalized = _normalized_density(pix_in[c], c, d, frame);
    // negative: invert the log-exposure axis. frame->pivot[c] already
    // bakes in v_star; frame->curv[c] is 0 unless Cast Removal found a
    // highlight reference.
    v[c] = frame->slope[c] * -(normalized - frame->pivot[c]) + frame->curv[c] * _film_bend(normalized);
    v[c] = _midtone_gamma(v[c], d->tune.midtone_gamma[c], frame->v_gamma[c]);
  }
  _apply_timing(v, frame);
  if(frame->compress) _compress_color(v, frame);
}

// The least exposure of a layer that can still come from the film
static float _film_end(const dt_iop_filminversion_data_t *const d,
                       const dt_iop_filminversion_frame_t *const frame)
{
  float v[3];
  for(int c = 0; c < 3; c++)
  {
    v[c] = frame->slope[c] * -(HD_FILM_GONE - frame->pivot[c]) + frame->curv[c] * _film_bend(HD_FILM_GONE);
    v[c] = _midtone_gamma(v[c], d->tune.midtone_gamma[c], frame->v_gamma[c]);
  }
  _apply_timing(v, frame);
  return fminf(v[0], fminf(v[1], v[2]));
}

// The paper's curve: each layer's print density, before the crosstalk
static inline void _paper_densities(const float v[3], dt_aligned_pixel_t D_print,
                                    const dt_iop_filminversion_frame_t *const frame)
{
  for(int c = 0; c < 3; c++)
    D_print[c] = _hd_curve(v[c], frame->a_sh_c[c], frame->a_hl_c[c], frame->d_min_eff, frame->d_max_eff);
}

// Dye crosstalk on the density above paper white, as NegPy mixes it: each
// channel's density is a mix of the three dye amounts. share is how much of
// it a pixel gets, less than 1 on skin that is spared
static inline void _apply_crosstalk(dt_aligned_pixel_t D_print, const float share,
                                    const dt_iop_filminversion_data_t *const d)
{
  if(!d->tune.crosstalk) return;
  const float pw = d->tune.paper_white;
  const float e[3] = { D_print[0] - pw, D_print[1] - pw, D_print[2] - pw };
  for(int r = 0; r < 3; r++)
  {
    const float mixed = pw + d->tune.xt[r][0] * e[0] + d->tune.xt[r][1] * e[1] + d->tune.xt[r][2] * e[2];
    D_print[r] = share < 1.0f ? D_print[r] + share * (mixed - D_print[r]) : mixed;
  }
}

// The print's dye densities for the layers' exposures: the paper's curve,
// then the dyes' crosstalk
static inline void _print_from_exposures(const float v[3], dt_aligned_pixel_t D_print,
                                         const dt_iop_filminversion_data_t *const d,
                                         const dt_iop_filminversion_frame_t *const frame)
{
  _paper_densities(v, D_print, frame);
  _apply_crosstalk(D_print, 1.0f, d);
}

static inline void _print_densities(const dt_aligned_pixel_t pix_in,
                                    dt_aligned_pixel_t D_print,
                                    const dt_iop_filminversion_data_t *const d,
                                    const dt_iop_filminversion_frame_t *const frame)
{
  float v[3];
  _layer_exposures(pix_in, v, d, frame);
  _print_from_exposures(v, D_print, d, frame);
}

static inline void _print_linear(const dt_aligned_pixel_t D_print, float print[3],
                                 const dt_iop_filminversion_frame_t *const frame)
{
  for(int c = 0; c < 3; c++)
    print[c] = frame->anchor_scale * _apply_bpc(_density_to_linear(D_print[c]), frame->bpc_black);
}

// The print skin is looked for in: without the crosstalk, which turns skin
// and would move it out of the hues to look for as its sliders move
static inline void _print_before_crosstalk(const dt_aligned_pixel_t pix_in, float print[3],
                                           const dt_iop_filminversion_data_t *const d,
                                           const dt_iop_filminversion_frame_t *const frame)
{
  float v[3];
  dt_aligned_pixel_t D = { 0.0f, 0.0f, 0.0f, 0.0f };
  _layer_exposures(pix_in, v, d, frame);
  _paper_densities(v, D, frame);
  _print_linear(D, print, frame);
}

// linear -> log10 density -> per-channel normalization -> pivot/slope
// bridge -> H&D curve -> dye adjustment -> linear -> mid-gray anchor. The result is in print
// primaries, see _output_matrix().
//
// weights, if not NULL, holds this pixel's skin and blue weights, already
// smoothed, see _protection_weights(); otherwise the pixel's own are used.
// A B&W pixel's exposure on the paper: one luminance density, no mask
// neutralization
static inline float _bw_exposure(const dt_aligned_pixel_t pix_in,
                                 const dt_iop_filminversion_data_t *const d,
                                 const dt_iop_filminversion_frame_t *const frame)
{
  const float luma = 0.2126f * pix_in[0] + 0.7152f * pix_in[1] + 0.0722f * pix_in[2];
  const float density = _input_density(luma, _is_positive(d->mode));
  const float range = fmaxf(frame->ceil_bw - frame->floor_bw, 1e-3f);
  const float normalized = (density - frame->floor_bw) / range;
  // invert sign for the log-exposure axis; v_star is already baked into
  // frame->pivot_bw, so no separate "+ v_star" here
  return _midtone_gamma(frame->slope_bw * -(normalized - frame->pivot_bw), d->tune.midtone_gamma[3],
                        frame->v_gamma[3]);
}

// The lightness the edge effect sharpens: the paper's exposure, the mean of
// the three layers' for color
static inline float _edge_lightness(const dt_aligned_pixel_t pix_in,
                                    const dt_iop_filminversion_data_t *const d,
                                    const dt_iop_filminversion_frame_t *const frame)
{
  if(_is_bw(d->mode)) return _bw_exposure(pix_in, d, frame);
  float v[3];
  _layer_exposures(pix_in, v, d, frame);
  return (v[0] + v[1] + v[2]) / 3.0f;
}

// linear Adobe RGB, the print's primaries, to linear sRGB; both are D65
static const float _print_to_srgb[3][3] = { { 1.3983557f, -0.3983557f, 0.0f },
                                            { 0.0f, 1.0f, 0.0f },
                                            { 0.0f, -0.0429290f, 1.0429290f } };

// Holding the strongest colors: where a channel counts as used up, see
// _limit_share(), the part of the picture ignored in each range of hues,
// and the cells along the longer side they are looked for in
#define HD_HOLD_REST 0.1f
#define HD_HOLD_STRAY 0.0002f
#define HD_HOLD_GRID 400
// Color compression: where along the paper's range it starts to run out of
// black, and where it has none left
#define HD_COMPRESS_DARK_FROM 0.5f
#define HD_COMPRESS_DARK_TO 0.9f

// How near a print color (linear, print primaries) is to the end of what
// sRGB can show for its hue and brightness: 0 for a gray, 1 at the end. That
// is where the brightest channel is full, or the darkest down to
// HD_HOLD_REST of the brightness. Dyes only creep up on an empty channel, so
// a color loses its shading well before it gets there.
static inline float _limit_share(const float print[3])
{
  float rgb[3];
  for(int r = 0; r < 3; r++)
    rgb[r] = _print_to_srgb[r][0] * print[0] + _print_to_srgb[r][1] * print[1] + _print_to_srgb[r][2] * print[2];
  const float gray = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
  const float y = CLAMP(gray, 0.0f, 1.0f);
  const float hi = fmaxf(rgb[0], fmaxf(rgb[1], rgb[2]));
  const float lo = fminf(rgb[0], fminf(rgb[1], rgb[2]));
  return fmaxf(fmaxf((hi - y) / (1.02f - y), (y - lo) / ((1.0f - HD_HOLD_REST) * y + 0.005f)), 0.0f);
}

// Whether the paper prints a color with its layers this far apart inside
// sRGB. dense is the exposure of the densest layer, layer how far below it
// each layer sits at a spread of 1.
static gboolean _paper_holds(const float dense, const float layer[3], const float spread,
                             const dt_iop_filminversion_data_t *const d,
                             const dt_iop_filminversion_frame_t *const frame)
{
  float v[3], print[3];
  for(int c = 0; c < 3; c++) v[c] = dense - spread * layer[c];
  dt_aligned_pixel_t D = { 0.0f, 0.0f, 0.0f, 0.0f };
  _print_from_exposures(v, D, d, frame);
  for(int c = 0; c < 3; c++)
    print[c] = frame->anchor_scale * _apply_bpc(_density_to_linear(D[c]), frame->bpc_black);
  return _limit_share(print) <= 1.0f;
}

// Finds the strongest color of each hue the paper prints inside sRGB, at the
// exposure that suits it best. A property of the paper and its settings, the
// picture has no part in it.
static void _setup_compression(const dt_iop_filminversion_data_t *const d, dt_iop_filminversion_frame_t *const frame)
{
  if(d->tune.color_compression <= 0.0f) return;
  for(int b = 0; b < HOLD_COLORS; b++)
  {
    const float hue = 2.0f * (float)M_PI * b / HOLD_COLORS, third = 2.0f * (float)M_PI / 3.0f;
    float layer[3] = { cosf(hue), cosf(hue - third), cosf(hue + third) };
    const float hi = fmaxf(layer[0], fmaxf(layer[1], layer[2]));
    const float lo = fminf(layer[0], fminf(layer[1], layer[2]));
    for(int c = 0; c < 3; c++) layer[c] = (hi - layer[c]) / (hi - lo);

    float limit = 0.0f;
    // from light to nearly black
    for(int e = 0; e < 15; e++)
    {
      const float dense = 0.5f + 0.1f * e;
      float in = 0.0f, out = 0.1f;
      while(out < 3.0f && _paper_holds(dense, layer, out, d, frame))
      {
        in = out;
        out += 0.1f;
      }
      if(out >= 3.0f) continue; // too light to ever get there
      for(int i = 0; i < 6; i++)
      {
        const float mid = 0.5f * (in + out);
        if(_paper_holds(dense, layer, mid, d, frame))
          in = mid;
        else
          out = mid;
      }
      limit = fmaxf(limit, in);
    }
    // at 70% the limit is the paper's own, all the way up it is stricter
    frame->compress_from[b] = limit > 0.0f ? d->tune.color_compression / (0.7f * fmaxf(limit, 0.3f)) : 0.0f;
  }
  // 8, 4 and 2 at a softness of 0, 50 and 100%
  frame->compress_knee = exp2f(3.0f - 2.0f * d->tune.compression_softness);
  frame->compress_brightness = d->tune.compression_brightness;
  const float range = frame->d_max_eff - frame->d_min_eff;
  // toward deeper colors it follows the dense layers further
  const float deeper = fmaxf(-d->tune.compression_brightness, 0.0f);
  frame->compress_dark[0] = frame->d_min_eff + (HD_COMPRESS_DARK_FROM + 0.25f * deeper) * range;
  frame->compress_dark[1] = frame->d_min_eff + (HD_COMPRESS_DARK_TO + 0.1f * deeper) * range;
  frame->compress = TRUE;
}

// The saturation a pixel gets while the strongest colors are held. The
// strongest one of its hue is pushed until it reaches the sRGB limit and no
// further, muted colors get all of it. In between it falls off so that the
// result always rises with the color and, next to the strongest one, as
// steeply as it did when that reached the limit: a red flower keeps the
// shading it had there. D is the print before the saturation.
static inline float _held_saturation(const float D[3], const float separation,
                                     const dt_iop_filminversion_frame_t *const frame)
{
  float spread;
  const float at = _dye_hue(D, &spread);
  const int i = (int)at % HOLD_COLORS, j = (i + 1) % HOLD_COLORS;
  const float w = at - floorf(at);
  const float stop = frame->hold_stop[i] + w * (frame->hold_stop[j] - frame->hold_stop[i]);
  const float reach = frame->hold_reach[i] + w * (frame->hold_reach[j] - frame->hold_reach[i]);
  const float left = 1.0f - fminf(spread * reach, 1.0f);
  return stop + (separation - stop) * left * left;
}

// edge is what the edge effect adds to the paper's exposure here, the
// same for all three layers, see _edge_delta()
static inline void _process_print(const dt_aligned_pixel_t pix_in,
                                  dt_aligned_pixel_t print,
                                  const dt_iop_filminversion_data_t *const d,
                                  const dt_iop_filminversion_frame_t *const frame,
                                  const float *const weights, const float edge)
{
  if(_is_bw(d->mode))
  {
    const float v = _bw_exposure(pix_in, d, frame) + edge;
    const float D_print = _hd_curve(v, frame->a_sh, frame->a_hl, frame->d_min_eff, frame->d_max_eff);
    if(!d->tune.toning)
    {
      const float out = frame->anchor_scale * _apply_bpc(_density_to_linear(D_print), frame->bpc_black);
      for_each_channel(c) print[c] = out;
    }
    else
    {
      // a toner changes the color of the silver, so it acts in proportion
      // to the silver above the paper; the highlight toner takes the light
      // end of the print and the shadow toner the dense end
      const float silver = fmaxf(D_print - frame->d_min_eff, 0.0f);
      const float pos = silver / fmaxf(frame->d_max_eff - frame->d_min_eff, 1e-3f);
      const float w = _smoothstep01((pos - d->tune.tone_split) / d->tune.tone_softness + 0.5f);
      for(int c = 0; c < 3; c++)
      {
        const float t = d->tune.tone_img[c] + (1.0f - w) * d->tune.tone_hl[c] + w * d->tune.tone_sh[c];
        // nothing prints denser than the paper's black, its base included
        const float D = fminf(fminf(D_print + silver * t, frame->d_max_eff) + d->tune.tone_paper[c],
                              frame->d_max_eff);
        print[c] = frame->anchor_scale * _apply_bpc(_density_to_linear(D), frame->bpc_black);
      }
      print[3] = 0.0f;
    }
  }
  else
  {
    // the measured per-channel normalization IS the mask neutralization
    dt_aligned_pixel_t D_print = { 0.0f, 0.0f, 0.0f, 0.0f };
    float v[3];
    _layer_exposures(pix_in, v, d, frame);
    for(int c = 0; c < 3; c++) v[c] += edge;
    _paper_densities(v, D_print, frame);
    float skin = 0.0f;
    if(weights)
      skin = weights[0];
    else if(_needs_skin(d))
    {
      float pre[3];
      _print_linear(D_print, pre, frame);
      skin = _skin_weight(pre, d->tune.skin_hue, d->tune.skin_range, d->tune.skin_chroma);
    }
    const float xt_share = 1.0f - d->tune.xt_skin * skin;
    _apply_crosstalk(D_print, xt_share, d);
    const float protect = d->tune.skin_protect * skin;
    float blue = 0.0f;
    if(weights)
      blue = d->tune.blue_protect * weights[1];
    else if(d->tune.blue_protect > 0.0f)
    {
      float pre[3];
      _print_linear(D_print, pre, frame);
      blue = d->tune.blue_protect * _blue_weight(pre, d->tune.blue_hue, d->tune.blue_scale);
    }
    // where the pixel sits along the print, before its colors change
    const float pos = ((D_print[0] + D_print[1] + D_print[2]) / 3.0f - frame->d_min_eff)
                      / fmaxf(frame->d_max_eff - frame->d_min_eff, 1e-3f);
    const float drain = _tone_drain(CLAMP(pos, 0.0f, 1.0f), d->tune.drain_sh, d->tune.drain_hl);
    const float separation = frame->hold ? _held_saturation(D_print, d->tune.dye_separation, frame)
                                         : d->tune.dye_separation;
    float k = _saturation_factor(D_print, separation, d->tune.separation_damping, protect, blue);
    if(d->tune.sat_negative && k != 1.0f)
    {
      // in the film, as its layers hold each other's development back:
      // each layer's exposure is pushed away from the least exposed one,
      // which prints lightest, before the paper's curve. The curve then rolls
      // the extra color off softly near paper white and black instead of the
      // limits cutting it flat. not from further out than the film goes: a
      // film holder is far denser and white, and the differences of its layers
      // out there would come back into view as green or purple
      const float from = fmaxf(fminf(v[0], fminf(v[1], v[2])), frame->film_end);
      for(int c = 0; c < 3; c++)
        if(v[c] > from) v[c] = from + k * (v[c] - from);
      _paper_densities(v, D_print, frame);
      _apply_crosstalk(D_print, xt_share, d);
      k = 1.0f;
    }
    _adjust_dyes(D_print, k, d->tune.layer_density, d->tune.paper_black, drain, &d->tune);
    for(int c = 0; c < 3; c++)
      print[c] = frame->anchor_scale * _apply_bpc(_density_to_linear(D_print[c]), frame->bpc_black);
    print[3] = 0.0f;
  }
}


static inline void _process_pixel(const dt_aligned_pixel_t pix_in,
                                  dt_aligned_pixel_t pix_out,
                                  const dt_iop_filminversion_data_t *const d,
                                  const dt_iop_filminversion_frame_t *const frame,
                                  const dt_colormatrix_t out_matrix,
                                  const float *const weights, const float edge)
{
  dt_aligned_pixel_t print;
  _process_print(pix_in, print, d, frame, weights, edge);
  for(int r = 0; r < 3; r++)
    pix_out[r] = out_matrix[r][0] * print[0] + out_matrix[r][1] * print[1] + out_matrix[r][2] * print[2];
  pix_out[3] = pix_in[3];
}

// The part of the frame to measure without a drawn area: the picture minus
// HD_ANALYSIS_EDGE_MARGIN on every side. film gate and film holder know
// where the picture lies inside what they put around it.
static void _whole_picture(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi, int box[4])
{
  float x0 = 0.0f, y0 = 0.0f, x1 = roi->width, y1 = roi->height;
  float corner[8];
  gboolean framed = FALSE;
  for(const GList *l = piece->pipe->nodes; l && l->data != piece; l = g_list_next(l))
  {
    dt_dev_pixelpipe_iop_t *const p = l->data;
    if(!p->enabled || !p->data
       || (dt_pipe_is_basic(piece->pipe) && dt_iop_module_is_skipped(piece->module->dev, p->module)))
      continue;
    if(!framed && (dt_iop_module_is(p->module, "filmgate") || dt_iop_module_is(p->module, "filmholder")))
    {
      const float w = p->buf_in.width, h = p->buf_in.height;
      const float whole[8] = { 0.0f, 0.0f, w, 0.0f, w, h, 0.0f, h };
      memcpy(corner, whole, sizeof(corner));
      framed = TRUE;
    }
    if(framed && p->module->distort_transform) p->module->distort_transform(p->module, p, corner, 4);
  }
  if(framed)
  {
    // the smallest upright box all four corners lie outside of
    const float s = roi->scale;
    x0 = CLAMP(fmaxf(corner[0], corner[6]) * s - roi->x, 0.0f, x1);
    y0 = CLAMP(fmaxf(corner[1], corner[3]) * s - roi->y, 0.0f, y1);
    x1 = CLAMP(fminf(corner[2], corner[4]) * s - roi->x, x0, x1);
    y1 = CLAMP(fminf(corner[5], corner[7]) * s - roi->y, y0, y1);
  }
  const int mx = (int)((x1 - x0) * HD_ANALYSIS_EDGE_MARGIN);
  const int my = (int)((y1 - y0) * HD_ANALYSIS_EDGE_MARGIN);
  box[0] = (int)x0 + mx;
  box[1] = (int)y0 + my;
  box[2] = (int)x1 - mx;
  box[3] = (int)y1 - my;
  if(box[2] <= box[0] || box[3] <= box[1])
  {
    box[0] = box[1] = 0;
    box[2] = roi->width;
    box[3] = roi->height;
  }
}

// Measurement over box (x0, y0, x1, y1) of a width x height buffer, or over
// whole, from _whole_picture(), with the unexposed surround rejected, when
// box is NULL. Requires a host-readable buffer.
static void _measure(const float *const restrict in, const int width, const int whole[4],
                     const int *const box, const gboolean positive,
                     dt_iop_filminversion_measurement_t *const m)
{
  const int *const area = box ? box : whole;
  const int ax0 = area[0], ay0 = area[1], ax1 = area[2], ay1 = area[3];

  float *grid[3];
  // the surround (rebate, holder) can only lie at the edges: a drawn area
  // reaching into the margin the whole-frame measurement leaves out gets the
  // same rejection, one inside it is trusted as drawn, flat sky and all
  const gboolean reject = !box || ax0 < whole[0] || ay0 < whole[1] || ax1 > whole[2] || ay1 > whole[3];
  size_t detailed;
  const size_t ncells = _build_density_grid(in, width, ax0, ay0, ax1, ay1, reject, positive, grid, &detailed);
  double base[3] = { 0.0, 0.0, 0.0 };
  if(box && !positive)
  {
    float *all[3];
    size_t detailed_all;
    const size_t n = _build_density_grid(in, width, whole[0], whole[1], whole[2], whole[3], TRUE, FALSE, all, &detailed_all);
    _measure_base(all, n, base);
    for(int c = 0; c < 3; c++) dt_free_align(all[c]);
  }
  const float trust = _measure_bounds(grid, ncells, detailed, positive, box && !positive ? base : NULL, m->floor, m->ceil);
  // a positive has no mask to take out, and stretching each channel over
  // its own range would balance its colors away, a sunset's included: all
  // three share one range, weighted as the eye weights them
  if(positive)
  {
    const float lo = 0.2126f * m->floor[0] + 0.7152f * m->floor[1] + 0.0722f * m->floor[2];
    const float hi = 0.2126f * m->ceil[0] + 0.7152f * m->ceil[1] + 0.0722f * m->ceil[2];
    for(int c = 0; c < 3; c++)
    {
      m->floor[c] = lo;
      m->ceil[c] = hi;
    }
  }

  // floor_ceil_range and textural_range are two different measurements of
  // this frame's density spread; damping their ratio is what sets the
  // slope-scaling range, not either measurement directly.
  const float floor_ceil_range = _floor_ceil_range(m->floor, m->ceil);
  const float textural_range = _measure_textural_range(grid, detailed);
  const float effective_range = _effective_grade_range(floor_ceil_range, textural_range);
  const float hardest = HD_FILM_RANGE_GRADE + trust * (HD_TEXTURAL_RANGE_MAX - HD_FILM_RANGE_GRADE);
  m->density_range = fmaxf(HD_TEXTURAL_RANGE_MIN, fminf(hardest, fabsf(effective_range)));

  m->anchor = _measure_anchor(grid, detailed, m->floor, m->ceil);

  // also taken for B&W, so switching to C-41 needs no new measurement
  m->na = _measure_neutral_axis(grid, detailed, m->floor, m->ceil);
  m->na.confidence *= trust;
  _measure_shadow_tie_ref(grid, ncells, m->shadow_tie);

  for(int c = 0; c < 3; c++) dt_free_align(grid[c]);
}

// TRUE while the focused module causes the full uncropped scan -- film
// rebate, holder and all -- to be handed to us instead of the user's crop.
// Measuring that would read the orange base as if it were picture content.
//
// Two unrelated mechanisms do this, and both have to be caught:
//  - retouch, liquify and rotate/perspective filter the cropping modules out
//    of the pipe entirely, which shows up in operation_tags_filter()
//  - crop and clipping stay in the pipe but commit an identity crop while
//    they have focus, which only shows up in their own operation_tags()
// Both are gated on a basic pipe and on the module groups being active,
// matching the dt_iop_has_focus()/_skip_piece_on_tags() conditions.
static gboolean _cropping_filtered_out(const dt_dev_pixelpipe_iop_t *const piece)
{
  const dt_iop_module_t *const gui_module = dt_dev_gui_module();
  if(!gui_module
     || !dt_pipe_is_basic(piece->pipe)
     || !dt_dev_modulegroups_test_activated(darktable.develop))
    return FALSE;

  return (gui_module->operation_tags_filter() & IOP_TAG_CROPPING)
      || (gui_module->operation_tags() & IOP_TAG_CROPPING);
}

// TRUE when this pipe run is the one darktable samples our measure-area
// picker from: the conditions of _request_color_pick() in pixelpipe_hb.c.
// The neutral-point picker needs no pixels of its own, only darktable's
// mean of the box.
static gboolean _picker_is_active(const dt_iop_module_t *const self, const dt_dev_pixelpipe_iop_t *const piece,
                                  const GtkWidget *const picker)
{
  const dt_develop_t *const dev = self->dev;
  return dev->gui_attached
      && self->gui_data
      && piece->pipe == dev->preview_pipe
      && darktable.lib->proxy.colorpicker.picker_proxy
      && darktable.lib->proxy.colorpicker.primary_sample
      && self == dev->gui_module
      && self->enabled
      && self->request_color_pick != DT_REQUEST_COLORPICK_OFF
      && darktable.lib->proxy.colorpicker.picker_proxy->colorpick == picker;
}

// the measure area picker, which measures its area in _resolve_measurement()
static gboolean _picker_active(const dt_iop_module_t *const self, const dt_dev_pixelpipe_iop_t *const piece)
{
  return self->gui_data
      && _picker_is_active(self, piece, ((const dt_iop_filminversion_gui_data_t *)self->gui_data)->picker);
}

// one of the skin hue pickers, which read their area in _sample_skin()
static gboolean _skin_picker_active(const dt_iop_module_t *const self, const dt_dev_pixelpipe_iop_t *const piece)
{
  const dt_iop_filminversion_gui_data_t *const g = self->gui_data;
  return g && (_picker_is_active(self, piece, g->skin_picker[0]) || _picker_is_active(self, piece, g->skin_picker[1]));
}

#ifdef HAVE_OPENCL
// TRUE when _resolve_measurement() or _resolve_hold() needs host pixels for this pipe run.
// Only the OpenCL path asks; the CPU path always has the pixels.
static gboolean _needs_pixels(dt_iop_module_t *const self, dt_dev_pixelpipe_iop_t *const piece)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  if(_picker_active(self, piece) || _skin_picker_active(self, piece)) return TRUE;
  const gboolean hold = d->hold && !d->hold_measured;
  if(d->measured && !hold) return FALSE;

  dt_iop_filminversion_gui_data_t *const g = self->dev->gui_attached ? self->gui_data : NULL;
  if(!g || dt_pipe_is_preview(piece->pipe)) return TRUE;

  dt_iop_gui_enter_critical_section(self);
  const dt_imgid_t imgid = self->dev->image_storage.id;
  const gboolean have = (d->measured || (g->auto_valid && g->auto_imgid == imgid))
                        && (!hold || (g->hold_valid && g->hold_imgid == imgid));
  dt_iop_gui_leave_critical_section(self);
  return !have;
}
#endif // HAVE_OPENCL

// Resolves the measurement this pipe renders with, and hands fresh ones to
// the GUI thread for storing. `in` may be NULL when _needs_pixels() said so;
// FALSE then means the frame has to be measured after all (the preview's
// measurement was taken for storing in between), and the caller fetches the
// pixels and asks again.
//
// A stored measurement always wins. An unmeasured instance measures the
// whole frame; only the preview pipe always sees all of it (the full pipe's
// roi shrinks to the viewport when zoomed past fit), so the preview pipe's
// measurement is the one committed, and the other pipes borrow it until
// then.
static gboolean _resolve_measurement(dt_iop_module_t *const self,
                                 dt_dev_pixelpipe_iop_t *const piece,
                                 const float *const restrict in,
                                 const dt_iop_roi_t *const roi_in,
                                 dt_iop_filminversion_measurement_t *const m)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  dt_iop_filminversion_gui_data_t *const g = self->dev->gui_attached ? self->gui_data : NULL;
  const dt_imgid_t imgid = self->dev->image_storage.id;
  const int width = roi_in->width;
  int whole[4];
  _whole_picture(piece, roi_in, whole);

  if(in && _picker_active(self, piece))
  {
    int box[4];
    // the user may still be drawing: work on the box as it is now
    const dt_colorpicker_sample_t sample = *darktable.lib->proxy.colorpicker.primary_sample;
    if(!dt_color_picker_box(self, roi_in, &sample, PIXELPIPE_PICKER_INPUT, box))
    {
      dt_iop_filminversion_measurement_t pm;
      if(_is_positive(d->mode) && d->measured)
      {
        pm = d->m;
        pm.anchor = _meter_positive(in, width, box, d->m.floor, d->m.ceil);
      }
      else
        _measure(in, width, whole, box, _is_positive(d->mode), &pm);
      dt_iop_gui_enter_critical_section(self);
      g->picked_m = pm;
      memcpy(g->picked_box, sample.box, sizeof(g->picked_box));
      g->picked_imgid = imgid;
      g->picked_valid = TRUE;
      dt_iop_gui_leave_critical_section(self);
    }
  }

  if(d->measured)
  {
    *m = d->m;
    return TRUE;
  }

  const gboolean is_preview = dt_pipe_is_preview(piece->pipe);
  if(g && !is_preview)
  {
    dt_iop_gui_enter_critical_section(self);
    const gboolean have = g->auto_valid && g->auto_imgid == imgid;
    if(have) *m = g->auto_m;
    dt_iop_gui_leave_critical_section(self);
    if(have) return TRUE;
  }

  // the preview's measurement can be stored, and so taken away, between
  // _needs_pixels() and here: without pixels there is nothing to measure
  if(!in) return FALSE;

  _measure(in, width, whole, NULL, _is_positive(d->mode), m);

  // with the crop filtered out of the pipe, the frame we were handed
  // includes the rebate: render with it, but don't store it
  if(g && is_preview && !_cropping_filtered_out(piece))
  {
    dt_iop_gui_enter_critical_section(self);
    g->auto_m = *m;
    g->auto_imgid = imgid;
    g->auto_valid = TRUE;
    dt_iop_gui_leave_critical_section(self);
  }
  return TRUE;
}

// Per-channel curve parameters for one frame. Pure param math on an already
// resolved measurement -- touches no pixel data, so the OpenCL path builds
// this without needing any host buffer.
static dt_iop_filminversion_frame_t _frame_from_measurement(
    const dt_iop_filminversion_measurement_t *const m,
    const dt_iop_filminversion_data_t *const d)
{
  // The fixed grade sits on the ISO-R scale mirrored around [105,150]'s
  // midpoint, which is where 127.5 maps onto itself.
  const float grade_slope_factor = HD_GRADE_CONTRAST_SCALE / (d->tune.grade / 100.0f);
  const float base_slope = fmaxf(HD_SLOPE_MIN, fminf(HD_SLOPE_MAX, grade_slope_factor * m->density_range));

  // Pivot/slope domain bridge. v_star, d_min_eff/d_max_eff are in absolute
  // log-density units; base_slope bridges those back from the 0-1
  // normalized domain.
  //
  // invert_sign must be folded into the v_star/density terms here. This
  // module measures floor/ceil in density and inverts when building v (see
  // _process_pixel), so applying NegPy's pivot formula verbatim would
  // double-apply the inversion -- v at the reference tone would land on
  // -v_star, washing the midtones out to paper white.
  const float invert_sign = -1.0f;

  dt_iop_filminversion_frame_t frame;
  frame.tune = d->tune;
  frame.hold = FALSE; // see _setup_hold()
  frame.compress = FALSE;
  frame.compress_knee = 4.0f;
  frame.compress_brightness = frame.compress_dark[0] = frame.compress_dark[1] = 0.0f;
  for(int c = 0; c < 4; c++)
  {
    frame.floor[c] = m->floor[c];
    frame.ceil[c] = m->ceil[c];
    frame.slope[c] = base_slope;
    frame.curv[c] = 0.0f;
  }

  // grade-coupled toe/shoulder needs green's per-frame slope (NegPy
  // couples to slopes[1]), which is base_slope before cast removal
  _compute_curve_shape(base_slope, &frame);

  for(int c = 0; c < 3; c++)
    frame.pivot[c] = m->anchor
                   - invert_sign * (frame.v_star / frame.slope[c] + d->tune.density * HD_DENSITY_MULTIPLIER);
  frame.pivot[3] = 0.0f;
  frame.v_mid = frame.v_star + base_slope * d->tune.density * HD_DENSITY_MULTIPLIER;
  // the paper's own middle gray, as NegPy turns its variable gamma on v_star:
  // fixed on the curve, so print density moves the picture, not the pivot
  for(int c = 0; c < 4; c++) frame.v_gamma[c] = frame.v_star;

  frame.floor_bw = 0.2126f * m->floor[0] + 0.7152f * m->floor[1] + 0.0722f * m->floor[2];
  frame.ceil_bw = 0.2126f * m->ceil[0] + 0.7152f * m->ceil[1] + 0.0722f * m->ceil[2];
  frame.slope_bw = base_slope;
  frame.pivot_bw = m->anchor
                 - invert_sign * (frame.v_star / frame.slope_bw + d->tune.density * HD_DENSITY_MULTIPLIER);

  // color only: the neutral-axis concept doesn't apply to B&W's single
  // channel, and a positive has no mask whose casts it would correct
  if(!_is_bw(d->mode))
  {
    if(d->mode == DT_FILMINVERSION_C41)
    {
      if(m->na.valid)
        _solve_cast_removal(&m->na, m->na.confidence, invert_sign, m->floor, m->ceil, &frame);
      else
        _solve_cast_removal_fallback(m->shadow_tie, invert_sign, m->anchor, m->floor, m->ceil, &frame);
    }
    _apply_layer_trims(&frame);
    // a layer with its own toe or shoulder prints middle gray at its own v
    for(int c = 0; c < 3; c++)
      if(frame.a_sh_c[c] != frame.a_sh || frame.a_hl_c[c] != frame.a_hl)
        frame.v_gamma[c] = _hd_curve_inverse(HD_ANCHOR_TARGET_DENSITY, frame.a_sh_c[c], frame.a_hl_c[c],
                                             frame.d_min_eff, frame.d_max_eff);
  }

  frame.film_end = _film_end(d, &frame);
  _setup_compression(d, &frame);
  return frame;
}

// Adobe RGB (1998) -> XYZ, Bradford-adapted to the D50 PCS darktable's
// profiles use (Lindbloom's table)
static const float _print_to_xyz[3][3] = {
  { 0.6097559f, 0.2052401f, 0.1492240f },
  { 0.3111242f, 0.6256560f, 0.0632197f },
  { 0.0194811f, 0.0608902f, 0.7448387f },
};

// The print takes its color from dye densities, not from light the sensor
// saw, and NegPy reads its primaries as its working space, Adobe RGB: no
// camera matrix ever applies to it. The print is handed on in the profile
// the pipe is in at this module. Before colorin that is the input profile,
// which colorin then applies to whatever it is handed: on the camera
// matrix that oversaturates and skews strong colors such as blue sky, so
// pre-multiplying by its inverse makes colorin read the print as Adobe RGB.
// After colorin, where the module goes when it inverts a negative made
// later in the pipe, it is the working profile. Identity when that profile
// has no plain matrix (a LUT or a nonlinear curve).
static void _output_matrix(const dt_iop_module_t *const self, const dt_dev_pixelpipe_iop_t *const piece,
                           dt_colormatrix_t M)
{
  for(int r = 0; r < 4; r++)
    for(int c = 0; c < 4; c++) M[r][c] = r == c ? 1.0f : 0.0f;

  const dt_iop_order_iccprofile_info_t *const in = dt_ioppr_get_pipe_current_profile_info(self, piece->pipe);
  if(!in || in->nonlinearlut || !dt_is_valid_colormatrix(in->matrix_out[0][0])) return;

  for(int r = 0; r < 3; r++)
    for(int c = 0; c < 3; c++)
      M[r][c] = in->matrix_out[r][0] * _print_to_xyz[0][c]
              + in->matrix_out[r][1] * _print_to_xyz[1][c]
              + in->matrix_out[r][2] * _print_to_xyz[2][c];
}

// The picture's strongest colors, one for each of HOLD_COLORS ranges of
// hue, as they print without added saturation. In each range a few cells
// may be stronger than the one taken, so a stray pixel doesn't decide it.
// The colors are kept as input values, which lets _setup_hold() print them
// with whatever settings the module has later.
static void _measure_hold(const float *const restrict in, const int width, const int height, const int whole[4],
                          const dt_iop_filminversion_data_t *const data,
                          const dt_iop_filminversion_frame_t *const frame, float colors[3 * HOLD_COLORS])
{
  memset(colors, 0, sizeof(float) * 3 * HOLD_COLORS);
  const int block = MAX(1, MAX(width, height) / HD_HOLD_GRID);
  const int gw = (whole[2] - whole[0]) / block, gh = (whole[3] - whole[1]) / block;
  if(gw < 1 || gh < 1) return;
  const size_t ncells = (size_t)gw * gh;
  // mean input color, then the chroma it prints with and its hue range
  float *const restrict cell = dt_alloc_align_float(4 * ncells);
  int *const restrict bin = dt_alloc_align_int(ncells);
  if(cell && bin)
  {
    dt_iop_filminversion_data_t d = *data;
    d.tune.dye_separation = 1.0f;
    DT_OMP_FOR()
    for(size_t i = 0; i < ncells; i++)
    {
      const int x0 = whole[0] + (int)(i % gw) * block, y0 = whole[1] + (int)(i / gw) * block;
      dt_aligned_pixel_t mean = { 0.0f, 0.0f, 0.0f, 0.0f };
      for(int y = y0; y < y0 + block; y++)
        for(int x = x0; x < x0 + block; x++)
          for(int c = 0; c < 3; c++) mean[c] += in[4 * ((size_t)y * width + x) + c];
      for(int c = 0; c < 3; c++) mean[c] = cell[4 * i + c] = mean[c] / (block * block);
      dt_aligned_pixel_t print;
      _process_print(mean, print, &d, frame, NULL, 0.0f);
      float lab[3], spread;
      _print_to_oklab(print, lab);
      cell[4 * i + 3] = hypotf(lab[1], lab[2]);
      dt_aligned_pixel_t D = { 0.0f, 0.0f, 0.0f, 0.0f };
      _print_densities(mean, D, &d, frame);
      // the ranges are centered on the steps _held_saturation() reads
      bin[i] = (int)(_dye_hue(D, &spread) + 0.5f) % HOLD_COLORS;
    }

    const int skip = MAX(3, (int)(ncells * HD_HOLD_STRAY));
    for(int b = 0; b < HOLD_COLORS; b++)
    {
      // chroma histogram in steps of 0.002, up to 0.5
      int hist[250] = { 0 };
      for(size_t i = 0; i < ncells; i++)
        if(bin[i] == b) hist[CLAMP((int)(cell[4 * i + 3] * 500.0f), 0, 249)]++;
      int step = 249, seen = 0;
      while(step > 0 && (seen += hist[step]) <= skip) step--;
      if(step == 0) continue; // too few cells, or none with a color
      for(size_t i = 0; i < ncells; i++)
        if(bin[i] == b && CLAMP((int)(cell[4 * i + 3] * 500.0f), 0, 249) == step)
        {
          for(int c = 0; c < 3; c++) colors[3 * b + c] = cell[4 * i + c];
          break;
        }
    }
  }
  dt_free_align(cell);
  dt_free_align(bin);
}

// How near the sRGB limit an input color prints with a saturation
static float _pushed_share(const float in[3], const float separation,
                           const dt_iop_filminversion_data_t *const data,
                           const dt_iop_filminversion_frame_t *const frame)
{
  dt_iop_filminversion_data_t d = *data;
  d.tune.dye_separation = separation;
  const dt_aligned_pixel_t pix = { in[0], in[1], in[2], 0.0f };
  dt_aligned_pixel_t print;
  _process_print(pix, print, &d, frame, NULL, 0.0f);
  return _limit_share(print);
}

// Finds the saturation that takes each of the strongest colors to the sRGB
// limit with the settings of this run. One that is over it without any
// saturation gets none, one that never reaches it is not held.
static void _setup_hold(const float colors[3 * HOLD_COLORS], const dt_iop_filminversion_data_t *const d,
                        dt_iop_filminversion_frame_t *const frame)
{
  const float separation = d->tune.dye_separation;
  float stop[HOLD_COLORS], reach[HOLD_COLORS];
  gboolean any = FALSE;
  for(int b = 0; b < HOLD_COLORS; b++)
  {
    const float *const in = colors + 3 * b;
    stop[b] = separation;
    reach[b] = 0.0f;
    if((in[0] == 0.0f && in[1] == 0.0f && in[2] == 0.0f) || _pushed_share(in, separation, d, frame) <= 1.0f)
      continue;
    const dt_aligned_pixel_t pix = { in[0], in[1], in[2], 0.0f };
    dt_aligned_pixel_t D = { 0.0f, 0.0f, 0.0f, 0.0f };
    float spread;
    _print_densities(pix, D, d, frame);
    _dye_hue(D, &spread);
    if(spread < 0.05f) continue; // next to gray
    float lo = 1.0f, hi = separation;
    for(int i = 0; i < 16; i++)
    {
      const float mid = 0.5f * (lo + hi);
      if(_pushed_share(in, mid, d, frame) < 1.0f) lo = mid;
      else hi = mid;
    }
    stop[b] = lo;
    reach[b] = 1.0f / spread;
    any = TRUE;
  }
  // a color between two steps is read from both, so each step also covers
  // its neighbors: it takes over the one that has to stop first
  for(int b = 0; b < HOLD_COLORS; b++)
  {
    int first = b;
    for(int k = -1; k <= 1; k += 2)
    {
      const int n = (b + k + HOLD_COLORS) % HOLD_COLORS;
      if(stop[n] < stop[first]) first = n;
    }
    frame->hold_stop[b] = stop[first];
    frame->hold_reach[b] = reach[first];
  }
  frame->hold = any;
}

// Sets up holding the strongest colors, with the stored colors, those the
// preview pipe found but the GUI thread has not stored yet, or by reading
// them from in, as _resolve_measurement() does. Without any of them this
// run prints without holding: the next one, after storing, has them.
static void _resolve_hold(dt_iop_module_t *const self, dt_dev_pixelpipe_iop_t *const piece,
                          const float *const restrict in, const dt_iop_roi_t *const roi_in,
                          dt_iop_filminversion_frame_t *const frame)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  if(!d->hold) return;
  if(d->hold_measured)
  {
    _setup_hold(d->hold_colors, d, frame);
    return;
  }

  dt_iop_filminversion_gui_data_t *const g = self->dev->gui_attached ? self->gui_data : NULL;
  const dt_imgid_t imgid = self->dev->image_storage.id;
  const gboolean is_preview = dt_pipe_is_preview(piece->pipe);
  float colors[3 * HOLD_COLORS];
  gboolean have = FALSE;
  if(g && !is_preview)
  {
    dt_iop_gui_enter_critical_section(self);
    have = g->hold_valid && g->hold_imgid == imgid;
    if(have) memcpy(colors, g->hold_colors, sizeof(colors));
    dt_iop_gui_leave_critical_section(self);
  }
  if(!have)
  {
    if(!in) return;
    int whole[4];
    _whole_picture(piece, roi_in, whole);
    // the strongest colors of the picture itself, whatever is done to them
    dt_iop_filminversion_frame_t plain = *frame;
    plain.compress = FALSE;
    _measure_hold(in, roi_in->width, roi_in->height, whole, d, &plain, colors);
    if(g && is_preview && !_cropping_filtered_out(piece))
    {
      dt_iop_gui_enter_critical_section(self);
      memcpy(g->hold_colors, colors, sizeof(colors));
      g->hold_imgid = imgid;
      g->hold_valid = TRUE;
      dt_iop_gui_leave_critical_section(self);
    }
  }
  _setup_hold(colors, d, frame);
}

// The skin picker's area: the hue its colors print with and how widely
// they spread, so the range covers the whole face and not one patch of
// it. Read from the print before the dye adjustment, as _skin_weight()
// sees it. Grays and the darkest and brightest tones carry no hue worth
// counting and get less say, with the same windows as the skin weight.
static void _sample_skin(dt_iop_module_t *const self, dt_dev_pixelpipe_iop_t *const piece,
                         const float *const restrict in, const dt_iop_roi_t *const roi_in,
                         const dt_iop_filminversion_frame_t *const frame)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  dt_iop_filminversion_gui_data_t *const g = self->gui_data;
  if(_is_bw(d->mode)) return;

  int box[4];
  if(dt_color_picker_box(self, roi_in, darktable.lib->proxy.colorpicker.primary_sample,
                         PIXELPIPE_PICKER_INPUT, box))
    return;
  const int x0 = MAX(box[0], 0), y0 = MAX(box[1], 0);
  const int x1 = MIN(box[2], roi_in->width), y1 = MIN(box[3], roi_in->height);
  if(x1 <= x0 || y1 <= y0) return;
  // about 40000 samples are plenty for a mean and a spread
  const int step = MAX(1, (int)sqrtf((float)(x1 - x0) * (y1 - y0) / 40000.0f));

  // chroma histogram for the saturation limit, bins of 0.002 up to 0.5
  enum { NBINS = 250 };
  double hist[NBINS] = { 0.0 };
  double sx = 0.0, sy = 0.0, sw = 0.0;
  for(int y = y0; y < y1; y += step)
    for(int x = x0; x < x1; x += step)
    {
      float print[3], lab[3];
      _print_before_crosstalk(in + 4 * ((size_t)y * roi_in->width + x), print, d, frame);
      _print_to_oklab(print, lab);
      const float chroma = hypotf(lab[1], lab[2]);
      if(chroma <= 0.0f) continue;
      const float w = _smoothstep01((chroma - HD_SKIN_CHROMA_NOISE_LO) / (HD_SKIN_CHROMA_NOISE_HI - HD_SKIN_CHROMA_NOISE_LO))
                    * _smoothstep01(lab[0] / HD_SKIN_L_LO)
                    * (1.0f - _smoothstep01((lab[0] - HD_SKIN_L_HI) / (1.0f - HD_SKIN_L_HI)));
      sx += w * lab[1] / chroma;
      sy += w * lab[2] / chroma;
      sw += w;
      hist[MIN((int)(chroma / 0.002f), NBINS - 1)] += w;
    }
  if(sw < 1.0) return; // nothing with a hue in the area

  // circular mean and spread of the hues; the gaussian of _skin_weight()
  // still gives 0.6 at its range, so twice the spread takes in the face
  const double r = fmin(hypot(sx, sy) / sw, 1.0);
  const double spread = sqrt(-2.0 * log(fmax(r, 1e-9))) * 180.0 / M_PI;
  double hue = atan2(sy, sx) * 180.0 / M_PI;
  if(hue < 0.0) hue += 360.0;

  // the limit puts 95% of the area's colors under full protection
  double acc = 0.0;
  int bin = 0;
  while(bin < NBINS - 1 && (acc += hist[bin]) < 0.95 * sw) bin++;
  const float chroma95 = (bin + 1) * 0.002f;

  dt_iop_gui_enter_critical_section(self);
  g->skin_pick_hue = (float)hue;
  g->skin_pick_range = CLAMP((float)(2.0 * spread), 10.0f, 60.0f);
  g->skin_pick_chroma = CLAMP(chroma95 / HD_SKIN_CHROMA_FULL_SHARE, 0.05f, 0.4f);
  g->skin_pick_imgid = self->dev->image_storage.id;
  g->skin_pick_valid = TRUE;
  dt_iop_gui_leave_critical_section(self);
}

// How far the skin and blue protection masks are softened, as the sigma of
// a gaussian in pixels of this roi, or 0 when there is nothing to soften.
// Relative to the image's shorter side, as grain does, so the preview, a
// zoomed view and the export look alike.
static float _protect_sigma(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  if(_is_bw(d->mode) || d->tune.protect_smooth <= 0.0f
     || (!_needs_skin(d) && d->tune.blue_protect <= 0.0f))
    return 0.0f;
  const float side = fminf(piece->buf_in.width, piece->buf_in.height);
  const float sigma = d->tune.protect_smooth * 0.01f * side * roi->scale / piece->iscale;
  // below that the blur would change next to nothing
  return sigma >= 0.3f ? sigma : 0.0f;
}

// How wide the edge effect reaches, as the sigma of a gaussian in pixels of
// this roi, or 0 when it is off. The radius is in pixels of the full scan,
// so a zoomed-out view shows less of it than the export will.
static float _edge_sigma(const dt_dev_pixelpipe_iop_t *const piece, const dt_iop_roi_t *const roi)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  if(d->tune.edge_amount <= 0.0f) return 0.0f;
  const float sigma = d->tune.edge_radius * roi->scale / piece->iscale;
  // narrower than that, the sharpening would only sharpen the resampling
  return sigma >= 0.2f ? sigma : 0.0f;
}

// The edge effect of development, worked out once for the whole roi: next
// to a dense edge the developer is spent and next to a thin one it is
// fresh, so the negative gains contrast right at its edges. On the
// paper's exposure (light, the lightness per pixel; blurred, the same
// blurred), this is an unsharp mask on lightness only, so grain does not
// turn colored and edges get no color fringes. Small differences, below
// the threshold, are left nearly alone, which keeps grain from being
// sharpened with the edges, and the halo limit holds each pixel close to
// the range of its neighbors. The paper's curve then rolls what is left of
// the halos off softly near paper white and black. blurred is replaced by
// what each pixel's exposure gains.
static void _edge_delta(const float *const restrict light, float *const restrict blurred,
                        const int width, const int height,
                        const dt_iop_filminversion_data_t *const d)
{
  const float amount = d->tune.edge_amount, threshold = d->tune.edge_threshold;
  const float halo = d->tune.edge_halo;
  DT_OMP_FOR()
  for(int y = 0; y < height; y++)
    for(int x = 0; x < width; x++)
    {
      const size_t i = (size_t)y * width + x;
      const float e = light[i];
      const float diff = e - blurred[i];
      const float detail = threshold > 0.0f ? diff - threshold * tanhf(diff / threshold) : diff;
      const float sharp = e + amount * detail;
      float lo = e, hi = e;
      for(int dy = -1; dy <= 1; dy++)
        for(int dx = -1; dx <= 1; dx++)
        {
          const int yy = CLAMP(y + dy, 0, height - 1), xx = CLAMP(x + dx, 0, width - 1);
          const float n = light[(size_t)yy * width + xx];
          lo = fminf(lo, n);
          hi = fmaxf(hi, n);
        }
      const float held = sharp + halo * (CLAMP(sharp, lo, hi) - sharp);
      blurred[i] = held - e;
    }
}

// A pixel's skin and blue weights, before the protection amounts, read from
// the print before the dye adjustment as _process_print() does
static inline void _protection_weights(const dt_aligned_pixel_t pix_in, float w[2],
                                       const dt_iop_filminversion_data_t *const d,
                                       const dt_iop_filminversion_frame_t *const frame)
{
  float v[3], pre[3];
  dt_aligned_pixel_t D = { 0.0f, 0.0f, 0.0f, 0.0f };
  _layer_exposures(pix_in, v, d, frame);
  _paper_densities(v, D, frame);
  _print_linear(D, pre, frame);
  w[0] = _skin_weight(pre, d->tune.skin_hue, d->tune.skin_range, d->tune.skin_chroma);
  _apply_crosstalk(D, 1.0f - d->tune.xt_skin * w[0], d);
  _print_linear(D, pre, frame);
  w[1] = _blue_weight(pre, d->tune.blue_hue, d->tune.blue_scale);
}

void tiling_callback(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece,
                     const dt_iop_roi_t *roi_in, const dt_iop_roi_t *roi_out,
                     dt_develop_tiling_t *tiling)
{
  const float sigma = _protect_sigma(piece, roi_in);
  const float esigma = _edge_sigma(piece, roi_in);
  // input and output, plus the two-channel weights and the blur's own
  // buffers when the protection masks are softened, and two one-channel
  // buffers and a blur for the edge effect
  tiling->factor = 2.0f + (sigma > 0.0f ? 1.5f : 0.0f) + (esigma > 0.0f ? 1.0f : 0.0f);
  tiling->factor_cl = tiling->factor;
  tiling->maxbuf = 1.0f;
  tiling->maxbuf_cl = 1.0f;
  tiling->overhead = 0;
  tiling->overlap = (int)ceilf(fmaxf(4.0f * sigma, esigma > 0.0f ? 4.0f * esigma + 1.0f : 0.0f));
  tiling->align = 1;
}

void process(dt_iop_module_t *const self, dt_dev_pixelpipe_iop_t *const piece,
             const void *const restrict ivoid, void *const restrict ovoid,
             const dt_iop_roi_t *const restrict roi_in, const dt_iop_roi_t *const restrict roi_out)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  assert(piece->colors == 4);

  const float *const restrict in = (float *)ivoid;
  float *const restrict out = (float *)ovoid;

  dt_iop_filminversion_measurement_t m;
  _resolve_measurement(self, piece, in, roi_in, &m);
  dt_iop_filminversion_frame_t frame = _frame_from_measurement(&m, d);
  _resolve_hold(self, piece, in, roi_in, &frame);
  if(_skin_picker_active(self, piece)) _sample_skin(self, piece, in, roi_in, &frame);
  dt_colormatrix_t out_matrix;
  _output_matrix(self, piece, out_matrix);

  const size_t npixels = (size_t)roi_out->height * roi_out->width;
  const float sigma = _protect_sigma(piece, roi_in);
  float *const restrict weights = sigma > 0.0f ? dt_alloc_align_float(npixels * 2) : NULL;
  if(weights)
  {
    DT_OMP_FOR()
    for(size_t i = 0; i < npixels; i++)
      _protection_weights(in + 4 * i, weights + 2 * i, d, &frame);
    dt_gaussian_mean_blur(weights, roi_out->width, roi_out->height, 2, sigma);
  }

  // the edge effect: each pixel's lightness, blurred, then what it gains
  const float esigma = _edge_sigma(piece, roi_in);
  float *const restrict edge = esigma > 0.0f ? dt_alloc_align_float(npixels) : NULL;
  float *const restrict light = edge ? dt_alloc_align_float(npixels) : NULL;
  if(edge && light)
  {
    DT_OMP_FOR()
    for(size_t i = 0; i < npixels; i++)
    {
      light[i] = _edge_lightness(in + 4 * i, d, &frame);
      edge[i] = light[i];
    }
    dt_gaussian_mean_blur(edge, roi_out->width, roi_out->height, 1, esigma);
    _edge_delta(light, edge, roi_out->width, roi_out->height, d);
  }
  dt_free_align(light);
  const gboolean sharpen = edge && light;

  DT_OMP_FOR()
  for(size_t i = 0; i < npixels; i++)
    _process_pixel(in + 4 * i, out + 4 * i, d, &frame, out_matrix, weights ? weights + 2 * i : NULL,
                   sharpen ? edge[i] : 0.0f);
  dt_free_align(edge);

  // the print, with how much each pixel counts as skin, or how much of
  // a tone's color loss reaches it, in the mask channel, which darktable
  // draws over it as its usual yellow mask
  if(d->mask == FI_MASK_SKIN && weights)
  {
    DT_OMP_FOR()
    for(size_t i = 0; i < npixels; i++) out[4 * i + 3] = weights[2 * i];
  }
  else if(d->mask == FI_MASK_SKIN)
  {
    DT_OMP_FOR()
    for(size_t k = 0; k < (size_t)roi_out->height * roi_out->width * 4; k += 4)
    {
      float print[3];
      _print_before_crosstalk(in + k, print, d, &frame);
      out[k + 3] = _skin_weight(print, d->tune.skin_hue, d->tune.skin_range, d->tune.skin_chroma);
    }
  }
  else if(d->mask == FI_MASK_SHADOWS || d->mask == FI_MASK_HIGHLIGHTS)
  {
    // the shape of the loss alone, as if its amount were 100%
    float sh[4], hl[4];
    for(int c = 0; c < 4; c++)
    {
      sh[c] = d->tune.drain_sh[c];
      hl[c] = d->tune.drain_hl[c];
    }
    sh[0] = d->mask == FI_MASK_SHADOWS ? 1.0f : 0.0f;
    hl[0] = d->mask == FI_MASK_HIGHLIGHTS ? 1.0f : 0.0f;
    const float range = fmaxf(frame.d_max_eff - frame.d_min_eff, 1e-3f);
    DT_OMP_FOR()
    for(size_t k = 0; k < (size_t)roi_out->height * roi_out->width * 4; k += 4)
    {
      dt_aligned_pixel_t D = { 0.0f, 0.0f, 0.0f, 0.0f };
      _print_densities(in + k, D, d, &frame);
      const float pos = ((D[0] + D[1] + D[2]) / 3.0f - frame.d_min_eff) / range;
      out[k + 3] = _tone_drain(CLAMP(pos, 0.0f, 1.0f), sh, hl);
    }
  }
  if(d->mask != FI_MASK_NONE)
  {
    piece->pipe->mask_display = DT_DEV_PIXELPIPE_DISPLAY_MASK;
    piece->pipe->bypass_blendif = TRUE;
  }
  dt_free_align(weights);
}

#ifdef HAVE_OPENCL
// what the kernel does with the protection weights, FI_WEIGHTS_* in
// filminversion.cl: work out each pixel's own, write them to the weights
// buffer instead of printing, or print with the (smoothed) ones from it
#define FI_WEIGHTS_OWN 0
#define FI_WEIGHTS_WRITE 1
#define FI_WEIGHTS_READ 2
// and with the edge effect, FI_EDGE_* there: none, write each pixel's
// lightness to the edge buffer instead of printing, or add what it gains
#define FI_EDGE_OFF 0
#define FI_EDGE_WRITE 1
#define FI_EDGE_READ 2

static cl_int _enqueue_print(const int devid, const dt_iop_filminversion_global_data_t *const gd,
                             cl_mem dev_in, cl_mem dev_out, const int width, const int height,
                             const dt_iop_filminversion_data_t *const d,
                             const dt_iop_filminversion_frame_t *const frame_p,
                             const dt_colormatrix_t M, const int wmode, cl_mem dev_w,
                             const int emode, cl_mem dev_e);

int process_cl(dt_iop_module_t *self, dt_dev_pixelpipe_iop_t *piece,
               cl_mem dev_in, cl_mem dev_out,
               const dt_iop_roi_t *const roi_in, const dt_iop_roi_t *const roi_out)
{
  const dt_iop_filminversion_data_t *const d = piece->data;
  const dt_iop_filminversion_global_data_t *const gd = self->global_data;

  const int devid = piece->pipe->devid;
  const int width = roi_in->width;
  const int height = roi_in->height;

  // A stored measurement needs no host pixels, which keeps the usual path
  // free of device->host transfers. Measuring reads the frame back once.
  dt_iop_filminversion_measurement_t m;
  float *buf = NULL;
  if(_needs_pixels(self, piece) || !_resolve_measurement(self, piece, NULL, roi_in, &m))
  {
    buf = dt_alloc_align_float((size_t)width * height * 4);
    if(!buf) return DT_OPENCL_SYSMEM_ALLOCATION;

    const cl_int err
        = dt_opencl_copy_image_to_host(devid, buf, dev_in, width, height, sizeof(float) * 4);
    if(err != CL_SUCCESS)
    {
      dt_free_align(buf);
      return err;
    }

    _resolve_measurement(self, piece, buf, roi_in, &m);
  }

  dt_iop_filminversion_frame_t frame = _frame_from_measurement(&m, d);
  _resolve_hold(self, piece, buf, roi_in, &frame);
  if(buf && _skin_picker_active(self, piece)) _sample_skin(self, piece, buf, roi_in, &frame);
  dt_free_align(buf);

  dt_colormatrix_t M;
  _output_matrix(self, piece, M);

  // softened protection masks: one run writes each pixel's weights, they
  // are blurred, and the second run prints with them
  const float sigma = _protect_sigma(piece, roi_in);
  cl_mem dev_w = NULL;
  cl_int err = CL_SUCCESS;
  if(sigma > 0.0f)
  {
    dev_w = dt_opencl_alloc_device_buffer(devid, sizeof(float) * 2 * width * height);
    if(!dev_w) return DT_OPENCL_DEFAULT_ERROR;
    err = _enqueue_print(devid, gd, dev_in, dev_out, width, height, d, &frame, M, FI_WEIGHTS_WRITE, dev_w,
                         FI_EDGE_OFF, NULL);
    if(err == CL_SUCCESS) err = dt_gaussian_mean_blur_cl(devid, dev_w, width, height, 2, sigma);
  }

  // the edge effect, as in process(): one run writes each pixel's
  // lightness, a copy of it is blurred and turned into what each pixel
  // gains, which the last run adds
  const float esigma = _edge_sigma(piece, roi_in);
  cl_mem dev_light = NULL, dev_edge = NULL;
  if(err == CL_SUCCESS && esigma > 0.0f)
  {
    dev_light = dt_opencl_alloc_device_buffer(devid, sizeof(float) * width * height);
    dev_edge = dt_opencl_alloc_device_buffer(devid, sizeof(float) * width * height);
    if(!dev_light || !dev_edge) err = DT_OPENCL_DEFAULT_ERROR;
    if(err == CL_SUCCESS)
      err = _enqueue_print(devid, gd, dev_in, dev_out, width, height, d, &frame, M, FI_WEIGHTS_OWN, NULL,
                           FI_EDGE_WRITE, dev_light);
    if(err == CL_SUCCESS)
      err = dt_opencl_enqueue_copy_buffer_to_buffer(devid, dev_light, dev_edge, 0, 0,
                                                    sizeof(float) * width * height);
    if(err == CL_SUCCESS) err = dt_gaussian_mean_blur_cl(devid, dev_edge, width, height, 1, esigma);
    if(err == CL_SUCCESS)
      err = dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_filminversion_edge, width, height,
                                             CLARG(dev_light), CLARG(dev_edge), CLARG(width), CLARG(height),
                                             CLARG(d->tune.edge_amount), CLARG(d->tune.edge_threshold),
                                             CLARG(d->tune.edge_halo));
  }
  if(err == CL_SUCCESS)
    err = _enqueue_print(devid, gd, dev_in, dev_out, width, height, d, &frame, M,
                         dev_w ? FI_WEIGHTS_READ : FI_WEIGHTS_OWN, dev_w,
                         dev_edge ? FI_EDGE_READ : FI_EDGE_OFF, dev_edge);
  dt_opencl_release_mem_object(dev_w);
  dt_opencl_release_mem_object(dev_light);
  dt_opencl_release_mem_object(dev_edge);
  return err;
}

static cl_int _enqueue_print(const int devid, const dt_iop_filminversion_global_data_t *const gd,
                             cl_mem dev_in, cl_mem dev_out, const int width, const int height,
                             const dt_iop_filminversion_data_t *const d,
                             const dt_iop_filminversion_frame_t *const frame_p,
                             const dt_colormatrix_t M, const int wmode, cl_mem dev_w,
                             const int emode, cl_mem dev_e)
{
  const dt_iop_filminversion_frame_t frame = *frame_p;
  const int mode = d->mode;
  const int xt_on = d->tune.crosstalk;
  const float frame_bw[4] = { frame.floor_bw, frame.ceil_bw, frame.slope_bw, frame.pivot_bw };
  const float curve[4] = { frame.a_sh, frame.a_hl, frame.d_min_eff, frame.d_max_eff };
  const float out_r[4] = { M[0][0], M[0][1], M[0][2], 0.0f };
  const float out_g[4] = { M[1][0], M[1][1], M[1][2], 0.0f };
  const float out_b[4] = { M[2][0], M[2][1], M[2][2], 0.0f };
  const float *const lm = d->tune.lab_to_lms, *const pm = d->tune.lms_to_print;
  const float lab_r0[4] = { lm[0], lm[1], lm[2], 0.0f }, lab_r1[4] = { lm[3], lm[4], lm[5], 0.0f },
              lab_r2[4] = { lm[6], lm[7], lm[8], 0.0f };
  const float prt_r0[4] = { pm[0], pm[1], pm[2], 0.0f }, prt_r1[4] = { pm[3], pm[4], pm[5], 0.0f },
              prt_r2[4] = { pm[6], pm[7], pm[8], 0.0f };

  // HOLD_COLORS steps, passed as a float16
  float hold_stop[16] = { 0.0f }, hold_reach[16] = { 0.0f };
  if(frame.hold)
  {
    memcpy(hold_stop, frame.hold_stop, sizeof(frame.hold_stop));
    memcpy(hold_reach, frame.hold_reach, sizeof(frame.hold_reach));
  }
  float compress_from[16] = { 0.0f };
  if(frame.compress) memcpy(compress_from, frame.compress_from, sizeof(frame.compress_from));
  const float compress_set[4] = { frame.compress_knee, frame.compress_brightness,
                                  frame.compress_dark[0], frame.compress_dark[1] };

  return dt_opencl_enqueue_kernel_2d_args(devid, gd->kernel_filminversion, width, height,
      CLARG(dev_in), CLARG(dev_out), CLARG(width), CLARG(height), CLARG(mode),
      CLFLARRAY(4, frame.floor), CLFLARRAY(4, frame.ceil),
      CLFLARRAY(4, frame.slope), CLFLARRAY(4, frame.pivot),
      CLFLARRAY(4, frame.curv), CLFLARRAY(4, frame_bw), CLFLARRAY(4, curve),
      CLARG(frame.bpc_black), CLARG(frame.anchor_scale), CLFLARRAY(4, d->neutral),
      CLFLARRAY(4, out_r), CLFLARRAY(4, out_g), CLFLARRAY(4, out_b),
      CLARG(d->tune.dye_separation), CLFLARRAY(4, d->tune.layer_density),
      CLFLARRAY(4, frame.a_sh_c), CLFLARRAY(4, frame.a_hl_c),
      CLARG(d->tune.separation_damping), CLARG(frame.v_mid),
      CLFLARRAY(4, d->tune.timing_shadows), CLFLARRAY(4, d->tune.timing_midtones),
      CLFLARRAY(4, d->tune.timing_highlights),
      CLARG(d->tune.skin_protect), CLARG(d->tune.skin_hue), CLARG(d->tune.skin_range), CLARG(d->tune.skin_chroma),
      CLARG(d->tune.blue_protect), CLARG(d->tune.blue_hue), CLARG(d->tune.blue_scale),
      CLARG(xt_on), CLFLARRAY(4, d->tune.xt[0]), CLFLARRAY(4, d->tune.xt[1]), CLFLARRAY(4, d->tune.xt[2]),
      CLARG(d->tune.xt_skin), CLARG(d->tune.paper_white), CLFLARRAY(4, d->tune.midtone_gamma), CLFLARRAY(4, frame.v_gamma),
      CLARG(wmode), CLARG(dev_w),
      CLARG(d->tune.toning), CLFLARRAY(4, d->tune.tone_hl), CLFLARRAY(4, d->tune.tone_sh),
      CLFLARRAY(4, d->tune.tone_img), CLFLARRAY(4, d->tune.tone_paper),
      CLARG(d->tune.tone_split), CLARG(d->tune.tone_softness),
      CLFLARRAY(4, d->tune.drain_sh), CLFLARRAY(4, d->tune.drain_hl),
      CLARG(d->tune.simplify), CLARG(d->tune.palette), CLFLARRAY(8, d->tune.gather_hues),
      CLFLARRAY(4, lab_r0), CLFLARRAY(4, lab_r1), CLFLARRAY(4, lab_r2),
      CLFLARRAY(4, prt_r0), CLFLARRAY(4, prt_r1), CLFLARRAY(4, prt_r2), CLARG(d->tune.sat_negative),
      CLARG(frame.film_end),
      CLARG(emode), CLARG(dev_e), CLARG(frame.hold),
      CLFLARRAY(16, hold_stop), CLFLARRAY(16, hold_reach),
      CLARG(frame.compress), CLFLARRAY(16, compress_from), CLFLARRAY(4, compress_set));
}
#endif

void init_global(dt_iop_module_so_t *self)
{
  const int program = 200; // filminversion.cl, from programs.conf
  dt_iop_filminversion_global_data_t *gd = malloc(sizeof(dt_iop_filminversion_global_data_t));
  self->data = gd;
  gd->kernel_filminversion = dt_opencl_create_kernel(program, "filminversion");
  gd->kernel_filminversion_edge = dt_opencl_create_kernel(program, "filminversion_edge");
}

void cleanup_global(dt_iop_module_so_t *self)
{
  dt_iop_filminversion_global_data_t *gd = self->data;
  dt_opencl_free_kernel(gd->kernel_filminversion);
  dt_opencl_free_kernel(gd->kernel_filminversion_edge);
  free(self->data);
  self->data = NULL;
}

// the $DEFAULT values, from the introspection as dt_iop_default_init() takes
// them: a preset that only sets the film type would leave every print
// setting at 0 (grade, sharpness, paper black), which the curve divides by
static void _preset_defaults(dt_iop_module_so_t *self, dt_iop_filminversion_params_t *p)
{
  memset(p, 0, sizeof(*p));
  for(dt_introspection_field_t *i = self->get_introspection_linear();
      i->header.type != DT_INTROSPECTION_TYPE_NONE; i++)
  {
    uint8_t *const at = (uint8_t *)p + i->header.offset;
    switch(i->header.type)
    {
      case DT_INTROSPECTION_TYPE_FLOAT: *(float *)at = i->Float.Default; break;
      case DT_INTROSPECTION_TYPE_INT: *(int *)at = i->Int.Default; break;
      case DT_INTROSPECTION_TYPE_ENUM: *(int *)at = i->Enum.Default; break;
      case DT_INTROSPECTION_TYPE_BOOL: *(gboolean *)at = i->Bool.Default; break;
      case DT_INTROSPECTION_TYPE_ARRAY:
        // the element before it set [0]: repeat it over the array
        for(size_t k = 1; k < i->Array.count; k++)
          memcpy(at + k * i->Array.field->header.size, at, i->Array.field->header.size);
        break;
      default: break;
    }
  }
}

void init_presets(dt_iop_module_so_t *self)
{
  // unmeasured, so applying either one measures the frame it lands on
  dt_iop_filminversion_params_t tmp;
  _preset_defaults(self, &tmp);
  tmp.mode = DT_FILMINVERSION_C41;

  dt_gui_presets_add_generic(_("color negative (C-41)"), self->op,
                             self->version(), &tmp, sizeof(tmp), TRUE, DEVELOP_BLEND_CS_RGB_SCENE);

  tmp.mode = DT_FILMINVERSION_BW;

  dt_gui_presets_add_generic(_("black and white negative"), self->op,
                             self->version(), &tmp, sizeof(tmp), TRUE, DEVELOP_BLEND_CS_RGB_SCENE);
}

void init_pipe(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece)
{
  piece->data = g_malloc0(sizeof(dt_iop_filminversion_data_t));
}

void cleanup_pipe(dt_iop_module_t *self, dt_dev_pixelpipe_t *pipe, dt_dev_pixelpipe_iop_t *piece)
{
  g_free(piece->data);
  piece->data = NULL;
}


/* Global GUI stuff */

// One channel's print value for a normalized-density offset `o`, i.e. the
// color path of _process_print() for that channel alone. Without the color
// timing and the dye adjustments, which are a look on top of the neutral
// balance: the picker neither cancels nor follows them.
static float _print_channel(const float density, const int c, const float o,
                            const dt_iop_filminversion_frame_t *const frame)
{
  const float range = fmaxf(frame->ceil[c] - frame->floor[c], 1e-3f);
  const float normalized = (density - frame->floor[c]) / range + o;
  const float v = _midtone_gamma(frame->slope[c] * -(normalized - frame->pivot[c])
                                 + frame->curv[c] * normalized * normalized,
                                 frame->tune.midtone_gamma[c], frame->v_gamma[c]);
  const float D_print = _hd_curve(v, frame->a_sh_c[c], frame->a_hl_c[c], frame->d_min_eff, frame->d_max_eff);
  return frame->anchor_scale * _apply_bpc(_density_to_linear(D_print), frame->bpc_black);
}

// Per-channel offsets making `patch` (the module input, linear) print
// neutral at its current luminance. Each channel is solved through the real
// print curve, cast removal included, so the patch is gray after the knees
// too, not merely at equal normalized density. The luminance is Adobe RGB's,
// the space the print is handed on in (see _output_matrix()); NegPy anchors
// on red instead, which also moves brightness. FALSE when there is nothing
// to solve against yet.
static gboolean _solve_neutral(const dt_iop_filminversion_params_t *const p, const dt_aligned_pixel_t patch,
                               float neutral[4])
{
  if(!p->measured || _is_bw(p->mode)) return FALSE;
  if(!(patch[0] > 0.0f && patch[1] > 0.0f && patch[2] > 0.0f)) return FALSE;

  dt_iop_filminversion_data_t d = { .mode = p->mode, .measured = TRUE };
  _tuning_from_params(p, &d.tune);
  _measurement_from_params(p, &d.m);
  const dt_iop_filminversion_frame_t frame = _frame_from_measurement(&d.m, &d);

  float density[3], current[3];
  for(int c = 0; c < 3; c++)
  {
    density[c] = _input_density(patch[c], _is_positive(p->mode));
    current[c] = _print_channel(density[c], c, p->neutral[c], &frame);
  }
  const float target = HD_BOUNDS_LUMA_R * current[0] + HD_BOUNDS_LUMA_G * current[1] + HD_BOUNDS_LUMA_B * current[2];

  // the print rises monotonically with the offset (cast removal's curvature
  // is clamped to keep each channel monotonic), so bisect
  for(int c = 0; c < 3; c++)
  {
    // the range of the neutral correction slider
    float lo = -0.5f, hi = 0.5f;
    for(int i = 0; i < 40; i++)
    {
      const float mid = 0.5f * (lo + hi);
      if(_print_channel(density[c], c, mid, &frame) < target) lo = mid;
      else hi = mid;
    }
    neutral[c] = 0.5f * (lo + hi);
  }
  neutral[3] = 0.0f;
  return TRUE;
}

// Shows the stored measurement and neutral correction on their sliders after
// a picker or the automatic measurement wrote them to the params.
static void _sync_sliders(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const dt_iop_filminversion_params_t *p = self->params;
  if(!g) return;

  ++darktable.gui->reset;
  for(int c = 0; c < 3; c++)
  {
    dt_bauhaus_slider_set(g->floor[c], p->floor[c]);
    dt_bauhaus_slider_set(g->ceil[c], p->ceil[c]);
    dt_bauhaus_slider_set(g->neutral[c], p->neutral[c]);
  }
  dt_bauhaus_slider_set(g->anchor, p->anchor);
  --darktable.gui->reset;
}

// Measure area: stores the measurement of the drawn area. darktable calls
// this after each preview run that moved the picker, which is also the run
// _resolve_measurement() measured the area on.
// Neutral point: solves the correction for darktable's mean of the box.
void color_picker_apply(dt_iop_module_t *self, GtkWidget *picker,
                        dt_dev_pixelpipe_t *pipe)
{
  if(darktable.gui->reset) return;
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  dt_iop_filminversion_params_t *p = self->params;

  if(picker == g->skin_picker[0] || picker == g->skin_picker[1])
  {
    // the hue the picked area prints with, before the dye adjustment
    if(!p->measured || _is_bw(p->mode))
    {
      if(!p->measured) dt_control_log(_("film lab: the frame is not measured yet"));
      return;
    }
    dt_iop_filminversion_data_t d = { .mode = p->mode, .measured = TRUE };
    _tuning_from_params(p, &d.tune);
    _measurement_from_params(p, &d.m);
    for(int c = 0; c < 4; c++) d.neutral[c] = p->neutral[c];
    const dt_iop_filminversion_frame_t frame = _frame_from_measurement(&d.m, &d);
    dt_iop_gui_enter_critical_section(self);
    const gboolean have = g->skin_pick_valid && g->skin_pick_imgid == self->dev->image_storage.id;
    const float hue = g->skin_pick_hue, range = g->skin_pick_range, chroma = g->skin_pick_chroma;
    g->skin_pick_valid = FALSE;
    dt_iop_gui_leave_critical_section(self);
    if(have)
    {
      p->skin_hue = hue;
      p->skin_range = range;
      p->skin_chroma = chroma;
    }
    else
    {
      // no sample of the area (yet): the hue of its mean color
      float print[3];
      _print_before_crosstalk(self->picked_color, print, &d, &frame);
      p->skin_hue = _print_hue_degrees(print);
    }
    ++darktable.gui->reset;
    for(int k = 0; k < 2; k++)
    {
      dt_bauhaus_slider_set(g->skin_hue[k], p->skin_hue);
      dt_bauhaus_slider_set(g->skin_range[k], p->skin_range);
      dt_bauhaus_slider_set(g->skin_chroma[k], p->skin_chroma);
    }
    --darktable.gui->reset;
    dt_dev_add_history_item(darktable.develop, self, TRUE);
    return;
  }

  if(picker == g->neutral_picker)
  {
    float neutral[4];
    if(!_solve_neutral(p, self->picked_color, neutral))
    {
      if(!p->measured) dt_control_log(_("film lab: the frame is not measured yet"));
      return;
    }
    for(int c = 0; c < 4; c++) p->neutral[c] = neutral[c];
    dt_dev_add_history_item(darktable.develop, self, TRUE);
    _sync_sliders(self);
    return;
  }

  dt_iop_filminversion_measurement_t m;
  dt_iop_gui_enter_critical_section(self);
  const gboolean have = g->picked_valid && g->picked_imgid == self->dev->image_storage.id;
  if(have)
  {
    m = g->picked_m;
    memcpy(g->stored_box, g->picked_box, sizeof(g->stored_box));
  }
  g->picked_valid = FALSE;
  dt_iop_gui_leave_critical_section(self);
  if(!have) return;

  // a measured positive's picker only sets the exposure, see
  // _meter_positive(), and keeps the neutral correction
  if(_is_positive(p->mode) && p->measured)
    p->anchor = m.anchor;
  else
    _store_measurement(p, &m);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
  _sync_sliders(self);

  // the box stays for the next time: the picker shows it again then, so it
  // should also measure it right away
  dt_iop_color_picker_reuse_area(g->picker, darktable.lib->proxy.colorpicker.primary_sample->box);
}

// Stores the whole-frame measurement of an unmeasured instance, once, and
// the strongest colors when they are to be held.
static void _preview_pipe_finished_callback(gpointer instance, dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  dt_iop_filminversion_params_t *p = self->params;
  dt_develop_t *dev = self->dev;
  if(!g || !self->enabled) return;

  // darktable takes the box for measured when the mouse moved on during a
  // measurement: use the last one of the drawn box then
  if(self->request_color_pick != DT_REQUEST_COLORPICK_OFF
     && darktable.lib->proxy.colorpicker.picker_proxy
     && darktable.lib->proxy.colorpicker.picker_proxy->colorpick == g->picker)
  {
    dt_iop_gui_enter_critical_section(self);
    const gboolean newer = g->picked_valid
                           && memcmp(g->picked_box, g->stored_box, sizeof(g->stored_box));
    dt_iop_gui_leave_critical_section(self);
    if(newer)
    {
      color_picker_apply(self, g->picker, dev->preview_pipe);
      return;
    }
  }

  const gboolean hold = _holds_color(p) && !_hold_is_stored(p, &dev->image_storage);
  if(p->measured && !hold) return;

  // storing adds a history item, which would discard everything above an
  // earlier history step the user is looking at
  if(dev->history_end != g_list_length(dev->history)) return;

  dt_iop_filminversion_measurement_t m = { 0 };
  dt_iop_gui_enter_critical_section(self);
  const gboolean have = !p->measured && g->auto_valid && g->auto_imgid == dev->image_storage.id;
  if(have) m = g->auto_m;
  g->auto_valid = FALSE;
  const gboolean have_hold = hold && g->hold_valid && g->hold_imgid == dev->image_storage.id;
  if(have_hold)
  {
    memcpy(p->hold_colors, g->hold_colors, sizeof(p->hold_colors));
    p->hold_measured = TRUE;
    p->hold_image = _image_key(&dev->image_storage);
  }
  g->hold_valid = FALSE;
  dt_iop_gui_leave_critical_section(self);
  if(!have && !have_hold) return;

  if(have) _store_measurement(p, &m);
  dt_dev_add_history_item(dev, self, TRUE);
  _sync_sliders(self);
}

static GtkWidget *_new_slider(dt_iop_module_t *self,
                              const char *field,
                              const char *label,
                              const char *tooltip,
                              const int digits)
{
  // no soft range: the slider shows everything the setting can do
  GtkWidget *w = dt_bauhaus_slider_from_params(self, field);
  if(label) dt_bauhaus_widget_set_label(w, NULL, label);
  dt_bauhaus_slider_set_digits(w, digits);
  gtk_widget_set_tooltip_text(w, tooltip);
  return w;
}

// a negative factor makes bauhaus run the slider right to left, but neither
// direction change moves the stored position, which then reads back as the
// mirrored value: set the value again afterwards. Going back to a positive
// factor needs the linear curve put back by hand.
static void _set_layer_direction(GtkWidget *w, const gboolean reversed, const float value)
{
  dt_bauhaus_slider_set_factor(w, reversed ? -1.0f : 1.0f);
  if(!reversed) dt_bauhaus_slider_set_curve(w, NULL);
  dt_bauhaus_slider_set(w, value);
}

// the layer sliders show the same numbers whichever way they are labeled.
// As dye layers, more cyan is more density in red. As light, more red is
// less cyan, so every layer slider but contrast runs the other way round
static void _apply_layer_view(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  static const char *const heading[2][3] = {
    { N_("cyan layer"), N_("magenta layer"), N_("yellow layer") },
    { N_("red (cyan layer)"), N_("green (magenta layer)"), N_("blue (yellow layer)") } };
  const dt_iop_filminversion_params_t *const p = self->params;
  const int light = dt_bauhaus_combobox_get(g->layer_view) == 1;
  ++darktable.gui->reset;
  for(int c = 0; c < 3; c++)
  {
    gtk_label_set_text(GTK_LABEL(g->layer_heading[c]), _(heading[light][c]));
    gtk_label_set_text(GTK_LABEL(g->timing_heading[c]), _(heading[light][c]));
    gtk_label_set_text(GTK_LABEL(g->xt_heading[c]), _(heading[light][c]));
    _set_layer_direction(g->layer_density[c], light, p->layer_density[c]);
    _set_layer_direction(g->timing_shadows[c], light, p->timing_shadows[c]);
    _set_layer_direction(g->timing_midtones[c], light, p->timing_midtones[c]);
    _set_layer_direction(g->timing_highlights[c], light, p->timing_highlights[c]);
    _set_layer_direction(g->layer_toe[c], light, p->layer_toe[c]);
    _set_layer_direction(g->layer_shoulder[c], light, p->layer_shoulder[c]);
  }
  --darktable.gui->reset;
}

// the color and tone tabs each have a copy of this combobox, kept in step
static void _layer_view_changed(GtkWidget *w, dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const int view = dt_bauhaus_combobox_get(w);
  dt_conf_set_int("plugins/darkroom/filminversion/layer_view", view);
  ++darktable.gui->reset;
  dt_bauhaus_combobox_set(w == g->layer_view ? g->curve_view : g->layer_view, view);
  --darktable.gui->reset;
  _apply_layer_view(self);
}

static GtkWidget *_new_layer_view(dt_iop_module_t *self)
{
  GtkWidget *w = dt_bauhaus_combobox_new(self);
  dt_bauhaus_widget_set_label(w, NULL, N_("layers shown as"));
  dt_bauhaus_combobox_add(w, _("dye layers (CMY)"));
  dt_bauhaus_combobox_add(w, _("light (RGB)"));
  gtk_widget_set_tooltip_text(w, _("name the sliders after the dyes or the light they absorb.\n"
                                   "the values stay the same"));
  dt_gui_box_add(self->widget, w);
  return w;
}

// dt_gui_new_collapsible_section() packs the section at the end of its
// box, and a notebook page is as tall as the tallest page, so on a short
// tab the header would sit at the bottom with a gap above it: move it back
// into the flow, after what came before
static void _section_in_order(dt_gui_collapsible_section_t *cs)
{
  GtkWidget *parent = GTK_WIDGET(cs->parent);
  g_object_ref(cs->expander);
  gtk_container_remove(GTK_CONTAINER(parent), cs->expander);
  dt_gui_box_add(parent, cs->expander);
  g_object_unref(cs->expander);
}

// Measured dye crosstalk, from NegPy's print color tables (GPLv3): the
// "flat" 3x3 each table carries, fitted to the stock's colors in CIEDE2000,
// in the same density space as this print (Adobe RGB primaries). Only the
// off-diagonal shares, in the order of the xt_* params.
typedef struct dt_iop_filminversion_xt_reference_t
{
  const char *name;
  float xt[6]; // cyan->green, cyan->blue, magenta->red, magenta->blue, yellow->red, yellow->green
} dt_iop_filminversion_xt_reference_t;

static const dt_iop_filminversion_xt_reference_t _xt_references[] = {
  { N_("scanner: Fujifilm Frontier"), { 0.145f, -0.009f, 0.136f, 0.204f, 0.054f, -0.022f } },
  { N_("scanner: Pakon"), { 0.073f, -0.001f, 0.257f, 0.072f, -0.042f, 0.054f } },
  { N_("scanner: Nikon Scan (LS-5000)"), { 0.057f, -0.015f, 0.226f, 0.023f, 0.035f, -0.025f } },
  { N_("paper: Fujicolor Crystal Archive"), { 0.139f, 0.033f, 0.227f, 0.118f, -0.011f, 0.114f } },
  { N_("paper: Fujicolor Crystal Archive HD"), { 0.137f, 0.035f, 0.233f, 0.116f, -0.017f, 0.100f } },
  { N_("paper: Kodak Portra / Supra Endura"), { 0.166f, 0.040f, 0.180f, 0.110f, -0.041f, 0.079f } },
  { N_("paper: Kodak Endura Premier"), { 0.144f, 0.023f, 0.195f, 0.115f, -0.035f, 0.088f } },
  { N_("print film: Kodak Vision 2383"), { 0.146f, 0.059f, 0.246f, 0.140f, -0.019f, 0.079f } },
  { N_("print film: Kodak Vision 2393"), { 0.144f, 0.067f, 0.271f, 0.131f, -0.030f, 0.085f } },
};

// the menu's entries: no crosstalk, the measured sets, then custom values
#define XT_MENU_CUSTOM (1 + (int)G_N_ELEMENTS(_xt_references))

static void _xt_fields(dt_iop_filminversion_params_t *p, float *field[6])
{
  field[0] = &p->xt_cyan_green;   field[1] = &p->xt_cyan_blue;
  field[2] = &p->xt_magenta_red;  field[3] = &p->xt_magenta_blue;
  field[4] = &p->xt_yellow_red;   field[5] = &p->xt_yellow_green;
}

// the menu shows what the six sliders hold, nothing of its own is stored:
// a measured set they match (to the 3 digits shown), none, or custom values
static void _xt_menu_sync(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  float *field[6];
  _xt_fields(self->params, field);
  int entry = XT_MENU_CUSTOM;
  for(int k = 0; k <= (int)G_N_ELEMENTS(_xt_references) && entry == XT_MENU_CUSTOM; k++)
  {
    gboolean same = TRUE;
    for(int i = 0; i < 6; i++)
      same &= fabsf(*field[i] - (k ? _xt_references[k - 1].xt[i] : 0.0f)) < 5e-4f;
    if(same) entry = k;
  }
  ++darktable.gui->reset;
  dt_bauhaus_combobox_set(g->xt_reference, entry);
  --darktable.gui->reset;
}

// fills the six sliders with the chosen set, or zeros, as one history item;
// the strength stays, so sets can be compared at the same strength
static void _xt_reference_changed(GtkWidget *w, dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const int which = dt_bauhaus_combobox_get(w);
  if(which < 0 || which >= XT_MENU_CUSTOM)
  {
    // custom values is a state, not something to load
    _xt_menu_sync(self);
    return;
  }

  float *field[6];
  _xt_fields(self->params, field);
  ++darktable.gui->reset;
  for(int i = 0; i < 6; i++)
  {
    *field[i] = which ? _xt_references[which - 1].xt[i] : 0.0f;
    dt_bauhaus_slider_set(g->xt[i], *field[i]);
  }
  --darktable.gui->reset;
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

// The knee's reach is about 1/sharpness, so equal slider travel should
// change sharpness by equal ratios. bauhaus's log curve spans three decades
// of the range above its minimum instead, which would spend half the slider
// on 0.2 to 0.5. Normalized value <-> position over the 0.2 to 10 range.
#define FI_SHARPNESS_RATIO (10.0f / 0.2f)
static float _sharpness_curve(const float in, const dt_bauhaus_curve_t dir)
{
  if(dir == DT_BAUHAUS_SET)
    return logf(1.0f + in * (FI_SHARPNESS_RATIO - 1.0f)) / logf(FI_SHARPNESS_RATIO);
  else
    return (powf(FI_SHARPNESS_RATIO, in) - 1.0f) / (FI_SHARPNESS_RATIO - 1.0f);
}

// the slider holding each mask's button
static GtkWidget *_mask_quad(dt_iop_filminversion_gui_data_t *g, const int mask)
{
  return mask == FI_MASK_SKIN      ? g->skin_range[0]
         : mask == FI_MASK_SHADOWS ? g->tone_sat[0][0]
         : mask == FI_MASK_HIGHLIGHTS ? g->tone_sat[1][0]
                                      : NULL;
}

static void _set_mask(dt_iop_module_t *self, const int mask)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  dt_iop_gui_enter_critical_section(self);
  const int was = g->mask;
  g->mask = mask;
  dt_iop_gui_leave_critical_section(self);
  if(was == mask) return;
  // one mask at a time: the button of the one it replaces goes out
  DT_ENTER_GUI_UPDATE();
  for(int m = FI_MASK_SKIN; m <= FI_MASK_HIGHLIGHTS; m++)
    dt_bauhaus_widget_set_quad_active(_mask_quad(g, m), m == mask);
  dt_bauhaus_widget_set_quad_active(g->skin_range[1], mask == FI_MASK_SKIN);
  DT_LEAVE_GUI_UPDATE();
}

static void _mask_callback(GtkWidget *quad, dt_iop_module_t *self)
{
  DT_GUARD_GUI_UPDATE();
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const gboolean on = dt_bauhaus_widget_get_quad_active(quad);
  int mask = FI_MASK_NONE;
  for(int m = FI_MASK_SKIN; m <= FI_MASK_HIGHLIGHTS; m++)
    if(quad == _mask_quad(g, m)) mask = m;
  if(quad == g->skin_range[1]) mask = FI_MASK_SKIN;

  // the blending's own mask display would draw over it
  if(on && self->request_mask_display)
  {
    dt_control_log(_("cannot display masks when the blending mask is displayed"));
    DT_ENTER_GUI_UPDATE();
    dt_bauhaus_widget_set_quad_active(quad, FALSE);
    DT_LEAVE_GUI_UPDATE();
    return;
  }
  _set_mask(self, on ? mask : FI_MASK_NONE);

  if(on && self->off) gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(self->off), TRUE);
  if(on) dt_iop_request_focus(self);
  dt_iop_refresh_center(self);
}

// leaving the module stops the mask, as in darktable's other modules
void gui_focus(dt_iop_module_t *self, gboolean in)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  if(in || !g || g->mask == FI_MASK_NONE) return;
  _set_mask(self, FI_MASK_NONE);
  dt_iop_refresh_center(self);
}

// a rough screen color for a hue, for the hue sliders' gradient
static void _hue_display_color(const float hue, float rgb[3])
{
  float t[3];
  _tone_vector(hue, 0.2f, t);
  for(int c = 0; c < 3; c++)
    rgb[c] = powf(CLAMP(0.45f * powf(10.0f, -0.75f * t[c]), 0.0f, 1.0f), 1.0f / 2.2f);
}

// Toners to start from: the menu only sets the hue, see _toner_menu_sync().
// Oklab hues picked by eye from toned prints; the paper changes them too.
static const struct
{
  const char *name;
  float hue;
} _toners[] = {
  { N_("sepia"), 65.0f },    // warm brown, bleach and redevelop
  { N_("selenium"), 10.0f }, // red-brown to purple-brown
  { N_("copper"), 40.0f },   // red-brown to red
  { N_("gold"), 255.0f },    // blue-black
  { N_("blue"), 240.0f },    // iron blue
  { N_("green"), 140.0f },   // the usual green, after sepia and blue
  { N_("cream"), 95.0f },    // warm highlights
};
#define TONER_MENU_CUSTOM ((int)G_N_ELEMENTS(_toners))

// the menu names the toner whose hue the slider holds, or says it is a
// custom hue, so it never claims a toner the slider has left
static void _toner_menu_sync(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const dt_iop_filminversion_params_t *const p = self->params;
  const float hue[2] = { p->tone_hl_hue, p->tone_sh_hue };
  ++darktable.gui->reset;
  for(int k = 0; k < 2; k++)
  {
    int entry = TONER_MENU_CUSTOM;
    for(int i = 0; i < (int)G_N_ELEMENTS(_toners); i++)
      if(fabsf(hue[k] - _toners[i].hue) < 0.5f) entry = i;
    dt_bauhaus_combobox_set(g->toner_menu[k], entry);
  }
  --darktable.gui->reset;
}

static void _toner_menu_changed(GtkWidget *w, dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const int which = dt_bauhaus_combobox_get(w);
  if(which < 0 || which >= TONER_MENU_CUSTOM)
  {
    // a custom hue is a state, not something to load
    _toner_menu_sync(self);
    return;
  }
  dt_bauhaus_slider_set(w == g->toner_menu[0] ? g->toner_hue[0] : g->toner_hue[1], _toners[which].hue);
}

// Toned looks to start from, in the order of the fields in
// _tone_fields(): highlight hue and strength, shadow hue and strength,
// split point and softness, image tone, paper tint. The first four are
// darkroom toners and their usual pairings; the others follow historical
// processes: an albumen print gold-toned, a platinum print, a cyanotype,
// and the sepia then blue split.
static const struct
{
  const char *name;
  float v[8];
} _tone_looks[] = {
  { N_("sepia and selenium"), { 65.0f, 1.0f, 10.0f, 1.0f, 0.5f, 0.5f, 0.0f, 0.0f } },
  { N_("cream and green"), { 95.0f, 1.0f, 140.0f, 1.2f, 0.45f, 0.5f, 0.0f, 0.6f } },
  { N_("cream and magenta"), { 95.0f, 0.6f, 350.0f, 1.5f, 0.5f, 0.5f, 0.0f, 0.0f } },
  { N_("gold"), { 80.0f, 0.0f, 255.0f, 1.0f, 0.5f, 0.5f, -0.5f, 0.0f } },
  { N_("albumen"), { 85.0f, 1.2f, 345.0f, 1.0f, 0.5f, 0.6f, 0.0f, 0.9f } },
  { N_("platinum"), { 70.0f, 0.6f, 55.0f, 0.8f, 0.5f, 0.8f, 0.4f, 0.4f } },
  { N_("cyanotype"), { 235.0f, 1.4f, 235.0f, 1.6f, 0.5f, 0.5f, 0.0f, 0.0f } },
  { N_("sepia and blue"), { 65.0f, 1.0f, 240.0f, 1.5f, 0.45f, 0.5f, 0.0f, 0.0f } },
};
#define TONE_LOOK_CUSTOM (1 + (int)G_N_ELEMENTS(_tone_looks))

static void _tone_fields(dt_iop_filminversion_params_t *p, float *field[8])
{
  field[0] = &p->tone_hl_hue;
  field[1] = &p->tone_hl_amount;
  field[2] = &p->tone_sh_hue;
  field[3] = &p->tone_sh_amount;
  field[4] = &p->tone_split;
  field[5] = &p->tone_softness;
  field[6] = &p->image_tone;
  field[7] = &p->paper_tint;
}

// the look menu shows "no toning" while nothing tones, a look while the
// sliders hold it, and "custom values" otherwise, as the crosstalk menu
static void _tone_look_sync(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  dt_iop_filminversion_params_t *p = self->params;
  float *field[8];
  _tone_fields(p, field);
  int entry = TONE_LOOK_CUSTOM;
  if(*field[1] == 0.0f && *field[3] == 0.0f && *field[6] == 0.0f && *field[7] == 0.0f)
    entry = 0;
  for(int k = 0; k < (int)G_N_ELEMENTS(_tone_looks) && entry == TONE_LOOK_CUSTOM; k++)
  {
    gboolean same = TRUE;
    for(int i = 0; i < 8; i++)
    {
      // a hue whose toner is off does not count
      if((i == 0 && *field[1] == 0.0f && _tone_looks[k].v[1] == 0.0f)
         || (i == 2 && *field[3] == 0.0f && _tone_looks[k].v[3] == 0.0f))
        continue;
      same &= fabsf(*field[i] - _tone_looks[k].v[i]) < 5e-4f * (i == 0 || i == 2 ? 1000.0f : 1.0f);
    }
    if(same) entry = k + 1;
  }
  ++darktable.gui->reset;
  dt_bauhaus_combobox_set(g->tone_look, entry);
  --darktable.gui->reset;
}

static void _toning_sensitivity(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const dt_iop_filminversion_params_t *const p = self->params;
  for(int k = 0; k < 2; k++)
  {
    const gboolean on = (k ? p->tone_sh_amount : p->tone_hl_amount) > 0.0f;
    gtk_widget_set_sensitive(g->toner_menu[k], on);
    gtk_widget_set_sensitive(g->toner_hue[k], on);
  }
  const gboolean any = p->tone_hl_amount > 0.0f || p->tone_sh_amount > 0.0f;
  gtk_widget_set_sensitive(g->tone_split, any);
  gtk_widget_set_sensitive(g->tone_softness, any);
}

// fills the toning sliders with the chosen look, or clears them, as one
// history item
static void _tone_look_changed(GtkWidget *w, dt_iop_module_t *self)
{
  if(darktable.gui->reset) return;
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const int which = dt_bauhaus_combobox_get(w);
  if(which < 0 || which >= TONE_LOOK_CUSTOM)
  {
    // custom values is a state, not something to load
    _tone_look_sync(self);
    return;
  }
  dt_iop_filminversion_params_t *p = self->params;
  float *field[8];
  _tone_fields(p, field);
  GtkWidget *const slider[8] = { g->toner_hue[0], g->toner_amount[0], g->toner_hue[1], g->toner_amount[1],
                                 g->tone_split, g->tone_softness, g->image_tone, g->paper_tint };
  float *def[8];
  _tone_fields(self->default_params, def);
  ++darktable.gui->reset;
  for(int i = 0; i < 8; i++)
  {
    *field[i] = which ? _tone_looks[which - 1].v[i] : *def[i];
    dt_bauhaus_slider_set(slider[i], *field[i]);
  }
  --darktable.gui->reset;
  _toner_menu_sync(self);
  _toning_sensitivity(self);
  dt_dev_add_history_item(darktable.develop, self, TRUE);
}

// what counts as skin. k is the place: 0 the color tab, 1 the crosstalk
static void _add_skin_sliders(dt_iop_module_t *self, const int k)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  g->skin_hue[k] = _new_slider(self, "skin_hue", N_("skin hue"),
                               _("hue of the skin. pick it from a face"), 0);
  dt_bauhaus_slider_set_format(g->skin_hue[k], "°");
  g->skin_picker[k] = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, g->skin_hue[k]);
  g->skin_range[k] = _new_slider(self, "skin_range", N_("skin range"),
                                 _("how many hues around the skin hue count as skin"), 0);
  dt_bauhaus_slider_set_format(g->skin_range[k], "°");
  // in the slider's own button, as color equalizer shows its masks
  dt_bauhaus_widget_set_quad(g->skin_range[k], self, dtgtk_cairo_paint_showmask, TRUE, _mask_callback,
                             _("show what counts as skin"));
  g->skin_chroma[k] = _new_slider(self, "skin_chroma", N_("skin saturation limit"),
                                  _("colors stronger than this don't count as skin"), 0);
  // shown as Oklab chroma x 100
  dt_bauhaus_slider_set_factor(g->skin_chroma[k], 100.0f);
}

void gui_init(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = IOP_GUI_ALLOC(filminversion);
  GtkWidget *main_box = dt_gui_vbox();

  static dt_action_def_t notebook_def = { };
  g->notebook = dt_ui_notebook_new(&notebook_def);
  dt_action_define_iop(self, NULL, N_("page"), GTK_WIDGET(g->notebook), &notebook_def);
  dt_gui_box_add(main_box, GTK_WIDGET(g->notebook));

  static const char *const idx[3] = { "[0]", "[1]", "[2]" };

  // ----- base: what the negative is -----

  self->widget = dt_ui_notebook_page(g->notebook, N_("base"),
                                     _("film measurement and color balance"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "measurement")));
  g->mode = dt_bauhaus_combobox_from_params(self, "mode");
  gtk_widget_set_tooltip_text(g->mode, _("type of film or image.\n"
                                         "switching between negative and positive measures again"));

  GtkWidget *area_label = dt_ui_label_new(_("measure area"));
  gtk_widget_set_hexpand(area_label, TRUE);
  // no default area: it would cover nearly the whole image, surround and all
  g->picker = dt_color_picker_new(self, DT_COLOR_PICKER_AREA | DT_COLOR_PICKER_DEFERRED_AREA, NULL);
  gtk_widget_set_tooltip_text(g->picker, _("measure the film in the drawn area, without its border.\n"
                                           "on positives, sets only the exposure"));
  dt_action_define_iop(self, N_("pickers"), N_("mask neutralize"), g->picker, &dt_action_def_toggle);
  dt_gui_box_add(self->widget, dt_gui_hbox(area_label, g->picker));

  GtkWidget *neutral_label = dt_ui_label_new(_("neutral point"));
  gtk_widget_set_hexpand(neutral_label, TRUE);
  g->neutral_picker = dt_color_picker_new(self, DT_COLOR_PICKER_AREA, NULL);
  gtk_widget_set_tooltip_text(g->neutral_picker, _("draw over something that should be neutral gray"));
  dt_action_define_iop(self, N_("pickers"), N_("neutral point"), g->neutral_picker, &dt_action_def_toggle);
  g->neutral_row = dt_gui_hbox(neutral_label, g->neutral_picker);
  dt_gui_box_add(self->widget, g->neutral_row);

  // the measured values show what the automatic measurement found: edit
  // them to correct it by hand
  static const char *const floor_label[3] = { N_("film base density red"), N_("film base density green"),
                                              N_("film base density blue") };
  static const char *const ceil_label[3] = { N_("maximum density red"), N_("maximum density green"),
                                             N_("maximum density blue") };

  // a positive has no film base, and its range is one for all channels
  GtkWidget *const measure_page = self->widget;
  g->range_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(measure_page, g->range_box);
  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "film base (mask)")));
  for(int c = 0; c < 3; c++)
  {
    char field[16];
    snprintf(field, sizeof(field), "floor%s", idx[c]);
    g->floor[c] = _new_slider(self, field, floor_label[c],
                              _("measured density of the clear film in this channel"), 3);
  }

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "density range")));
  for(int c = 0; c < 3; c++)
  {
    char field[16];
    snprintf(field, sizeof(field), "ceil%s", idx[c]);
    g->ceil[c] = _new_slider(self, field, ceil_label[c],
                             _("measured maximum density in this channel"), 3);
  }
  self->widget = measure_page;

  // the anchor and print density both move the print's brightness; the
  // anchor is part of the measurement, so it stays here with the others
  g->anchor = _new_slider(self, "anchor", N_("exposure anchor"),
                          _("the measured tone that prints as middle gray.\n"
                            "for brightness, use print density instead"), 3);

  // set by the neutral point picker, or by hand; there is nothing to balance in B&W
  GtkWidget *base_page = self->widget;
  g->balance_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(base_page, g->balance_box);
  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "color balance")));
  g->cast_removal = _new_slider(self, "cast_removal", N_("cast removal"),
                                _("removes color casts that differ between shadows and highlights"), 2);
  static const char *const neutral_label_text[3] = { N_("neutral correction red"), N_("neutral correction green"),
                                                     N_("neutral correction blue") };
  for(int c = 0; c < 3; c++)
  {
    char field[24];
    snprintf(field, sizeof(field), "neutral%s", idx[c]);
    g->neutral[c] = _new_slider(self, field, neutral_label_text[c],
                                _("set by the neutral point picker, or by hand"), 3);
  }

  // ----- tone: the paper's curve -----

  self->widget = dt_ui_notebook_page(g->notebook, N_("tone"),
                                     _("exposure, contrast and paper curve"));

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "exposure and contrast")));
  g->density = _new_slider(self, "density", N_("print density"),
                           _("higher prints darker, lower brighter"), 2);
  g->grade = _new_slider(self, "grade", N_("paper grade"),
                         _("lower is more contrast, higher is less"), 1);
  g->midtone_gamma = _new_slider(self, "midtone_gamma", N_("midtone contrast"),
                                 _("contrast of the midtones only.\n"
                                   "white and black stay where they are"), 2);

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "paper")));
  g->paper_white = _new_slider(self, "paper_white", N_("paper white density"),
                               _("the brightest the paper gets. higher is duller"), 3);
  g->paper_white_at_one = dt_bauhaus_toggle_from_params(self, "paper_white_at_one");
  gtk_widget_set_tooltip_text(g->paper_white_at_one,
                              _("show paper white as full white on the screen"));
  g->paper_black = _new_slider(self, "paper_black", N_("paper black density"),
                               _("the darkest the paper gets. lower lifts the blacks"), 2);
  g->toe_sharpness = _new_slider(self, "toe_sharpness", N_("toe sharpness"),
                                 _("how suddenly shadows turn black.\n"
                                   "lower is a longer, softer roll-off"), 2);
  g->shoulder_sharpness = _new_slider(self, "shoulder_sharpness", N_("shoulder sharpness"),
                                      _("how suddenly highlights turn white.\n"
                                        "lower is a longer, softer roll-off"), 2);
  // linear wheel steps on the ratio curve: fine enough at the soft end
  dt_bauhaus_slider_set_curve(g->toe_sharpness, _sharpness_curve);
  dt_bauhaus_slider_set_curve(g->shoulder_sharpness, _sharpness_curve);
  dt_bauhaus_slider_set_step(g->toe_sharpness, 0.05f);
  dt_bauhaus_slider_set_step(g->shoulder_sharpness, 0.05f);

  // per-layer trims, folded away by default to keep the tab short; the
  // section is one widget, so B&W can hide it in one go
  dt_gui_new_collapsible_section(&g->curves_section, "plugins/darkroom/filminversion/expand_layer_curves",
                                 C_("section", "layer curves"), GTK_BOX(self->widget), DT_ACTION(self));
  _section_in_order(&g->curves_section);
  g->layer_curves = g->curves_section.expander;
  self->widget = GTK_WIDGET(g->curves_section.container);
  g->bypass_layer_curves = dt_bauhaus_toggle_from_params(self, "bypass_layer_curves");
  gtk_widget_set_tooltip_text(g->bypass_layer_curves,
                              _("turn the layer curves off to compare"));
  g->curve_view = _new_layer_view(self);
  GtkWidget *curves_container = self->widget;
  g->curves_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(curves_container, g->curves_box);
  // grouped by layer; the headings follow the layer view, the slider labels
  // stay the same. The dye names are the shortcut sections
  static const char *const layer_section[3] = { N_("cyan layer"), N_("magenta layer"), N_("yellow layer") };
  for(int c = 0; c < 3; c++)
  {
    char field[24];
    g->layer_heading[c] = dt_ui_section_label_new(_(layer_section[c]));
    dt_gui_box_add(self->widget, g->layer_heading[c]);

    snprintf(field, sizeof(field), "layer_contrast%s", idx[c]);
    g->layer_contrast[c] = _new_slider(self, field, NULL,
                                       _("contrast of this layer.\n"
                                         "tints shadows and highlights in opposite colors"), 2);
    dt_bauhaus_widget_set_label(g->layer_contrast[c], layer_section[c], N_("contrast"));

    snprintf(field, sizeof(field), "layer_midtones%s", idx[c]);
    g->layer_midtones[c] = _new_slider(self, field, NULL,
                                       _("midtone contrast of this layer, on top of the overall one"), 2);
    dt_bauhaus_widget_set_label(g->layer_midtones[c], layer_section[c], N_("midtone contrast"));

    snprintf(field, sizeof(field), "layer_toe%s", idx[c]);
    g->layer_toe[c] = _new_slider(self, field, NULL,
                                  _("higher adds this dye to the deep shadows, lower removes it"), 2);
    dt_bauhaus_widget_set_label(g->layer_toe[c], layer_section[c], N_("toe"));

    snprintf(field, sizeof(field), "layer_shoulder%s", idx[c]);
    g->layer_shoulder[c] = _new_slider(self, field, NULL,
                                       _("higher adds this dye to the bright highlights, lower removes it"), 2);
    dt_bauhaus_widget_set_label(g->layer_shoulder[c], layer_section[c], N_("shoulder"));
  }

  // ----- color: balance and dyes -----

  g->color_page = self->widget = dt_ui_notebook_page(g->notebook, N_("color"),
                                                     _("saturation and color timing"));


  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "saturation")));
  g->dye_separation = _new_slider(self, "dye_separation", N_("subtractive saturation"),
                                  _("makes colors deeper and darker. 1 is unchanged"), 2);
  g->separation_damping = _new_slider(self, "separation_damping", N_("saturation damping"),
                                      _("less saturation for colors that are already strong"), 2);
  g->sat_negative = dt_bauhaus_toggle_from_params(self, "sat_negative");
  gtk_widget_set_tooltip_text(g->sat_negative,
                              _("saturates before the paper curve.\n"
                                "gentler near white and black"));
  g->sat_hold = dt_bauhaus_toggle_from_params(self, "sat_hold");
  gtk_widget_set_tooltip_text(g->sat_hold,
                              _("keeps strong colors from turning into flat patches.\n"
                                "toggle it again if the image before this module changes"));

  GtkWidget *const color_box = self->widget;

  // what holds the saturation back on skin and blues, folded away by
  // default like the other per-color groups
  dt_gui_new_collapsible_section(&g->protect_section, "plugins/darkroom/filminversion/expand_saturation_protection",
                                 C_("section", "saturation protection"), GTK_BOX(color_box), DT_ACTION(self));
  _section_in_order(&g->protect_section);
  self->widget = GTK_WIDGET(g->protect_section.container);
  g->blue_protect = _new_slider(self, "blue_protect", N_("blue protection"),
                                _("less saturation for blues and violets.\n"
                                  "above 100% they lose some of their own"), 0);
  dt_bauhaus_slider_set_format(g->blue_protect, "%");
  dt_bauhaus_slider_set_digits(g->blue_protect, 0);
  g->blue_hue = _new_slider(self, "blue_hue", N_("blue hue"),
                            _("lower protects more cyan, higher more violet"), 0);
  dt_bauhaus_slider_set_format(g->blue_hue, "°");
  g->blue_range = _new_slider(self, "blue_range", N_("blue range"),
                              _("how many hues around blue are protected"), 0);
  dt_bauhaus_slider_set_format(g->blue_range, "%");
  dt_bauhaus_slider_set_digits(g->blue_range, 0);
  g->skin_protect = _new_slider(self, "skin_protect", N_("skin protection"),
                                _("less saturation for skin"), 0);
  dt_bauhaus_slider_set_format(g->skin_protect, "%");
  dt_bauhaus_slider_set_digits(g->skin_protect, 0);
  _add_skin_sliders(self, 0);
  g->protect_smooth = _new_slider(self, "protect_smooth", N_("protection smoothing"),
                                  _("smooths the protected areas so that grain doesn't show in them.\n"
                                    "the image isn't blurred"), 3);
  dt_bauhaus_slider_set_format(g->protect_smooth, "%");
  self->widget = color_box;

  // what squeezes strong colors before the paper's curve
  dt_gui_new_collapsible_section(&g->compress_section, "plugins/darkroom/filminversion/expand_color_compression",
                                 C_("section", "color compression"), GTK_BOX(color_box), DT_ACTION(self));
  _section_in_order(&g->compress_section);
  self->widget = GTK_WIDGET(g->compress_section.container);
  g->color_compression = _new_slider(self, "color_compression", N_("strength"),
                                     _("brings back detail in colors that are too strong for the paper.\n"
                                       "works before the paper curve"), 0);
  g->compression_softness = _new_slider(self, "compression_softness", NULL,
                                        _("low only touches the strongest colors, high reaches weaker ones too"), 0);
  g->compression_brightness = _new_slider(self, "compression_brightness", NULL,
                                          _("lower makes the compressed colors deeper, higher makes them lighter"), 0);
  GtkWidget *const percent[] = { g->color_compression, g->compression_softness, g->compression_brightness };
  for(int i = 0; i < G_N_ELEMENTS(percent); i++)
  {
    dt_bauhaus_slider_set_format(percent[i], "%");
    dt_bauhaus_slider_set_digits(percent[i], 0);
  }
  self->widget = color_box;

  // the print's color character: its palette and how the color is spread
  // over the tones. Folded away by default like the other groups, after
  // the protection, which holds back neither
  dt_gui_new_collapsible_section(&g->chrome_section, "plugins/darkroom/filminversion/expand_chrome",
                                 C_("section", "chrome"), GTK_BOX(color_box), DT_ACTION(self));
  _section_in_order(&g->chrome_section);
  self->widget = GTK_WIDGET(g->chrome_section.container);
  g->bypass_chrome = dt_bauhaus_toggle_from_params(self, "bypass_chrome");
  gtk_widget_set_tooltip_text(g->bypass_chrome, _("turn this section off to compare"));
  GtkWidget *const chrome_container = self->widget;
  g->chrome_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(chrome_container, g->chrome_box);
  g->simplify = _new_slider(self, "simplify", N_("color simplification"),
                            _("pulls colors toward six basic hues"), 0);
  dt_bauhaus_slider_set_format(g->simplify, "%");
  dt_bauhaus_slider_set_digits(g->simplify, 0);
  g->palette_shift = _new_slider(self, "palette_shift", N_("chrome palette"),
                                 _("slide film colors: orange reds, golden yellows, deep blues"), 0);
  dt_bauhaus_slider_set_format(g->palette_shift, "%");
  dt_bauhaus_slider_set_digits(g->palette_shift, 0);
  static const char *const end_field[2][3] = {
    { "sat_shadow", "sat_shadow_reach", "sat_shadow_falloff" },
    { "sat_highlight", "sat_highlight_reach", "sat_highlight_falloff" },
  };
  static const char *const end_tooltip[2][3] = {
    { N_("removes color from the shadows"),
      N_("how far up from black it reaches"),
      N_("lower affects the whole range evenly,\n"
         "higher mostly the darkest tones") },
    { N_("removes color from the highlights"),
      N_("how far down from white it reaches"),
      N_("lower affects the whole range evenly,\n"
         "higher mostly the brightest tones") },
  };
  for(int e = 0; e < 2; e++)
    for(int i = 0; i < 3; i++)
    {
      GtkWidget *const w = _new_slider(self, end_field[e][i], NULL, _(end_tooltip[e][i]), 0);
      dt_bauhaus_slider_set_format(w, "%");
      dt_bauhaus_slider_set_digits(w, 0);
      g->tone_sat[e][i] = w;
    }
  dt_bauhaus_widget_set_quad(g->tone_sat[0][0], self, dtgtk_cairo_paint_showmask, TRUE, _mask_callback,
                             _("show the affected shadows"));
  dt_bauhaus_widget_set_quad(g->tone_sat[1][0], self, dtgtk_cairo_paint_showmask, TRUE, _mask_callback,
                             _("show the affected highlights"));
  self->widget = color_box;


  // grouped by layer like the layer curves; the overall density is applied
  // after the print curve, the three tone zones before it. Folded away by
  // default, like the layer curves
  dt_gui_new_collapsible_section(&g->timing_section, "plugins/darkroom/filminversion/expand_color_timing",
                                 C_("section", "color timing"), GTK_BOX(self->widget), DT_ACTION(self));
  _section_in_order(&g->timing_section);
  self->widget = GTK_WIDGET(g->timing_section.container);
  g->bypass_timing = dt_bauhaus_toggle_from_params(self, "bypass_timing");
  gtk_widget_set_tooltip_text(g->bypass_timing, _("turn color timing off to compare"));
  g->layer_view = _new_layer_view(self);
  GtkWidget *timing_container = self->widget;
  g->timing_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(timing_container, g->timing_box);
  static const char *const timing_section[3] = { N_("cyan layer"), N_("magenta layer"), N_("yellow layer") };
  for(int c = 0; c < 3; c++)
  {
    char field[32];
    g->timing_heading[c] = dt_ui_section_label_new(_(timing_section[c]));
    dt_gui_box_add(self->widget, g->timing_heading[c]);

    snprintf(field, sizeof(field), "layer_density%s", idx[c]);
    g->layer_density[c] = _new_slider(self, field, NULL,
                                      _("adds this dye to the whole print, white included"), 3);
    dt_bauhaus_widget_set_label(g->layer_density[c], timing_section[c], N_("overall"));

    snprintf(field, sizeof(field), "timing_shadows%s", idx[c]);
    g->timing_shadows[c] = _new_slider(self, field, NULL,
                                       _("more or less of this dye in the shadows"), 3);
    dt_bauhaus_widget_set_label(g->timing_shadows[c], timing_section[c], N_("shadows"));

    snprintf(field, sizeof(field), "timing_midtones%s", idx[c]);
    g->timing_midtones[c] = _new_slider(self, field, NULL,
                                        _("more or less of this dye in the midtones"), 3);
    dt_bauhaus_widget_set_label(g->timing_midtones[c], timing_section[c], N_("midtones"));

    snprintf(field, sizeof(field), "timing_highlights%s", idx[c]);
    g->timing_highlights[c] = _new_slider(self, field, NULL,
                                          _("more or less of this dye in the highlights"), 3);
    dt_bauhaus_widget_set_label(g->timing_highlights[c], timing_section[c], N_("highlights"));
  }

  // ----- development: the edge effect, and what each dye also absorbs -----

  g->xt_page = self->widget = dt_ui_notebook_page(g->notebook, N_("development"),
                                                  _("sharpening and dye crosstalk"));
  GtkWidget *const dev_page = self->widget;
  dt_gui_box_add(dev_page, dt_ui_section_label_new(C_("section", "edge effect")));
  g->edge_amount = _new_slider(self, "edge_amount", N_("edge sharpening"),
                               _("sharpens brightness only, before the paper curve.\n"
                                 "judge it at 100% zoom"), 0);
  dt_bauhaus_slider_set_format(g->edge_amount, "%");
  dt_bauhaus_slider_set_digits(g->edge_amount, 0);
  g->edge_radius = _new_slider(self, "edge_radius", N_("edge radius"),
                               _("width of the sharpened edges, in pixels of the full image"), 2);
  dt_bauhaus_slider_set_format(g->edge_radius, " px");
  g->edge_threshold = _new_slider(self, "edge_threshold", N_("edge threshold"),
                                  _("higher leaves grain and noise unsharpened"), 0);
  dt_bauhaus_slider_set_format(g->edge_threshold, "%");
  dt_bauhaus_slider_set_digits(g->edge_threshold, 1);
  g->edge_halo = _new_slider(self, "edge_halo", N_("halo limit"),
                             _("higher keeps bright and dark outlines down"), 0);
  dt_bauhaus_slider_set_format(g->edge_halo, "%");
  dt_bauhaus_slider_set_digits(g->edge_halo, 0);

  // the crosstalk, for color only
  g->xt_part = self->widget = dt_gui_vbox();
  dt_gui_box_add(dev_page, g->xt_part);
  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "dye crosstalk")));
  g->bypass_crosstalk = dt_bauhaus_toggle_from_params(self, "bypass_crosstalk");
  gtk_widget_set_tooltip_text(g->bypass_crosstalk, _("turn crosstalk off to compare"));

  GtkWidget *const xt_part = self->widget;
  g->xt_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(xt_part, g->xt_box);

  g->xt_reference = dt_bauhaus_combobox_new(self);
  // the label shows only as the open menu's heading and names the shortcut;
  // the entries say what the sliders hold, see _xt_menu_sync()
  dt_bauhaus_widget_set_label(g->xt_reference, NULL, N_("measured sets"));
  dt_bauhaus_widget_hide_label(g->xt_reference);
  dt_bauhaus_combobox_set_selected_text_align(g->xt_reference, DT_BAUHAUS_COMBOBOX_ALIGN_LEFT);
  dt_bauhaus_combobox_add(g->xt_reference, _("no crosstalk"));
  for(int i = 0; i < (int)G_N_ELEMENTS(_xt_references); i++)
    dt_bauhaus_combobox_add(g->xt_reference, _(_xt_references[i].name));
  dt_bauhaus_combobox_add(g->xt_reference, _("custom values"));
  gtk_widget_set_tooltip_text(g->xt_reference,
                              _("load the crosstalk of a real scanner, paper or print film"));
  dt_gui_box_add(self->widget, g->xt_reference);
  g_signal_connect(G_OBJECT(g->xt_reference), "value-changed", G_CALLBACK(_xt_reference_changed), self);

  g->xt_strength = _new_slider(self, "xt_strength", N_("crosstalk strength"),
                               _("scales the six values below"), 0);
  dt_bauhaus_slider_set_format(g->xt_strength, "%");
  dt_bauhaus_slider_set_digits(g->xt_strength, 0);

  static const char *const xt_field[6] = { "xt_cyan_green", "xt_cyan_blue", "xt_magenta_red",
                                           "xt_magenta_blue", "xt_yellow_red", "xt_yellow_green" };
  static const char *const xt_label[6] = { N_("also absorbs green"), N_("also absorbs blue"),
                                           N_("also absorbs red"), N_("also absorbs blue"),
                                           N_("also absorbs red"), N_("also absorbs green") };
  // effects measured on typical print colors at +0.2 (Oklab hue and chroma);
  // each also mutes colors overall, as crosstalk does on real paper
  static const char *const xt_tooltip[6] = {
    N_("higher makes cyans bluer, reds and skin yellower"),
    N_("higher makes cyans greener, reds and skin redder"),
    N_("higher makes magentas bluer, skin and oranges yellower"),
    N_("higher makes violets and magentas redder"),
    N_("higher makes yellows greener, oranges and skin yellower"),
    N_("higher makes yellows more orange, blues more cyan"),
  };
  static const char *const xt_section[3] = { N_("cyan layer"), N_("magenta layer"), N_("yellow layer") };
  for(int c = 0; c < 3; c++)
  {
    g->xt_heading[c] = dt_ui_section_label_new(_(xt_section[c]));
    dt_gui_box_add(self->widget, g->xt_heading[c]);
    for(int k = 0; k < 2; k++)
    {
      const int i = 2 * c + k;
      g->xt[i] = _new_slider(self, xt_field[i], NULL, _(xt_tooltip[i]), 3);
      dt_bauhaus_widget_set_label(g->xt[i], xt_section[c], xt_label[i]);
    }
  }

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "skin")));
  g->xt_skin = _new_slider(self, "xt_skin", N_("spare skin"),
                           _("leaves skin out of the crosstalk"), 0);
  dt_bauhaus_slider_set_format(g->xt_skin, "%");
  dt_bauhaus_slider_set_digits(g->xt_skin, 0);
  GtkWidget *const xt_box = self->widget;
  g->xt_skin_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(xt_box, g->xt_skin_box);
  _add_skin_sliders(self, 1);
  self->widget = xt_box;

  g->toning_page = self->widget = dt_ui_notebook_page(g->notebook, N_("toning"),
                                                      _("toning for black & white prints"));
  g->bypass_toning = dt_bauhaus_toggle_from_params(self, "bypass_toning");
  gtk_widget_set_tooltip_text(g->bypass_toning, _("turn toning off to compare"));
  GtkWidget *const toning_page = self->widget;
  g->tone_box = self->widget = dt_gui_vbox();
  dt_gui_box_add(toning_page, g->tone_box);

  g->tone_look = dt_bauhaus_combobox_new(self);
  // the label shows only as the open menu's heading and names the shortcut;
  // the entries say what the sliders hold, see _tone_look_sync()
  dt_bauhaus_widget_set_label(g->tone_look, NULL, N_("toned looks"));
  dt_bauhaus_widget_hide_label(g->tone_look);
  dt_bauhaus_combobox_set_selected_text_align(g->tone_look, DT_BAUHAUS_COMBOBOX_ALIGN_LEFT);
  dt_bauhaus_combobox_add(g->tone_look, _("no toning"));
  for(int i = 0; i < (int)G_N_ELEMENTS(_tone_looks); i++)
    dt_bauhaus_combobox_add(g->tone_look, _(_tone_looks[i].name));
  dt_bauhaus_combobox_add(g->tone_look, _("custom values"));
  gtk_widget_set_tooltip_text(g->tone_look,
                              _("load a toned look"));
  dt_gui_box_add(self->widget, g->tone_look);
  g_signal_connect(G_OBJECT(g->tone_look), "value-changed", G_CALLBACK(_tone_look_changed), self);
  static const char *const toner_section[2] = { N_("highlight toner"), N_("shadow toner") };
  static const char *const toner_hue_field[2] = { "tone_hl_hue", "tone_sh_hue" };
  static const char *const toner_amount_field[2] = { "tone_hl_amount", "tone_sh_amount" };
  static const char *const toner_amount_tooltip[2] = {
    N_("colors the light end of the print"),
    N_("colors the dark end of the print"),
  };
  for(int k = 0; k < 2; k++)
  {
    dt_gui_box_add(self->widget, dt_ui_section_label_new(_(toner_section[k])));
    g->toner_menu[k] = dt_bauhaus_combobox_new(self);
    dt_bauhaus_widget_set_label(g->toner_menu[k], toner_section[k], N_("toner"));
    for(int i = 0; i < (int)G_N_ELEMENTS(_toners); i++)
      dt_bauhaus_combobox_add(g->toner_menu[k], _(_toners[i].name));
    dt_bauhaus_combobox_add(g->toner_menu[k], _("custom hue"));
    gtk_widget_set_tooltip_text(g->toner_menu[k], _("start from the color of a real toner"));
    dt_gui_box_add(self->widget, g->toner_menu[k]);
    g_signal_connect(G_OBJECT(g->toner_menu[k]), "value-changed", G_CALLBACK(_toner_menu_changed), self);

    g->toner_hue[k] = _new_slider(self, toner_hue_field[k], NULL,
                                  _("the toner's color, as a hue"), 0);
    dt_bauhaus_widget_set_label(g->toner_hue[k], toner_section[k], N_("hue"));
    dt_bauhaus_slider_set_format(g->toner_hue[k], "°");
    for(int i = 0; i <= 12; i++)
    {
      float rgb[3];
      _hue_display_color(30.0f * i, rgb);
      dt_bauhaus_slider_set_stop(g->toner_hue[k], i / 12.0f, rgb[0], rgb[1], rgb[2]);
    }
    g->toner_amount[k] = _new_slider(self, toner_amount_field[k], NULL, _(toner_amount_tooltip[k]), 0);
    dt_bauhaus_widget_set_label(g->toner_amount[k], toner_section[k], N_("strength"));
    dt_bauhaus_slider_set_format(g->toner_amount[k], "%");
    dt_bauhaus_slider_set_digits(g->toner_amount[k], 0);
  }

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "split")));
  g->tone_split = _new_slider(self, "tone_split", N_("split point"),
                              _("where the highlight toner hands over to the shadow toner"), 0);
  dt_bauhaus_slider_set_format(g->tone_split, "%");
  dt_bauhaus_slider_set_digits(g->tone_split, 0);
  g->tone_softness = _new_slider(self, "tone_softness", N_("split softness"),
                                 _("how gradually the toners blend"), 0);
  dt_bauhaus_slider_set_format(g->tone_softness, "%");
  dt_bauhaus_slider_set_digits(g->tone_softness, 0);

  dt_gui_box_add(self->widget, dt_ui_section_label_new(C_("section", "paper")));
  g->image_tone = _new_slider(self, "image_tone", N_("image tone"),
                              _("lower is cooler, higher is warmer"), 0);
  dt_bauhaus_slider_set_format(g->image_tone, "%");
  dt_bauhaus_slider_set_digits(g->image_tone, 0);
  g->paper_tint = _new_slider(self, "paper_tint", N_("paper tint"),
                              _("lower is bluish white, higher is cream"), 0);
  dt_bauhaus_slider_set_format(g->paper_tint, "%");
  dt_bauhaus_slider_set_digits(g->paper_tint, 0);

  self->widget = main_box;

  const int view = dt_conf_get_int("plugins/darkroom/filminversion/layer_view") == 1 ? 1 : 0;
  dt_bauhaus_combobox_set(g->layer_view, view);
  dt_bauhaus_combobox_set(g->curve_view, view);
  _apply_layer_view(self);
  g_signal_connect(G_OBJECT(g->layer_view), "value-changed", G_CALLBACK(_layer_view_changed), self);
  g_signal_connect(G_OBJECT(g->curve_view), "value-changed", G_CALLBACK(_layer_view_changed), self);

  DT_CONTROL_SIGNAL_HANDLE(DT_SIGNAL_DEVELOP_PREVIEW_PIPE_FINISHED, _preview_pipe_finished_callback);
}


// has the preview read the strongest colors anew
static void _forget_hold(dt_iop_module_t *self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  ((dt_iop_filminversion_params_t *)self->params)->hold_measured = FALSE;
  dt_iop_gui_enter_critical_section(self);
  g->hold_valid = FALSE;
  dt_iop_gui_leave_critical_section(self);
}

void gui_changed(dt_iop_module_t *self, GtkWidget *w, void *previous)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  const dt_iop_filminversion_params_t *const p = self->params;

  // B&W has a single density: nothing to balance and no dye layers, so the
  // color and crosstalk tabs and the layer curves go. A positive has no
  // film base and no mask casts, and its range is one for all channels.
  if(!w || w == g->mode)
  {
    const gboolean color = !_is_bw(p->mode);
    const gboolean positive = _is_positive(p->mode);
    gtk_widget_set_visible(g->neutral_row, color);
    gtk_widget_set_visible(g->balance_box, color);
    gtk_widget_set_visible(g->layer_curves, color);
    gtk_widget_set_visible(g->color_page, color);
    gtk_widget_set_visible(g->xt_part, color);
    gtk_widget_set_visible(g->toning_page, !color);
    gtk_widget_set_visible(g->range_box, !positive);
    gtk_widget_set_visible(g->cast_removal, !positive);
  }
  // the stored measurement was read the other way round: take a new one
  if(w == g->mode && previous && _is_positive(p->mode) != _is_positive(*(const int *)previous))
  {
    dt_iop_filminversion_params_t *const pw = self->params;
    pw->measured = FALSE;
    pw->hold_measured = FALSE;
    for(int c = 0; c < 4; c++) pw->neutral[c] = 0.0f;
    dt_iop_gui_enter_critical_section(self);
    g->auto_valid = FALSE;
    g->hold_valid = FALSE;
    g->picked_valid = FALSE;
    dt_iop_gui_leave_critical_section(self);
  }
  if(!w || w == g->color_compression)
  {
    gtk_widget_set_sensitive(g->compression_softness, p->color_compression > 0.0f);
    gtk_widget_set_sensitive(g->compression_brightness, p->color_compression > 0.0f);
  }
  if(!w || w == g->dye_separation)
  {
    gtk_widget_set_sensitive(g->separation_damping, p->dye_separation != 1.0f);
    gtk_widget_set_sensitive(g->sat_negative, p->dye_separation != 1.0f);
    gtk_widget_set_sensitive(g->sat_hold, p->dye_separation != 1.0f);
  }
  // switched on again, it looks for the strongest colors anew
  if(w == g->sat_hold) _forget_hold(self);
  if(!w || w == g->skin_protect || w == g->blue_protect || w == g->xt_skin)
    gtk_widget_set_sensitive(g->protect_smooth,
                             p->skin_protect > 0.0f || p->blue_protect > 0.0f || p->xt_skin > 0.0f);
  if(!w || w == g->xt_skin)
    gtk_widget_set_sensitive(g->xt_skin_box, p->xt_skin > 0.0f);
  // the other slider of the same setting follows
  for(int k = 0; w && k < 2; k++)
  {
    DT_ENTER_GUI_UPDATE();
    if(w == g->skin_hue[k]) dt_bauhaus_slider_set(g->skin_hue[1 - k], p->skin_hue);
    if(w == g->skin_range[k]) dt_bauhaus_slider_set(g->skin_range[1 - k], p->skin_range);
    if(w == g->skin_chroma[k]) dt_bauhaus_slider_set(g->skin_chroma[1 - k], p->skin_chroma);
    DT_LEAVE_GUI_UPDATE();
  }
  if(!w || w == g->blue_protect)
  {
    gtk_widget_set_sensitive(g->blue_hue, p->blue_protect > 0.0f);
    gtk_widget_set_sensitive(g->blue_range, p->blue_protect > 0.0f);
  }
  // grayed out rather than hidden, so the panel doesn't jump while comparing
  if(!w || w == g->bypass_timing)
    gtk_widget_set_sensitive(g->timing_box, !p->bypass_timing);
  if(!w || w == g->bypass_layer_curves)
    gtk_widget_set_sensitive(g->curves_box, !p->bypass_layer_curves);
  if(!w || w == g->bypass_crosstalk)
    gtk_widget_set_sensitive(g->xt_box, !p->bypass_crosstalk);
  gboolean xt_slider = !w;
  for(int i = 0; i < 6; i++) xt_slider |= w == g->xt[i];
  if(xt_slider) _xt_menu_sync(self);

  if(!w || w == g->toner_hue[0] || w == g->toner_hue[1]) _toner_menu_sync(self);
  if(!w || w == g->toner_amount[0] || w == g->toner_amount[1]) _toning_sensitivity(self);
  if(!w || w == g->bypass_toning)
    gtk_widget_set_sensitive(g->tone_box, !p->bypass_toning);
  if(!w || w == g->bypass_chrome)
    gtk_widget_set_sensitive(g->chrome_box, !p->bypass_chrome);
  gboolean tone_slider = !w;
  GtkWidget *const tone_sliders[8] = { g->toner_hue[0], g->toner_amount[0], g->toner_hue[1], g->toner_amount[1],
                                       g->tone_split, g->tone_softness, g->image_tone, g->paper_tint };
  for(int i = 0; i < 8; i++) tone_slider |= w == tone_sliders[i];
  if(tone_slider) _tone_look_sync(self);

}

void gui_update(dt_iop_module_t *const self)
{
  dt_iop_filminversion_gui_data_t *g = self->gui_data;
  dt_gui_update_collapsible_section(&g->curves_section);
  dt_gui_update_collapsible_section(&g->timing_section);
  dt_gui_update_collapsible_section(&g->protect_section);
  dt_gui_update_collapsible_section(&g->compress_section);
  dt_gui_update_collapsible_section(&g->chrome_section);
  dt_iop_color_picker_reset(self, TRUE);
  gui_changed(self, NULL, NULL);
}

void gui_reset(dt_iop_module_t *self)
{
  dt_iop_color_picker_reset(self, TRUE);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
