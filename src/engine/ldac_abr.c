// SPDX-License-Identifier: GPL-3.0-only
// Pure C five-step LDAC Adaptive Bitrate (ABR) controller over 500 ms windows.

#include "ldac_abr.h"

#include <string.h>

// Per-window classification thresholds over a 500 ms window (Spec 015 D-1).
#define LDAC_ABR_SEVERE_DROPS 8U          // late packet drops in one window -> -2 tiers
#define LDAC_ABR_SEVERE_STALL_US 50000ULL // 50 ms peak stall in one window -> -2 tiers
#define LDAC_ABR_CONG_DROPS 2U            // late packet drops in one window -> -1 tier
#define LDAC_ABR_CONG_EAGAIN 12U          // EAGAIN retries in one window -> -1 tier
#define LDAC_ABR_CONG_STALL_US 25000ULL   // 25 ms peak stall in one window -> -1 tier
#define LDAC_ABR_LIGHT_DROPS 1U           // mild pressure drop threshold (2 consecutive -> -1)
#define LDAC_ABR_LIGHT_EAGAIN 6U          // mild pressure EAGAIN threshold (2 consecutive -> -1)
#define LDAC_ABR_LIGHT_STREAK_LIMIT 2U    // consecutive mild windows before downgrade
#define LDAC_ABR_CLEAN_MAX_EAGAIN 2U      // max EAGAIN retries to count window as clean
#define LDAC_ABR_CLEAN_MAX_STALL_US 15000ULL // < 15 ms peak stall to count window as clean

// Upgrade horizon formula: base = 12 - 2*tier windows, adapted from ldacBT_abr.c:262-263
// (mirrored for descending-bitrate tier indices 0=HQ..4=MQ -> 10, 8, 6, 4 windows).
#define LDAC_ABR_UPGRADE_BASE_WINDOWS 12U
#define LDAC_ABR_UPGRADE_TIER_STEP 2U

static const int kBitrates48k[LDAC_ABR_NUM_TIERS] = {990, 660, 492, 396, 330};
static const int kBitrates44k[LDAC_ABR_NUM_TIERS] = {909, 606, 452, 363, 303};
static const char *const kTierNames[LDAC_ABR_NUM_TIERS] = {"HQ", "SQ", "Q0", "Q1", "MQ"};

static inline void sat_inc_u32(uint32_t *v) {
    if (*v < UINT32_MAX) {
        (*v)++;
    }
}

void ldac_abr_init(ldac_abr_state *s) {
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->tier = LDAC_ABR_TIER_SQ;
    s->unstable_ceiling = LDAC_ABR_TIER_NONE;
    s->penalty = 1;
    s->blocked_tier = LDAC_ABR_TIER_NONE;
    s->warmup_left = LDAC_ABR_WARMUP_WINDOWS;
}

int ldac_abr_tier_kbps(int tier, int sample_rate) {
    if (tier < 0 || tier >= LDAC_ABR_NUM_TIERS) return 0;
    if (sample_rate == 44100 || sample_rate == 88200) {
        return kBitrates44k[tier];
    }
    if (sample_rate == 48000 || sample_rate == 96000) {
        return kBitrates48k[tier];
    }
    return 0;
}

const char *ldac_abr_tier_name(int tier) {
    if (tier < 0 || tier >= LDAC_ABR_NUM_TIERS) return "?";
    return kTierNames[tier];
}

