// SPDX-License-Identifier: GPL-3.0-only
// Pure C11 helpers for the local Mac->BT TX meter.
// Reports delivery ratio before/at the local classic.xpc write(); does not measure RF link loss.

#pragma once

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint64_t packets;
    uint64_t dropped_late;
    uint64_t eagain;
    uint64_t splits;
    uint64_t bytes;
} tx_meter_counters;

static inline tx_meter_counters tx_meter_delta(tx_meter_counters cur, tx_meter_counters prev) {
    tx_meter_counters d;
    d.packets = cur.packets >= prev.packets ? cur.packets - prev.packets : cur.packets;
    d.dropped_late =
        cur.dropped_late >= prev.dropped_late ? cur.dropped_late - prev.dropped_late : cur.dropped_late;
    d.eagain = cur.eagain >= prev.eagain ? cur.eagain - prev.eagain : cur.eagain;
    d.splits = cur.splits >= prev.splits ? cur.splits - prev.splits : cur.splits;
    d.bytes = cur.bytes >= prev.bytes ? cur.bytes - prev.bytes : cur.bytes;
    return d;
}

// Converts bytes transferred over elapsed_ms into kbit/s (bytes * 8 bits / ms = kbit/s).
static inline uint64_t tx_meter_wire_kbps(uint64_t delta_bytes, uint64_t elapsed_ms) {
    if (delta_bytes == 0 || elapsed_ms == 0) return 0;
    __uint128_t kbps = ((__uint128_t)delta_bytes * 8U) / elapsed_ms;
    return kbps > UINT64_MAX ? UINT64_MAX : (uint64_t)kbps;
}

static inline int tx_meter_format_bar_title(char *out, size_t cap, int abr_kbps,
                                            uint64_t wire_kbps) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    int n;
    if (abr_kbps > 0) {
        n = snprintf(out, cap, " %dk", abr_kbps);
    } else if (wire_kbps > 0) {
        n = snprintf(out, cap, " %lluk", (unsigned long long)wire_kbps);
    } else {
        return 0;
    }
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    return (size_t)n >= cap ? (int)(cap - 1) : n;
}

// Returns sent / (sent + dropped_late) in tenths of a percent (0..1000), or -1 if total == 0.
static inline int tx_meter_delivery_permille(uint64_t sent, uint64_t dropped_late) {
    __uint128_t total = (__uint128_t)sent + (__uint128_t)dropped_late;
    if (total == 0) return -1;
    return (int)(((__uint128_t)sent * 1000U) / total);
}

static inline int tx_meter_format_ex(char *out, size_t cap, tx_meter_counters win,
                                     tx_meter_counters total, uint64_t elapsed_ms, int abr_kbps) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';

    int win_pm = tx_meter_delivery_permille(win.packets, win.dropped_late);
    int tot_pm = tx_meter_delivery_permille(total.packets, total.dropped_late);
    int n;

    if (win_pm < 0) {
        if (tot_pm < 0) {
            if (abr_kbps > 0) {
                n = snprintf(out, cap, "TX Mac→BT: — · alvo %dk · não mede RF", abr_kbps);
            } else {
                n = snprintf(out, cap, "TX Mac→BT: — (não mede RF)");
            }
        } else {
            if (abr_kbps > 0) {
                n = snprintf(out, cap,
                             "TX Mac→BT: — (sessão: %d.%d%%, %llu perd.) · alvo %dk · não mede RF",
                             tot_pm / 10, tot_pm % 10,
                             (unsigned long long)total.dropped_late, abr_kbps);
            } else {
                n = snprintf(out, cap,
                             "TX Mac→BT: — (sessão: %d.%d%%, %llu perd.) · não mede RF",
                             tot_pm / 10, tot_pm % 10,
                             (unsigned long long)total.dropped_late);
            }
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

    if (abr_kbps > 0) {
        n = snprintf(out + pos, cap - pos, " · alvo %dk", abr_kbps);
        if (n < 0) return (int)pos;
        if ((size_t)n >= cap - pos) return (int)(cap - 1);
        pos += (size_t)n;
    }
    if (elapsed_ms > 0 && win.bytes > 0) {
        uint64_t wire_kbps = tx_meter_wire_kbps(win.bytes, elapsed_ms);
        if (wire_kbps > 0) {
            n = snprintf(out + pos, cap - pos, " · %llu kbps", (unsigned long long)wire_kbps);
            if (n < 0) return (int)pos;
            if ((size_t)n >= cap - pos) return (int)(cap - 1);
            pos += (size_t)n;
        }
    }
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

static inline int tx_meter_format(char *out, size_t cap, tx_meter_counters win,
                                  tx_meter_counters total) {
    return tx_meter_format_ex(out, cap, win, total, 0, 0);
}

static inline const char *tx_meter_find_n(const char *hay, size_t hay_len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0 || hay_len < nlen) return NULL;
    for (size_t i = 0; i <= hay_len - nlen; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0) return hay + i;
    }
    return NULL;
}

