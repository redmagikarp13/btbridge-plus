// SPDX-License-Identifier: GPL-3.0-only
// Splits concatenated AVDTP messages (as one stream read can deliver them) and checks
// every boundary. Messages are real ones captured from a WH-1000XM6.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "avdtp.h"
_Static_assert(AVDTP_START == 0x07, "AVDTP 1.3 Table 8.5: START is 0x07");
_Static_assert(AVDTP_CLOSE == 0x08, "AVDTP 1.3 Table 8.5: CLOSE is 0x08");
#include "avdtp_fixtures.h"

typedef struct {
    const char *name;
    uint8_t bytes[64];
    size_t len;
} msg;

static const msg kMessages[] = {
    {"DISCOVER accept (3 sinks)", {0x02, 0x01, 0x04, 0x08, 0x08, 0x08, 0x0c, 0x08}, 8},
    {"GET_ALL_CAPS accept (SBC)",
     {0x12, 0x0c, 0x01, 0x00, 0x07, 0x06, 0x00, 0x00, 0x3f, 0xff, 0x02, 0x35, 0x04, 0x02, 0x02, 0x00, 0x08, 0x00},
     18},
    // Bytes come from the shared fixture (tests/avdtp_fixtures.h), the same LDAC frame the
    // golden re-pins. Only the data source moved; the split/fuzz logic below is unchanged.
    {"GET_ALL_CAPS accept (LDAC)", {AVDTP_SINK_CAPS_LDAC_BYTES}, AVDTP_SINK_CAPS_LDAC_LEN},
    {"DISCOVER command from sink", {0x40, 0x01}, 2},
    {"SET_CONFIGURATION accept", {0x42, 0x03}, 2},
    {"DELAY_REPORT command", {0x50, 0x0d, 0x04, 0x07, 0xd0}, 5},
    // Signal ids per Bluetooth SIG AVDTP 1.3 Table 8.5: 0x07 is START, 0x08 is CLOSE.
    {"START accept", {0x62, 0x07}, 2},
    {"OPEN reject", {0x73, 0x06, 0x31}, 3},
    {"START reject", {0x83, 0x07, 0x0c, 0x31}, 4},
    {"general reject", {0x91, 0x0e}, 2},
    {"SUSPEND command from sink", {0xa0, 0x09, 0x0c}, 3},
};
#define COUNT (sizeof kMessages / sizeof kMessages[0])