int ldac_abr_update(ldac_abr_state *s, const ldac_abr_window *w) {
    if (!s || !w) return 0;

    if (s->warmup_left > 0U) {
        s->warmup_left--;
        sat_inc_u32(&s->steady_windows);
        s->clean_streak = 0U;
        s->light_pressure_streak = 0U;
        return 0;
    }

    int severe = (w->delta_dropped_late >= LDAC_ABR_SEVERE_DROPS ||
                  w->window_max_stall_us >= LDAC_ABR_SEVERE_STALL_US);
    int single_cong = (w->delta_dropped_late >= LDAC_ABR_CONG_DROPS ||
                       w->delta_eagain >= LDAC_ABR_CONG_EAGAIN ||
                       w->window_max_stall_us >= LDAC_ABR_CONG_STALL_US);
    int light_pressure = (w->delta_dropped_late >= LDAC_ABR_LIGHT_DROPS ||
                          w->delta_eagain >= LDAC_ABR_LIGHT_EAGAIN);

    int drop_steps = 0;
    if (severe) {
        drop_steps = 2;
    } else if (single_cong) {
        drop_steps = 1;
    } else if (light_pressure) {
        sat_inc_u32(&s->light_pressure_streak);
        if (s->light_pressure_streak >= LDAC_ABR_LIGHT_STREAK_LIMIT) {
            drop_steps = 1;
        }
    } else {
        s->light_pressure_streak = 0U;
    }

    if (drop_steps > 0) {
        int prev_tier = s->tier;
        int next_tier = prev_tier + drop_steps;
        if (next_tier > LDAC_ABR_TIER_MQ) {
            next_tier = LDAC_ABR_TIER_MQ;
        }

        s->clean_streak = 0U;
        s->light_pressure_streak = 0U;

        if (next_tier == prev_tier) {
            sat_inc_u32(&s->steady_windows);
            return 0;
        }

        if (s->last_was_upgrade && s->steady_windows < LDAC_ABR_MIN_STEADY_WINDOWS) {
            // Keep the LOWEST failed tier (spec 015 REQ-1.5): a later early failure deeper in
            // the ladder must not "forget" an earlier HQ failure and reopen the 990<->660 yoyo.
            if (s->unstable_ceiling == LDAC_ABR_TIER_NONE || prev_tier < s->unstable_ceiling) {
                s->unstable_ceiling = prev_tier;
            }
            if (s->penalty < LDAC_ABR_MAX_PENALTY) {
                s->penalty *= 2;
                // Unreachable today (doubling stays inside {2, 4, 8} because MAX_PENALTY is a
                // power of two and every entry is below it); kept as a deliberate safeguard so
                // raising LDAC_ABR_MAX_PENALTY off a power-of-two ladder cannot overshoot the cap.
                if (s->penalty > LDAC_ABR_MAX_PENALTY) {
                    s->penalty = LDAC_ABR_MAX_PENALTY;
                }
            }
            if (prev_tier == LDAC_ABR_TIER_HQ) {
                if (s->hq_fails < LDAC_ABR_MAX_HQ_FAILS) s->hq_fails++;
                if (s->hq_fails >= LDAC_ABR_MAX_HQ_FAILS) {
                    s->blocked_tier = LDAC_ABR_TIER_HQ;
                }
            }
        }

        s->tier = next_tier;
        sat_inc_u32(&s->downgrades);
        s->steady_windows = 0U;
        s->last_was_upgrade = 0;
        return prev_tier - next_tier;
    }

    int is_clean = (w->delta_packets > 0U &&
                    w->delta_dropped_late == 0U &&
                    w->delta_eagain <= LDAC_ABR_CLEAN_MAX_EAGAIN &&
                    w->window_max_stall_us < LDAC_ABR_CLEAN_MAX_STALL_US);

    if (!is_clean) {
        s->clean_streak = 0U;
        sat_inc_u32(&s->steady_windows);
        return 0;
    }

    sat_inc_u32(&s->clean_streak);
    sat_inc_u32(&s->steady_windows);

    if (s->penalty > 1 &&
        s->unstable_ceiling >= 0 &&
        s->tier <= s->unstable_ceiling &&
        s->clean_streak >= LDAC_ABR_PENALTY_RESET_WINDOWS) {
        s->penalty = 1;
        s->hq_fails = 0;
        s->unstable_ceiling = LDAC_ABR_TIER_NONE;
    }

    if (s->tier > LDAC_ABR_TIER_HQ &&
        (s->blocked_tier == LDAC_ABR_TIER_NONE || (s->tier - 1) > s->blocked_tier)) {
        uint32_t base = LDAC_ABR_UPGRADE_BASE_WINDOWS -
                        LDAC_ABR_UPGRADE_TIER_STEP * (uint32_t)s->tier;
        uint32_t mult = 1U;
        if (s->unstable_ceiling >= 0 && (s->tier - 1) <= s->unstable_ceiling) {
            mult = (uint32_t)s->penalty;
        }
        uint32_t horizon = base * mult;
        if (s->clean_streak >= horizon) {
            s->tier -= 1;
            sat_inc_u32(&s->upgrades);
            s->clean_streak = 0U;
            s->steady_windows = 0U;
            s->last_was_upgrade = 1;
            return 1;
        }
    }

    return 0;
}
