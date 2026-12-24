// SPDX-License-Identifier: GPL-3.0-only
// The codec vtable contract and its LDAC adapter (spec 002 REQ-1, REQ-2).
//
// Every check here is [E] (executable): each asserted value is either read from a
// production object that lives in another translation unit (a2dp_codec_ldac, defined in
// src/codec/a2dp_codec_ldac.c, or a2dp_codec_match_ids, defined in src/codec/a2dp_codec.c,
// both reachable here only through an external reference), produced by calling production code
// (the vtable entry points, ldac_rtp_config, ldac_rtp_create, avdtp_parse_codec,
// a2dp_codec_name), or taken from a production header macro (src/codec/ldac_rtp.h,
// src/bluetooth/avdtp.h, third_party/libldac/inc/ldacBT.h).
// There are no [T] checks in this file on purpose: T2's contract is plain C and callable
// from here, so - unlike A2DPLink.m's startLDACAtRate:error:, which
// tests/test_codec_golden.c can only transcribe - nothing has to be copied. A pin that
// compared a literal against the same literal would be folded away and could never fail;
// none of those live here.
//
// Identity and geometry fields are each pinned twice: once against the macro they are
// supposed to come from (so a wrong constant copied into the adapter trips this file) and
// once against the literal REQ-2 names (so a change to a header macro trips the golden's
// check_geometry instead). Both directions are covered.
//
// REQ-5, the intersection. A2DPLink.m:193 sends `wanted` on the wire today; :170 and :175
// only TEST the sink's masks. The adapter computes the intersection instead (plan D-3),
// and the two are the same two bytes whenever both masks pass, because ldac_rtp_config
// returns exactly one rate bit (ldac_rtp.c:22-33) and exactly one channel bit (:37).
// check_select_config() pins that equality against ldac_rtp_config's own output, and pins
// the other half of the rule: an empty intersection returns false and writes nothing, so a
// zeroed codec information element can never reach the headphone.
//
// D-9: the two halves of the contract that carry information beyond yes/no.
//   - matches takes the vtable it is asking, so nothing in an adapter binds an address by hand.
//     check_matches() proves the argument is really read: a copy of LDAC's vtable with aptX's ids
//     must flip both answers. A shim that ignored self and used &a2dp_codec_ldac would keep
//     answering "LDAC" there, which is the silent mis-match D-9a exists to prevent.
//   - select_config reports which mask refused. Each of the five reasons below is asserted by
//     its enum value, never only by the false: a test that checked false alone would pass with
//     any reason spelled at any of the six branches, which is exactly the distinction the link
//     needs to build A2DPLink.m:167/:172/:176's three different messages (REQ-7 in T3).
//     `why` also has to survive being NULL, so one call passes NULL and is checked for the
//     return value only.
//
// No error string is duplicated here. tests/test_codec_golden.c owns them (REQ-7); the
// labels below only name the A2DPLink.m line a refusal routes to today.

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "a2dp_codec.h"
#include "avdtp.h"
#include "ldac_rtp.h"
// The rate and channel-mode bits ldac_rtp.c writes into the codec information element, so
// the expected bytes below are named rather than remembered.
#include "ldacBT.h"
// The real captured LDAC capability element, reused rather than retyped: this file never
// spells out the 22 bytes of the WH-1000XM6 capture.
#include "avdtp_fixtures.h"

// Total assertions main() must execute, counting the self-check itself. Breakdown, so a
// future edit knows what it is changing: check_identity 9, check_geometry 13,
// check_matches 17, check_select_config 57, check_create_encode 8, check_step_quality 21,
// check_registry 65, check_identity_key 22, [meta] 1.
// The [meta] line below is what proves this number, not this comment: it compares the count
// that actually ran against the define, and the T2 fix round caught two wrong guesses here.
#define kExpectedAssertions 219

#define kSentinel 0xa5       // fills every output buffer before a call that may refuse
#define kLenSentinel 0xa5a5u // fills *out_len before a call that may refuse

static int checks;
static int failures;

static void expect_long(const char *what, long got, long want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %ld, want %ld\n", what, got, want);
        failures++;
    }
}

static void expect_true(const char *what, int got) { expect_long(what, got != 0, 1); }

// Clamped on purpose: this runs only on the failure path, and a caller that passed a length
// it should not have (kLenSentinel, or a value past the array) would otherwise make the
// diagnostic read off the end of the buffer and turn a FAIL into a sanitizer report.
static void print_hex(const uint8_t *b, size_t n) {
    if (n > 64) n = 64;
    for (size_t i = 0; i < n; i++) printf("%s%02x", i ? " " : "", b[i]);
}

static void expect_bytes(const char *what, const uint8_t *got, size_t n, const uint8_t *want, size_t m) {
    checks++;
    if (n != m || memcmp(got, want, n) != 0) {
        printf("FAIL: %s\n  got : ", what);
        print_hex(got, n);
        printf("\n  want: ");
        print_hex(want, m);
        printf("  (%zu bytes, want %zu)\n", n, m);
        failures++;
    }
}

static void expect_str(const char *what, const char *got, const char *want) {
    checks++;
    // Guarded: a NULL here is the bug being looked for (an adapter that forgot .name, a helper
    // that returned NULL), and strcmp would segfault instead of printing which check caught it.
    if (!got || !want) {
        printf("FAIL: %s: got \"%s\", want \"%s\"\n", what, got ? got : "(null)", want ? want : "(null)");
        failures++;
    } else if (strcmp(got, want) != 0) {
        printf("FAIL: %s\n  got : \"%s\"\n  want: \"%s\"\n", what, got, want);
        failures++;
    }
}

// ---------------------------------------------------------------------------
// Capability elements for the matcher.
// ---------------------------------------------------------------------------

// Builds the payload avdtp_parse_codec expects, i.e. the capability element that follows
// the 2-byte AVDTP header (A2DPLink.m:144-146 hands it resp+2 after GET_ALL_CAPABILITIES).
// The identity octets are written little-endian exactly as avdtp.c:254-255 reads them back,
// from the macros in avdtp.h:47-50, so no identity byte is typed from memory here.
// `cap` is the caller's array size: an element longer than what a buffer holds returns 0
// instead of writing past it. The aptX Adaptive work passes a 40-byte capability
// element through here, and a
// silently overflowing helper would corrupt the test rather than report.
static size_t build_caps(uint8_t *out, size_t cap, uint8_t codec_type, uint32_t vendor_id,
                         uint16_t vendor_codec_id, const uint8_t *info, size_t info_len) {
    size_t need = 6 + (codec_type == A2DP_CODEC_VENDOR ? 6 : 0) + info_len;
    if (cap < need) return 0;
    size_t n = 0;
    out[n++] = AVDTP_CAT_MEDIA_TRANSPORT;
    out[n++] = 0;
    out[n++] = AVDTP_CAT_MEDIA_CODEC;
    // MEDIA_CODEC length = audio + codec type (+ the 6 vendor octets) + information, the
    // arithmetic plan D-5 generalizes; A2DPLink.m:187 writes the literal 10 for LDAC today.
    out[n++] = (uint8_t)(2u + (codec_type == A2DP_CODEC_VENDOR ? 6u : 0u) + (unsigned)info_len);
    out[n++] = 0x00; // media codec field 0 = audio (A2DPLink.m:188)
    out[n++] = codec_type;
    if (codec_type == A2DP_CODEC_VENDOR) {
        out[n++] = (uint8_t)vendor_id;
        out[n++] = (uint8_t)(vendor_id >> 8);
        out[n++] = (uint8_t)(vendor_id >> 16);
        out[n++] = (uint8_t)(vendor_id >> 24);
        out[n++] = (uint8_t)vendor_codec_id;
        out[n++] = (uint8_t)(vendor_codec_id >> 8);
    }
    for (size_t i = 0; i < info_len; i++) out[n++] = info[i];
    return n;
}

// ---------------------------------------------------------------------------
// REQ-1 / REQ-2: the identity half of the contract.
// ---------------------------------------------------------------------------

