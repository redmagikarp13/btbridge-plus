// SPDX-License-Identifier: GPL-3.0-only
// Pure C11 helpers for the local Mac->BT TX meter.
// Reports delivery ratio before/at the local classic.xpc write(); does not measure RF link loss.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

typedef struct {
    uint64_t packets;
    uint64_t dropped_late;
    uint64_t eagain;
    uint64_t splits;
} tx_meter_counters;

static inline tx_meter_counters tx_meter_delta(tx_meter_counters cur, tx_meter_counters prev) {
    tx_meter_counters d;
    d.packets = cur.packets >= prev.packets ? cur.packets - prev.packets : cur.packets;
    d.dropped_late =
        cur.dropped_late >= prev.dropped_late ? cur.dropped_late - prev.dropped_late : cur.dropped_late;
    d.eagain = cur.eagain >= prev.eagain ? cur.eagain - prev.eagain : cur.eagain;
    d.splits = cur.splits >= prev.splits ? cur.splits - prev.splits : cur.splits;
    return d;
}

// Returns sent / (sent + dropped_late) in tenths of a percent (0..1000), or -1 if total == 0.
static inline int tx_meter_delivery_permille(uint64_t sent, uint64_t dropped_late) {
    __uint128_t total = (__uint128_t)sent + (__uint128_t)dropped_late;
    if (total == 0) return -1;
    return (int)(((__uint128_t)sent * 1000U) / total);
}

static inline int tx_meter_format(char *out, size_t cap, tx_meter_counters win,
                                  tx_meter_counters total) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';

    int win_pm = tx_meter_delivery_permille(win.packets, win.dropped_late);
    int tot_pm = tx_meter_delivery_permille(total.packets, total.dropped_late);
    int n;

    if (win_pm < 0) {
        if (tot_pm < 0) {
            n = snprintf(out, cap, "TX Mac→BT: — (não mede RF)");
        } else {
            n = snprintf(out, cap,
                         "TX Mac→BT: — (sessão: %d.%d%%, %llu perd.) · não mede RF",
                         tot_pm / 10, tot_pm % 10,
                         (unsigned long long)total.dropped_late);
        }
        if (n < 0) {
            out[0] = '\0';
            return 0;
        }
        return (size_t)n >= cap ? (int)(cap - 1) : n;
    }

    size_t pos = 0;
    if (tot_pm < 0) {
        n = snprintf(out + pos, cap - pos,
                     "TX Mac→BT: %d.%d%% · %llu perd. (sessão: —)",
                     win_pm / 10, win_pm % 10,
                     (unsigned long long)win.dropped_late);
    } else {
        n = snprintf(out + pos, cap - pos,
                     "TX Mac→BT: %d.%d%% · %llu perd. (sessão: %d.%d%%, %llu perd.)",
                     win_pm / 10, win_pm % 10,
                     (unsigned long long)win.dropped_late,
                     tot_pm / 10, tot_pm % 10,
                     (unsigned long long)total.dropped_late);
    }
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    if ((size_t)n >= cap - pos) return (int)(cap - 1);
    pos += (size_t)n;

    if (win.eagain > 0) {
        n = snprintf(out + pos, cap - pos, " · eagain %llu",
                     (unsigned long long)win.eagain);
        if (n < 0) return (int)pos;
        if ((size_t)n >= cap - pos) return (int)(cap - 1);
        pos += (size_t)n;
    }
    if (win.splits > 0) {
        n = snprintf(out + pos, cap - pos, " · splits %llu",
                     (unsigned long long)win.splits);
        if (n < 0) return (int)pos;
        if ((size_t)n >= cap - pos) return (int)(cap - 1);
        pos += (size_t)n;
    }
    n = snprintf(out + pos, cap - pos, " · não mede RF");
    if (n < 0) return (int)pos;
    if ((size_t)n >= cap - pos) return (int)(cap - 1);
    pos += (size_t)n;
    return (int)pos;
}
