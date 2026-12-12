// SPDX-License-Identifier: GPL-3.0-only
// What our own source endpoint advertises (spec 003 T5, REQ-4, plan D-G): the capability element
// A2DPLink.m's localCapabilities answers a GET_CAPABILITIES / GET_ALL_CAPABILITIES with, built by
// production C out of the fields of the codec vtable that was negotiated.
//
// Why the builder is in avdtp.c and not in the link. No test binary in this repo links Obj-C, so
// bytes that live only in A2DPLink.m can be pinned by a transcription and by nothing executable:
// tests/test_codec_golden.c:782-825 is that case, and its own header says so ([T] transcription -
// it compares two arrays THIS file writes). avdtp_build_local_capability is the first version of
// those bytes a C harness can call, so every pin below is [E]: it fails when production changes.
// The helper is avdtp_build_set_configuration's symmetric twin, minus the two SEID octets a
// capability element does not carry (avdtp.h:117-139 states the SET_CONFIGURATION shape; the
// categories and their lengths are identical in both).
//
// Sources of every constant asserted here (rule 01):
//   avdtp.h:36-38   media transport / media codec category ids
//   avdtp.h:42-44   A2DP_CODEC_SBC / _AAC / _VENDOR
//   avdtp.h:47-48   LDAC vendor id 0x0000012d and codec id 0x00aa, as this repo names them
//   avdtp.h:49-50   aptX vendor id 0x0000004f and codec id 0x0001
//   avdtp_fixtures.h:13 the same LDAC identity octets as they appear little-endian on the wire
//   ldacBT.h:506-512 the four LDAC sampling-frequency bits, :535 the stereo channel mode
//   aptx_rtp.h APTX_CFG_441 / APTX_CFG_STEREO (AOSP system/stack/include/
//              a2dp_vendor_aptx_constants.h, Apache-2.0) and APTX_MAX_CONFIG_LEN
//
// Assertions: kExpectedAssertions 6, printed as its own line `aptx advertise: 6 assertions` so the
// counts the earlier tasks pinned stay untouched.
//   check_ldac 3 - the 14 octets the hardcoded array carried, byte for byte; the two lengths as
//     arithmetic; the element parsed back by avdtp_parse_codec as the codec we stream.
//   check_synthetic 1 - a vtable that belongs to no product codec, so identity copied from LDAC's
//     constants, or a vendor header written big-endian, fails here.
//   check_aptx 2 - the media codec length computed as 2 + 6 + 1 instead of LDAC's 10, and the whole
//     13-byte element.
// The [meta] guard does not count itself, the rule tests/test_codec_aptx.c:625-629 states.
//
// What is NOT asserted, stated rather than left silent: the builder's refusal rules (a buffer that
// cannot hold the element, a NULL information pointer with a non-zero length, an element no length
// octet can express) are pinned by check_build_set_configuration (tests/test_codec_golden.c:569-677).
// Those pins now run THROUGH this function, because avdtp_build_set_configuration delegates its tail
// to it; a second copy of them here would raise a count without covering one line more.

#include <stdio.h>
#include <string.h>

#include "a2dp_codec.h"
#include "aptx_rtp.h"
#include "avdtp.h"
#include "ldac_rtp.h"
// The header constants ldac_rtp.c:23-37 writes into LDAC's information element, so the two octets
// handed to the builder below are named instead of remembered.
#include "ldacBT.h"
#include "avdtp_fixtures.h"

// Total assertions main() must execute. Breakdown in the header above; the [meta] guard is what
// proves this number, not this comment.
#define kExpectedAssertions 6

#define kSentinel 0x5a   // fills every output buffer before a call, so a short write is visible
#define kHexDumpMax 32   // clamps the failure dump, as tests/test_codec_golden.c's kHexDumpMax does

static int checks;
static int failures;

static void print_hex(const uint8_t *b, size_t n) {
    if (n > kHexDumpMax) n = kHexDumpMax;
    for (size_t i = 0; i < n; i++) printf("%s%02x", i ? " " : "", b[i]);
}

// One assertion, both numbers: the length returned and the bytes at that length. Clamped like the
// golden's version so a wrong length prints a dump instead of reading off the end of the buffer.
static void expect_bytes(const char *what, const uint8_t *got, size_t n, const uint8_t *want, size_t m) {
    checks++;
    size_t cmp = n > kHexDumpMax ? kHexDumpMax : n;
    if (n != m || memcmp(got, want, cmp) != 0) {
        printf("FAIL: %s\n  got : ", what);
        print_hex(got, n);
        printf("\n  want: ");
        print_hex(want, m);
        printf("  (%zu bytes, want %zu)\n", n, m);
        failures++;
    }
}