static void check_identity(void) {
    // name is diagnostic only (plan D-6); nothing in this file feeds a decision from it.
    expect_str("[E] a2dp_codec_ldac.name (src/codec/a2dp_codec_ldac.c)", a2dp_codec_ldac.name, "LDAC");
    expect_long("[E] codec_type == A2DP_CODEC_VENDOR (avdtp.h:44)", a2dp_codec_ldac.codec_type, A2DP_CODEC_VENDOR);
    // The same macro pair avdtp.c:276 compares, so the adapter and the name helper agree on
    // LDAC's identity without either spelling out a byte. The vendor/codec names read swapped
    // next to BlueZ; they are pinned as they are, not "fixed" (rule 01, A2DPLink.m:190).
    expect_long("[E] vendor_id == A2DP_VENDOR_SONY (avdtp.h:47)", (long)a2dp_codec_ldac.vendor_id,
                (long)A2DP_VENDOR_SONY);
    expect_long("[E] vendor_id is REQ-2's literal 0x0000012d", (long)a2dp_codec_ldac.vendor_id, 0x0000012dL);
    expect_long("[E] vendor_codec_id == A2DP_CODEC_LDAC (avdtp.h:48)", (long)a2dp_codec_ldac.vendor_codec_id,
                (long)A2DP_CODEC_LDAC);
    expect_long("[E] vendor_codec_id is REQ-2's literal 0x00aa", (long)a2dp_codec_ldac.vendor_codec_id, 0x00aaL);
    // An unset field is NULL and the engine would crash on the first call through it.
    expect_true("[E] matches/select_config/create/encode/destroy are all present",
                a2dp_codec_ldac.matches != NULL && a2dp_codec_ldac.select_config != NULL &&
                    a2dp_codec_ldac.create != NULL && a2dp_codec_ldac.encode != NULL &&
                    a2dp_codec_ldac.destroy != NULL);
    expect_true("[E] step_quality is present on a2dp_codec_ldac", a2dp_codec_ldac.step_quality != NULL);
    expect_true("[E] frames_for_next is NULL on fixed-frame a2dp_codec_ldac",
                a2dp_codec_ldac.frames_for_next == NULL);
}

// ---------------------------------------------------------------------------
// REQ-2: the geometry half. The engine sizes its buffers by these (T4) and the link
// refuses an MTU under min_media_mtu (A2DPLink.m:213, T3).
// ---------------------------------------------------------------------------

static void check_geometry(void) {
    expect_long("[E] frames_per_call == LDAC_RTP_FRAMES (ldac_rtp.h:21)", a2dp_codec_ldac.frames_per_call,
                LDAC_RTP_FRAMES);
    expect_long("[E] frames_per_call is REQ-2's literal 128", a2dp_codec_ldac.frames_per_call, 128);
    expect_long("[E] min_media_mtu == LDAC_RTP_MIN_MTU (ldac_rtp.h:24)", a2dp_codec_ldac.min_media_mtu,
                LDAC_RTP_MIN_MTU);
    expect_long("[E] min_media_mtu is REQ-2's literal 679", a2dp_codec_ldac.min_media_mtu, 679);
    expect_long("[E] max_packet == LDAC_RTP_MAX_PACKET (ldac_rtp.h:28)", a2dp_codec_ldac.max_packet,
                LDAC_RTP_MAX_PACKET);
    expect_long("[E] max_packet is REQ-2's literal 12 + 1 + 679", a2dp_codec_ldac.max_packet, 12 + 1 + 679);
    expect_long("[E] max_config_len is REQ-2's literal 2", (long)a2dp_codec_ldac.max_config_len, 2);
    // A2DP_CODEC_MAX_CONFIG sizes the caller's SET_CONFIGURATION buffer (plan D-5); an
    // adapter with a longer element than it would overflow that buffer in T3.
    expect_true("[E] max_config_len fits A2DP_CODEC_MAX_CONFIG",
                a2dp_codec_ldac.max_config_len <= (size_t)A2DP_CODEC_MAX_CONFIG);
    expect_long("[E] min_caps_info_len is REQ-2's literal 2", (long)a2dp_codec_ldac.min_caps_info_len, 2);
    expect_long("[E] a2dp_codec_min_caps_len(&a2dp_codec_ldac) == 2",
                (long)a2dp_codec_min_caps_len(&a2dp_codec_ldac), 2);
    a2dp_codec_vtable splitVt = a2dp_codec_ldac;
    splitVt.min_caps_info_len = 4;
    splitVt.max_config_len = 8;
    expect_long("[E] a2dp_codec_min_caps_len prefers explicit min_caps_info_len (4 over 8)",
                (long)a2dp_codec_min_caps_len(&splitVt), 4);
    a2dp_codec_vtable fallbackVt = a2dp_codec_ldac;
    fallbackVt.min_caps_info_len = 0;
    fallbackVt.max_config_len = 3;
    expect_long("[E] a2dp_codec_min_caps_len falls back to max_config_len when min_caps_info_len is 0",
                (long)a2dp_codec_min_caps_len(&fallbackVt), 3);
    expect_long("[E] a2dp_codec_min_caps_len(NULL) == 0", (long)a2dp_codec_min_caps_len(NULL), 0);
}

// ---------------------------------------------------------------------------
// REQ-1 / D-6: matching by ids, never by name.
// ---------------------------------------------------------------------------

