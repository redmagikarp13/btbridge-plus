// SPDX-License-Identifier: GPL-3.0-only
// The float-to-s32 sample scale of the aptX classic path (spec 003 REQ-7, plan D-E).
//
// This header makes the two pure decisions on the way from a float sample to the planar int32 the
// encoder reads: how a value scales (f2s32), and how the scaled samples are laid out
// (aptx_planar_split). The FFmpeg `aptx` encoder takes AV_SAMPLE_FMT_S32P, planar signed 32-bit
// (spec 003 evidence E2, VERIFICADO by `ffmpeg -hide_banner -h encoder=aptx`), while the capture tap
// delivers interleaved float in [-1.0, 1.0). Scale, rounding, the NaN/Inf policy and the de-interleave
// geometry therefore have to live somewhere single and testable; these two functions are that place,
// and the encoder adapter (src/codec/a2dp_codec_aptx.c) calls them instead of repeating the work.
//
// Like src/codec/aptx_rtp.h, this file includes no <libavcodec/*>: both decisions are pure, so
// tests/test_aptx_scale.c pins them inside plain `make test`, on a machine without FFmpeg
// (plan D-C'). Nothing here allocates, logs or reads global state; f2s32 is called once per sample per
// channel (512 times per frame) and aptx_planar_split once per frame.

#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>

// --- the full-scale factor ---------------------------------------------------
// 2^31 = 2147483648.0: the number of positive levels a signed 32-bit two's-complement sample has,
// so one LSB is 1/2^31 of full scale and f2s32(x) is x * 2^31 rounded. Unit: counts of
// 1/2147483648 of full scale. Source: plan D-E, against the encoder's `s32p` input format (E2).
// Two alternatives the plan rejects, and why:
//   - x * INT32_MAX (2147483647.0): 2^31 - 1 is not a power of two, so the multiply is no longer
//     exact in binary floating point and adds a rounding error of its own to every sample, and the
//     top of the domain stops lining up with the input range;
//   - a factor displaced by a power of two. 2^8 off is 48 dB of level, either way, and the pipeline
//     cannot see it: a wrong scale is not an error, it is quiet or clipped audio.
// The literal is exact in double, being a power of two, so the multiply in f2s32 is one rounding
// step and not two.
#define APTX_FULL_SCALE_BASE 2147483648.0

// Test knob, nothing else: displaces the factor by a power of two so a build can prove that
// tests/test_aptx_scale.c notices the defect. The mutation this exists for is
// -DAPTX_FULL_SCALE_SHIFT=8, i.e. a factor of 2^39, which plan D-E also requires as the
// sensitivity case of the round-trip oracle. The shifts worth asking for are small (0..8; 1u is
// 32 bits, so a shift at or above 32 is not supported); the production value is 0, and with it
// APTX_FULL_SCALE == APTX_FULL_SCALE_BASE == 2147483648.0. Nothing in app/, src/, tools/ or the
// Makefile overrides the default, so every build this repo makes gets 0; a shift reaching a shipped
// build would itself be a bug.
#ifndef APTX_FULL_SCALE_SHIFT
#define APTX_FULL_SCALE_SHIFT 0
#endif

// The effective factor: 2^(31 + APTX_FULL_SCALE_SHIFT). An arithmetic constant expression, so the
// multiply below folds against a literal and the knob costs nothing at run time.
#define APTX_FULL_SCALE (APTX_FULL_SCALE_BASE * (double)(1u << APTX_FULL_SCALE_SHIFT))

// One float/double sample in [-1.0, 1.0) to the int32 the encoder wants: saturating, never
// wrapping, and rounded rather than truncated (truncation biases every value toward zero, which at
// the bottom of the range is silence instead of detail).
//
// The domain is taken from plan D-E. Because INT32_MIN (-2^31) is reachable while +2^31 is not,
// the mapping is deliberately asymmetric at the ends: -1.0 maps to INT32_MIN, and anything at or
// above +1.0 maps to INT32_MAX. Every clamp below runs BEFORE the rounding, so llround() only ever
// sees a finite value inside the int32 domain and the cast can never be the out-of-range one.
static inline int32_t f2s32(double x) {
    // NaN first, and explicitly: every comparison with a NaN is false, so an unchecked NaN would
    // fall through the clamps to llround(), whose result for a NaN is unspecified. The declared
    // policy is silence, because the tap hands over whatever the system produced and a full-scale
    // pop is worse than a dropped sample.
    if (isnan(x)) return 0;
    // Amplitude clamp. This is also where +INFINITY and -INFINITY are decided, and where a value
    // that overflowed a gain stage stops being a problem for the multiply below.
    if (x >= 1.0) return INT32_MAX;
    if (x < -1.0) return INT32_MIN;
    double scaled = x * APTX_FULL_SCALE; // finite, and |scaled| <= 2^31
    // llround() rounds half away from zero, so just inside the top edge the rounded result can
    // still leave the domain: x = 1.0 - 2^-33 scales to 2147483647.75, whose nearest integer is
    // 2147483648 and does not fit. Clamping here keeps the cast total, and never changes a value
    // that llround() could have produced anyway - both bounds are integers themselves.
    if (scaled >= (double)INT32_MAX) return INT32_MAX;
    if (scaled <= (double)INT32_MIN) return INT32_MIN;
    return (int32_t)llround(scaled);
}

// --- the planar de-interleave ------------------------------------------------
// The layout the encoder reads. AV_SAMPLE_FMT_S32P is planar: one whole channel per half, not the
// interleaved L0 R0 L1 R1 ... the capture tap hands over (spec 003 evidence E2, VERIFICADO by
// `ffmpeg -hide_banner -h encoder=aptx`; the frame wiring is plan D-D: in->data[0] = planar,
// in->data[1] = planar + frames). Between the two layouts sits a de-interleave, and that geometry is
// the part worth pinning offline: an off-by-one or overlapping split makes the encoder read the
// right channel's head as the left channel's tail, which is a stereo image collapse and a DC offset
// on left, not a crash.
//
// This is the de-interleave alone, as pure production code: f2s32 owns the value, this owns the
// position. It scales nothing, allocates nothing, reads no global state and links no <libavcodec/*>,
// so tests/test_aptx_scale.c can exercise the split through a real function on a machine without
// FFmpeg (plan D-C'). Geometry, with unit "samples per channel" and `frames` that count:
//   in    = interleaved[2 * frames] int32, L at even indices, R at odd;
//   out   = planar[2 * frames] int32, planar[0 .. frames-1] = left, planar[frames .. 2*frames-1] =
//           right, the halves adjacent and disjoint - so planar[frames-1] (last left) and
//           planar[frames] (first right) are different samples, never the same word.
// The caller sizes planar to exactly 2 * frames; nothing here runs past it. frames is typically
// APTX_FRAME_SAMPLES (256, aptx_rtp.h), one encoder frame.
//
// Scope note: this is the de-interleave only. The full encoder loop of plan D-D, which scales the
// interleaved float samples through f2s32 as it writes them into these two halves, is T3's and lives
// in src/codec/a2dp_codec_aptx.c; it is deliberately not here, because that loop needs libavcodec and
// this file must stay linkable inside plain `make test`.
static inline void aptx_planar_split(const int32_t *interleaved, int32_t *planar, size_t frames) {
    for (size_t i = 0; i < frames; i++) {
        planar[i] = interleaved[2 * i];              // left channel
        planar[frames + i] = interleaved[2 * i + 1]; // right channel, at the half boundary
    }
}
