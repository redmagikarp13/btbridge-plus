// SPDX-License-Identifier: GPL-3.0-only
// Deterministic table-driven unit tests for the five-step LDAC ABR controller (spec 015 REQ-1).

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ldac_abr.h"

// Total assertions main() must execute, counting [meta]:
//   A. Ladder rates & init                         = 41
//   B. Warmup (6 windows) + post-warmup window 7   = 11
//   C. Downgrades & severe collapse (-2 / clamp)   = 38
//   D. Upgrade cadence (12-2*tier) & noise reset   = 27
//   E. Exponential backoff, ceiling, HQ cap & 40w  = 108
//   F. Guards, neutral reset & non-cumulative      = 70
//   G. Pre-blocked HQ cap (<=660 kbps mode)        = 119
//   [meta] self-count                              =  1
// Total                                            = 415
#define kExpectedAssertions 415

static int checks;
static int failures;

static void expect_eq_i(const char *what, int got, int want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %d, want %d\n", what, got, want);
        failures++;
    }
}

static void expect_eq_u32(const char *what, uint32_t got, uint32_t want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %u, want %u\n", what, got, want);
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

static const ldac_abr_window kCleanWin = {31, 0, 0, 4000};

static void run_warmup_clean(ldac_abr_state *s) {
    for (uint32_t i = 0; i < LDAC_ABR_WARMUP_WINDOWS; i++) {
        (void)ldac_abr_update(s, &kCleanWin);
    }
}

static int run_windows(ldac_abr_state *s, ldac_abr_window w, uint32_t count) {
    int last = 0;
    for (uint32_t i = 0; i < count; i++) {
        last = ldac_abr_update(s, &w);
    }
    return last;
}

static void test_section_a_rates_and_init(void) {
    static const struct {
        int tier;
        int rate_48k;
        int rate_44k;
        const char *name;
    } kLadder[] = {
        {0, 990, 909, "HQ"},
        {1, 660, 606, "SQ"},
        {2, 492, 452, "Q0"},
        {3, 396, 363, "Q1"},
        {4, 330, 303, "MQ"},
    };

    for (size_t i = 0; i < sizeof kLadder / sizeof kLadder[0]; i++) {
        expect_eq_i("kbps 48k", ldac_abr_tier_kbps(kLadder[i].tier, 48000), kLadder[i].rate_48k);
        expect_eq_i("kbps 96k", ldac_abr_tier_kbps(kLadder[i].tier, 96000), kLadder[i].rate_48k);
        expect_eq_i("kbps 44.1k", ldac_abr_tier_kbps(kLadder[i].tier, 44100), kLadder[i].rate_44k);
        expect_eq_i("kbps 88.2k", ldac_abr_tier_kbps(kLadder[i].tier, 88200), kLadder[i].rate_44k);
        expect_true("tier name", strcmp(ldac_abr_tier_name(kLadder[i].tier), kLadder[i].name) == 0);
    }
    expect_eq_i("kbps invalid -1", ldac_abr_tier_kbps(-1, 48000), 0);
    expect_eq_i("kbps invalid 5", ldac_abr_tier_kbps(5, 48000), 0);
    expect_eq_i("kbps invalid rate 0", ldac_abr_tier_kbps(1, 0), 0);
    expect_eq_i("kbps invalid rate -1", ldac_abr_tier_kbps(1, -1), 0);
    expect_eq_i("kbps invalid rate 16000", ldac_abr_tier_kbps(1, 16000), 0);
    expect_eq_i("kbps invalid rate 44101", ldac_abr_tier_kbps(1, 44101), 0);
    expect_true("tier name -1 -> ?", strcmp(ldac_abr_tier_name(-1), "?") == 0);
    expect_true("tier name 5 -> ?", strcmp(ldac_abr_tier_name(5), "?") == 0);

    ldac_abr_state s;
    memset(&s, 0xA5, sizeof s);
    ldac_abr_init(&s);
    expect_eq_i("init tier == 1 (SQ)", s.tier, LDAC_ABR_TIER_SQ);
    expect_eq_i("init penalty == 1", s.penalty, 1);
    expect_eq_u32("init upgrades == 0", s.upgrades, 0);
    expect_eq_u32("init downgrades == 0", s.downgrades, 0);
    expect_eq_u32("init warmup == 6", s.warmup_left, 6);
    expect_eq_i("init unstable_ceiling == NONE", s.unstable_ceiling, LDAC_ABR_TIER_NONE);
    expect_eq_i("init hq_fails == 0", s.hq_fails, 0);
    expect_eq_i("init blocked_tier == NONE", s.blocked_tier, LDAC_ABR_TIER_NONE);
}

static void test_section_b_warmup(void) {
    static const ldac_abr_window kStartupBurst[6] = {
        {25, 20, 11, 8000},
        {28, 17, 9,  8000},
        {30, 15, 8,  8000},
        {31, 13, 7,  8000},
        {31, 12, 6,  8000},
        {31, 11, 5,  8000},
    };

    ldac_abr_state s;
    ldac_abr_init(&s);

    for (size_t i = 0; i < 6; i++) {
        int delta = ldac_abr_update(&s, &kStartupBurst[i]);
        expect_eq_i("warmup burst delta == 0", delta, 0);
    }
    expect_eq_i("post-warmup tier still 1", s.tier, 1);
    expect_eq_u32("post-warmup downgrades == 0", s.downgrades, 0);
    expect_eq_i("post-warmup penalty == 1", s.penalty, 1);

    ldac_abr_window drop2 = {31, 0, 2, 5000};
    int d7 = ldac_abr_update(&s, &drop2);
    expect_eq_i("window 7 drop=2 downgrades -1", d7, -1);
    expect_eq_i("window 7 tier == 2 (Q0)", s.tier, 2);
}

static void test_section_c_downgrades_and_collapse(void) {
    static const struct {
        const char *label;
        ldac_abr_window w1;
        int has_w2;
        ldac_abr_window w2;
        int want_delta;
    } kSingleTriggers[] = {
        {"drop >= 2",          {31, 0, 2, 4000},  0, {0}, -1},
        {"eagain >= 12",       {31, 12, 0, 4000}, 0, {0}, -1},
        {"stall >= 25000",     {31, 0, 0, 25000}, 0, {0}, -1},
        {"2x light pressure",  {31, 0, 1, 4000},  1, {31, 6, 0, 4000}, -1},
    };

    for (size_t i = 0; i < sizeof kSingleTriggers / sizeof kSingleTriggers[0]; i++) {
        ldac_abr_state s;
        ldac_abr_init(&s);
        run_warmup_clean(&s);
        // Climb 1 -> 0 (10 clean windows).
        expect_eq_i("setup climb to HQ", run_windows(&s, kCleanWin, 10), 1);
        expect_eq_i("setup at tier 0", s.tier, 0);

        int d = ldac_abr_update(&s, &kSingleTriggers[i].w1);
        if (kSingleTriggers[i].has_w2) {
            expect_eq_i("light pressure 1st window holds", d, 0);
            d = ldac_abr_update(&s, &kSingleTriggers[i].w2);
        }
        expect_eq_i(kSingleTriggers[i].label, d, kSingleTriggers[i].want_delta);
        expect_eq_i("downgraded to SQ (1)", s.tier, 1);
    }

    // Continuous congestion from 660 -> 492 -> 396 -> 330 and floor clamp at 330.
    ldac_abr_state s;
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    ldac_abr_window cong = {31, 12, 0, 10000};
    expect_eq_i("660 -> 492", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("tier == 2 (Q0)", s.tier, 2);
    expect_eq_i("492 -> 396", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("tier == 3 (Q1)", s.tier, 3);
    expect_eq_i("396 -> 330", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("tier == 4 (MQ)", s.tier, 4);
    expect_eq_i("floor clamp at MQ", ldac_abr_update(&s, &cong), 0);
    expect_eq_i("still tier == 4", s.tier, 4);
    expect_eq_u32("downgrades == 3", s.downgrades, 3);

    // Severe collapse -2 tiers: 990 -> 492 (drop >= 8) and 660 -> 396 (stall >= 50000), plus clamp 396 -> 330.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    run_windows(&s, kCleanWin, 10); // tier 0
    ldac_abr_window sev_drop = {31, 0, 8, 5000};
    expect_eq_i("severe drop 990 -> 492 (-2)", ldac_abr_update(&s, &sev_drop), -2);
    expect_eq_i("tier == 2", s.tier, 2);

    ldac_abr_init(&s);
    run_warmup_clean(&s); // tier 1
    ldac_abr_window sev_stall = {31, 0, 0, 50000};
    expect_eq_i("severe stall 660 -> 396 (-2)", ldac_abr_update(&s, &sev_stall), -2);
    expect_eq_i("tier == 3", s.tier, 3);
    expect_eq_i("severe drop 396 -> 330 (-1 clamp)", ldac_abr_update(&s, &sev_drop), -1);
    expect_eq_i("tier == 4", s.tier, 4);
    uint32_t drops_at_floor = s.downgrades;
    expect_eq_i("severe collapse at floor MQ returns 0", ldac_abr_update(&s, &sev_stall), 0);
    expect_eq_i("still tier == 4 at floor", s.tier, 4);
    expect_eq_u32("downgrades unchanged at floor", s.downgrades, drops_at_floor);
}

static void test_section_d_upgrade_and_noise_reset(void) {
    ldac_abr_state s;
    ldac_abr_init(&s);
    run_warmup_clean(&s);

    // Drop to tier 4 (MQ) via two severe collapses.
    ldac_abr_window sev = {31, 0, 8, 50000};
    (void)ldac_abr_update(&s, &sev); // 1 -> 3
    (void)ldac_abr_update(&s, &sev); // 3 -> 4
    expect_eq_i("at MQ (4)", s.tier, 4);

    static const struct {
        int from_tier;
        int to_tier;
        uint32_t horizon;
    } kClimb[] = {
        {4, 3, 4},
        {3, 2, 6},
        {2, 1, 8},
        {1, 0, 10},
    };

    for (size_t i = 0; i < sizeof kClimb / sizeof kClimb[0]; i++) {
        expect_eq_i("hold before horizon", run_windows(&s, kCleanWin, kClimb[i].horizon - 1), 0);
        expect_eq_i("still at from_tier", s.tier, kClimb[i].from_tier);
        expect_eq_i("upgrade on horizon", ldac_abr_update(&s, &kCleanWin), 1);
        expect_eq_i("reached to_tier", s.tier, kClimb[i].to_tier);
    }
    expect_eq_i("ceiling clamp at HQ (0)", ldac_abr_update(&s, &kCleanWin), 0);
    expect_eq_i("still at HQ (0)", s.tier, 0);

    // Noise reset: at tier 1 (SQ), 9 clean + 1 drop=1 resets streak, then 9 clean still holds, 10th upgrades.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("9 clean holds at SQ", run_windows(&s, kCleanWin, 9), 0);
    ldac_abr_window drop1 = {31, 0, 1, 4000};
    expect_eq_i("1 drop=1 holds without downgrade", ldac_abr_update(&s, &drop1), 0);
    expect_eq_i("still SQ", s.tier, 1);
    expect_eq_u32("clean_streak reset to 0", s.clean_streak, 0);
    expect_eq_i("9 more clean still holds", run_windows(&s, kCleanWin, 9), 0);
    expect_eq_i("still SQ before 10th", s.tier, 1);
    expect_eq_i("10th clean after reset upgrades", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("upgraded to HQ", s.tier, 0);
}

static void test_section_e_exponential_backoff(void) {
    ldac_abr_state s;
    ldac_abr_init(&s);
    run_warmup_clean(&s);

    ldac_abr_window cong = {31, 0, 2, 4000};

    // 1) Climb 660 -> 990 (10 clean), fail quickly -> penalty = 2, unstable_ceiling = 0.
    expect_eq_i("climb 1->0 (10w)", run_windows(&s, kCleanWin, 10), 1);
    expect_eq_i("quick fail in HQ -> penalty=2", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("tier back to 1", s.tier, 1);
    expect_eq_i("unstable_ceiling == 0", s.unstable_ceiling, 0);
    expect_eq_i("penalty == 2", s.penalty, 2);

    // 2) Need 10*2 = 20 clean windows to retry 660 -> 990.
    expect_eq_i("19w holds at SQ (p=2)", run_windows(&s, kCleanWin, 19), 0);
    expect_eq_i("still SQ at 19w", s.tier, 1);
    expect_eq_i("20th upgrades to HQ", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("quick fail in HQ -> penalty=4", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("penalty == 4", s.penalty, 4);

    // 3) Need 10*4 = 40 clean windows to retry 660 -> 990; 3rd early HQ failure sets session soft-cap.
    expect_eq_i("39w holds at SQ (p=4)", run_windows(&s, kCleanWin, 39), 0);
    expect_eq_i("still SQ at 39w", s.tier, 1);
    expect_eq_i("40th upgrades to HQ", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("quick fail in HQ -> penalty=8", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("penalty == 8", s.penalty, 8);
    expect_eq_i("hq_fails == 3", s.hq_fails, 3);
    expect_eq_i("blocked_tier == HQ (0)", s.blocked_tier, LDAC_ABR_TIER_HQ);

    // 4) Once HQ is soft-capped, even 100 clean windows at SQ never retry HQ.
    expect_eq_i("100w clean at SQ stays capped", run_windows(&s, kCleanWin, 100), 0);
    expect_eq_i("still SQ after 100w clean", s.tier, 1);

    // 5) Drop to MQ (4): recovering 330 -> 396 -> 492 -> 660 below blocked_tier=0 uses base horizons (4,6,8).
    expect_eq_i("drop 1->2", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("drop 2->3", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("drop 3->4", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("at MQ (4)", s.tier, 4);
    expect_eq_i("unstable_ceiling still 0", s.unstable_ceiling, 0);
    expect_eq_i("penalty still 8", s.penalty, 8);

    expect_eq_i("330 -> 396 in 4w", run_windows(&s, kCleanWin, 4), 1);
    expect_eq_i("tier == 3", s.tier, 3);
    expect_eq_i("396 -> 492 in 6w", run_windows(&s, kCleanWin, 6), 1);
    expect_eq_i("tier == 2", s.tier, 2);
    expect_eq_i("492 -> 660 in 8w", run_windows(&s, kCleanWin, 8), 1);
    expect_eq_i("tier == 1", s.tier, 1);
    expect_eq_i("penalty still 8 at SQ", s.penalty, 8);

    // 6) Even 100 clean windows after recovering to SQ keep HQ soft-capped.
    expect_eq_i("100w after recovery stay at SQ", run_windows(&s, kCleanWin, 100), 0);
    expect_eq_i("still at SQ (1)", s.tier, 1);
    expect_eq_i("blocked_tier remains HQ (0)", s.blocked_tier, LDAC_ABR_TIER_HQ);
    expect_eq_i("penalty stays 8 (not reset at SQ)", s.penalty, 8);

    // 6b) With only 2 early HQ failures, HQ is still retried and 40 clean windows at HQ reset penalty+hq_fails.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("reset2 climb 1->0 (10w)", run_windows(&s, kCleanWin, 10), 1);
    expect_eq_i("reset2 fail #1", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("reset2 climb 1->0 (20w)", run_windows(&s, kCleanWin, 20), 1);
    expect_eq_i("reset2 fail #2", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("reset2 hq_fails == 2", s.hq_fails, 2);
    expect_eq_i("reset2 blocked_tier still NONE", s.blocked_tier, LDAC_ABR_TIER_NONE);
    expect_eq_i("reset2 climb 1->0 (40w)", run_windows(&s, kCleanWin, 40), 1);
    (void)run_windows(&s, kCleanWin, 39);
    expect_eq_i("39w clean at HQ keeps penalty=4", s.penalty, 4);
    (void)ldac_abr_update(&s, &kCleanWin);
    expect_eq_i("40w clean at HQ resets penalty=1", s.penalty, 1);
    expect_eq_i("40w clean at HQ resets hq_fails=0", s.hq_fails, 0);
    expect_eq_i("unstable_ceiling reset to NONE", s.unstable_ceiling, LDAC_ABR_TIER_NONE);

    // 7) Downgrade with steady_windows >= 6 does NOT trigger penalty (boundary at 6).
    // First test steady_windows == 5 triggers backoff (from fresh climb to HQ).
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("climb to HQ for boundary=5", run_windows(&s, kCleanWin, 10), 1);
    (void)run_windows(&s, kCleanWin, 5); // steady_windows == 5
    expect_eq_i("fail at steady==5 downgrades", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("fail at steady==5 sets penalty=2", s.penalty, 2);

    // Boundary steady_windows == 6 does NOT trigger backoff.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("climb to HQ for boundary=6", run_windows(&s, kCleanWin, 10), 1);
    (void)run_windows(&s, kCleanWin, 6); // steady_windows == 6
    expect_eq_i("fail at steady==6 downgrades", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("fail at steady==6 keeps penalty=1", s.penalty, 1);

    // 8) Intermediate newly upgraded tier (492 -> 660, tier 1) sets unstable_ceiling = 1.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("drop 1->2", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("climb 2->1 (8w)", run_windows(&s, kCleanWin, 8), 1);
    expect_eq_i("quick fail in SQ -> -1", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("unstable_ceiling == 1", s.unstable_ceiling, 1);
    expect_eq_i("penalty == 2", s.penalty, 2);
    expect_eq_i("15w holds at Q0 (8*2=16)", run_windows(&s, kCleanWin, 15), 0);
    expect_eq_i("16th climbs Q0 -> SQ", ldac_abr_update(&s, &kCleanWin), 1);

    // 9) Unstable ceiling at Q0 (tier 2): climbing MQ->Q1 stays 4w, Q1->Q0->SQ->HQ applies penalty=2.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("drop 1->2 (Q0)", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("drop 2->3 (Q1)", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("climb 3->2 (6w)", run_windows(&s, kCleanWin, 6), 1);
    expect_eq_i("quick fail in Q0 -> -1", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("unstable_ceiling == 2 (Q0)", s.unstable_ceiling, LDAC_ABR_TIER_Q0);
    expect_eq_i("penalty == 2", s.penalty, 2);
    expect_eq_i("drop 3->4 (MQ)", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("MQ -> Q1 below ceiling in 4w", run_windows(&s, kCleanWin, 4), 1);
    expect_eq_i("11w holds at Q1 (6*2=12)", run_windows(&s, kCleanWin, 11), 0);
    expect_eq_i("12th climbs Q1 -> Q0", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("15w holds at Q0 (8*2=16)", run_windows(&s, kCleanWin, 15), 0);
    expect_eq_i("16th climbs Q0 -> SQ", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("19w holds at SQ (10*2=20)", run_windows(&s, kCleanWin, 19), 0);
    expect_eq_i("20th climbs SQ -> HQ", ldac_abr_update(&s, &kCleanWin), 1);
    (void)run_windows(&s, kCleanWin, 40);
    expect_eq_i("40w clean at HQ resets penalty=1", s.penalty, 1);

    // 10) F-1 regression: unstable_ceiling is the LOWEST tier index that failed early, never
    // overwritten by a later, deeper failure. Scenario: HQ (tier 0) fails fast (ceiling=0,
    // penalty=2), congestion sinks us to Q0 (tier 2), we climb clean 3->2, then congestion
    // demotes 2->3 less than 6 steady windows after that upgrade. That early failure at
    // prev_tier=2 must NOT rewrite the ceiling to 2: doing so "forgets" the HQ failure and
    // reopens the 990<->660 yoyo the exponential backoff exists to close.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    expect_eq_i("f1 climb 1->0 (10w)", run_windows(&s, kCleanWin, 10), 1);
    expect_eq_i("f1 at HQ (0)", s.tier, 0);
    expect_eq_i("f1 HQ fail downgrades", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("f1 tier back to 1", s.tier, 1);
    expect_eq_i("f1 ceiling == 0", s.unstable_ceiling, 0);
    expect_eq_i("f1 penalty == 2", s.penalty, 2);
    expect_eq_i("f1 drop 1->2", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("f1 drop 2->3", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("f1 at Q1 (3)", s.tier, 3);
    expect_eq_i("f1 ceiling still 0", s.unstable_ceiling, 0);
    expect_eq_i("f1 penalty still 2", s.penalty, 2);
    expect_eq_i("f1 5w holds below tier-3 horizon", run_windows(&s, kCleanWin, 5), 0);
    expect_eq_i("f1 6th climbs 3->2", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("f1 tier == 2", s.tier, 2);
    // Early failure one tier below the recorded ceiling (downgrade 2->3, steady < 6):
    // the ceiling must stay the minimum 0, while the penalty still doubles.
    expect_eq_i("f1 fast fail at Q0 (2->3)", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("f1 tier == 3", s.tier, 3);
    expect_eq_i("f1 ceiling stays 0 (min, not overwritten)", s.unstable_ceiling, 0);
    expect_eq_i("f1 penalty doubled to 4", s.penalty, 4);
    // With ceiling=0 the recovery climb is unpenalized below the failed HQ tier: 3->2 in the
    // base 6 windows (a wrongly rewritten ceiling of 2 would demand 6*4=24) and 2->1 in the
    // base 8 (not 32).
    expect_eq_i("f1 5w holds", run_windows(&s, kCleanWin, 5), 0);
    expect_eq_i("f1 6th climbs 3->2 unpenalised", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("f1 tier == 2", s.tier, 2);
    expect_eq_i("f1 7w holds", run_windows(&s, kCleanWin, 7), 0);
    expect_eq_i("f1 8th climbs 2->1 unpenalised", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("f1 tier == 1", s.tier, 1);
    // Another early failure right after an upgrade at SQ: ceiling keeps 0, penalty 8,
    // and hq_fails MUST stay 1 (only HQ failures increment hq_fails).
    expect_eq_i("f1 fast fail 1->2", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("f1 ceiling still 0", s.unstable_ceiling, 0);
    expect_eq_i("f1 penalty == 8", s.penalty, 8);
    expect_eq_i("f1 hq_fails still 1", s.hq_fails, 1);
    expect_eq_i("f1 blocked_tier still NONE", s.blocked_tier, LDAC_ABR_TIER_NONE);
    expect_eq_i("f1 7w holds", run_windows(&s, kCleanWin, 7), 0);
    expect_eq_i("f1 8th climbs 2->1", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("f1 tier == 1", s.tier, 1);
    // The SQ -> HQ retry is still governed by the ORIGINAL ceiling 0 with the full penalty:
    // horizon 10*8 = 80 clean windows (the anti-yoyo guarantee).
    expect_eq_i("f1 79w holds at SQ (10*8=80)", run_windows(&s, kCleanWin, 79), 0);
    expect_eq_i("f1 still SQ at 79w", s.tier, 1);
    expect_eq_i("f1 80th retries SQ -> HQ", ldac_abr_update(&s, &kCleanWin), 1);
    expect_eq_i("f1 back at HQ (0)", s.tier, 0);
}

static void test_section_f_guards_and_non_cumulative(void) {
    ldac_abr_state s;
    ldac_abr_init(NULL);
    ldac_abr_init(&s);
    ldac_abr_state snap = s;

    ldac_abr_window w = kCleanWin;
    expect_eq_i("NULL state returns 0", ldac_abr_update(NULL, &w), 0);
    expect_eq_i("NULL window returns 0", ldac_abr_update(&s, NULL), 0);
    expect_true("NULL window leaves state untouched", memcmp(&s, &snap, sizeof s) == 0);

    // delta_packets == 0 is not clean for upgrade.
    run_warmup_clean(&s);
    ldac_abr_window sev = {31, 0, 8, 50000};
    (void)ldac_abr_update(&s, &sev);
    (void)ldac_abr_update(&s, &sev); // tier 4 (needs 4 clean)
    expect_eq_i("at tier 4", s.tier, 4);
    (void)run_windows(&s, kCleanWin, 3);
    ldac_abr_window idle = {0, 0, 0, 0};
    expect_eq_i("0 packets does not upgrade", ldac_abr_update(&s, &idle), 0);
    expect_eq_i("still tier 4 after 0-pkt", s.tier, 4);
    expect_eq_i("1 clean after 0-pkt does not upgrade", ldac_abr_update(&s, &kCleanWin), 0);
    expect_eq_i("still tier 4", s.tier, 4);

    // Non-cumulative signal: 20 windows of eagain=5 (sum=100) never downgrades; alternating drop=1/clean never downgrades.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    ldac_abr_window mild_eagain = {31, 5, 0, 4000};
    for (int i = 0; i < 20; i++) {
        expect_eq_i("eagain=5 holds", ldac_abr_update(&s, &mild_eagain), 0);
    }
    expect_eq_u32("20x eagain=5 downgrades==0", s.downgrades, 0);

    ldac_abr_window drop1 = {31, 0, 1, 4000};
    for (int i = 0; i < 5; i++) {
        expect_eq_i("isolated drop=1 holds", ldac_abr_update(&s, &drop1), 0);
        expect_eq_i("followed by clean holds", ldac_abr_update(&s, &kCleanWin), 0);
    }
    expect_eq_u32("alternating drop=1/clean downgrades==0", s.downgrades, 0);

    // (a) delta_packets == 0 with congestion still downgrades.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    ldac_abr_window idle_cong = {0, 0, 2, 30000};
    expect_eq_i("0-pkt congestion downgrades -1", ldac_abr_update(&s, &idle_cong), -1);
    expect_eq_i("0-pkt congestion tier == 2", s.tier, 2);

    // (b) Neutral window (eagain=3 or stall=18000) between two light-pressure windows resets light_pressure_streak.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    ldac_abr_window neutral_eagain = {31, 3, 0, 4000};
    (void)ldac_abr_update(&s, &drop1);
    expect_eq_i("neutral eagain=3 holds", ldac_abr_update(&s, &neutral_eagain), 0);
    expect_eq_i("drop=1 after neutral holds", ldac_abr_update(&s, &drop1), 0);
    expect_eq_i("still SQ after eagain=3 break", s.tier, 1);

    ldac_abr_init(&s);
    run_warmup_clean(&s);
    ldac_abr_window neutral_stall = {31, 0, 0, 18000};
    (void)ldac_abr_update(&s, &drop1);
    expect_eq_i("neutral stall=18000 holds", ldac_abr_update(&s, &neutral_stall), 0);
    expect_eq_i("drop=1 after stall=18000 holds", ldac_abr_update(&s, &drop1), 0);
    expect_eq_i("still SQ after stall=18000 break", s.tier, 1);

    // M-6: is_clean boundaries (spec 015 D-1: eagain <= 2 and stall < 15000 keep a window
    // clean for the upgrade streak; one more does not, but stays below every downgrade trigger).
    // eagain == 2 is clean: the 6th window completes the tier-3 climb (base 12-2*3 = 6).
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    (void)ldac_abr_update(&s, &sev); // 1 -> 3 (severe collapse, past the 6 warmup windows)
    expect_eq_i("clean-bound setup tier == 3", s.tier, 3);
    expect_eq_i("clean-bound 5w holds", run_windows(&s, kCleanWin, 5), 0);
    ldac_abr_window ea2 = {31, 2, 0, 4000};
    expect_eq_i("eagain=2 is clean and upgrades", ldac_abr_update(&s, &ea2), 1);
    expect_eq_i("eagain=2 reached tier 2", s.tier, 2);

    // eagain == 3 is not clean (below the light-pressure floor, so a hold): it resets the
    // streak, and the climb then needs the full base of 6 windows again.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    (void)ldac_abr_update(&s, &sev); // 1 -> 3 (severe collapse, past the 6 warmup windows)
    expect_eq_i("notclean setup tier == 3", s.tier, 3);
    expect_eq_i("notclean 5w holds", run_windows(&s, kCleanWin, 5), 0);
    ldac_abr_window ea3 = {31, 3, 0, 4000};
    expect_eq_i("eagain=3 not clean holds", ldac_abr_update(&s, &ea3), 0);
    expect_eq_i("eagain=3 tier stays 3", s.tier, 3);
    expect_eq_u32("eagain=3 resets clean_streak", s.clean_streak, 0);
    expect_eq_i("5 clean after reset holds", run_windows(&s, kCleanWin, 5), 0);
    expect_eq_i("6th clean after reset upgrades", ldac_abr_update(&s, &kCleanWin), 1);

    // stall == 14999 (< 15000) is still clean ...
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    (void)ldac_abr_update(&s, &sev); // 1 -> 3 (severe collapse, past the 6 warmup windows)
    expect_eq_i("stall-bound setup tier == 3", s.tier, 3);
    expect_eq_i("stall-bound 5w holds", run_windows(&s, kCleanWin, 5), 0);
    ldac_abr_window st_lo = {31, 0, 0, 14999};
    expect_eq_i("stall=14999 is clean and upgrades", ldac_abr_update(&s, &st_lo), 1);
    expect_eq_i("stall=14999 reached tier 2", s.tier, 2);

    // ... while stall == 15000 is not (boundary is exclusive), resets the streak, and holds.
    ldac_abr_init(&s);
    run_warmup_clean(&s);
    (void)ldac_abr_update(&s, &sev); // 1 -> 3 (severe collapse, past the 6 warmup windows)
    expect_eq_i("stall-hi setup tier == 3", s.tier, 3);
    expect_eq_i("stall-hi 5w holds", run_windows(&s, kCleanWin, 5), 0);
    ldac_abr_window st_hi = {31, 0, 0, 15000};
    expect_eq_i("stall=15000 not clean holds", ldac_abr_update(&s, &st_hi), 0);
    expect_eq_i("stall=15000 tier stays 3", s.tier, 3);
    expect_eq_u32("stall=15000 resets clean_streak", s.clean_streak, 0);
    expect_eq_i("5 clean after stall reset holds", run_windows(&s, kCleanWin, 5), 0);
    expect_eq_i("6th clean after stall reset upgrades", ldac_abr_update(&s, &kCleanWin), 1);
}

static void test_section_g_cap_below_hq(void) {
    ldac_abr_state s;
    ldac_abr_init(&s);
    s.blocked_tier = LDAC_ABR_TIER_HQ;

    expect_eq_i("cap660 init tier == SQ (1)", s.tier, LDAC_ABR_TIER_SQ);
    expect_eq_i("cap660 init kbps == 660", ldac_abr_tier_kbps(s.tier, 48000), 660);
    expect_eq_i("cap660 blocked_tier == HQ (0)", s.blocked_tier, LDAC_ABR_TIER_HQ);

    // 60 consecutive clean windows (including warmup): never climbs to HQ.
    for (int i = 0; i < 60; i++) {
        expect_eq_i("cap660 clean holds at SQ", ldac_abr_update(&s, &kCleanWin), 0);
    }
    expect_eq_i("cap660 still SQ after 60w clean", s.tier, LDAC_ABR_TIER_SQ);
    expect_eq_i("cap660 still 660 kbps after 60w clean", ldac_abr_tier_kbps(s.tier, 48000), 660);
    expect_eq_u32("cap660 zero upgrades from SQ", s.upgrades, 0);

    // Congestion descends normally: SQ -> Q0 -> Q1 -> MQ (660 -> 492 -> 396 -> 330).
    ldac_abr_window cong = {31, 0, 2, 4000};
    expect_eq_i("cap660 drop 660 -> 492", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("cap660 tier == Q0", s.tier, LDAC_ABR_TIER_Q0);
    expect_eq_i("cap660 kbps == 492", ldac_abr_tier_kbps(s.tier, 48000), 492);
    expect_eq_i("cap660 drop 492 -> 396", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("cap660 tier == Q1", s.tier, LDAC_ABR_TIER_Q1);
    expect_eq_i("cap660 kbps == 396", ldac_abr_tier_kbps(s.tier, 48000), 396);
    expect_eq_i("cap660 drop 396 -> 330", ldac_abr_update(&s, &cong), -1);
    expect_eq_i("cap660 tier == MQ", s.tier, LDAC_ABR_TIER_MQ);
    expect_eq_i("cap660 kbps == 330", ldac_abr_tier_kbps(s.tier, 48000), 330);
    expect_eq_i("cap660 floor clamp at MQ", ldac_abr_update(&s, &cong), 0);
    expect_eq_i("cap660 still MQ at floor", s.tier, LDAC_ABR_TIER_MQ);

    // Clean recovery climbs MQ -> Q1 -> Q0 -> SQ (330 -> 396 -> 492 -> 660).
    expect_eq_i("cap660 climb 330 -> 396 (4w)", run_windows(&s, kCleanWin, 4), 1);
    expect_eq_i("cap660 recovered to Q1", s.tier, LDAC_ABR_TIER_Q1);
    expect_eq_i("cap660 recovered kbps == 396", ldac_abr_tier_kbps(s.tier, 48000), 396);
    expect_eq_i("cap660 climb 396 -> 492 (6w)", run_windows(&s, kCleanWin, 6), 1);
    expect_eq_i("cap660 recovered to Q0", s.tier, LDAC_ABR_TIER_Q0);
    expect_eq_i("cap660 recovered kbps == 492", ldac_abr_tier_kbps(s.tier, 48000), 492);
    expect_eq_i("cap660 climb 492 -> 660 (8w)", run_windows(&s, kCleanWin, 8), 1);
    expect_eq_i("cap660 recovered to SQ", s.tier, LDAC_ABR_TIER_SQ);
    expect_eq_i("cap660 recovered kbps == 660", ldac_abr_tier_kbps(s.tier, 48000), 660);

    // 30 more consecutive clean windows stop at SQ and never climb to HQ.
    for (int i = 0; i < 30; i++) {
        expect_eq_i("cap660 post-recovery clean holds at SQ", ldac_abr_update(&s, &kCleanWin), 0);
    }
    expect_eq_i("cap660 still SQ after 30w post-recovery", s.tier, LDAC_ABR_TIER_SQ);
    expect_eq_i("cap660 still 660 kbps post-recovery", ldac_abr_tier_kbps(s.tier, 48000), 660);
    expect_eq_i("cap660 blocked_tier remains HQ", s.blocked_tier, LDAC_ABR_TIER_HQ);
}

int main(void) {
    test_section_a_rates_and_init();
    test_section_b_warmup();
    test_section_c_downgrades_and_collapse();
    test_section_d_upgrade_and_noise_reset();
    test_section_e_exponential_backoff();
    test_section_f_guards_and_non_cumulative();
    test_section_g_cap_below_hq();

    int executed = checks + 1;
    checks++;
    if (executed != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", executed,
               kExpectedAssertions);
        failures++;
    }
    printf("%s: ldac abr: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks,
           failures);
    return failures != 0;
}