// ---------------------------------------------------------------------------
// LDAC: the codec that works today must keep advertising exactly what it advertised before this
// task, octet for octet. The reference is the array A2DPLink.m:61-62 hardcoded (and which
// tests/test_codec_golden.c:781 pins as kLocalCaps); the identity octets come from the shared wire
// fixture and the two information octets from the ldacBT.h bits, so neither literal is quoted from
// memory. 14 = 2 + 2 + 10, the two category pairs plus the media codec body.
// ---------------------------------------------------------------------------

static void check_ldac(void) {
    static const uint8_t kInfo[2] = {
        (uint8_t)(LDACBT_SAMPLING_FREQ_044100 | LDACBT_SAMPLING_FREQ_048000 | LDACBT_SAMPLING_FREQ_088200 |
                  LDACBT_SAMPLING_FREQ_096000),
        LDACBT_CHANNEL_MODE_STEREO};
    static const uint8_t kAdvertise[14] = {AVDTP_CAT_MEDIA_TRANSPORT, 0, AVDTP_CAT_MEDIA_CODEC, 10, 0x00,
                                           A2DP_CODEC_VENDOR, AVDTP_LDAC_ID_BYTES, kInfo[0], kInfo[1]};

    uint8_t got[32];
    memset(got, kSentinel, sizeof got);
    // The production vtable's own fields (src/codec/a2dp_codec_ldac.c), exactly as A2DPLink.m hands
    // them over - not literals, so a renamed or retuned adapter changes here too.
    const size_t n = avdtp_build_local_capability(a2dp_codec_ldac.codec_type, a2dp_codec_ldac.vendor_id,
                                                  a2dp_codec_ldac.vendor_codec_id, kInfo, sizeof kInfo, got,
                                                  sizeof got);

    expect_bytes("[advertise] LDAC element == the 14 octets A2DPLink.m's hardcoded caps[] carried", got, n,
                 kAdvertise, sizeof kAdvertise);

    // The same two numbers as arithmetic, because kAdvertise above spells the length octet 10: a
    // builder that still wrote LDAC's constant would satisfy that pin and lie about the rule.
    checks++;
    const long octet = got[3];
    const long wantOctet = (long)(2 + 6 + sizeof kInfo); // media type + codec type + vendor header + info
    if (octet != wantOctet || (long)n != 2 + 2 + octet) {
        printf("FAIL: [advertise] LDAC lengths are not computed from the element: MEDIA_CODEC octet %ld"
               " (want 2 + 6 + %zu = %ld), total %ld (want 2 + 2 + octet = %ld)\n",
               octet, sizeof kInfo, wantOctet, (long)n, 2 + 2 + wantOctet);
        failures++;
    }

    // Inverse direction: a sink reads our advertisement with the same parser it reads a sink's, and
    // learns the codec we are actually going to stream. A capability element carries no SEIDs, so the
    // payload starts at the first category, and production hands the parser the same way: probeSink:
    // passes resp with no offset at all (A2DPLink.m:232), which is why this call takes got at byte 0.
    a2dp_codec_caps back;
    checks++;
    if (!avdtp_parse_codec(got, n, &back) || back.codec_type != a2dp_codec_ldac.codec_type ||
        back.vendor_id != a2dp_codec_ldac.vendor_id || back.vendor_codec_id != a2dp_codec_ldac.vendor_codec_id ||
        back.info_len != sizeof kInfo || memcmp(back.info, kInfo, sizeof kInfo) != 0) {
        printf("FAIL: [advertise] what we advertise does not parse back as the codec we stream:"
               " type 0x%02x vendor 0x%08x codec 0x%04x info_len %zu (want 0x%02x 0x%08x 0x%04x %zu)\n",
               back.codec_type, back.vendor_id, back.vendor_codec_id, back.info_len, a2dp_codec_ldac.codec_type,
               a2dp_codec_ldac.vendor_id, a2dp_codec_ldac.vendor_codec_id, sizeof kInfo);
        failures++;
    }
}

// ---------------------------------------------------------------------------
// A vtable that belongs to nothing: the element must come out of the arguments. LDAC's identity
// written anywhere inside the builder fails this, and so does a big-endian vendor header - the
// pattern 78 56 34 12 / bc 9a has one byte order that reads right.
// ---------------------------------------------------------------------------