static void check_matches(void) {
    // The captured XM6 element, parsed by production.
    static const uint8_t kSinkCapsLdac[] = {AVDTP_SINK_CAPS_LDAC_BYTES};
    a2dp_codec_caps ldac;
    checks++;
    if (!avdtp_parse_codec(kSinkCapsLdac + 2, sizeof kSinkCapsLdac - 2, &ldac)) {
        printf("FAIL: [E] the captured LDAC capability element no longer parses; the matcher has"
               " nothing to run on (A2DPLink.m:146)\n");
        failures++;
        return;
    }
    expect_str("[E] the parsed fixture is LDAC (avdtp.c:276)", a2dp_codec_name(&ldac), "LDAC");
    expect_true("[E] matches(self, caps) accepts a real LDAC capability element",
                a2dp_codec_ldac.matches(&a2dp_codec_ldac, &ldac));
    expect_true("[E] a2dp_codec_match_ids() accepts the same element",
                a2dp_codec_match_ids(&a2dp_codec_ldac, &ldac));
    // D-9a's structural pin: the field holds the shared function itself. Were it a per-adapter
    // shim, this address would differ and the binding below could go stale silently.
    expect_true("[E] .matches IS a2dp_codec_match_ids, not a shim binding an address (D-9a)",
                a2dp_codec_ldac.matches == a2dp_codec_match_ids);

    // aptX: same shape, same information bytes, only the identity differs. If the matcher
    // accepts this it is not comparing ids. The masks are reused from the LDAC fixture so
    // the vendor pair (avdtp.h:49-50) is the single variable.
    uint8_t aptxElem[32];
    size_t aptxLen = build_caps(aptxElem, sizeof aptxElem, A2DP_CODEC_VENDOR, A2DP_VENDOR_APTX,
                                A2DP_CODEC_APTX, ldac.info, ldac.info_len);
    a2dp_codec_caps aptX;
    checks++;
    if (!avdtp_parse_codec(aptxElem, aptxLen, &aptX)) {
        printf("FAIL: [E] the synthetic aptX capability element no longer parses\n");
        failures++;
    }
    expect_str("[E] the synthetic element is aptX, not LDAC (avdtp.c:277)", a2dp_codec_name(&aptX), "aptX");
    expect_long("[E] matches() refuses an aptX element (0x4f/0x0001)",
                a2dp_codec_ldac.matches(&a2dp_codec_ldac, &aptX), 0);
    expect_long("[E] a2dp_codec_match_ids() refuses it too", a2dp_codec_match_ids(&a2dp_codec_ldac, &aptX), 0);

    // `self` is read, not remembered (D-9a). A copy of the LDAC vtable whose ids become aptX's
    // has to flip both answers. An adapter that kept the old shim - a2dp_codec_match_ids with
    // &a2dp_codec_ldac bound by hand - would still answer LDAC here and mis-match the endpoint.
    a2dp_codec_vtable asAptX = a2dp_codec_ldac;
    asAptX.vendor_id = A2DP_VENDOR_APTX;    // avdtp.h:49
    asAptX.vendor_codec_id = A2DP_CODEC_APTX; // avdtp.h:50
    expect_long("[E] self read: ids swapped, the LDAC element is now refused", asAptX.matches(&asAptX, &ldac), 0);
    expect_true("[E] self read: ids swapped, the aptX element is now accepted", asAptX.matches(&asAptX, &aptX));

    // SBC: a non-vendor element, refused on codec_type alone (avdtp.h:42).
    uint8_t sbcElem[32];
    static const uint8_t kSbcInfo[4] = {0x11, 0x0a, 0x15, 0x09};
    size_t sbcLen = build_caps(sbcElem, sizeof sbcElem, A2DP_CODEC_SBC, 0, 0, kSbcInfo, sizeof kSbcInfo);
    a2dp_codec_caps sbc;
    checks++;
    if (!avdtp_parse_codec(sbcElem, sbcLen, &sbc)) {
        printf("FAIL: [E] the synthetic SBC capability element no longer parses\n");
        failures++;
    }
    expect_long("[E] matches() refuses a non-vendor element", a2dp_codec_ldac.matches(&a2dp_codec_ldac, &sbc), 0);

    // The strongest form of the same point: a vtable that exists only on this stack. It shares
    // the matcher function with LDAC's adapter and overrides the identity fields it needs - the
    // remaining operations and `name` are still LDAC's, which does not matter here because only
    // matches() is called. It needs no binding code to answer for its own ids, which is what a
    // new adapter gets for free once matches takes self.
    a2dp_codec_vtable asSbc = a2dp_codec_ldac;
    asSbc.codec_type = A2DP_CODEC_SBC;      // avdtp.h:42
    asSbc.vendor_id = 0;                    // no vendor fields for a non-vendor codec
    asSbc.vendor_codec_id = 0;
    expect_true("[E] a stack vtable sharing only the matcher matches the SBC element",
                asSbc.matches(&asSbc, &sbc));
    expect_long("[E] ...and refuses the LDAC element", asSbc.matches(&asSbc, &ldac), 0);

    // Matching is by identity only: the same LDAC ids with no information bytes still
    // match. The length gate belongs to the endpoint scan (A2DPLink.m:152) and to
    // select_config, not to matches() (plan D-6).
    a2dp_codec_caps shortCaps = ldac;
    shortCaps.info_len = 0;
    expect_true("[E] matches() ignores info_len; only ids decide",
                a2dp_codec_ldac.matches(&a2dp_codec_ldac, &shortCaps));

    expect_long("[E] a2dp_codec_match_ids() refuses a NULL vtable or caps",
                (long)(a2dp_codec_match_ids(NULL, &ldac) || a2dp_codec_match_ids(&a2dp_codec_ldac, NULL)), 0);
}

// ---------------------------------------------------------------------------
// REQ-1 / D-3: the codec information element, including the sink intersection.
// ---------------------------------------------------------------------------