int main(void) {
    int failures = 0;
    // Every ordered pair, glued together, must split back at the right place.
    for (size_t i = 0; i < COUNT; i++) {
        for (size_t j = 0; j < COUNT; j++) {
            uint8_t buf[128];
            memcpy(buf, kMessages[i].bytes, kMessages[i].len);
            memcpy(buf + kMessages[i].len, kMessages[j].bytes, kMessages[j].len);
            size_t total = kMessages[i].len + kMessages[j].len;
            size_t first = avdtp_message_length(buf, total);
            size_t second = avdtp_message_length(buf + first, total - first);
            if (first != kMessages[i].len || second != kMessages[j].len) {
                printf("FAIL: %s + %s split as %zu+%zu, expected %zu+%zu\n", kMessages[i].name, kMessages[j].name,
                       first, second, kMessages[i].len, kMessages[j].len);
                failures++;
            }
        }
    }
    printf("%s: %zu pairs, %d failures\n", failures ? "FAIL" : "OK", COUNT * COUNT, failures);

    // Untrusted input: random and truncated buffers through every parser. Run under
    // -fsanitize=address,undefined (make test-asan) to catch out-of-bounds reads.
    srand(1);
    int fuzzFailures = 0;
    for (int iter = 0; iter < 200000; iter++) {
        uint8_t buf[64];
        size_t n = (size_t)(rand() % (int)sizeof buf);
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)rand();
        // Half the time start from a real message so the grammar paths get exercised.
        if (iter & 1) {
            const msg *m = &kMessages[rand() % (int)COUNT];
            size_t keep = m->len < n ? m->len : n;
            memcpy(buf, m->bytes, keep);
        }
        size_t total = 0;
        for (size_t off = 0; off < n;) {
            size_t len = avdtp_message_length(buf + off, n - off);
            if (len == 0 || len > n - off) {
                fuzzFailures++;
                break;
            }
            avdtp_msg msgOut;
            avdtp_parse(buf + off, len, &msgOut);
            off += len;
            total = off;
        }
        if (n && total != n) fuzzFailures++;
        a2dp_codec_caps caps;
        avdtp_parse_codec(buf, n, &caps);
        avdtp_sep seps[16];
        avdtp_parse_discover(buf, n, seps, 16);
    }
    printf("%s: 200000 random buffers, %d failures\n", fuzzFailures ? "FAIL" : "OK", fuzzFailures);

    // Wide vendor capability elements (40-byte info buffer): verify parse, clamp, build, and round-trip.
    int wideFailures = 0;
    uint8_t info44[44];
    for (size_t i = 0; i < sizeof info44; i++) info44[i] = (uint8_t)(0x10u + i);
    info44[32] = 0xde;
    info44[33] = 0xef;

    uint8_t wire40[2 + 2 + 2 + 6 + 34]; // transport(2) + codec hdr(2) + audio/type(2) + vendor hdr(6) + info(34) = 46
    wire40[0] = AVDTP_CAT_MEDIA_TRANSPORT;
    wire40[1] = 0;
    wire40[2] = AVDTP_CAT_MEDIA_CODEC;
    wire40[3] = 2 + 6 + 34; // 42 (0x2a)
    wire40[4] = 0x00;
    wire40[5] = A2DP_CODEC_VENDOR;
    wire40[6] = 0x78; wire40[7] = 0x56; wire40[8] = 0x34; wire40[9] = 0x12; // vendor_id = 0x12345678u LE
    wire40[10] = 0xbc; wire40[11] = 0x9a;                                   // vendor_codec_id = 0x9abcu LE
    memcpy(wire40 + 12, info44, 34);

    a2dp_codec_caps parsed40;
    if (!avdtp_parse_codec(wire40, sizeof wire40, &parsed40) ||
        parsed40.codec_type != A2DP_CODEC_VENDOR ||
        parsed40.vendor_id != 0x12345678u ||
        parsed40.vendor_codec_id != 0x9abcu ||
        parsed40.info_len != 34 ||
        parsed40.info[32] != 0xde ||
        parsed40.info[33] != 0xef ||
        memcmp(parsed40.info, info44, 34) != 0) {
        printf("FAIL: wide vendor parse did not preserve 34-byte info (info_len=%zu, [32]=0x%02x, [33]=0x%02x)\n",
               parsed40.info_len, parsed40.info[32], parsed40.info[33]);
        wideFailures++;
    }

    uint8_t wire44[2 + 2 + 2 + 6 + 44]; // 56 bytes
    wire44[0] = AVDTP_CAT_MEDIA_TRANSPORT;
    wire44[1] = 0;
    wire44[2] = AVDTP_CAT_MEDIA_CODEC;
    wire44[3] = 2 + 6 + 44; // 52
    wire44[4] = 0x00;
    wire44[5] = A2DP_CODEC_VENDOR;
    wire44[6] = 0x78; wire44[7] = 0x56; wire44[8] = 0x34; wire44[9] = 0x12;
    wire44[10] = 0xbc; wire44[11] = 0x9a;
    memcpy(wire44 + 12, info44, 44);

    a2dp_codec_caps clamped;
    if (!avdtp_parse_codec(wire44, sizeof wire44, &clamped) ||
        clamped.info_len != 40 ||
        memcmp(clamped.info, info44, 40) != 0) {
        printf("FAIL: wide vendor parse clamp expected info_len=40, got %zu\n", clamped.info_len);
        wideFailures++;
    }

    uint8_t cfg[54];
    memset(cfg, 0x5a, sizeof cfg);
    size_t built = avdtp_build_set_configuration(10, 1, A2DP_CODEC_VENDOR, 0x12345678u, 0x9abcu, info44, 34, cfg, 54);
    if (built != 48 ||
        cfg[0] != (10 << 2) || cfg[1] != (1 << 2) ||
        cfg[2] != AVDTP_CAT_MEDIA_TRANSPORT || cfg[3] != 0 ||
        cfg[4] != AVDTP_CAT_MEDIA_CODEC || cfg[5] != 0x2a ||
        cfg[6] != 0x00 || cfg[7] != A2DP_CODEC_VENDOR ||
        memcmp(cfg + 8, wire40 + 6, 6) != 0 ||
        memcmp(cfg + 14, info44, 34) != 0) {
        printf("FAIL: wide vendor set_configuration build failed (built=%zu, cat=0x%02x, len=0x%02x)\n",
               built, cfg[4], cfg[5]);
        wideFailures++;
    }

    a2dp_codec_caps back;
    if (!avdtp_parse_codec(cfg + 2, 46, &back) ||
        back.codec_type != A2DP_CODEC_VENDOR ||
        back.vendor_id != 0x12345678u ||
        back.vendor_codec_id != 0x9abcu ||
        back.info_len != 34 ||
        back.info[32] != 0xde ||
        back.info[33] != 0xef ||
        memcmp(back.info, info44, 34) != 0) {
        printf("FAIL: wide vendor set_configuration round-trip failed (info_len=%zu)\n", back.info_len);
        wideFailures++;
    }

    uint8_t exact[48];
    memset(exact, 0x5a, sizeof exact);
    size_t builtExact = avdtp_build_set_configuration(10, 1, A2DP_CODEC_VENDOR, 0x12345678u, 0x9abcu, info44, 34, exact, 48);
    if (builtExact != 48 || memcmp(exact, cfg, 48) != 0) {
        printf("FAIL: wide vendor set_configuration exact cap=48 returned %zu\n", builtExact);
        wideFailures++;
    }

    uint8_t shortBuf[47];
    uint8_t sentinel47[47];
    memset(shortBuf, 0x5a, sizeof shortBuf);
    memset(sentinel47, 0x5a, sizeof sentinel47);
    size_t builtShort = avdtp_build_set_configuration(10, 1, A2DP_CODEC_VENDOR, 0x12345678u, 0x9abcu, info44, 34, shortBuf, 47);
    if (builtShort != 0 || memcmp(shortBuf, sentinel47, sizeof shortBuf) != 0) {
        printf("FAIL: wide vendor set_configuration cap=47 returned %zu or modified buffer\n", builtShort);
        wideFailures++;
    }

    printf("%s: wide vendor element checks, %d failures\n", wideFailures ? "FAIL" : "OK", wideFailures);
    return failures != 0 || fuzzFailures != 0 || wideFailures != 0;
}
