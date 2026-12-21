// SPDX-License-Identifier: GPL-3.0-only
// Cumulative frame pacing, catch-up reconciliation, and poll timeout helpers for the
// codec-agnostic encode loop.
//
// Converts between PCM frame counts and microseconds in exact 1.0x integer arithmetic with
// overflow saturation, derives every packet deadline from a start timestamp and cumulative
// scheduled frames (eliminating per-packet rounding drift), reconciles catch-up jumps while
// preserving un-emitted buffered frames, and bounds poll wait slices.

#pragma once

#include <stdint.h>

// Converts a PCM frame count (samples per channel) at `rate` Hz to microseconds using
// 1.0x exact integer arithmetic, saturating at UINT64_MAX on overflow.
static inline uint64_t engine_frames_to_us(uint64_t frames, int rate) {
    if (rate <= 0) return 0;
    uint64_t r = (uint64_t)rate;
    if (frames <= UINT64_MAX / 1000000ULL) {
        return frames * 1000000ULL / r;
    }
    uint64_t q = frames / r;
    uint64_t rem = frames % r;
    uint64_t rem_us = rem * 1000000ULL / r;
    if (q > (UINT64_MAX - rem_us) / 1000000ULL) return UINT64_MAX;
    return q * 1000000ULL + rem_us;
}

// Converts elapsed microseconds at `rate` Hz to PCM frames (samples per channel), saturating
// at UINT64_MAX on overflow.
static inline uint64_t engine_us_to_frames(uint64_t elapsed_us, int rate) {
    if (rate <= 0) return 0;
    uint64_t r = (uint64_t)rate;
    if (elapsed_us <= UINT64_MAX / r) {
        return elapsed_us * r / 1000000ULL;
    }
    uint64_t q = elapsed_us / 1000000ULL;
    uint64_t rem = elapsed_us % 1000000ULL;
    uint64_t rem_frames = rem * r / 1000000ULL;
    if (q > (UINT64_MAX - rem_frames) / r) return UINT64_MAX;
    return q * r + rem_frames;
}

// Microseconds represented by one emitted packet carrying `calls_since_emit * frames_per_call`
// PCM frames at `rate` Hz (1.0x sample duration, no fractional factor). Clamps zero/negative
// counts to 1 so an accidental counter bug cannot yield a zero period.
static inline uint64_t engine_packet_us(int calls_since_emit, int frames_per_call, int rate) {
    if (calls_since_emit < 1) calls_since_emit = 1;
    if (frames_per_call < 1) frames_per_call = 1;
    if (rate <= 0) return 0;
    return engine_frames_to_us((uint64_t)calls_since_emit * (uint64_t)frames_per_call, rate);
}

// Advances `*scheduled_frames` by `calls_since_emit * frames_per_call` and returns the packet's
// cumulative absolute deadline relative to `t0_us`, optionally writing the packet's own period
// to `*out_period_us`. When `slot_closed` is set, guarantees the returned deadline is strictly
// greater than `last_deadline_us` (unless saturated at UINT64_MAX).
static inline uint64_t engine_pacing_deadline_us(uint64_t t0_us, uint64_t *scheduled_frames,
                                                 int calls_since_emit, int frames_per_call,
                                                 int rate, int slot_closed,
                                                 uint64_t last_deadline_us,
                                                 uint64_t *out_period_us) {
    if (calls_since_emit < 1) calls_since_emit = 1;
    if (frames_per_call < 1) frames_per_call = 1;
    uint64_t pkt_frames = (uint64_t)calls_since_emit * (uint64_t)frames_per_call;
    uint64_t period_us = engine_frames_to_us(pkt_frames, rate);
    if (out_period_us) *out_period_us = period_us;
    if (rate <= 0) return t0_us;

    uint64_t total = scheduled_frames ? *scheduled_frames : 0;
    total = (pkt_frames <= UINT64_MAX - total) ? (total + pkt_frames) : UINT64_MAX;
    if (scheduled_frames) *scheduled_frames = total;

    uint64_t audio_us = engine_frames_to_us(total, rate);
    uint64_t deadline_us = (audio_us > UINT64_MAX - t0_us) ? UINT64_MAX : (t0_us + audio_us);
    if (slot_closed && deadline_us <= last_deadline_us) {
        deadline_us = (last_deadline_us < UINT64_MAX) ? (last_deadline_us + 1ULL) : UINT64_MAX;
    }
    return deadline_us;
}