static inline int tx_meter_match_kbps(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if ((size_t)(end - p) < 4) return 0;
    if (!(tolower((unsigned char)p[0]) == 'k' &&
          tolower((unsigned char)p[1]) == 'b' &&
          tolower((unsigned char)p[2]) == 'p' &&
          tolower((unsigned char)p[3]) == 's')) {
        return 0;
    }
    if ((size_t)(end - p) == 4) return 1;
    char after = p[4];
    return after == ' ' || after == '\t' || after == ',' || after == '.' ||
           after == ';' || after == ')';
}

static inline unsigned int tx_meter_parse_kbps_in_span(const char *start, const char *end) {
    // Prefer "max: <int> kbps" when present on the line.
    const char *max_pos = tx_meter_find_n(start, (size_t)(end - start), "max: ");
    if (max_pos) {
        const char *p = max_pos + 5;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p < end && isdigit((unsigned char)*p)) {
            uint64_t v = 0;
            int overflow = 0;
            while (p < end && isdigit((unsigned char)*p)) {
                if (v >= 100000U) overflow = 1;
                else v = v * 10U + (uint64_t)(*p - '0');
                p++;
            }
            if (!overflow && v > 0 && v <= 99999U && tx_meter_match_kbps(p, end))
                return (unsigned int)v;
        }
    }
    // Fallback: any unsigned integer immediately followed by optional whitespace and "kbps".
    const char *p = start;
    while (p < end) {
        if (isdigit((unsigned char)*p)) {
            const char *num_start = p;
            uint64_t v = 0;
            int overflow = 0;
            while (p < end && isdigit((unsigned char)*p)) {
                if (v >= 100000U) overflow = 1;
                else v = v * 10U + (uint64_t)(*p - '0');
                p++;
            }
            if (num_start == start || (!isdigit((unsigned char)num_start[-1]) &&
                                       num_start[-1] != '.')) {
                if (!overflow && v > 0 && v <= 99999U && tx_meter_match_kbps(p, end))
                    return (unsigned int)v;
            }
            continue;
        }
        p++;
    }
    return 0;
}

// Extracts the last macOS A2DP configured codec from bluetoothd Server.A2DP log text.
// Only lines containing both "A2DP configured" and "Codec: " are accepted; returns 1 on match, 0 otherwise.
static inline int tx_meter_parse_macos_a2dp_codec(const char *log_text, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (cap == 1 || !log_text) return 0;

    int found = 0;
    char best_codec[17] = {0};
    unsigned int best_kbps = 0;

    const char *line = log_text;
    while (*line != '\0') {
        const char *nl = strchr(line, '\n');
        const char *line_end = nl ? nl : line + strlen(line);
        const char *trim_end = line_end;
        while (trim_end > line && trim_end[-1] == '\r') trim_end--;
        size_t line_len = (size_t)(trim_end - line);

        if (tx_meter_find_n(line, line_len, "A2DP configured") != NULL) {
            const char *codec_marker = tx_meter_find_n(line, line_len, "Codec: ");
            if (codec_marker) {
                const char *cstart = codec_marker + 7;
                while (cstart < trim_end && (*cstart == ' ' || *cstart == '\t')) cstart++;

                char norm[17] = {0};
                size_t rem = (size_t)(trim_end - cstart);
                if (rem >= 12 && memcmp(cstart, "MPEG-2,4 AAC", 12) == 0) {
                    size_t k = 12;
                    if (rem >= 15 && memcmp(cstart + 12, "-LC", 3) == 0) k = 15;
                    if (rem == k || cstart[k] == ' ' || cstart[k] == '\t' ||
                        cstart[k] == ',' || cstart[k] == '.') {
                        memcpy(norm, "AAC", 4);
                    }
                }
                if (norm[0] == '\0') {
                    const char *cend = cstart;
                    while (cend < trim_end && *cend != ',' && *cend != '.') cend++;
                    while (cend > cstart && (cend[-1] == ' ' || cend[-1] == '\t')) cend--;
                    size_t raw_len = (size_t)(cend - cstart);
                    if ((raw_len == 6 && memcmp(cstart, "AAC-LC", 6) == 0) ||
                        (raw_len == 3 && memcmp(cstart, "AAC", 3) == 0)) {
                        memcpy(norm, "AAC", 4);
                    } else if (raw_len == 3 && memcmp(cstart, "SBC", 3) == 0) {
                        memcpy(norm, "SBC", 4);
                    } else {
                        size_t j = 0;
                        for (const char *p = cstart; p < cend && j < 16; p++) {
                            unsigned char ch = (unsigned char)*p;
                            if (isalnum(ch) || ch == '.' || ch == '_' || ch == '-') {
                                norm[j++] = (char)ch;
                            }
                        }
                        norm[j] = '\0';
                    }
                }

                if (norm[0] != '\0') {
                    memcpy(best_codec, norm, sizeof(best_codec));
                    best_kbps = tx_meter_parse_kbps_in_span(cstart, trim_end);
                    found = 1;
                }
            }
        }

        if (!nl) break;
        line = nl + 1;
    }

    if (!found) return 0;
    if (best_kbps > 0) {
        (void)snprintf(out, cap, "%s %uk", best_codec, best_kbps);
    } else {
        (void)snprintf(out, cap, "%s", best_codec);
    }
    return 1;
}
