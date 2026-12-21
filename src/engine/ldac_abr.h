// SPDX-License-Identifier: GPL-3.0-only
// Pure C five-step LDAC Adaptive Bitrate (ABR) controller over 500 ms windows.

#ifndef BTBRIDGE_LDAC_ABR_H
#define BTBRIDGE_LDAC_ABR_H

#include <stdint.h>

#define LDAC_ABR_WINDOW_US 500000ULL
#define LDAC_ABR_NUM_TIERS 5
#define LDAC_ABR_TIER_NONE (-1)
#define LDAC_ABR_TIER_HQ 0
#define LDAC_ABR_TIER_SQ 1
#define LDAC_ABR_TIER_Q0 2
#define LDAC_ABR_TIER_Q1 3
#define LDAC_ABR_TIER_MQ 4

#define LDAC_ABR_WARMUP_WINDOWS 6U
#define LDAC_ABR_MIN_STEADY_WINDOWS 6U
#define LDAC_ABR_MAX_PENALTY 8
#define LDAC_ABR_MAX_HQ_FAILS 3
#define LDAC_ABR_PENALTY_RESET_WINDOWS 40U

/**
 * Per-window traffic deltas fed to ldac_abr_update() once per 500 ms window.
 * All counters MUST be per-window deltas (never session-cumulative totals).
 */
typedef struct ldac_abr_window {
    uint32_t delta_packets;       /**< Packets transmitted in this window. */
    uint32_t delta_eagain;        /**< EAGAIN write retries in this window. */
    uint32_t delta_dropped_late;  /**< Late packets dropped in this window. */
    uint64_t window_max_stall_us; /**< Peak write stall in this window, in microseconds. */
} ldac_abr_window;

/**
 * Stack-allocatable ABR state (zero heap allocation, zero locks).
 * Tier indices are ordered by descending bitrate: 0=HQ, 1=SQ, 2=Q0, 3=Q1, 4=MQ.
 */
typedef struct ldac_abr_state {
    int tier;                       /**< Active tier index in [0..4] (descending bitrate). */
    int unstable_ceiling;           /**< Lowest tier index that failed early, or LDAC_ABR_TIER_NONE. */
    int penalty;                    /**< Exponential backoff multiplier in {1, 2, 4, 8}. */
    int last_was_upgrade;           /**< Non-zero if the active tier was entered via upgrade. */
    int hq_fails;                   /**< Consecutive early failures at HQ (0..LDAC_ABR_MAX_HQ_FAILS). */
    int blocked_tier;               /**< Session soft-cap tier (e.g. HQ), or LDAC_ABR_TIER_NONE. */
    uint32_t warmup_left;           /**< Remaining startup warmup windows (6 -> 0). */
    uint32_t clean_streak;          /**< Consecutive clean windows at current tier (saturating). */
    uint32_t steady_windows;        /**< Non-downgrade windows since last tier change (saturating). */
    uint32_t light_pressure_streak; /**< Consecutive mild-pressure windows. */
    uint32_t upgrades;              /**< Total upward quality transitions. */
    uint32_t downgrades;            /**< Total downward quality transitions. */
} ldac_abr_state;

/**
 * Initialize ABR state for Auto mode: tier=1 (SQ), penalty=1, warmup_left=6.
 * NULL-safe: returns immediately when s is NULL.
 */
void ldac_abr_init(ldac_abr_state *s);

/**
 * Advance the ABR state machine by one discrete 500 ms window using only
 * current-window deltas in w.
 *
 * Note the sign convention relative to tier indices (0=HQ .. 4=MQ):
 *   +1  quality step up   (tier - 1, toward HQ)
 *    0  hold current tier (also returned if s == NULL or w == NULL, without mutating s)
 *   -1  quality step down (tier + 1, toward MQ)
 *   -2  severe collapse   (tier + 2, clamped at MQ)
 */
int ldac_abr_update(ldac_abr_state *s, const ldac_abr_window *w);

/**
 * Return nominal LDAC bitrate in kbps for tier [0..4] and sample_rate in
 * {44100, 88200, 48000, 96000}. Returns 0 if tier or sample_rate is invalid.
 */
int ldac_abr_tier_kbps(int tier, int sample_rate);

/**
 * Return short tier label ("HQ", "SQ", "Q0", "Q1", "MQ") for tier [0..4],
 * or "?" when tier is out of range. Test/diagnostic use only: the engine and
 * encodeLoop never call this (spec 015 keeps tier naming out of the RT path).
 */
const char *ldac_abr_tier_name(int tier);

#endif