// Reconciles `*consumed` and `*scheduled_frames` when `due` exceeds `*consumed + max_behind`,
// advancing both by the same jump so un-emitted encoder frames (`*consumed - *scheduled_frames`)
// stay intact, and flooring `*scheduled_frames` to `last_deadline_us - t0_us` when `slot_closed`.
// Returns 1 if a catch-up jump was applied, 0 otherwise.
static inline int engine_pacing_catchup(uint64_t due, uint64_t *consumed,
                                        uint64_t *scheduled_frames, uint64_t max_behind,
                                        int frames_per_call, int rate, int slot_closed,
                                        uint64_t last_deadline_us, uint64_t t0_us) {
    if (!consumed || !scheduled_frames || frames_per_call < 1) return 0;
    uint64_t limit = (*consumed > UINT64_MAX - max_behind) ? UINT64_MAX : (*consumed + max_behind);
    if (due <= limit) return 0;

    uint64_t fpc = (uint64_t)frames_per_call;
    uint64_t old_consumed = *consumed;
    uint64_t new_consumed = (due > fpc) ? (due - fpc) : 0;
    if (new_consumed <= old_consumed) return 0;

    uint64_t advance = new_consumed - old_consumed;
    *consumed = new_consumed;
    *scheduled_frames =
        (advance <= UINT64_MAX - *scheduled_frames) ? (*scheduled_frames + advance) : UINT64_MAX;

    if (slot_closed && rate > 0 && last_deadline_us >= t0_us) {
        uint64_t min_frames = engine_us_to_frames(last_deadline_us - t0_us, rate);
        if (*scheduled_frames < min_frames) *scheduled_frames = min_frames;
    }
    return 1;
}

// Returns the poll() timeout in milliseconds to wait until `deadline_us + budget_packets * period_us`
// from `now_us`, clamped to `max_slice_ms`, with a 1 ms floor when `0 < rem_us < 1000` to avoid
// spinning in the final millisecond.
static inline int engine_pacing_poll_timeout_ms(uint64_t now_us, uint64_t deadline_us,
                                                uint64_t period_us, int budget_packets,
                                                int max_slice_ms) {
    if (max_slice_ms <= 0) return 0;
    uint64_t budget = 0;
    if (budget_packets > 0 && period_us > 0) {
        budget = ((uint64_t)budget_packets > UINT64_MAX / period_us)
                     ? UINT64_MAX
                     : (uint64_t)budget_packets * period_us;
    }
    uint64_t limit = (deadline_us > UINT64_MAX - budget) ? UINT64_MAX : (deadline_us + budget);
    if (now_us >= limit) return 0;

    uint64_t rem_us = limit - now_us;
    if (rem_us < 1000ULL) return 1;
    uint64_t rem_ms = rem_us / 1000ULL;
    return (rem_ms < (uint64_t)max_slice_ms) ? (int)rem_ms : max_slice_ms;
}

// Ensures at least `min_headroom_us` remain in the ring after reading one `frames_per_call`
// block, clamped to `max_queued`. Preserves `base_jitter` when it already satisfies that floor.
static inline uint32_t engine_pacing_jitter_frames(uint32_t base_jitter, int frames_per_call,
                                                   int rate, uint32_t min_headroom_us,
                                                   uint32_t max_queued) {
    if (frames_per_call <= 0 || rate <= 0) return base_jitter <= max_queued ? base_jitter : max_queued;
    uint64_t headroom = engine_us_to_frames((uint64_t)min_headroom_us, rate);
    uint64_t need = (uint64_t)frames_per_call + headroom;
    uint64_t chosen = need > (uint64_t)base_jitter ? need : (uint64_t)base_jitter;
    if (chosen > (uint64_t)max_queued) chosen = (uint64_t)max_queued;
    return (uint32_t)chosen;
}