static void check_select_config(void) {
    static const uint8_t kSinkCapsLdac[] = {AVDTP_SINK_CAPS_LDAC_BYTES};
    a2dp_codec_caps caps;
    checks++;
    if (!avdtp_parse_codec(kSinkCapsLdac + 2, sizeof kSinkCapsLdac - 2, &caps)) {
        printf("FAIL: [E] the captured LDAC capability element no longer parses; select_config has"
               " no sink to intersect with\n");
        failures++;
        return;
    }
    // The fixture's information bytes, read back through the production parser, so 0x3c and
    // 0x07 are the sink's advertised masks rather than a second copy of a literal.
    expect_long("[E] fixture sink rate mask (wire octet 14)", caps.info[0], 0x3c);
    expect_long("[E] fixture sink channel mask (wire octet 15)", caps.info[1], 0x07);
    expect_long("[E] fixture advertises exactly max_config_len information bytes", (long)caps.info_len,
                (long)a2dp_codec_ldac.max_config_len);

    // (a) the path production takes today: 48 kHz stereo on a sink that supports it.
    uint8_t wanted[2] = {0, 0};
    checks++;
    if (!ldac_rtp_config(48000, wanted)) {
        printf("FAIL: [E] ldac_rtp_config(48000) returned false; the equality below would run on"
               " {0,0} (A2DPLink.m:167 would now fire)\n");
        failures++;
    }
    uint8_t out[8];
    uint8_t before[8];
    size_t len;
    // `why` is seeded so both directions are pinned: before a refusal it is NONE, so a call that
    // refuses without naming a reason fails; before a success it is a refusal value, so a success
    // that leaves the previous reason standing fails.
    a2dp_refusal why;

    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    why = A2DP_REFUSE_NO_MODE;
    expect_true("[E] select_config accepts 48 kHz stereo on the captured sink",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 48000, out, sizeof out, &len, &why));
    expect_long("[E] a success names no reason: A2DP_REFUSE_NONE (D-9b)", why, A2DP_REFUSE_NONE);
    expect_long("[E] select_config reports exactly max_config_len bytes", (long)len,
                (long)a2dp_codec_ldac.max_config_len);
    // REQ-5's load-bearing equality: what the adapter hands the link is the same two bytes
    // A2DPLink.m:193 sends today, because both masks of :170/:175 pass.
    expect_bytes("[E] select_config 48k == ldac_rtp_config's wanted (A2DPLink.m:193)", out, len, wanted,
                 sizeof wanted);
    // The same pair spelled from the header constants, and as REQ-5's literal: these are
    // octets 14..15 of kGoldenProduction in tests/test_codec_golden.c.
    expect_long("[E] select_config rate byte == LDACBT_SAMPLING_FREQ_048000", out[0],
                LDACBT_SAMPLING_FREQ_048000);
    expect_long("[E] select_config channel byte == LDACBT_CHANNEL_MODE_STEREO", out[1],
                LDACBT_CHANNEL_MODE_STEREO);
    static const uint8_t kInfo48Stereo[2] = {0x10, 0x01};
    expect_bytes("[E] select_config 48k is the golden's information pair 10 01", out, len, kInfo48Stereo,
                 sizeof kInfo48Stereo);

    // 96 kHz on the same sink: the element follows the request; it is not a hard 0x10.
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    why = A2DP_REFUSE_NO_MODE;
    expect_true("[E] select_config accepts 96 kHz on the captured sink",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 96000, out, sizeof out, &len, &why));
    expect_long("[E] the 96k success also reports A2DP_REFUSE_NONE", why, A2DP_REFUSE_NONE);
    expect_long("[E] select_config 96k rate byte == LDACBT_SAMPLING_FREQ_096000", out[0],
                LDACBT_SAMPLING_FREQ_096000);
    expect_long("[E] select_config 96k channel byte stays stereo", out[1], LDACBT_CHANNEL_MODE_STEREO);
    expect_long("[E] select_config 96k length", (long)len, 2);

    // (b) the sink does not have the requested rate. Drop the 48 kHz bit from the captured
    // wire element and re-parse, so the predicate runs on real parser output. Synthetic:
    // the XM6 does advertise 48 kHz.
    uint8_t noRate[sizeof kSinkCapsLdac];
    memcpy(noRate, kSinkCapsLdac, sizeof noRate);
    noRate[AVDTP_SINK_INFO_RATES] = (uint8_t)(caps.info[0] & ~LDACBT_SAMPLING_FREQ_048000);
    a2dp_codec_caps sinkNoRate;
    checks++;
    if (!avdtp_parse_codec(noRate + 2, sizeof noRate - 2, &sinkNoRate)) {
        printf("FAIL: [E] the no-48 kHz sink variant stopped parsing\n");
        failures++;
    }
    // The poke hit the byte the parser hands to select_config, and the sink is still LDAC:
    // without these two the refusal below could be passing for the wrong reason.
    expect_long("[E] noRate variant: parsed rate byte is the poked one", sinkNoRate.info[0],
                noRate[AVDTP_SINK_INFO_RATES]);
    expect_str("[E] noRate variant is still LDAC, so this tests the mask and not the ids",
               a2dp_codec_name(&sinkNoRate), "LDAC");
    memset(out, kSentinel, sizeof out);
    memcpy(before, out, sizeof before);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses 48 kHz on a sink without that bit (A2DPLink.m:172)",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &sinkNoRate, 48000, out, sizeof out, &len, &why),
                0);
    // The reason, not just the verdict: NO_MODE and SINK_RATE both mean "this rate is out", and
    // only one of them is the sink's fault. A2DPLink.m:172's message is built from this value.
    expect_long("[E] that refusal is named A2DP_REFUSE_SINK_RATE", why, A2DP_REFUSE_SINK_RATE);
    expect_true("[E] that refusal wrote no configuration bytes", memcmp(out, before, sizeof out) == 0);
    expect_long("[E] that refusal left *out_len untouched", (long)len, (long)kLenSentinel);

    // A sink with the rate but no stereo bit: the other mask, A2DPLink.m:176.
    uint8_t noStereo[sizeof kSinkCapsLdac];
    memcpy(noStereo, kSinkCapsLdac, sizeof noStereo);
    noStereo[AVDTP_SINK_INFO_MODES] = (uint8_t)(caps.info[1] & ~LDACBT_CHANNEL_MODE_STEREO);
    a2dp_codec_caps sinkNoStereo;
    checks++;
    if (!avdtp_parse_codec(noStereo + 2, sizeof noStereo - 2, &sinkNoStereo)) {
        printf("FAIL: [E] the no-stereo sink variant stopped parsing\n");
        failures++;
    }
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses stereo on a sink without that bit (A2DPLink.m:176)",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &sinkNoStereo, 48000, out, sizeof out, &len,
                                              &why),
                0);
    expect_long("[E] that refusal is named A2DP_REFUSE_SINK_CHANNELS", why, A2DP_REFUSE_SINK_CHANNELS);

    // A rate LDAC has no mode for at all, before any sink is consulted (A2DPLink.m:167). 32 kHz
    // is not an LDAC rate; 192 kHz is a rate other A2DP codecs advertise (rule 01's byte-6 table)
    // that LDAC has no encoder mode or header for. Both are the codec's own limitation, so both
    // must say NO_MODE rather than blaming the sink.
    memset(out, kSentinel, sizeof out);
    memcpy(before, out, sizeof before);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses a rate with no LDAC mode (A2DPLink.m:167)",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 32000, out, sizeof out, &len, &why), 0);
    expect_long("[E] that refusal is named A2DP_REFUSE_NO_MODE", why, A2DP_REFUSE_NO_MODE);
    expect_bytes("[E] the 32000 refusal wrote no bytes", out, sizeof out, before, sizeof before);
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses 192 kHz, a rate no LDAC mode exists for",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 192000, out, sizeof out, &len, &why), 0);
    expect_long("[E] and names it A2DP_REFUSE_NO_MODE, not SINK_RATE", why, A2DP_REFUSE_NO_MODE);

    // The caller's buffer. One byte short of the codec's own element length is refused and named
    // BUFFER_SMALL; exactly that length is accepted, which is what shows the gate is `<` against
    // self->max_config_len rather than a literal written into the adapter.
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses an out_cap shorter than the element",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 48000, out,
                                              a2dp_codec_ldac.max_config_len - 1, &len, &why),
                0);
    expect_long("[E] that refusal is named A2DP_REFUSE_BUFFER_SMALL", why, A2DP_REFUSE_BUFFER_SMALL);
    why = A2DP_REFUSE_NO_MODE;
    expect_true("[E] out_cap exactly max_config_len is accepted, so the gate reads the vtable",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 48000, out,
                                              a2dp_codec_ldac.max_config_len, &len, &why));

    // The gate really follows the vtable, not the literal inside the adapter. Above, the field
    // and LDAC's own element length are both 2, so "2 == 2" proves nothing on its own: a stack
    // copy declaring a longer element has to change the verdicts. Without these four, an adapter
    // gating on LDAC_MAX_CONFIG_LEN alone would let a 1-byte buffer through and then write two.
    a2dp_codec_vtable asBig = a2dp_codec_ldac;
    asBig.max_config_len = 3;
    asBig.min_caps_info_len = 3;
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    // cap 2 and info_len 2 are both short of 3: the caller's buffer is reported first (the
    // order a2dp_codec.h promises), so this pins precedence as well as the gate.
    expect_long("[E] asBig (max_config_len 3): cap 2 refuses",
                asBig.select_config(&asBig, &caps, 48000, out, 2, &len, &why), 0);
    expect_long("[E] ...and names BUFFER_SMALL, the caller's error before the sink's", why,
                A2DP_REFUSE_BUFFER_SMALL);
    why = A2DP_REFUSE_NONE;
    expect_long("[E] asBig: cap 8 is roomy, so only the sink's 2 bytes are short",
                asBig.select_config(&asBig, &caps, 48000, out, 8, &len, &why), 0);
    expect_long("[E] ...and that refusal is named CAPS_TOO_SHORT, not BUFFER_SMALL", why,
                A2DP_REFUSE_CAPS_TOO_SHORT);

    // Split fields: max_config_len stays 2 while min_caps_info_len is 3. Distinguishes
    // a2dp_codec_min_caps_len(self) from self->max_config_len inside ldac_select_config.
    a2dp_codec_vtable splitCfg = a2dp_codec_ldac;
    splitCfg.max_config_len = 2;
    splitCfg.min_caps_info_len = 3;
    memset(out, kSentinel, sizeof out);
    memcpy(before, out, sizeof before);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] splitCfg (max_config_len 2, min_caps_info_len 3): info_len 2 refuses",
                splitCfg.select_config(&splitCfg, &caps, 48000, out, 8, &len, &why), 0);
    expect_long("[E] splitCfg refusal is named CAPS_TOO_SHORT", why, A2DP_REFUSE_CAPS_TOO_SHORT);
    expect_true("[E] splitCfg refusal wrote no configuration bytes", memcmp(out, before, sizeof out) == 0);
    expect_long("[E] splitCfg refusal left *out_len untouched", (long)len, (long)kLenSentinel);

    // The direction that actually overflows: a vtable declaring a SHORTER element than LDAC
    // writes. Gating on self->max_config_len alone says "1 byte is room enough", and the store
    // then writes two - LDAC's element length is a property of ldac_rtp_config, not of this
    // field. The buffer here is one byte, so the unfixed adapter does not merely return the
    // wrong reason: under test-asan it trips a stack-buffer-overflow.
    a2dp_codec_vtable asTiny = a2dp_codec_ldac;
    asTiny.max_config_len = 1;
    uint8_t oneByte[1];
    memset(oneByte, kSentinel, sizeof oneByte);
    len = kLenSentinel;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] asTiny (max_config_len 1): a 1-byte buffer is refused anyway",
                asTiny.select_config(&asTiny, &caps, 48000, oneByte, 1, &len, &why), 0);
    expect_long("[E] ...and named BUFFER_SMALL, because the store length is the codec's, not the field's",
                why, A2DP_REFUSE_BUFFER_SMALL);
    // Direct write oracle, so the refusal is proven by the byte and not only by the return
    // value: measured with the gate reverted to `cap < self->max_config_len` alone, the store
    // writes two bytes into this array and test-asan reports
    // "AddressSanitizer: stack-buffer-overflow ... in ldac_select_config".
    expect_true("[E] asTiny: the refused call left the single byte untouched", oneByte[0] == kSentinel);

    // A capability element too short to read: what A2DPLink.m:152 screens out before configuring.
    a2dp_codec_caps thinCaps = caps;
    thinCaps.info_len = 1;
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses a sink advertising less than 2 information bytes",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &thinCaps, 48000, out, sizeof out, &len, &why),
                0);
    expect_long("[E] that refusal is named A2DP_REFUSE_CAPS_TOO_SHORT", why, A2DP_REFUSE_CAPS_TOO_SHORT);
    // No element at all is the same class of failure; no place to write is the other one.
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses a NULL caps",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, NULL, 48000, out, sizeof out, &len, &why), 0);
    expect_long("[E] a NULL caps is A2DP_REFUSE_CAPS_TOO_SHORT, not a silent false", why,
                A2DP_REFUSE_CAPS_TOO_SHORT);
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses a NULL out",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 48000, NULL, sizeof out, &len, &why), 0);
    expect_long("[E] and names it A2DP_REFUSE_BUFFER_SMALL", why, A2DP_REFUSE_BUFFER_SMALL);
    // Both NULL at once: the missing element is the more fundamental failure, so the caps side
    // wins here - the opposite order from cap-vs-info_len, where the caller's buffer wins. The
    // distinction only matters because one class is soft and the other hard (a2dp_codec.h).
    why = A2DP_REFUSE_NONE;
    expect_long("[E] select_config refuses a NULL caps and a NULL out together",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, NULL, 48000, NULL, sizeof out, &len, &why), 0);
    expect_long("[E] ...and names CAPS_TOO_SHORT: no element to read outranks nowhere to write",
                why, A2DP_REFUSE_CAPS_TOO_SHORT);

    // A caller that does not care about the reason passes NULL; the verdict must not change.
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    expect_true("[E] select_config works with why == NULL on the accepted path",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 48000, out, sizeof out, &len, NULL));
    expect_bytes("[E] and still writes the golden information pair", out, len, kInfo48Stereo,
                 sizeof kInfo48Stereo);
    len = kLenSentinel;
    expect_long("[E] why == NULL on a refused path still refuses",
                a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &sinkNoRate, 48000, out, sizeof out, &len, NULL),
                0);
}

