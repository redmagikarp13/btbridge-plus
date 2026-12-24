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
    tx_meter_counters prev = {100, 3, 5, 2, 0};
    tx_meter_counters cur = {150, 4, 5, 6, 0};
    tx_meter_counters d = tx_meter_delta(cur, prev);
    expect_eq_u64("delta normal packets", d.packets, 50);
    expect_eq_u64("delta normal dropped_late", d.dropped_late, 1);
    expect_eq_u64("delta normal eagain", d.eagain, 0);
    expect_eq_u64("delta normal splits", d.splits, 4);

    tx_meter_counters reset = {12, 1, 2, 0, 0};
    tx_meter_counters dr = tx_meter_delta(reset, prev);
    expect_eq_u64("delta reset packets", dr.packets, 12);
    expect_eq_u64("delta reset dropped_late", dr.dropped_late, 1);
    expect_eq_u64("delta reset eagain", dr.eagain, 2);
    expect_eq_u64("delta reset splits", dr.splits, 0);

    tx_meter_counters mixed = {10, 5, 2, 7, 0};
    tx_meter_counters dm = tx_meter_delta(mixed, prev);
    expect_eq_u64("delta mixed packets reset", dm.packets, 10);
    expect_eq_u64("delta mixed dropped sub", dm.dropped_late, 2);
    expect_eq_u64("delta mixed eagain reset", dm.eagain, 2);
    expect_eq_u64("delta mixed splits sub", dm.splits, 5);
}

