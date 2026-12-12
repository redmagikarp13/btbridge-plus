// SPDX-License-Identifier: GPL-3.0-only
// Pacing equivalence of the codec-agnostic engine (spec 010 T1, REQ-3 / plan D-D).
//
// The engine used to derive the minimum inter-write spacing by sniffing the LDAC media
// header byte the encoder itself wrote: `nf = n > 12 ? (pkt[12] & 0x0f) : 1` with
// `frameSamples = rate > 48000 ? 256 : 128`, then
// `pktUs = 0.85 * (nf * frameSamples / rate) * 1e6` (BridgeEngine.m:429-431 at 1a0833c).
// That byte is codec payload: with aptX at H_rtp = 0 octet 12 is compressed data, so the
// spacing would come from garbage. The new formula never looks at the packet; it counts
// encode() calls since the last emission and multiplies by the codec's frames_per_call:
// `pktUs = 0.85 * (calls * frames_per_call / rate) * 1e6` (engine_pacing.h).
//
// The equivalence is structural, not asserted at random: ldac_rtp_encode consumes exactly
// LDAC_RTP_FRAMES (128) per call and advances its RTP timestamp by the accumulated frames
// (src/codec/ldac_rtp.c:76,92), while out[12] carries the frame count of the emitted packet
// (ldac_rtp.c:90). So the samples a packet represents are `calls * 128` in the new formula
// and `nf * frameSamples` in the old one, and they are equal by that invariant. One LDAC
// frame is 128 samples at <=48 kHz and 256 at >48 kHz, which is precisely why the old code
// needed the `_rate > 48000` correction that disappears here.
//
// Every check compares the SHARED function (the one the loop runs, via engine_pacing.h) with
// a transcription of the deleted legacy expression. Nothing is compared to itself: the legacy
// reference hard-codes the sniffed nf and the rate correction, so a formula that dropped them
// would diverge. The [meta] guard proves the count, as in tests/test_channel_retry.c.

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>

#include "engine_pacing.h" // the new formula, shared with src/engine/BridgeEngine.m
#include "ldac_rtp.h"      // LDAC_RTP_FRAMES = 128 (src/codec/ldac_rtp.h:21), for the geometry only

// LDAC's frames_per_call, i.e. what codec->frames_per_call returns for the LDAC adapter
// (src/codec/a2dp_codec_ldac.c:108 -> LDAC_RTP_FRAMES).
#define kLdacFramesPerCall LDAC_RTP_FRAMES

// aptX classic geometry (spec 010 E8 / plan D-D): 256 samples per call, one packet per call
// after a priming of three calls that return 0 (src/codec/a2dp_codec_aptx.c frames_per_call).
#define kAptxFramesPerCall 256
#define kAptxRate 48000

// Total assertions main() must execute, counting the [meta] self-check. Breakdown:
//   LDAC equivalence table 12 (4 rates x nf in {1,2,3})
//   nf == 0 block           8 (per rate: one equivalence + one calls >= 1 invariant)
//   aptX single packet      1
//   aptX priming            3 (one-emission invariant + first/steady values)
//   mutation sensitivity    2
//   [meta] self-count       1
// The number is pinned so a row silently skipped trips the [meta] guard.
#define kExpectedAssertions 27

// Declared tolerance for the equivalence. The two expressions are evaluated over identical
// double numerators (nf * frameSamples == calls * 128 exactly for every graded case), so the
// comparison is bit-for-bit and the tolerance is 0. It is stated as a named constant, not
// folded into the code, so a future rewrite that changes the arithmetic notices it moved.
#define kToleranceUs 0

static int checks;
static int failures;

static void expect_eq_us(const char *what, uint64_t got, uint64_t want, uint64_t tol) {
    checks++;
    uint64_t diff = got > want ? got - want : want - got;
    if (diff > tol) {
        printf("FAIL: %s: pktUs = %llu, want %llu (+/- %llu)\n", what, (unsigned long long)got,
               (unsigned long long)want, (unsigned long long)tol);
        failures++;
    }
}