// ---------------------------------------------------------------------------
// REQ-1 / REQ-2: create / encode / destroy delegate to ldac_rtp (ldac_rtp.h:17-33).
// ---------------------------------------------------------------------------

// Two channels x frames_per_call floats (plan D-2); frames_per_call is pinned to
// LDAC_RTP_FRAMES in check_geometry. Silence is enough: these checks are about the
// wrapper's contract, not about libldac's output.
static const float kPcm[LDAC_RTP_FRAMES * 2];

static void check_create_encode(void) {
    // Valid path, so the delegation really runs. Every handle this returns is released in the
    // same function, by construction: the pairing is NOT proven by the sanitizer. Measured on
    // this machine - running the test-asan binary with ASAN_OPTIONS=detect_leaks=1 aborts with
    // "AddressSanitizer: detect_leaks is not supported on this platform" - so a dropped
    // destroy() here stays silent (verified: deleting the destroy(e) below leaves
    // `make test-asan` green). What test-asan does cover is a store crossing one of the arrays
    // declared here and UBSan on the wrapper's arithmetic.
    a2dp_codec *e = a2dp_codec_ldac.create(48000, 0, 692);
    checks++;
    if (e == NULL) {
        printf("FAIL: [E] create(48000, 0, 692) returned NULL; the encode checks below cannot"
               " run (ldac_rtp.h:15-17)\n");
        failures++;
        return;
    }
    uint8_t out[LDAC_RTP_MAX_PACKET];
    memset(out, kSentinel, sizeof out);
    // A buffer too small must be refused before the encoder runs: ldac_rtp_encode writes
    // LDAC_RTP_MAX_PACKET bytes and takes no length of its own (ldac_rtp.h:30-33).
    // Physically larger than anything the callee can write, so a -1 below has exactly one
    // possible origin: the wrapper's own capacity check. Without the margin, a short buffer
    // could be blamed on the guard while the encoder was in fact running into the same array.
    uint8_t big[LDAC_RTP_MAX_PACKET + 64];
    uint8_t before_big[LDAC_RTP_MAX_PACKET + 64];
    memset(big, kSentinel, sizeof big);
    memcpy(before_big, big, sizeof before_big);
    int small = a2dp_codec_ldac.encode(e, kPcm, big, (size_t)(LDAC_RTP_MAX_PACKET - 1));
    expect_long("[E] encode with out_cap one byte short returns -1", small, -1);
    expect_true("[E] the refused encode wrote nothing into the too-small buffer",
                memcmp(big, before_big, sizeof before_big) == 0);
    // The same call with room for a full packet is accepted: 0 means no complete packet yet
    // and >0 a packet; only -1 would mean the wrapper broke the delegation. Left at >= 0
    // rather than > 0 because nothing here measures whether the first call emits a packet -
    // the -1 proof above stands on the buffer margin, not on this line's strength.
    int ok = a2dp_codec_ldac.encode(e, kPcm, out, LDAC_RTP_MAX_PACKET);
    expect_true("[E] encode with out_cap == max_packet is not refused", ok >= 0);
    a2dp_codec_ldac.destroy(e);

    // min_media_mtu is a real threshold, not decoration: 679 creates, 678 does not
    // (ldac_rtp.c:43; A2DPLink.m:213 compares the same macro).
    a2dp_codec *edge = a2dp_codec_ldac.create(48000, 0, LDAC_RTP_MIN_MTU);
    checks++;
    if (edge == NULL) {
        printf("FAIL: [E] create at exactly min_media_mtu (679) was refused\n");
        failures++;
    }
    a2dp_codec_ldac.destroy(edge); // NULL-safe, so this is a no-op if the create failed
    expect_true("[E] create succeeds at exactly min_media_mtu", edge != NULL);
    expect_long("[E] create refuses an MTU below min_media_mtu",
                (long)(a2dp_codec_ldac.create(48000, 0, LDAC_RTP_MIN_MTU - 1) != NULL), 0);
    expect_long("[E] create refuses a rate with no LDAC mode",
                (long)(a2dp_codec_ldac.create(32000, 0, 692) != NULL), 0);
    // destroy(NULL) has to be safe too: the engine's teardown calls it when create failed.
    // A crash here fails the run through the exit code, so it needs no expect_* of its own.
    a2dp_codec_ldac.destroy(NULL);
}

// ---------------------------------------------------------------------------
// Spec 015 T2 (REQ-2): five-step LDAC quality stepping on packet boundaries.
// ---------------------------------------------------------------------------

typedef struct {
    int delta;
    int want_kbps;
    int want_len;
    uint8_t want_nfrm;
} ldac_step_expect;

typedef struct {
    int has_prev;
    uint16_t prev_seq;
    uint32_t prev_ts;
    uint32_t prev_pkt_samples;
    uint32_t cur_samples;
} rtp_stream_check;

static uint16_t read_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Encodes one packet worth of PCM and verifies its RTP framing, packet length and frame count.
// Returns 1 on a valid packet matching (want_len, want_nfrm), 0 on failure.
static int encode_and_verify_packet(a2dp_codec *e, rtp_stream_check *s, int want_len, uint8_t want_nfrm) {
    uint8_t out[LDAC_RTP_MAX_PACKET];
    for (int calls = 0; calls < 32; calls++) {
        int n = a2dp_codec_ldac.encode(e, kPcm, out, sizeof out);
        if (n < 0) return 0;
        s->cur_samples += LDAC_RTP_FRAMES;
        if (n == 0) continue;

        if (n < 669 || n != want_len) {
            printf("FAIL: [E] step_quality packet len=%d, want=%d (nfrm=%u)\n", n, want_len,
                   (unsigned)(out[12] & 0x0f));
            return 0;
        }
        if (out[0] != 0x80 || out[1] != 96) {
            printf("FAIL: [E] step_quality RTP header %02x %02x\n", out[0], out[1]);
            return 0;
        }
        if ((out[12] & 0x0f) != want_nfrm) {
            printf("FAIL: [E] step_quality frame count=%u, want=%u (len=%d)\n",
                   (unsigned)(out[12] & 0x0f), (unsigned)want_nfrm, n);
            return 0;
        }
        uint16_t seq = read_be16(out + 2);
        uint32_t ts = read_be32(out + 4);
        if (s->has_prev) {
            if (seq != (uint16_t)(s->prev_seq + 1u)) {
                printf("FAIL: [E] step_quality RTP seq=%u, want=%u\n", (unsigned)seq,
                       (unsigned)(uint16_t)(s->prev_seq + 1u));
                return 0;
            }
            if (ts != (uint32_t)(s->prev_ts + s->prev_pkt_samples)) {
                printf("FAIL: [E] step_quality RTP ts=%u, want=%u (prev_samples=%u)\n", ts,
                       (uint32_t)(s->prev_ts + s->prev_pkt_samples), s->prev_pkt_samples);
                return 0;
            }
        }
        s->has_prev = 1;
        s->prev_seq = seq;
        s->prev_ts = ts;
        s->prev_pkt_samples = s->cur_samples;
        s->cur_samples = 0;
        return 1;
    }
    return 0;
}

