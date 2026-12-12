// SPDX-License-Identifier: GPL-3.0-only
// aptX classic float-to-s32 sample scale (spec 003 T2, REQ-7, plan D-E).
//
// Why this file exists. The FFmpeg `aptx` encoder takes AV_SAMPLE_FMT_S32P, planar signed 32-bit
// (spec 003 evidence E2, VERIFICADO by `ffmpeg -hide_banner -h encoder=aptx`), while the capture
// tap hands us interleaved float in [-1.0, 1.0). Something has to scale, round and de-interleave,
// and a factor that is wrong by a power of two does not fail: it makes the audio 48 dB quieter or
// saturating, and the pipeline reports nothing at all (spec 003 risks, "the sample scale kills in
// silence"). So the scale is ONE pure function - f2s32 in src/codec/aptx_scale.h - and this file
// pins it before any encoder, adapter or radio is involved.
//
// Everything here is offline and links no <libavcodec/*>: the checks call f2s32 directly, so
// `make test` runs this on a machine without FFmpeg (plan D-C'). There is no .c to link either,
// because f2s32 is inline and pure.
//
// Assertion inventory (kExpectedAssertions 14): nine single-value pins (zero, one LSB, the bottom
// edge, the top edge in range, +2 and -2 saturation, +Inf, -Inf, NaN), one rounding pin that a
// truncating implementation loses, monotonicity over 8 points, symmetry over 4 pairs, and the two
// planar-split geometry pins. The [meta] guard at the end of main() is not counted as an assertion
// of its own; as in tests/test_codec_aptx.c it only proves those 14 ran.
//
// The factor is pinned behaviourally, by the "one LSB scales to one count" row, rather than by
// comparing APTX_FULL_SCALE to a literal: a macro compared to itself proves nothing, while that row
// fails the moment the factor moves by a power of two - which is what APTX_FULL_SCALE_SHIFT exists
// to demonstrate. Measured on this machine: with -DAPTX_FULL_SCALE_SHIFT=8 (factor 2^39) this run
// reports 4 failures - the LSB row, the rounding row, monotonicity and symmetry - so a displaced
// scale cannot pass unnoticed.

#include <math.h>
#include <stdint.h>
#include <stdio.h>

// APTX_FRAME_SAMPLES, not a second 256: the split below is one encoder frame wide, and the
// geometry is already pinned to the FFmpeg measurement in tests/test_codec_aptx.c. Header-only
// dependency - this binary links no aptx_rtp.c.
#include "aptx_rtp.h"
#include "aptx_scale.h"

// Total assertions main() must execute. Breakdown in the header comment above; the [meta]
// guard below is what proves this number, not this comment.
#define kExpectedAssertions 14

// A word no sample the split row feeds in can equal: the interleaved inputs are f2s32(0.25) and
// f2s32(-0.5), i.e. 536870912 and -1073741824, neither of which is 0x5a5a5a5a. So a planar word still
// equal to the sentinel was never written by aptx_planar_split, and a guard word that stopped being
// the sentinel was written past the 2 * APTX_FRAME_SAMPLES the split is allowed to touch.
#define kPlanarSentinel ((int32_t)0x5a5a5a5a)
#define kGuard 8 // words after the 2 * APTX_FRAME_SAMPLES the split is allowed to touch

static int checks;
static int failures;

// One input, one expected int32. The verdict is f2s32's, never a recomputation of it here.
static void expect_s32(const char *what, double x, int32_t want) {
    checks++;
    int32_t got = f2s32(x);
    if (got != want) {
        printf("FAIL: [E] %s: f2s32(%.17g) = %lld, want %lld\n", what, x, (long long)got, (long long)want);
        failures++;
    }
}

// A single check that the value lies inside [lo, hi]. Used where the exact count is not the point.
static void expect_between(const char *what, long long got, long long lo, long long hi) {
    checks++;
    if (got < lo || got > hi) {
        printf("FAIL: [E] %s: got %lld, want in [%lld, %lld]\n", what, got, lo, hi);
        failures++;
    }
}

// ---------------------------------------------------------------------------
// The nine single-value pins.
// ---------------------------------------------------------------------------