static void test_format(void) {
    char buf[256];
    tx_meter_counters zero = {0, 0, 0, 0, 0};

    int n = tx_meter_format(buf, sizeof buf, zero, zero);
    expect_str("idle 0/0", buf, "TX Mac→BT: — (não mede RF)");
    expect_eq_i("idle 0/0 len", n, (int)strlen(buf));
    expect_true("no NaN", strstr(buf, "NaN") == NULL && strstr(buf, "nan") == NULL);
    expect_true("no inf", strstr(buf, "inf") == NULL && strstr(buf, "INF") == NULL);

    tx_meter_counters tot_only = {98, 2, 0, 0, 0};
    n = tx_meter_format(buf, sizeof buf, zero, tot_only);
    expect_str("zero win with session", buf,
               "TX Mac→BT: — (sessão: 98.0%, 2 perd.) · não mede RF");
    expect_eq_i("zero win with session len", n, (int)strlen(buf));

    tx_meter_counters win100 = {100, 0, 0, 0, 0};
    tx_meter_counters tot100 = {1999, 1, 0, 0, 0};
    n = tx_meter_format(buf, sizeof buf, win100, tot100);
    expect_str("100.0% win / 99.9% session", buf,
               "TX Mac→BT: 100.0% · 0 perd. (sessão: 99.9%, 1 perd.) · não mede RF");
    expect_eq_i("100.0% len", n, (int)strlen(buf));
    expect_true("no Link 100%", strstr(buf, "Link 100%") == NULL);
    expect_true("no chegando", strstr(buf, "chegando") == NULL);

    tx_meter_counters win_ea = {99, 1, 4, 0, 0};
    n = tx_meter_format(buf, sizeof buf, win_ea, win_ea);
    expect_str("with eagain", buf,
               "TX Mac→BT: 99.0% · 1 perd. (sessão: 99.0%, 1 perd.) · eagain 4 · não mede RF");
    expect_eq_i("with eagain len", n, (int)strlen(buf));

    tx_meter_counters win_sp = {0, 5, 0, 3, 0};
    n = tx_meter_format(buf, sizeof buf, win_sp, win_sp);
    expect_str("0.0% with splits", buf,
               "TX Mac→BT: 0.0% · 5 perd. (sessão: 0.0%, 5 perd.) · splits 3 · não mede RF");
    expect_eq_i("0.0% with splits len", n, (int)strlen(buf));

    tx_meter_counters win_both = {1999, 1, 7, 2, 0};
    tx_meter_counters tot_both = {10000, 10, 20, 5, 0};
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
    tx_meter_counters half = {UINT64_MAX / 2, UINT64_MAX / 2, 0, 0, 0};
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

static void test_delta_bytes(void) {
    tx_meter_counters prev = {100, 3, 5, 2, 10000};
    tx_meter_counters cur = {150, 4, 5, 6, 58000};
    tx_meter_counters d = tx_meter_delta(cur, prev);
    expect_eq_u64("delta bytes normal", d.bytes, 48000);

    tx_meter_counters reset = {12, 1, 2, 0, 1234};
    tx_meter_counters dr = tx_meter_delta(reset, prev);
    expect_eq_u64("delta bytes reset", dr.bytes, 1234);
}

static void test_wire_kbps(void) {
    expect_eq_u64("wire kbps 0 bytes", tx_meter_wire_kbps(0, 1000), 0);
    expect_eq_u64("wire kbps 0 ms", tx_meter_wire_kbps(48000, 0), 0);
    expect_eq_u64("wire kbps 0/0", tx_meter_wire_kbps(0, 0), 0);
    expect_eq_u64("wire kbps 48000B/1000ms = 384", tx_meter_wire_kbps(48000, 1000), 384);
    expect_eq_u64("wire kbps 55444B/1000ms = 443", tx_meter_wire_kbps(55444, 1000), 443);
    expect_eq_u64("wire kbps large no overflow",
                    tx_meter_wire_kbps(UINT64_MAX / 8, 1), (UINT64_MAX / 8) * 8);
    expect_eq_u64("wire kbps saturate max", tx_meter_wire_kbps(UINT64_MAX, 1), UINT64_MAX);
}

static void test_bar_title(void) {
    char buf[32];
    int n;

    n = tx_meter_format_bar_title(buf, sizeof buf, 427, 384);
    expect_str("bar abr wins over wire", buf, " 427k");
    expect_eq_i("bar abr len", n, 5);

    n = tx_meter_format_bar_title(buf, sizeof buf, 0, 384);
    expect_str("bar wire when abr==0", buf, " 384k");
    expect_eq_i("bar wire len", n, 5);

    n = tx_meter_format_bar_title(buf, sizeof buf, -1, 512);
    expect_str("bar wire when abr<0", buf, " 512k");
    expect_eq_i("bar wire neg len", n, 5);

    buf[0] = 'X';
    n = tx_meter_format_bar_title(buf, sizeof buf, 0, 0);
    expect_str("bar both 0 empty", buf, "");
    expect_eq_i("bar both 0 len", n, 0);

    expect_eq_i("bar NULL out", tx_meter_format_bar_title(NULL, 16, 427, 384), 0);
    buf[0] = 'X';
    expect_eq_i("bar cap 0", tx_meter_format_bar_title(buf, 0, 427, 384), 0);
    expect_eq_i("bar cap 0 untouched", (unsigned char)buf[0], 'X');

    char small[4] = {'A', 'B', 'C', 'D'};
    n = tx_meter_format_bar_title(small, 4, 427, 384);
    expect_eq_i("bar cap 4 clamped len", n, 3);
    expect_str("bar cap 4 text", small, " 42");
}

static void test_format_ex(void) {
    char buf[256];
    tx_meter_counters zero = {0, 0, 0, 0, 0};

    int n = tx_meter_format_ex(buf, sizeof buf, zero, zero, 0, 0);
    expect_str("ex idle 0/0", buf, "TX Mac→BT: — (não mede RF)");
    expect_eq_i("ex idle 0/0 len", n, (int)strlen(buf));

    n = tx_meter_format_ex(buf, sizeof buf, zero, zero, 1000, 427);
    expect_str("ex idle with abr", buf, "TX Mac→BT: — · alvo 427k · não mede RF");
    expect_eq_i("ex idle with abr len", n, (int)strlen(buf));

    tx_meter_counters tot_only = {98, 2, 0, 0, 10000};
    n = tx_meter_format_ex(buf, sizeof buf, zero, tot_only, 1000, 427);
    expect_str("ex zero win session with abr", buf,
               "TX Mac→BT: — (sessão: 98.0%, 2 perd.) · alvo 427k · não mede RF");
    expect_eq_i("ex zero win session with abr len", n, (int)strlen(buf));

    tx_meter_counters win_abr = {100, 0, 0, 0, 55625};
    tx_meter_counters tot_abr = {1000, 0, 0, 0, 556250};
    n = tx_meter_format_ex(buf, sizeof buf, win_abr, tot_abr, 1000, 427);
    expect_str("ex abr + wire", buf,
               "TX Mac→BT: 100.0% · 0 perd. (sessão: 100.0%, 0 perd.) · alvo 427k · 445 kbps · não mede RF");
    expect_eq_i("ex abr + wire len", n, (int)strlen(buf));

    tx_meter_counters win_fixed = {187, 0, 0, 0, 48000};
    tx_meter_counters tot_fixed = {1870, 0, 0, 0, 480000};
    n = tx_meter_format_ex(buf, sizeof buf, win_fixed, tot_fixed, 1000, 0);
    expect_str("ex fixed wire only", buf,
               "TX Mac→BT: 100.0% · 0 perd. (sessão: 100.0%, 0 perd.) · 384 kbps · não mede RF");
    expect_eq_i("ex fixed wire only len", n, (int)strlen(buf));

    tx_meter_counters win_ev = {99, 1, 2, 3, 48000};
    n = tx_meter_format_ex(buf, sizeof buf, win_ev, win_ev, 1000, 427);
    expect_str("ex abr + wire + eagain + splits", buf,
               "TX Mac→BT: 99.0% · 1 perd. (sessão: 99.0%, 1 perd.) · alvo 427k · 384 kbps · eagain 2 · splits 3 · não mede RF");
    expect_eq_i("ex full len", n, (int)strlen(buf));

    expect_eq_i("ex NULL out", tx_meter_format_ex(NULL, 64, win_fixed, tot_fixed, 1000, 0), 0);
    buf[0] = 'Z';
    expect_eq_i("ex cap 0", tx_meter_format_ex(buf, 0, win_fixed, tot_fixed, 1000, 0), 0);
    expect_eq_i("ex cap 0 untouched", (unsigned char)buf[0], 'Z');
}

static void test_parse_macos_a2dp_codec(void) {
    char out[32];

    const char *aac_full =
        "2026-12-24 10:00:00.123 bluetoothd[123:456] A2DP configured at 44.1 KHz. "
        "Codec: AAC-LC, VBR max: 256 kbps. 1 frames per packet\n";
    expect_eq_i("parse AAC-LC 256k ok", tx_meter_parse_macos_a2dp_codec(aac_full, out, sizeof out), 1);
    expect_str("parse AAC-LC 256k", out, "AAC 256k");

    const char *aac_nobit = "A2DP configured at 44.1 KHz. Codec: AAC-LC\n";
    expect_eq_i("parse AAC-LC no br ok", tx_meter_parse_macos_a2dp_codec(aac_nobit, out, sizeof out), 1);
    expect_str("parse AAC-LC no br", out, "AAC");

    const char *aac_mpeg =
        "A2DP configured at 44.1 KHz. Codec: MPEG-2,4 AAC, VBR max: 256 kbps.\n";
    expect_eq_i("parse MPEG-2,4 AAC ok", tx_meter_parse_macos_a2dp_codec(aac_mpeg, out, sizeof out), 1);
    expect_str("parse MPEG-2,4 AAC", out, "AAC 256k");

    const char *sbc_plain = "A2DP configured at 44.1 KHz. Codec: SBC, Joint Stereo\n";
    expect_eq_i("parse SBC plain ok", tx_meter_parse_macos_a2dp_codec(sbc_plain, out, sizeof out), 1);
    expect_str("parse SBC plain", out, "SBC");

    const char *sbc_br = "A2DP configured at 44.1 KHz. Codec: SBC, bitrate: 328 kbps\n";
    expect_eq_i("parse SBC 328k ok", tx_meter_parse_macos_a2dp_codec(sbc_br, out, sizeof out), 1);
    expect_str("parse SBC 328k", out, "SBC 328k");

    const char *multi =
        "2026-12-24 09:00:00 bluetoothd: A2DP configured at 44.1 KHz. Codec: SBC, bitrate: 328 kbps\n"
        "2026-12-24 09:05:00 bluetoothd: AuLQ Codc SBC, BtRt 0 Kbps, AoS 0\n"
        "2026-12-24 09:10:00 bluetoothd: A2DP configured at 44.1 KHz. Codec: AAC-LC, VBR max: 256 kbps. 1 frames\n"
        "2026-12-24 09:15:00 bluetoothd: GetControllerInfo Chip BCM_4378\n";
    expect_eq_i("parse multi ok", tx_meter_parse_macos_a2dp_codec(multi, out, sizeof out), 1);
    expect_str("parse multi picks last", out, "AAC 256k");

    const char *multi_reset_br =
        "A2DP configured at 44.1 KHz. Codec: AAC-LC, VBR max: 256 kbps.\n"
        "A2DP configured at 48.0 KHz. Codec: SBC, Joint Stereo\n";
    expect_eq_i("parse multi reset ok", tx_meter_parse_macos_a2dp_codec(multi_reset_br, out, sizeof out), 1);
    expect_str("parse multi reset bitrate", out, "SBC");

    const char *aulq = "2026-12-24 09:05:00 bluetoothd: AuLQ Codc SBC, BtRt 0 Kbps, AoS 0\n";
    out[0] = 'X';
    expect_eq_i("ignore AuLQ", tx_meter_parse_macos_a2dp_codec(aulq, out, sizeof out), 0);
    expect_str("ignore AuLQ cleared", out, "");

    expect_eq_i("parse empty", tx_meter_parse_macos_a2dp_codec("", out, sizeof out), 0);
    expect_eq_i("parse NULL text", tx_meter_parse_macos_a2dp_codec(NULL, out, sizeof out), 0);
    expect_eq_i("parse garbage", tx_meter_parse_macos_a2dp_codec("hello world\nno codec\n", out, sizeof out), 0);
    expect_eq_i("parse NULL out", tx_meter_parse_macos_a2dp_codec(aac_full, NULL, 16), 0);
    out[0] = 'Q';
    expect_eq_i("parse cap 0", tx_meter_parse_macos_a2dp_codec(aac_full, out, 0), 0);
    expect_eq_i("parse cap 0 untouched", (unsigned char)out[0], 'Q');

    char tiny[6];
    memset(tiny, 0x5A, sizeof tiny);
    expect_eq_i("parse tiny cap ok", tx_meter_parse_macos_a2dp_codec(aac_full, tiny, 5), 1);
    expect_str("parse tiny cap truncated", tiny, "AAC ");
    expect_eq_i("parse tiny cap guard", (unsigned char)tiny[5], 0x5A);

    char cap1[3] = {'A', 'B', 'C'};
    expect_eq_i("parse cap 1 returns 0", tx_meter_parse_macos_a2dp_codec(aac_full, cap1, 1), 0);
    expect_eq_i("parse cap 1 NUL", cap1[0], '\0');
    expect_eq_i("parse cap 1 guard", cap1[1], 'B');

    const char *crlf =
        "A2DP configured at 44.1 KHz. Codec: SBC, bitrate: 328 kbps\r\n"
        "A2DP configured at 44.1 KHz. Codec: AAC-LC, VBR max: 256 kbps\r\n";
    expect_eq_i("parse CRLF ok", tx_meter_parse_macos_a2dp_codec(crlf, out, sizeof out), 1);
    expect_str("parse CRLF", out, "AAC 256k");

    const char *no_nl = "A2DP configured at 48.0 KHz. Codec: SBC, bitrate: 328 kbps";
    expect_eq_i("parse no trailing nl ok", tx_meter_parse_macos_a2dp_codec(no_nl, out, sizeof out), 1);
    expect_str("parse no trailing nl", out, "SBC 328k");

    const char *br_10000 = "A2DP configured at 48.0 KHz. Codec: LDAC, bitrate: 10000 kbps\n";
    expect_eq_i("parse 10000 kbps ok", tx_meter_parse_macos_a2dp_codec(br_10000, out, sizeof out), 1);
    expect_str("parse 10000 kbps", out, "LDAC 10000k");

    const char *br_overflow =
        "A2DP configured at 48.0 KHz. Codec: SBC, bitrate: 99999999999999999999 kbps\n";
    expect_eq_i("parse overflow kbps ok", tx_meter_parse_macos_a2dp_codec(br_overflow, out, sizeof out), 1);
    expect_str("parse overflow kbps omitted", out, "SBC");

    const char *br_decimal = "A2DP configured at 44.1 kbps. Codec: SBC, 44.1 kbps\n";
    expect_eq_i("parse 44.1 kbps ok", tx_meter_parse_macos_a2dp_codec(br_decimal, out, sizeof out), 1);
    expect_str("parse 44.1 kbps omitted", out, "SBC");

    const char *kbps_suffix = "A2DP configured at 48.0 KHz. Codec: SBC, 328 kbpsX\n";
    expect_eq_i("parse kbps suffix ok", tx_meter_parse_macos_a2dp_codec(kbps_suffix, out, sizeof out), 1);
    expect_str("parse kbps needs delimiter", out, "SBC");

    const char *mpeg_lc =
        "A2DP configured at 44.1 KHz. Codec: MPEG-2,4 AAC-LC, VBR max: 256 kbps.\n";
    expect_eq_i("parse MPEG-2,4 AAC-LC ok", tx_meter_parse_macos_a2dp_codec(mpeg_lc, out, sizeof out), 1);
    expect_str("parse MPEG-2,4 AAC-LC", out, "AAC 256k");
}

int main(void) {
    test_permille();
    test_delta();
    test_format();
    test_delta_bytes();
    test_wire_kbps();
    test_bar_title();
    test_format_ex();
    test_parse_macos_a2dp_codec();
    printf("%s: tx meter: %d assertions, %d failures\n",
           failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