static int run_ladder_at_rate(int sample_rate, int mid_packet) {
    static const ldac_step_expect kLadder[] = {
        { 1, 990, 673, 2}, // SQ -> HQ
        { 1, 990, 673, 2}, // clamp at HQ
        {-1, 660, 673, 3}, // HQ -> SQ
        {-1, 492, 669, 4}, // SQ -> Q0
        {-1, 396, 673, 5}, // Q0 -> Q1
        {-1, 330, 673, 6}, // Q1 -> MQ
        {-1, 330, 673, 6}, // clamp at MQ
        { 1, 396, 673, 5}, // MQ -> Q1
        { 1, 492, 669, 4}, // Q1 -> Q0
        { 1, 660, 673, 3}, // Q0 -> SQ
        {-2, 396, 673, 5}, // multi-step SQ -> Q1
        { 2, 660, 673, 3}, // multi-step Q1 -> SQ
    };

    a2dp_codec *e = a2dp_codec_ldac.create(sample_rate, 1, LDAC_RTP_MIN_MTU);
    if (!e) return 0;

    int ok = (a2dp_codec_ldac.step_quality(e, 0) == 660);
    rtp_stream_check s = {0};
    int cur_len = 673;
    uint8_t cur_nfrm = 3;

    // Emit two initial packets at SQ before stepping.
    for (int p = 0; ok && p < 2; p++) ok = encode_and_verify_packet(e, &s, cur_len, cur_nfrm);

    for (size_t i = 0; ok && i < sizeof kLadder / sizeof kLadder[0]; i++) {
        if (mid_packet) {
            uint8_t scratch[LDAC_RTP_MAX_PACKET];
            int n0 = a2dp_codec_ldac.encode(e, kPcm, scratch, sizeof scratch);
            if (n0 != 0) {
                ok = 0;
                break;
            }
            s.cur_samples += LDAC_RTP_FRAMES;
        }

        int kbps = a2dp_codec_ldac.step_quality(e, kLadder[i].delta);
        int query = a2dp_codec_ldac.step_quality(e, 0);
        if (kbps != kLadder[i].want_kbps || query != kLadder[i].want_kbps) {
            printf("FAIL: [E] rate %d step %zu: got kbps=%d query=%d, want=%d\n", sample_rate, i, kbps,
                   query, kLadder[i].want_kbps);
            ok = 0;
            break;
        }

        if (mid_packet) {
            // The in-flight packet finishes at the previous tier without a short FLASH packet.
            ok = encode_and_verify_packet(e, &s, cur_len, cur_nfrm);
        }

        cur_len = kLadder[i].want_len;
        cur_nfrm = kLadder[i].want_nfrm;
        for (int p = 0; ok && p < 2; p++) ok = encode_and_verify_packet(e, &s, cur_len, cur_nfrm);
    }

    a2dp_codec_ldac.destroy(e);
    return ok;
}

static void check_step_quality(void) {
    expect_long("[E] step_quality(NULL, 1) returns -1", a2dp_codec_ldac.step_quality(NULL, 1), -1);
    expect_long("[E] step_quality(NULL, 0) returns -1", a2dp_codec_ldac.step_quality(NULL, 0), -1);

    a2dp_codec_vtable empty = a2dp_codec_ldac;
    a2dp_codec bad = {.impl = NULL};
    expect_long("[E] step_quality with NULL impl returns -1", empty.step_quality(&bad, 1), -1);

    // Boundary and overflow safety (INT_MIN / INT_MAX) plus 44.1 kHz nominal bitrates.
    a2dp_codec *e48 = a2dp_codec_ldac.create(48000, 1, LDAC_RTP_MIN_MTU);
    expect_true("[E] step_quality: create(48000, 1) succeeds", e48 != NULL);
    if (e48) {
        expect_long("[E] step_quality(0) at 48 kHz SQ returns 660", a2dp_codec_ldac.step_quality(e48, 0), 660);
        expect_long("[E] step_quality(INT_MIN) clamps to MQ 330 without overflow",
                    a2dp_codec_ldac.step_quality(e48, INT_MIN), 330);
        expect_long("[E] step_quality(INT_MAX) clamps to HQ 990 without overflow",
                    a2dp_codec_ldac.step_quality(e48, INT_MAX), 990);
        a2dp_codec_ldac.destroy(e48);
    }

    a2dp_codec *e44 = a2dp_codec_ldac.create(44100, 1, LDAC_RTP_MIN_MTU);
    expect_true("[E] step_quality: create(44100, 1) succeeds", e44 != NULL);
    if (e44) {
        expect_long("[E] 44.1 kHz SQ == 606", a2dp_codec_ldac.step_quality(e44, 0), 606);
        expect_long("[E] 44.1 kHz HQ == 909", a2dp_codec_ldac.step_quality(e44, 1), 909);
        expect_long("[E] 44.1 kHz SQ == 606 (down)", a2dp_codec_ldac.step_quality(e44, -1), 606);
        expect_long("[E] 44.1 kHz Q0 == 452", a2dp_codec_ldac.step_quality(e44, -1), 452);
        expect_long("[E] 44.1 kHz Q1 == 363", a2dp_codec_ldac.step_quality(e44, -1), 363);
        expect_long("[E] 44.1 kHz MQ == 303", a2dp_codec_ldac.step_quality(e44, -1), 303);
        a2dp_codec_ldac.destroy(e44);
    }

    // 88.2 kHz shares the 44.1 kHz table; start at quality=2 (MQ).
    a2dp_codec *e88 = a2dp_codec_ldac.create(88200, 2, LDAC_RTP_MIN_MTU);
    expect_true("[E] step_quality: create(88200, 2) succeeds", e88 != NULL);
    if (e88) {
        expect_long("[E] 88.2 kHz quality=2 starts at MQ 303", a2dp_codec_ldac.step_quality(e88, 0), 303);
        expect_long("[E] 88.2 kHz +1 steps to Q1 363", a2dp_codec_ldac.step_quality(e88, 1), 363);
        a2dp_codec_ldac.destroy(e88);
    }

    expect_true("[E] 48000 Hz full ladder on packet boundaries (no FLASH, RTP/len/nfrm exact)",
                run_ladder_at_rate(48000, 0));
    expect_true("[E] 48000 Hz full ladder mid-packet deferred to packet boundary",
                run_ladder_at_rate(48000, 1));
    expect_true("[E] 96000 Hz full ladder on packet boundaries (no FLASH, RTP/len/nfrm exact)",
                run_ladder_at_rate(96000, 0));
    expect_true("[E] 96000 Hz full ladder mid-packet deferred to packet boundary",
                run_ladder_at_rate(96000, 1));

    // Experimental fixed 798 kbps (266 B x 2 frames = 545 B RTP at 48 kHz): no EQMID stepping.
    a2dp_codec *e798 = a2dp_codec_ldac.create(48000, LDAC_RTP_QUALITY_EXP_798, LDAC_RTP_MIN_MTU);
    expect_true("[E] exp 798 kbps: create(48000, 4) succeeds", e798 != NULL);
    if (e798) {
        expect_long("[E] exp 798 kbps: step_quality(0) returns -1", a2dp_codec_ldac.step_quality(e798, 0), -1);
        expect_long("[E] exp 798 kbps: step_quality(1) returns -1", a2dp_codec_ldac.step_quality(e798, 1), -1);
        expect_long("[E] exp 798 kbps: step_quality(-1) returns -1", a2dp_codec_ldac.step_quality(e798, -1), -1);
        uint8_t out[LDAC_RTP_MAX_PACKET];
        uint16_t prev_seq = 0;
        uint32_t prev_ts = 0;
        for (int p = 0; p < 2; p++) {
            int n = 0;
            uint32_t samples = 0;
            for (int c = 0; c < 4 && n == 0; c++) {
                n = a2dp_codec_ldac.encode(e798, kPcm, out, sizeof out);
                samples += LDAC_RTP_FRAMES;
            }
            int ok = (n == 545 && out[0] == 0x80 && out[1] == 96 &&
                      (out[12] & 0x0f) == 2 && samples == 2 * LDAC_RTP_FRAMES);
            uint16_t seq = read_be16(out + 2);
            uint32_t ts = read_be32(out + 4);
            if (p > 0) {
                ok = ok && (seq == (uint16_t)(prev_seq + 1u)) &&
                     (ts == (uint32_t)(prev_ts + 2 * LDAC_RTP_FRAMES));
            }
            prev_seq = seq;
            prev_ts = ts;
            expect_true(p == 0 ? "[E] exp 798 kbps: packet 1 is 545 B / 2 frames"
                               : "[E] exp 798 kbps: packet 2 is 545 B / 2 frames (seq+ts exact)", ok);
        }
        a2dp_codec_ldac.destroy(e798);
    }
}