static void check_values(void) {
    expect_s32("silence stays silence", 0.0, 0);
    // The exact-factor pin. 1/2^31 is one LSB of the target domain, so it must come back as the
    // integer 1: x * INT32_MAX (the off-by-one plan D-E rejects) still gives 1 here, but any
    // displaced factor turns it into 0 or into a saturated value, and the row is what catches that.
    expect_s32("one LSB scales to one count", 1.0 / 2147483648.0, 1);
    // -1.0 is representable: two's complement has one more negative level than positive, so the
    // bottom edge lands on INT32_MIN exactly and must not be clamped up by one.
    expect_s32("-1.0 reaches INT32_MIN", -1.0, INT32_MIN);
    // Out of range by amplitude: saturate, never wrap. A wrapping 2.0 would read as a large
    // negative sample and sound like a burst of noise, not like an error.
    expect_s32("+2.0 saturates to INT32_MAX instead of wrapping", 2.0, INT32_MAX);
    expect_s32("-2.0 saturates to INT32_MIN instead of wrapping", -2.0, INT32_MIN);
    // The tap delivers whatever the system hands it, and a following gain stage can overflow to
    // ±Inf. llround() of an infinite double has no representation, so both infinities have to be
    // decided by the clamp before any rounding happens.
    expect_s32("+INFINITY saturates to INT32_MAX", INFINITY, INT32_MAX);
    expect_s32("-INFINITY saturates to INT32_MIN", -INFINITY, INT32_MIN);
    // Declared policy (plan D-E): NaN becomes silence, not a full-scale pop.
    expect_s32("NaN becomes silence", NAN, 0);
}

// The top edge, kept inside the int32 domain. Two-sided and evaluated in long long on purpose:
// `f2s32(0.9999999) <= INT32_MAX` alone is a tautology for an int32_t return type, and the defect
// this must catch is a value that crosses 2^31 while rounding and comes back as a wrapped negative.
static void check_top_edge_does_not_wrap(void) {
    expect_between("0.9999999 stays a large positive count (no wrap past 2^31)",
                   (long long)f2s32(0.9999999), 1, (long long)INT32_MAX);
}

// ---------------------------------------------------------------------------
// Rounding, not truncation: truncation adds a correlated quantization error and, at the bottom of
// the range, turns a nonzero sample into silence.
// ---------------------------------------------------------------------------

static void check_rounding_not_truncation(void) {
    // 0.75 of one LSB. llround() rounds half away from zero, so the answer is 1; a cast without
    // rounding gives 0, and that is the whole difference between dithered detail and a noise gate.
    expect_s32("0.75 LSB rounds up instead of truncating to zero", 0.5 / 2147483648.0 * 1.5, 1);
}

// ---------------------------------------------------------------------------
// Monotonicity: no input ordering may be inverted by the scale.
// ---------------------------------------------------------------------------

