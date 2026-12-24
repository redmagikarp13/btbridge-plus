// SPDX-License-Identifier: GPL-3.0-only
// Unit tests for local Mac->BT TX meter helpers (header-only C11, zero Foundation/Obj-C).

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "tx_meter.h"

static int checks;
static int failures;

static void expect_eq_i(const char *what, int got, int want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %d, want %d\n", what, got, want);
        failures++;
    }
}

static void expect_eq_u64(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %llu, want %llu\n", what,
               (unsigned long long)got, (unsigned long long)want);
        failures++;
    }
}

static void expect_str(const char *what, const char *got, const char *want) {
    checks++;
    if (strcmp(got, want) != 0) {
        printf("FAIL: %s: got \"%s\", want \"%s\"\n", what, got, want);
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

static void test_permille(void) {
    expect_eq_i("0/0 -> -1", tx_meter_delivery_permille(0, 0), -1);
    expect_eq_i("100/0 -> 1000", tx_meter_delivery_permille(100, 0), 1000);
    expect_eq_i("99/1 -> 990", tx_meter_delivery_permille(99, 1), 990);
    expect_eq_i("0/5 -> 0", tx_meter_delivery_permille(0, 5), 0);
    expect_eq_i("1999/1 -> 999", tx_meter_delivery_permille(1999, 1), 999);
    expect_eq_i("overflow half/0 -> 1000",
                tx_meter_delivery_permille(UINT64_MAX / 2, 0), 1000);
    expect_eq_i("overflow half/half -> 500",
                tx_meter_delivery_permille(UINT64_MAX / 2, UINT64_MAX / 2), 500);
    expect_eq_i("overflow max/max -> 500",
                tx_meter_delivery_permille(UINT64_MAX, UINT64_MAX), 500);
    expect_eq_i("overflow max/0 -> 1000",
                tx_meter_delivery_permille(UINT64_MAX, 0), 1000);
    expect_eq_i("overflow 0/max -> 0",
                tx_meter_delivery_permille(0, UINT64_MAX), 0);
}

static void test_delta(void) {
    tx_meter_counters prev = {100, 3, 5, 2};
    tx_meter_counters cur = {150, 4, 5, 6};
    tx_meter_counters d = tx_meter_delta(cur, prev);
    expect_eq_u64("delta normal packets", d.packets, 50);
    expect_eq_u64("delta normal dropped_late", d.dropped_late, 1);
    expect_eq_u64("delta normal eagain", d.eagain, 0);
    expect_eq_u64("delta normal splits", d.splits, 4);

    tx_meter_counters reset = {12, 1, 2, 0};
    tx_meter_counters dr = tx_meter_delta(reset, prev);
    expect_eq_u64("delta reset packets", dr.packets, 12);
    expect_eq_u64("delta reset dropped_late", dr.dropped_late, 1);
    expect_eq_u64("delta reset eagain", dr.eagain, 2);
    expect_eq_u64("delta reset splits", dr.splits, 0);

    tx_meter_counters mixed = {10, 5, 2, 7};
    tx_meter_counters dm = tx_meter_delta(mixed, prev);
    expect_eq_u64("delta mixed packets reset", dm.packets, 10);
    expect_eq_u64("delta mixed dropped sub", dm.dropped_late, 2);
    expect_eq_u64("delta mixed eagain reset", dm.eagain, 2);
    expect_eq_u64("delta mixed splits sub", dm.splits, 5);
}

static void test_format(void) {
    char buf[256];
    tx_meter_counters zero = {0, 0, 0, 0};

    int n = tx_meter_format(buf, sizeof buf, zero, zero);
    expect_str("idle 0/0", buf, "TX Mac→BT: — (não mede RF)");
    expect_eq_i("idle 0/0 len", n, (int)strlen(buf));
    expect_true("no NaN", strstr(buf, "NaN") == NULL && strstr(buf, "nan") == NULL);
    expect_true("no inf", strstr(buf, "inf") == NULL && strstr(buf, "INF") == NULL);

    tx_meter_counters tot_only = {98, 2, 0, 0};
    n = tx_meter_format(buf, sizeof buf, zero, tot_only);
    expect_str("zero win with session", buf,
               "TX Mac→BT: — (sessão: 98.0%, 2 perd.) · não mede RF");
    expect_eq_i("zero win with session len", n, (int)strlen(buf));

    tx_meter_counters win100 = {100, 0, 0, 0};
    tx_meter_counters tot100 = {1999, 1, 0, 0};
    n = tx_meter_format(buf, sizeof buf, win100, tot100);
    expect_str("100.0% win / 99.9% session", buf,
               "TX Mac→BT: 100.0% · 0 perd. (sessão: 99.9%, 1 perd.) · não mede RF");
    expect_eq_i("100.0% len", n, (int)strlen(buf));
    expect_true("no Link 100%", strstr(buf, "Link 100%") == NULL);
    expect_true("no chegando", strstr(buf, "chegando") == NULL);

    tx_meter_counters win_ea = {99, 1, 4, 0};
    n = tx_meter_format(buf, sizeof buf, win_ea, win_ea);
    expect_str("with eagain", buf,
               "TX Mac→BT: 99.0% · 1 perd. (sessão: 99.0%, 1 perd.) · eagain 4 · não mede RF");
    expect_eq_i("with eagain len", n, (int)strlen(buf));

    tx_meter_counters win_sp = {0, 5, 0, 3};
    n = tx_meter_format(buf, sizeof buf, win_sp, win_sp);
    expect_str("0.0% with splits", buf,
               "TX Mac→BT: 0.0% · 5 perd. (sessão: 0.0%, 5 perd.) · splits 3 · não mede RF");
    expect_eq_i("0.0% with splits len", n, (int)strlen(buf));

    tx_meter_counters win_both = {1999, 1, 7, 2};
    tx_meter_counters tot_both = {10000, 10, 20, 5};
    n = tx_meter_format(buf, sizeof buf, win_both, tot_both);
    expect_str("with eagain and splits", buf,
               "TX Mac→BT: 99.9% · 1 perd. (sessão: 99.9%, 10 perd.) · eagain 7 · splits 2 · não mede RF");
    expect_eq_i("with eagain and splits len", n, (int)strlen(buf));

    // Defensive: non-empty window with empty total must not fabricate a session percentage.
    n = tx_meter_format(buf, sizeof buf, win100, zero);
    expect_str("non-zero win / zero total", buf,
               "TX Mac→BT: 100.0% · 0 perd. (sessão: —) · não mede RF");
    expect_eq_i("non-zero win / zero total len", n, (int)strlen(buf));

    // Overflow-safe formatting.
    tx_meter_counters half = {UINT64_MAX / 2, UINT64_MAX / 2, 0, 0};
    n = tx_meter_format(buf, sizeof buf, half, half);
    expect_true("overflow format contains 50.0%", strstr(buf, "TX Mac→BT: 50.0%") == buf);
    expect_true("overflow format contains não mede RF", strstr(buf, "não mede RF") != NULL);
    expect_eq_i("overflow format len", n, (int)strlen(buf));

    // Edge cases: NULL out, cap == 0, cap == 1, cap == 16 with guard sentinel.
    expect_eq_i("NULL out returns 0", tx_meter_format(NULL, 64, win100, tot100), 0);
    buf[0] = 'X';
    expect_eq_i("cap 0 returns 0", tx_meter_format(buf, 0, win100, tot100), 0);
    expect_eq_i("cap 0 leaves buf untouched", (unsigned char)buf[0], 'X');

    char small1[4] = {'A', 'B', 'C', 'D'};
    expect_eq_i("cap 1 returns 0", tx_meter_format(small1, 1, win100, tot100), 0);
    expect_eq_i("cap 1 NUL", small1[0], '\0');
    expect_eq_i("cap 1 guard", small1[1], 'B');

    char small16[20];
    memset(small16, 0x5A, sizeof small16);
    n = tx_meter_format(small16, 16, win_both, tot_both);
    expect_eq_i("cap 16 clamped len", n, 15);
    expect_eq_i("cap 16 NUL terminated", small16[15], '\0');
    expect_eq_i("cap 16 guard[16]", (unsigned char)small16[16], 0x5A);
    expect_eq_i("cap 16 guard[19]", (unsigned char)small16[19], 0x5A);
    expect_eq_i("cap 16 strlen == 15", (int)strlen(small16), 15);
}

int main(void) {
    test_permille();
    test_delta();
    test_format();
    printf("%s: tx meter: %d assertions, %d failures\n",
           failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