static void check_registry(void) {
    static const uint32_t kFakeVendorId = 0x12345678u;
    static const uint16_t kFakeCodecId = 0x9abcu;
    static const uint16_t kFakeOtherCodecId = 0x9abdu;
    static const uint8_t kFakeInfo[4] = {0x11, 0x22, 0x33, 0x44};
    static const uint8_t kSbcInfo[4] = {0x11, 0x0a, 0x15, 0x09};
    static const uint8_t kAacInfo[6] = {0x80, 0x01, 0x84, 0x80, 0x00, 0x00};

    a2dp_codec_vtable fake = {
        .name = "Fake Codec",
        .codec_type = A2DP_CODEC_VENDOR,
        .vendor_id = kFakeVendorId,
        .vendor_codec_id = kFakeCodecId,
        .frames_per_call = 64,
        .min_media_mtu = 256,
        .max_packet = 256,
        .max_config_len = sizeof kFakeInfo,
        .min_caps_info_len = sizeof kFakeInfo,
        .matches = a2dp_codec_match_ids,
    };
    a2dp_codec_vtable noMatch = fake;
    noMatch.matches = NULL;
    a2dp_codec_vtable fakeDup = fake;

    a2dp_codec_registry_reset();
    expect_long("[E] registry reset clears count", (long)a2dp_codec_registered_count(), 0);
    expect_long("[E] register(NULL) refuses", a2dp_codec_register(NULL), 0);
    expect_long("[E] register(matches == NULL) refuses", a2dp_codec_register(&noMatch), 0);
    expect_long("[E] rejected registrations leave count at 0", (long)a2dp_codec_registered_count(), 0);

    expect_true("[E] register(Fake Codec) succeeds", a2dp_codec_register(&fake));
    expect_long("[E] registered count is 1", (long)a2dp_codec_registered_count(), 1);
    expect_true("[E] registered_at(0) == &fake", a2dp_codec_registered_at(0) == &fake);
    expect_true("[E] registered_at(1) == NULL", a2dp_codec_registered_at(1) == NULL);

    expect_true("[E] re-registering same pointer is idempotent", a2dp_codec_register(&fake));
    expect_long("[E] count remains 1 after same-pointer re-register", (long)a2dp_codec_registered_count(), 1);
    expect_long("[E] distinct pointer with duplicate identity is refused", a2dp_codec_register(&fakeDup), 0);
    expect_long("[E] count remains 1 after duplicate identity refusal", (long)a2dp_codec_registered_count(), 1);

    {
        // Vendor registry identity is the endpoint tuple plus the display name, so two distinct
        // adapters may share one tuple while their names differ. An adapter with no name falls
        // back to the tuple alone, which keeps anonymous duplicates refused.
        a2dp_codec_vtable otherName = fake;
        otherName.name = "Fake Other";
        expect_true("[E] same ids with a different name register a second adapter",
                    a2dp_codec_register(&otherName));
        expect_long("[E] count is 2 after a different-name vendor registration",
                    (long)a2dp_codec_registered_count(), 2);

        a2dp_codec_vtable variantName = fake;
        variantName.name = "fake-codec";
        expect_long("[E] same ids with a normalized-variant name is refused",
                    a2dp_codec_register(&variantName), 0);

        a2dp_codec_vtable anonName = fake;
        anonName.name = "";
        expect_long("[E] same ids with an empty name falls back to the tuple and is refused",
                    a2dp_codec_register(&anonName), 0);

        uint8_t dupBuf[64];
        a2dp_codec_caps dupCaps;
        size_t dupLen = build_caps(dupBuf, sizeof dupBuf, A2DP_CODEC_VENDOR, kFakeVendorId,
                                   kFakeCodecId, kFakeInfo, sizeof kFakeInfo);
        (void)avdtp_parse_codec(dupBuf, dupLen, &dupCaps);
        expect_true("[E] find_caps returns the first registered adapter for shared ids",
                    a2dp_codec_find_caps(&dupCaps) == &fake);
    }
    a2dp_codec_registry_reset();
    a2dp_codec_register(&fake);

    uint8_t buf[64];
    a2dp_codec_caps fakeCaps, fakeOtherCaps, ldac, sbc, aac;
    static const uint8_t kSinkCapsLdac[] = {AVDTP_SINK_CAPS_LDAC_BYTES};

    size_t n = build_caps(buf, sizeof buf, A2DP_CODEC_VENDOR, kFakeVendorId, kFakeCodecId,
                          kFakeInfo, sizeof kFakeInfo);
    expect_true("[E] synthetic fake caps parse", avdtp_parse_codec(buf, n, &fakeCaps));
    n = build_caps(buf, sizeof buf, A2DP_CODEC_VENDOR, kFakeVendorId, kFakeOtherCodecId,
                   kFakeInfo, sizeof kFakeInfo);
    expect_true("[E] synthetic same-vendor/other-codec caps parse", avdtp_parse_codec(buf, n, &fakeOtherCaps));
    expect_true("[E] LDAC fixture parses for registry checks",
                avdtp_parse_codec(kSinkCapsLdac + 2, sizeof kSinkCapsLdac - 2, &ldac));
    n = build_caps(buf, sizeof buf, A2DP_CODEC_SBC, 0, 0, kSbcInfo, sizeof kSbcInfo);
    expect_true("[E] synthetic SBC caps parse", avdtp_parse_codec(buf, n, &sbc));
    n = build_caps(buf, sizeof buf, A2DP_CODEC_AAC, 0, 0, kAacInfo, sizeof kAacInfo);
    expect_true("[E] synthetic AAC caps parse", avdtp_parse_codec(buf, n, &aac));

    expect_true("[E] find_caps matches registered 0x12345678/0x9abc",
                a2dp_codec_find_caps(&fakeCaps) == &fake);
    expect_true("[E] find_caps refuses same vendor with codec 0x9abd",
                a2dp_codec_find_caps(&fakeOtherCaps) == NULL);
    expect_true("[E] find_caps refuses unregistered LDAC", a2dp_codec_find_caps(&ldac) == NULL);
    expect_true("[E] find_caps refuses unregistered SBC", a2dp_codec_find_caps(&sbc) == NULL);
    expect_true("[E] find_caps refuses unregistered AAC", a2dp_codec_find_caps(&aac) == NULL);
    expect_true("[E] find_caps refuses NULL", a2dp_codec_find_caps(NULL) == NULL);

    expect_str("[E] display_name returns registered name", a2dp_codec_display_name(&fakeCaps), "Fake Codec");
    expect_str("[E] display_name falls back to LDAC", a2dp_codec_display_name(&ldac), "LDAC");
    expect_str("[E] display_name falls back to vendor", a2dp_codec_display_name(&fakeOtherCaps), "vendor");
    expect_str("[E] display_name falls back to SBC", a2dp_codec_display_name(&sbc), "SBC");
    expect_str("[E] display_name returns other for NULL", a2dp_codec_display_name(NULL), "other");

    expect_true("[E] find_by_name matches exact name", a2dp_codec_find_by_name("Fake Codec") == &fake);
    expect_true("[E] find_by_name matches hyphenated lowercase", a2dp_codec_find_by_name("fake-codec") == &fake);
    expect_true("[E] find_by_name matches underscored uppercase", a2dp_codec_find_by_name("FAKE_CODEC") == &fake);
    expect_true("[E] find_by_name refuses unknown", a2dp_codec_find_by_name("unknown") == NULL);
    expect_true("[E] find_by_name refuses empty string", a2dp_codec_find_by_name("") == NULL);
    expect_true("[E] find_by_name refuses NULL", a2dp_codec_find_by_name(NULL) == NULL);

    const a2dp_codec_vtable *found = a2dp_codec_find_by_name("fake-codec");
    uint8_t cfg[64];
    size_t cfgLen = found ? avdtp_build_set_configuration(5, 1, found->codec_type, found->vendor_id,
                                                          found->vendor_codec_id, kFakeInfo,
                                                          sizeof kFakeInfo, cfg, sizeof cfg)
                          : 0;
    expect_long("[E] registered synthetic vtable builds 18-byte SET_CONFIGURATION", (long)cfgLen, 18);
    a2dp_codec_caps parsedCfg;
    memset(&parsedCfg, 0, sizeof parsedCfg);
    expect_true("[E] built SET_CONFIGURATION parses back",
                cfgLen > 2 && avdtp_parse_codec(cfg + 2, cfgLen - 2, &parsedCfg));
    expect_long("[E] parsed SET_CONFIGURATION codec_type is vendor", parsedCfg.codec_type, A2DP_CODEC_VENDOR);
    expect_long("[E] parsed SET_CONFIGURATION vendor_id matches", (long)parsedCfg.vendor_id, (long)kFakeVendorId);
    expect_long("[E] parsed SET_CONFIGURATION vendor_codec_id matches", (long)parsedCfg.vendor_codec_id,
                (long)kFakeCodecId);
    expect_bytes("[E] parsed SET_CONFIGURATION info matches", parsedCfg.info, parsedCfg.info_len,
                 kFakeInfo, sizeof kFakeInfo);

    a2dp_codec_registry_reset();
    a2dp_codec_vtable noName = fake;
    noName.name = NULL;
    expect_true("[E] register vtable with NULL name succeeds", a2dp_codec_register(&noName));
    expect_str("[E] display_name falls back when registered name is NULL",
               a2dp_codec_display_name(&fakeCaps), "vendor");
    expect_true("[E] find_by_name ignores empty lookup with NULL-named entry",
                a2dp_codec_find_by_name("") == NULL);
    expect_true("[E] find_by_name skips NULL-named entry", a2dp_codec_find_by_name("Fake Codec") == NULL);

    a2dp_codec_registry_reset();
    a2dp_codec_vtable emptyName = fake;
    emptyName.name = "";
    expect_true("[E] register vtable with empty name succeeds", a2dp_codec_register(&emptyName));
    expect_str("[E] display_name falls back when registered name is empty",
               a2dp_codec_display_name(&fakeCaps), "vendor");
    expect_true("[E] find_by_name skips empty-named entry", a2dp_codec_find_by_name("") == NULL);

    a2dp_codec_registry_reset();
    expect_long("[E] A2DP_CODEC_REGISTRY_MAX == 8", A2DP_CODEC_REGISTRY_MAX, 8);
    a2dp_codec_vtable slots[A2DP_CODEC_REGISTRY_MAX + 1];
    for (size_t i = 0; i < A2DP_CODEC_REGISTRY_MAX + 1; i++) {
        slots[i] = fake;
        slots[i].vendor_codec_id = (uint16_t)(0x9a00u + i);
    }
    for (size_t i = 0; i < A2DP_CODEC_REGISTRY_MAX; i++) {
        expect_true("[E] register up to A2DP_CODEC_REGISTRY_MAX succeeds", a2dp_codec_register(&slots[i]));
    }
    expect_long("[E] count equals A2DP_CODEC_REGISTRY_MAX", (long)a2dp_codec_registered_count(),
                A2DP_CODEC_REGISTRY_MAX);
    expect_long("[E] 9th distinct registration is refused",
                a2dp_codec_register(&slots[A2DP_CODEC_REGISTRY_MAX]), 0);
    expect_long("[E] count stays at A2DP_CODEC_REGISTRY_MAX after overflow refusal",
                (long)a2dp_codec_registered_count(), A2DP_CODEC_REGISTRY_MAX);

    a2dp_codec_registry_reset();
    expect_long("[E] trailing registry reset clears count", (long)a2dp_codec_registered_count(), 0);
}