static void check_synthetic(void) {
    static const uint8_t kInfo[3] = {0x11, 0x22, 0x33};
    static const a2dp_codec_vtable fake = {.name = "fake-codec",
                                           .codec_type = A2DP_CODEC_VENDOR,
                                           .vendor_id = 0x12345678u,
                                           .vendor_codec_id = 0x9abc,
                                           .max_config_len = sizeof kInfo};
    uint8_t want[16];
    size_t m = 0;
    want[m++] = AVDTP_CAT_MEDIA_TRANSPORT; // avdtp.h:36
    want[m++] = 0;                         // empty body
    want[m++] = AVDTP_CAT_MEDIA_CODEC;     // avdtp.h:37
    want[m++] = (uint8_t)(2 + 6 + sizeof kInfo);
    want[m++] = 0x00;                  // media type: audio
    want[m++] = fake.codec_type;       // avdtp.h:44
    want[m++] = (uint8_t)fake.vendor_id;
    want[m++] = (uint8_t)(fake.vendor_id >> 8);
    want[m++] = (uint8_t)(fake.vendor_id >> 16);
    want[m++] = (uint8_t)(fake.vendor_id >> 24);
    want[m++] = (uint8_t)fake.vendor_codec_id;
    want[m++] = (uint8_t)(fake.vendor_codec_id >> 8);
    for (size_t i = 0; i < sizeof kInfo; i++) want[m++] = kInfo[i];

    uint8_t got[32];
    memset(got, kSentinel, sizeof got);
    const size_t n =
        avdtp_build_local_capability(fake.codec_type, fake.vendor_id, fake.vendor_codec_id, kInfo, sizeof kInfo, got,
                                     sizeof got);
    expect_bytes("[advertise] an unrelated vtable is advertised from its own fields", got, n, want, m);
}

// ---------------------------------------------------------------------------
// aptX classic: one information octet, so the media codec body is 2 + 6 + 1 = 9 and the element 13
// bytes long. This is the case D-G exists for - LDAC's 10 and 14 must not be anybody's default.
// ---------------------------------------------------------------------------

static void check_aptx(void) {
    // 0x22 = 44.1 kHz + stereo, the two bits named by AOSP through src/codec/aptx_rtp.h. Written as
    // the OR of the constants rather than as the literal, the way the adapter composes it.
    static const uint8_t kInfo[APTX_MAX_CONFIG_LEN] = {APTX_CFG_441 | APTX_CFG_STEREO};
    // The identity src/codec/a2dp_codec_aptx.c registers (avdtp.h:49-50); the adapter itself links
    // libavcodec, so this binary mirrors its fields instead of pulling Homebrew into `make test`.
    static const a2dp_codec_vtable aptx = {.name = "aptX",
                                           .codec_type = A2DP_CODEC_VENDOR,
                                           .vendor_id = A2DP_VENDOR_APTX,
                                           .vendor_codec_id = A2DP_CODEC_APTX,
                                           .max_config_len = APTX_MAX_CONFIG_LEN};
    static const uint8_t kAdvertise[13] = {AVDTP_CAT_MEDIA_TRANSPORT, 0, AVDTP_CAT_MEDIA_CODEC,
                                           2 + 6 + APTX_MAX_CONFIG_LEN, 0x00, A2DP_CODEC_VENDOR,
                                           (uint8_t)A2DP_VENDOR_APTX, (uint8_t)(A2DP_VENDOR_APTX >> 8),
                                           (uint8_t)(A2DP_VENDOR_APTX >> 16), (uint8_t)(A2DP_VENDOR_APTX >> 24),
                                           (uint8_t)A2DP_CODEC_APTX, (uint8_t)(A2DP_CODEC_APTX >> 8),
                                           APTX_CFG_441 | APTX_CFG_STEREO};

    uint8_t got[32];
    memset(got, kSentinel, sizeof got);
    const size_t n = avdtp_build_local_capability(aptx.codec_type, aptx.vendor_id, aptx.vendor_codec_id, kInfo,
                                                  sizeof kInfo, got, sizeof got);

    // The arithmetic first, spelled out: 2 + 6 + info_len = 9 for the body and 13 in all. Both are
    // one less than LDAC's, which is precisely what a builder that kept the old constant gets wrong.
    checks++;
    const long octet = got[3];
    const long wantOctet = (long)(2 + 6 + sizeof kInfo);
    if (octet != wantOctet || (long)n != 2 + 2 + octet) {
        printf("FAIL: [advertise] aptX length is not 2 + 6 + %zu: MEDIA_CODEC octet %ld, total %ld"
               " (want %ld and %ld)\n",
               sizeof kInfo, octet, (long)n, wantOctet, 2 + 2 + wantOctet);
        failures++;
    }
    // Then the octets, including the little-endian identity 4f 00 00 00 / 01 00 and the information
    // byte itself at the end.
    expect_bytes("[advertise] aptX element == media transport + aptX identity + one information octet", got, n,
                 kAdvertise, sizeof kAdvertise);
}

int main(void) {
    check_ldac();
    check_synthetic();
    check_aptx();

    if (checks != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", checks, kExpectedAssertions);
        failures++;
    }
    printf("%s: aptx advertise: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