static void expect_true(const char *what, int cond) {
    checks++;
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

// Transcription of the pacing formula being removed (BridgeEngine.m:429-431 at 1a0833c).
// nf_raw is the byte the engine read out of pkt[12] (libldac wrote `frames & 0x0f`), and
// n is the byte length encode() returned. n > 12 is what separates "packet emitted" from
// "just the RTP header" in the old sniff.
static uint64_t legacy_pkt_us(int n, int nf_raw, int rate) {
    int nf = n > 12 ? (nf_raw & 0x0f) : 1;
    if (nf < 1) nf = 1;
    int frame_samples = rate > 48000 ? kLdacFramesPerCall * 2 : kLdacFramesPerCall;
    return (uint64_t)(0.85 * ((double)nf * frame_samples / rate) * 1000000.0);
}

// Number of encode() calls libldac needs to accumulate an nf-frame packet at this rate: one
// LDAC frame is frame_samples wide, one call consumes kLdacFramesPerCall, so a call feeds
// half a frame above 48 kHz and a whole one at or below it. This is the structural link the
// [meta]-guarded table relies on; it is not a copy of the formula under test.
static int structural_calls(int nf, int rate) {
    int frame_samples = rate > 48000 ? kLdacFramesPerCall * 2 : kLdacFramesPerCall;
    return nf * frame_samples / kLdacFramesPerCall; // nf at <=48k, 2*nf at >48k
}

int main(void) {
    static const int rates[] = {44100, 48000, 88200, 96000};

    // 1. Equivalence table, LDAC: new formula (from the call count) == legacy (from the sniff).
    //    4 rates x nf in {1,2,3} = 12 rows. n is any value > 12 (a packet was emitted).
    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        int rate = rates[r];
        for (int nf = 1; nf <= 3; nf++) {
            int calls = structural_calls(nf, rate);
            char label[96];
            snprintf(label, sizeof label, "LDAC equivalence rate=%d nf=%d (calls=%d)", rate, nf, calls);
            expect_eq_us(label, engine_packet_us(calls, kLdacFramesPerCall, rate),
                         legacy_pkt_us(13, nf, rate), kToleranceUs);
        }
    }

    // 2. Degenerate nf == 0 (LDAC wrote pkt[12] = 0, which the old code forced to 1). The new
    //    formula has no sniff; a packet always represents >= 1 call, so feeding calls(1) must
    //    match what the legacy produced. 4 rows, one per rate; the calls >= 1 invariant is the
    //    reason the new path cannot produce a zero spacing.
    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        int rate = rates[r];
        int calls = structural_calls(1, rate); // nf forced to 1, exactly like the legacy
        char label[96];
        snprintf(label, sizeof label, "LDAC nf=0 equivalence rate=%d", rate);
        // Legacy reads nf_raw = 0 -> forced to 1 -> same spacing as one frame. The calls >= 1
        // invariant is what lets the new formula drop the "if (nf < 1) nf = 1" repair entirely.
        expect_eq_us(label, engine_packet_us(calls, kLdacFramesPerCall, rate),
                     legacy_pkt_us(13, 0, rate), kToleranceUs);
        snprintf(label, sizeof label, "LDAC nf=0: calls >= 1 at rate=%d (no zero spacing)", rate);
        expect_true(label, calls >= 1);
    }

    // 3. aptX: one call after priming emits one packet of frames_per_call samples.
    //    0.85 * 256 / 48000 * 1e6 = 4533.33 -> 4533 us.
    expect_eq_us("aptX single call -> 4533 us", engine_packet_us(1, kAptxFramesPerCall, kAptxRate),
                 4533, 1);

    // 4. aptX priming: three calls return 0, the fourth emits. callsSinceEmit = 4 -> ~18 ms,
    //    and it is a single emission (one write delayed, not the rhythm changed). 4th and 5th
    //    calls confirm the counter resets to 1 afterward.
    int callsSinceEmit = 0;
    int emissions = 0;
    uint64_t firstEmitUs = 0, secondEmitUs = 0;
    const int retBytes[5] = {0, 0, 0, kAptxFramesPerCall, kAptxFramesPerCall};
    for (int i = 0; i < 5; i++) {
        callsSinceEmit++;
        if (retBytes[i] > 0) {
            uint64_t us = engine_packet_us(callsSinceEmit, kAptxFramesPerCall, kAptxRate);
            if (emissions == 0) firstEmitUs = us;
            if (emissions == 1) secondEmitUs = us;
            emissions++;
            callsSinceEmit = 0; // reset on emission
        }
    }
    expect_true("aptX priming: exactly one emission through the 3 silent calls", emissions == 2 && firstEmitUs != 0);
    expect_eq_us("aptX priming: first emission (4 calls) ~18133 us", firstEmitUs, 18133, 1);
    expect_eq_us("aptX steady state: next emission (1 call) 4533 us", secondEmitUs, 4533, 1);

    // 5. Mutation sensitivity (documented, permanent). Forcing calls = 1 on every emission -
    //    the bug the mutation step introduces - must break the LDAC table wherever a packet is
    //    wider than one call. Two known cases prove the table is not blind to it.
    expect_true("mutation: calls=1 differs from legacy at 48k nf=2",
                engine_packet_us(1, kLdacFramesPerCall, 48000) != legacy_pkt_us(13, 2, 48000));
    expect_true("mutation: calls=1 differs from legacy at 96k nf=1",
                engine_packet_us(1, kLdacFramesPerCall, 96000) != legacy_pkt_us(13, 1, 96000));

    // [meta] self-count, same guard as tests/test_channel_retry.c: a skipped row trips this even
    // when every executed check passed. Counts itself.
    int executed = checks + 1;
    checks++;
    if (executed != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", executed,
               kExpectedAssertions);
        failures++;
    }
    printf("%s: engine pacing: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