static void check_identity_key(void) {
    char key[A2DP_CODEC_IDENTITY_KEY_CAP];

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key vendor LDAC succeeds",
                a2dp_codec_identity_key(A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, key, sizeof key), 1);
    expect_str("[E] identity_key vendor LDAC format", key, "v:0000012d:00aa");

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key vendor aptX succeeds",
                a2dp_codec_identity_key(A2DP_CODEC_VENDOR, A2DP_VENDOR_APTX, A2DP_CODEC_APTX, key, sizeof key), 1);
    expect_str("[E] identity_key vendor aptX format", key, "v:0000004f:0001");

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key SBC succeeds",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, 0, 0, key, sizeof key), 1);
    expect_str("[E] identity_key SBC format", key, "t:00");

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key AAC succeeds",
                a2dp_codec_identity_key(A2DP_CODEC_AAC, 0, 0, key, sizeof key), 1);
    expect_str("[E] identity_key AAC format", key, "t:02");

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key SBC ignores non-zero vendor fields",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, key, sizeof key), 1);
    expect_str("[E] identity_key SBC format ignores vendor fields", key, "t:00");

    expect_long("[E] identity_key refuses NULL out",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, 0, 0, NULL, sizeof key), 0);
    expect_long("[E] identity_key refuses cap == 0",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, 0, 0, key, 0), 0);

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key SBC truncates at cap == 1",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, 0, 0, key, 1), 0);
    expect_long("[E] identity_key SBC cap == 1 clears out[0]", key[0], '\0');

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key SBC truncates at cap == 4",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, 0, 0, key, 4), 0);
    expect_long("[E] identity_key SBC truncation clears out[0]", key[0], '\0');

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key SBC fits exactly at cap == 5",
                a2dp_codec_identity_key(A2DP_CODEC_SBC, 0, 0, key, 5), 1);
    expect_str("[E] identity_key SBC exact-fit format", key, "t:00");

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key vendor truncates at cap == 15",
                a2dp_codec_identity_key(A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, key, 15), 0);
    expect_long("[E] identity_key vendor truncation clears out[0]", key[0], '\0');

    memset(key, kSentinel, sizeof key);
    expect_long("[E] identity_key vendor fits exactly at cap == 16",
                a2dp_codec_identity_key(A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, key, 16), 1);
    expect_str("[E] identity_key vendor exact-fit format", key, "v:0000012d:00aa");
}

int main(void) {
    check_identity();
    check_geometry();
    check_matches();
    check_select_config();
    check_create_encode();
    check_step_quality();
    check_registry();
    check_identity_key();

    // Self-counting guard: `checks` reflects the assertions that actually ran, including on
    // the early-return paths above, so a regression that skips a whole group trips this.
    // kExpectedAssertions counts this assertion as well.
    int executed = checks + 1;
    expect_long("[meta] assertions executed == kExpectedAssertions (edit it when a check changes)", executed,
                kExpectedAssertions);

    printf("%s: %d vtable assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
