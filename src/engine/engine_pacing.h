// SPDX-License-Identifier: GPL-3.0-only
// Minimum inter-write spacing for the codec-agnostic encode loop (spec 010 T1, REQ-3 / plan D-D).
//
// Extracted from src/engine/BridgeEngine.m so tests/test_engine_pacing.c exercises the exact
// expression the real-time loop runs instead of a copy that could drift. This header adds no
// field to the codec vtable (plan D-J forbids a contract change) and knows no codec by name:
// it takes the geometry the engine cached at start (frames_per_call) and an integer count of
// encode() calls accumulated since the last packet was emitted.
//
// The 0.85 factor and the microsecond result are carried over unchanged from the LDAC path
// (BridgeEngine.m:432 at 1a0833c) so REQ-9's "byte-behaviourally unchanged for LDAC" holds:
// with calls * frames_per_call == nf * frameSamples (the ldac_rtp.c invariant), the double
// numerator is identical and the truncation lands on the same uint64_t.

#pragma once

#include <stdint.h>

// Microseconds of minimum spacing to hold after emitting a packet that represents
// `calls_since_emit * frames_per_call` PCM samples per channel played at `rate` Hz.
// `calls_since_emit` is a per-loop counter: incremented on every encode() call, reset to 0 on
// every emission, so at an emission it is always >= 1. The clamp keeps a caller bug (a reset
// wired wrong) from producing a zero spacing that would coalesce SDUs and silence the sink -
// the measured failure recorded in BridgeEngine.m:417-418 - instead of trusting the counter.
static inline uint64_t engine_packet_us(int calls_since_emit, int frames_per_call, int rate) {
    if (calls_since_emit < 1) calls_since_emit = 1;
    if (frames_per_call < 1) frames_per_call = 1;
    if (rate <= 0) return 0;
    double samples = (double)((uint64_t)calls_since_emit * (uint64_t)frames_per_call);
    return (uint64_t)(0.85 * (samples / (double)rate) * 1000000.0);
}