static void check_monotonic(void) {
    // Every consecutive pair here is at least one LSB apart in the intended domain, so the correct
    // scale is strictly increasing on these points. A plateau between them means the mapping lost
    // resolution (a displaced factor saturates the interior points, a sign error inverts them).
    static const double kPoints[8] = {
        -1.0, -0.5, -1.0 / 2147483648.0, 0.0,
        1.0 / 2147483648.0, 0.5, 0.9999999, 1.0,
    };
    checks++;
    for (int i = 1; i < 8; i++) {
        long long prev = (long long)f2s32(kPoints[i - 1]);
        long long cur = (long long)f2s32(kPoints[i]);
        if (cur <= prev) {
            printf("FAIL: [E] monotonic: f2s32(%.17g) = %lld is not above f2s32(%.17g) = %lld\n",
                   kPoints[i], cur, kPoints[i - 1], prev);
            failures++;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// Symmetry: the same amplitude with the opposite sign must be the same count with the opposite
// sign. A scale that biases one polarity shifts the DC of everything it touches.
// ---------------------------------------------------------------------------

static void check_symmetry(void) {
    // Strictly inside [-1.0, 1.0) on purpose. The two ends are asymmetric by construction, not by
    // defect: -1.0 reaches INT32_MIN (-2^31) while +1.0 saturates at INT32_MAX (2^31 - 1), so a
    // symmetry assertion across ±1.0 would assert a falsehood about two's complement.
    static const double kAbs[4] = { 1.0 / 2147483648.0, 0.25, 0.5, 0.9999999 };
    checks++;
    for (int i = 0; i < 4; i++) {
        long long pos = (long long)f2s32(kAbs[i]);
        long long neg = (long long)f2s32(-kAbs[i]);
        if (neg != -pos) {
            printf("FAIL: [E] symmetry: f2s32(-%.17g) = %lld, want -%lld\n", kAbs[i], neg, pos);
            failures++;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// The planar layout the encoder frame points at (plan D-D): in->data[0] = planar,
// in->data[1] = planar + 256. Two pins: the split writes exactly 2 * 256 words, and the two
// halves are disjoint.
//
// What this exercises: the de-interleave runs through production code, the inline aptx_planar_split
// in src/codec/aptx_scale.h, not a copy written here. The test only builds the interleaved input and
// reads the result back; if the geometry moves a word, misses one or overlaps the halves it is
// aptx_planar_split that is caught, which is the requirement T2 pins. Scaling is not re-pinned here
// (twelve earlier rows own f2s32's values); the interleaved buffer is just filled with two values
// f2s32 turns into counts the sentinel check can distinguish. The full loop of plan D-D, which scales
// the float samples as it de-interleaves and needs libavcodec, is T3's (plan D-C').
// ---------------------------------------------------------------------------

static void check_planar_split(void) {
    enum { kWords = 2 * APTX_FRAME_SAMPLES };
    int32_t buf[kWords + kGuard];
    for (int i = 0; i < kWords + kGuard; i++) buf[i] = kPlanarSentinel;

    // Interleaved s32 stereo (L0 R0 L1 R1 ...): the shape aptx_planar_split consumes. Two distinct
    // counts, so a collapsed or overlapping split is visible at the boundary; built through f2s32 so
    // the values are ones the sentinel can never coincide with.
    int32_t interleaved[2 * APTX_FRAME_SAMPLES];
    for (int i = 0; i < APTX_FRAME_SAMPLES; i++) {
        interleaved[2 * i] = f2s32(0.25);      // L, scales to 536870912
        interleaved[2 * i + 1] = f2s32(-0.5);  // R, scales to -1073741824
    }
    aptx_planar_split(interleaved, buf, APTX_FRAME_SAMPLES);

    // Pin 1: exactly 2 * APTX_FRAME_SAMPLES words, no more and no less. A short count would leave
    // the encoder reading a sentinel as if it were audio; a long one would step into the memory
    // after the frame, which in the adapter is the next frame's data.
    checks++;
    int written = 0;
    for (int i = 0; i < kWords + kGuard; i++) {
        if (buf[i] != kPlanarSentinel) written++;
    }
    if (written != kWords) {
        printf("FAIL: [E] planar split wrote %d words, want %d, guard words intact: %s\n", written, kWords,
               buf[kWords] == kPlanarSentinel && buf[kWords + kGuard - 1] == kPlanarSentinel ? "yes" : "no");
        failures++;
    }

    // Pin 2: the halves do not overlap. planar[255] is the last L sample and planar[256] the first
    // R; an off-by-one or overlapping split writes the same value into both, or leaves one of them
    // the sentinel.
    checks++;
    int32_t last_l = buf[APTX_FRAME_SAMPLES - 1];
    int32_t first_r = buf[APTX_FRAME_SAMPLES];
    if (last_l == kPlanarSentinel || first_r == kPlanarSentinel || last_l == first_r) {
        printf("FAIL: [E] planar split overlaps or skips the boundary: planar[255] = %lld, planar[256] = %lld\n",
               (long long)last_l, (long long)first_r);
        failures++;
    }
}

int main(void) {
    check_values();
    check_top_edge_does_not_wrap();
    check_rounding_not_truncation();
    check_monotonic();
    check_symmetry();
    check_planar_split();

    // Self-counting guard, the shape tests/test_codec_aptx.c:376-394 uses: the guard does not
    // count itself, so the number printed is the 14 checks this file makes about the scale and not
    // 15. It still fails the run, and it still catches a regression that skips a whole group while
    // every executed check passed.
    if (checks != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", checks, kExpectedAssertions);
        failures++;
    }
    printf("%s: aptx scale: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
