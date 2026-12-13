// SPDX-License-Identifier: GPL-3.0-only
// aptX classic configuration layer and RTP packetiser (spec 003 T1/T4, REQ-1, REQ-3 and REQ-4).
//
// Everything asserted here is pure and offline. The constants come from src/codec/aptx_rtp.h and
// every verdict comes from calling aptx_config_select() (the configuration half, T1) or
// aptx_rtp_put() (the packet half, T4), the two functions src/codec/aptx_rtp.c defines and the
// a2dp_codec_aptx vtable delegates to (plan D-I). No <libavcodec/*> is linked into this binary and
// aptx_rtp.c includes none either, so `make test` runs it on a machine without FFmpeg (plan D-C').
//
// Sources of the octet constants (rule 01; src/codec/aptx_rtp.h cites them the same way):
//   AOSP system/stack/include/a2dp_vendor_aptx_constants.h - stereo 0x02, 44.1 kHz 0x20,
//   48 kHz 0x10. Public, Apache-2.0, transcribed by the spec 003 T0. The mask 0x32 is the
//   union of those three bits and nothing more: the same AOSP block also defines mono 0x01,
//   32 kHz 0x04 and 16 kHz 0x08, and this build understands none of them, so they are masked
//   out rather than copied from the sink. A bit we cannot decode is not a bit we may send.
//
// Assertion inventory, two self-counting groups, one printed line each:
//   aptx config: kExpectedAssertions 24 - check_constants 6, check_config_len 1, check_matrix 14,
//                check_refusal_writes_nothing 1, check_reason_matches_verdict 1,
//                check_mask_composition 1.
//   aptx packet: kExpectedPacketAssertions 17 - check_packet_constants 5, check_packet_golden 11,
//                check_packet_capacity 1 (spec 003 T4, REQ-3; re-derived by spec 010 T4 for the
//                H = 0 default. Against the 18 the 12-octet build had: the three octet-level header
//                checks (version, payload type, marker) are gone and one named negative assertion
//                stands in their place, the four wire-field checks (sequence twice, timestamp twice)
//                became checks of the packetiser's internal state, and check_packet_constants gained
//                the payload-type constant, which no octet carries here but the knob build writes.
// The two [meta] guards are not counted as assertions of their own; they only prove those 24 and
// 17 ran. The two groups are counted separately on purpose: the exit status is the sum of both, so
// a mutation of the packetiser fails the run even while the config line still reads OK.
//
// What is NOT here: identity. Whether an endpoint is an aptX sink at all is the vtable's
// .matches (a2dp_codec_match_ids), not select_config's business, and the LDAC adapter follows
// the same split (src/codec/a2dp_codec_ldac.c:34-74 reads no vendor id either).
//
// Which build this suite belongs to, stated because the answer used to be the other one (spec 010
// REQ-7): the default build, APTX_RTP_HEADER_BYTES = 0, the wire the ear approved (spec 003
// E29/E32). It is NOT "the 12 build reports 9 of 18 failures at 0" any more - `make -s test` ends
// with 0 failures here. Flip the knob with `make -s test APTX_H=12` and this suite fails on purpose,
// on exactly the assertions that name the default - the H == 0 constant, APTX_RTP_MAX_PACKET == N *
// 256, the two packet lengths, the two byte-for-byte goldens, "packet 2 is packet 1 octet for octet"
// and the 0x80/0x60 negative (seven of the 17, measured): 12 is the negative control spec 003
// measured, not a second approved path, and the binary prints the H and N it was compiled with
// before any assertion so a stale artifact cannot hide behind either.
//
// Sources, with what each one decides in this build (rule 01; src/codec/aptx_rtp.c cites them the
// same way per field). Every one of them is a public file, and the spec 003 T0 gate settled them:
//   AOSP system/stack/a2dp/a2dp_vendor_aptx.cc:304-308 (Apache-2.0) - the codec-header hook of
//   aptX classic is `// Nothing to do`, so there is no payload header: APTX_PAYLOAD_HEADER_BYTES = 0,
//   which is what the default packet is (header-less RTP plus that zero).
//   IETF draft-ietf-payload-rtp-aptx-05 (written by APT Ltd, the holder of the codec) section 5.2 -
//   coded samples "packed contiguously into payload octets", so the first payload octet is the first
//   octet of the first frame, and at H = 0 that is out[0].
//   AOSP system/bta/av/bta_av_aact.cc:2219 (Apache-2.0) - `uint8_t m_pt = 0x60;`, i.e. payload type
//   96, the number this fork already sends for LDAC (src/codec/ldac_rtp.c:11); and AOSP
//   a2dp_vendor_aptx.cc:384 - useRtpHeaderMarkerBit() returns false, so the marker stays clean.
//   Both decide octet 1 of the APTX_H=12 control packet only: in the default build no octet carries
//   them, which is why they are pinned as constants here and not as wire bytes.
//   IETF draft-ietf-payload-rtp-aptx-05 section 5.1 - PT is a dynamic payload type and the timestamp
//   is per RFC 3550, the instant the first sample in the packet was taken; that is the unit of
//   aptx_rtp_state::timestamp, which at H = 0 is stream bookkeeping that never reaches the air.
//   Section 5.3 - a 4 ms default packetisation interval, which the FFmpeg frame granularity of
//   5.33 ms cannot express (plan D-B).

#include <stdio.h>
#include <string.h>

#include "a2dp_codec.h"
#include "aptx_rtp.h"

// Total assertions main() must execute in the config group. Breakdown in the header comment above;
// the [meta] guard below is what proves this number, not this comment.
#define kExpectedAssertions 24

// ... and in the packet group (spec 003 T4, re-derived for H = 0 by spec 010 T4). Same rule: pinned
// by its own [meta] guard.
#define kExpectedPacketAssertions 17

#define kSentinel 0xa5       // fills every output buffer before a call that may refuse
#define kLenSentinel 0xa5a5u // fills *out_len before a call that may refuse
#define kBuf 4               // bytes of output buffer: more than the one octet aptX writes

static int checks;
static int failures;

static void expect_long(const char *what, long got, long want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %ld, want %ld\n", what, got, want);
        failures++;
    }
}

// Clamped on purpose: it runs only on a failure path, and a length that should not have come
// back would otherwise make the diagnostic read off the end of a buffer.
static void print_hex(const uint8_t *b, size_t n) {
    if (n > kBuf) n = kBuf;
    for (size_t i = 0; i < n; i++) printf("%s%02x", i ? " " : "", b[i]);
}

// ---------------------------------------------------------------------------
// The constants, each against the literal the spec names rather than against another macro.
// ---------------------------------------------------------------------------

static void check_constants(void) {
    // Channel mode, stereo. AOSP system/stack/include/a2dp_vendor_aptx_constants.h,
    // A2DP_APTX_CHANNELS_STEREO. Unit: the bit inside the codec information octet.
    expect_long("[E] APTX_CFG_STEREO is the stereo channel bit", APTX_CFG_STEREO, 0x02);
    // Sampling frequency, 44.1 kHz. Same header, A2DP_APTX_SAMPLERATE_44100.
    expect_long("[E] APTX_CFG_441 is the 44.1 kHz rate bit", APTX_CFG_441, 0x20);
    // Sampling frequency, 48 kHz. Same header, A2DP_APTX_SAMPLERATE_48000. 48 kHz is 0x10 here,
    // not 0x20 - the swap is what matrix row 1 and check_mask_composition() exist to catch.
    expect_long("[E] APTX_CFG_48 is the 48 kHz rate bit", APTX_CFG_48, 0x10);
    // The bits this build decodes, and only those: stereo | 48 kHz | 44.1 kHz.
    expect_long("[E] APTX_CFG_MASK is the three bits above", APTX_CFG_MASK, 0x32);
    // Frame geometry, bytes. Measured against the FFmpeg 9.0.1 `aptx` encoder (spec 003 E3):
    // one encoded frame is exactly 256 bytes. Unit: bytes.
    expect_long("[E] APTX_FRAME_BYTES is bytes per encoded frame", APTX_FRAME_BYTES, 256);
    // Frame geometry, samples per channel. Same measurement: 256 samples per channel per frame,
    // which at 48 kHz is 187.5 frames/s and 256 B * 8 * 187.5 = 384 kbps. Unit: samples/channel.
    expect_long("[E] APTX_FRAME_SAMPLES is samples per channel per frame", APTX_FRAME_SAMPLES, 256);
}

// ---------------------------------------------------------------------------
// The element fits the buffer a caller sizes with A2DP_CODEC_MAX_CONFIG.
// ---------------------------------------------------------------------------

static void check_config_len(void) {
    // aptX classic writes one octet, so this does not force A2DP_CODEC_MAX_CONFIG
    // (src/codec/a2dp_codec.h:22) up from 2 - plan D-F says so explicitly. The compile-time half
    // of the same invariant is the _Static_assert in aptx_rtp.h; this is the half that runs, so a
    // change to either side is reported here too.
    expect_long("[E] aptX's one-octet element fits A2DP_CODEC_MAX_CONFIG",
                (long)(APTX_MAX_CONFIG_LEN <= A2DP_CODEC_MAX_CONFIG), 1);
}

// ---------------------------------------------------------------------------
// The matrix: intersection with what the sink advertises, and every refusal named.
// ---------------------------------------------------------------------------

// One row of the matrix and everything its single assertion has to look at. The rows are kept in
// a table rather than discarded, because the last two assertions are aggregate over all of them:
// "a refusal writes nothing" and "the reason always matches the verdict" are only visible by
// looking at every row together.
typedef struct {
    int row;
    const char *what;
    int verdict;          // what aptx_config_select returned
    a2dp_refusal why;     // the reason it named
    uint8_t before[kBuf]; // out[] before the call, all kSentinel
    uint8_t after[kBuf];  // out[] after the call
    size_t len_after;     // *out_len after the call
    bool has_out;         // the row handed over a buffer that can be inspected
    bool has_len;         // ... and an *out_len that can be inspected
    bool want_ok;         // what the row expects
    a2dp_refusal want_why;
    uint8_t want_octet;   // expected out[0], on success
    size_t want_len;      // expected *out_len, on success
} aptx_row;

#define kMatrixRows 14
static aptx_row kRows[kMatrixRows];
static int kRowCount;

// An aptX classic sink's capability element as avdtp.c hands it over: one information octet after
// the vendor ids. The octet is a literal spelled by the caller, so the expected values below are
// independent of the macros in aptx_rtp.h - a swapped rate bit has to fail here, not cancel out.
static void caps_advertising(a2dp_codec_caps *c, uint8_t octet, size_t info_len) {
    memset(c, 0, sizeof *c);
    c->codec_type = A2DP_CODEC_VENDOR;     // avdtp.h:44
    c->vendor_id = A2DP_VENDOR_APTX;       // avdtp.h:49
    c->vendor_codec_id = A2DP_CODEC_APTX;  // avdtp.h:50
    c->info[0] = octet;
    c->info_len = info_len;
}

// Begins the next matrix row and records what it expects.
static aptx_row *begin_row(int row, const char *what, bool want_ok, a2dp_refusal want_why, uint8_t want_octet,
                           size_t want_len) {
    // Bound check (T1 quality review, B2). kRows is exactly kMatrixRows long and every caller here
    // assumes a usable row comes back, so a 15th row added without raising kMatrixRows used to write
    // past the array in silence. Now it fails the run and reuses the last slot: an out-of-range write
    // is not an option a test gets to take, and the aggregate loops below stay inside the array too.
    if (kRowCount >= kMatrixRows) {
        printf("FAIL: matrix row %d overflows kMatrixRows %d; raise kMatrixRows with check_matrix()\n", row,
               kMatrixRows);
        failures++;
        kRowCount = kMatrixRows - 1;
    }
    aptx_row *r = &kRows[kRowCount++];
    memset(r, 0, sizeof *r);
    r->row = row;
    r->what = what;
    r->want_ok = want_ok;
    r->want_why = want_why;
    r->want_octet = want_octet;
    r->want_len = want_len;
    return r;
}

// Runs one row. `out`, `cap` and `out_len` are passed through exactly as given, NULL included:
// rows 8 and 9 are about the call surviving a missing pointer.
static void run_row(aptx_row *r, const a2dp_codec_caps *caps, int sample_rate, uint8_t *out, size_t cap,
                    size_t *out_len) {
    r->verdict = 0;
    // Seeded with a value outside the enum (T1 quality review, B4) so that a call which leaves `why`
    // untouched is visible on every row: a2dp_refusal runs 0..5 (src/codec/a2dp_codec.h:45-57), so
    // -1 is no reason at all, and expect_row()'s comparison and the aggregate
    // check_reason_matches_verdict() below both trip on it. The previous seed was
    // A2DP_REFUSE_NO_MODE, which is the expected reason of rows 11-13 - a refusal that forgot to
    // write *why passed those three rows by accident. A success must still land on
    // A2DP_REFUSE_NONE (src/codec/a2dp_codec.h:115), which no seed can fake.
    r->why = (a2dp_refusal)-1;
    memset(r->before, kSentinel, sizeof r->before);
    memset(r->after, kSentinel, sizeof r->after);
    r->len_after = kLenSentinel;
    r->has_out = out != NULL;
    r->has_len = out_len != NULL;
    if (r->has_out) memcpy(r->before, out, kBuf);
    r->verdict = aptx_config_select(caps, sample_rate, out, cap, out_len, &r->why);
    if (r->has_out) memcpy(r->after, out, kBuf);
    if (r->has_len) r->len_after = *out_len;
}

// One counted assertion per row: the verdict, the named reason, and - on success - the octet and
// the length. The sentinel and verdict-vs-reason invariants are the two aggregate assertions.
static void expect_row(const aptx_row *r) {
    checks++;
    const char *bad = NULL;
    if ((r->verdict != 0) != r->want_ok) {
        bad = "verdict";
    } else if (r->why != r->want_why) {
        bad = "refusal reason";
    } else if (r->want_ok && r->len_after != r->want_len) {
        bad = "*out_len";
    } else if (r->want_ok && r->after[0] != r->want_octet) {
        bad = "octet written";
    }
    if (bad) {
        printf("FAIL: row %d (%s): %s disagrees\n", r->row, r->what, bad);
        printf("  verdict %s (want %s), why %d (want %d)\n", r->verdict ? "true" : "false",
               r->want_ok ? "true" : "false", (int)r->why, (int)r->want_why);
        printf("  out[0] %02x (want %02x), *out_len %zu (want %zu)\n", r->after[0], r->want_octet,
               r->len_after, r->want_len);
        failures++;
    }
}

static void check_matrix(void) {
    a2dp_codec_caps caps;
    uint8_t out[kBuf];
    size_t len;
    aptx_row *r;

    // Row 1: the route this spec takes - a sink advertising stereo and both rates, asked for
    // stereo at 48 kHz. The octet is the intersection 0x32 & 0x12 = 0x12, i.e. APTX_CFG_48 |
    // APTX_CFG_STEREO, and the length is the one octet aptX has.
    caps_advertising(&caps, 0x32, 1);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(1, "stereo+44.1+48 sink at 48 kHz", true, A2DP_REFUSE_NONE, 0x12, 1);
    run_row(r, &caps, 48000, out, sizeof out, &len);
    expect_row(r);

    // Row 2: the same sink at 44.1 kHz. Same intersection rule, the other rate bit: 0x22.
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(2, "stereo+44.1+48 sink at 44.1 kHz", true, A2DP_REFUSE_NONE, 0x22, 1);
    run_row(r, &caps, 44100, out, sizeof out, &len);
    expect_row(r);

    // Row 3: 0x22 is stereo + 44.1 kHz with no 48 kHz bit, so asking for 48 kHz is the sink's
    // missing rate. The reason has to be SINK_RATE and not a bare false: the link builds a
    // different message from each (src/codec/a2dp_codec.h:46-47).
    caps_advertising(&caps, 0x22, 1);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(3, "sink without the 48 kHz bit", false, A2DP_REFUSE_SINK_RATE, 0, 0);
    run_row(r, &caps, 48000, out, sizeof out, &len);
    expect_row(r);

    // Row 4: the 48 kHz bit present but no channel mode bit at all.
    caps_advertising(&caps, 0x10, 1);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(4, "sink with the 48 kHz bit but no channel mode", false, A2DP_REFUSE_SINK_CHANNELS, 0, 0);
    run_row(r, &caps, 48000, out, sizeof out, &len);
    expect_row(r);

    // Row 5: nothing advertised. Both masks fail and the rate is the one reported, because the
    // rate is tested first - the order the LDAC adapter uses (src/codec/a2dp_codec_ldac.c:56-59)
    // and the one src/codec/a2dp_codec.h fixes for every adapter.
    caps_advertising(&caps, 0x00, 1);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(5, "sink advertising nothing", false, A2DP_REFUSE_SINK_RATE, 0, 0);
    run_row(r, &caps, 48000, out, sizeof out, &len);
    expect_row(r);

    // Row 6: an element too short to hold the one octet. Soft refusal - the endpoint scan in
    // A2DPLink.m skips such an endpoint without a message (src/codec/a2dp_codec.h:48-53).
    caps_advertising(&caps, 0x32, 0);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(6, "information element with no octets", false, A2DP_REFUSE_CAPS_TOO_SHORT, 0, 0);
    run_row(r, &caps, 48000, out, sizeof out, &len);
    expect_row(r);

    // Row 7: no caps at all - there are no information bytes to read (a2dp_codec.h:118-119).
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(7, "NULL caps", false, A2DP_REFUSE_CAPS_TOO_SHORT, 0, 0);
    run_row(r, NULL, 48000, out, sizeof out, &len);
    expect_row(r);

    // Row 8: nowhere to put the element. The call has to refuse rather than fault.
    len = kLenSentinel;
    r = begin_row(8, "NULL out", false, A2DP_REFUSE_BUFFER_SMALL, 0, 0);
    run_row(r, &caps, 48000, NULL, sizeof out, &len);
    expect_row(r);

    // Row 9: nowhere to report the length. The buffer is still there, so the aggregate assertion
    // below still checks that it was left alone.
    r = begin_row(9, "NULL out_len", false, A2DP_REFUSE_BUFFER_SMALL, 0, 0);
    run_row(r, &caps, 48000, out, sizeof out, NULL);
    expect_row(r);

    // Row 10: a zero-capacity buffer, reported as the caller's mistake before the sink's. `caps`
    // here is still the row-6 element (info_len 0), so this also pins the precedence
    // a2dp_codec.h:120-121 fixes: the buffer is reported before the short element.
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(10, "cap 0", false, A2DP_REFUSE_BUFFER_SMALL, 0, 0);
    run_row(r, &caps, 48000, out, 0, &len);
    expect_row(r);

    // Rows 11-13: rates the aptX profile has no mode for. The FFmpeg encoder does accept 8000 Hz
    // (spec 003 E2: its rate list is 8000..48000) but the profile over A2DP defines only 44.1 and
    // 48 kHz, so we never send a rate the encoder would take and the profile would not. 96 kHz is
    // a rate other codecs advertise and aptX classic has no mode for; 0 Hz is a caller bug and is
    // refused rather than defaulted.
    caps_advertising(&caps, 0x32, 1);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(11, "96 kHz", false, A2DP_REFUSE_NO_MODE, 0, 0);
    run_row(r, &caps, 96000, out, sizeof out, &len);
    expect_row(r);

    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(12, "8 kHz, which the encoder accepts and the profile does not", false,
                  A2DP_REFUSE_NO_MODE, 0, 0);
    run_row(r, &caps, 8000, out, sizeof out, &len);
    expect_row(r);

    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(13, "0 Hz", false, A2DP_REFUSE_NO_MODE, 0, 0);
    run_row(r, &caps, 0, out, sizeof out, &len);
    expect_row(r);

    // Row 14: a sink advertising every bit in the octet. The bits this build cannot decode (mono,
    // 32 kHz, 16 kHz) are masked off, so the answer is still 0x12 and never a copy of the
    // advertised byte: echoing 0xff back would announce channel modes and rates we cannot carry.
    caps_advertising(&caps, 0xff, 1);
    memset(out, kSentinel, sizeof out);
    len = kLenSentinel;
    r = begin_row(14, "sink advertising 0xff", true, A2DP_REFUSE_NONE, 0x12, 1);
    run_row(r, &caps, 48000, out, sizeof out, &len);
    expect_row(r);
}

// Row 15 (aggregate): a refusal writes nothing. Every refusal row ran against a buffer filled
// with kSentinel and a length of kLenSentinel, and both have to be exactly as they were: the link
// reuses that buffer and the spec 002 golden pins the untouched sentinel
// (src/codec/a2dp_codec.h:110-112). Rows 8 and 9 handed over no pointer to inspect and are
// skipped by their own flags, not by a special case here.
static void check_refusal_writes_nothing(void) {
    checks++;
    for (int i = 0; i < kRowCount; i++) {
        const aptx_row *r = &kRows[i];
        if (r->want_ok) continue;
        if (r->has_out && memcmp(r->before, r->after, kBuf) != 0) {
            printf("FAIL: row %d (%s) wrote into out[] on a refusal:\n  got : ", r->row, r->what);
            print_hex(r->after, kBuf);
            printf("\n  want: ");
            print_hex(r->before, kBuf);
            printf("\n");
            failures++;
            return;
        }
        if (r->has_len && r->len_after != kLenSentinel) {
            printf("FAIL: row %d (%s) changed *out_len on a refusal: got %zu, want %u\n", r->row, r->what,
                   r->len_after, kLenSentinel);
            failures++;
            return;
        }
    }
}

// Row 16 (aggregate): no output without a reason, and no reason on a success. `why` is optional
// for a caller that does not care (a2dp_codec.h:114-115), but every row here passes one, so a
// stale or missing reason has nowhere to hide.
static void check_reason_matches_verdict(void) {
    checks++;
    for (int i = 0; i < kRowCount; i++) {
        const aptx_row *r = &kRows[i];
        if (r->verdict && r->why != A2DP_REFUSE_NONE) {
            printf("FAIL: row %d (%s) succeeded but named reason %d\n", r->row, r->what, (int)r->why);
            failures++;
            return;
        }
        if (!r->verdict && r->why == A2DP_REFUSE_NONE) {
            printf("FAIL: row %d (%s) refused without naming a reason\n", r->row, r->what);
            failures++;
            return;
        }
    }
}

// ---------------------------------------------------------------------------
// The mask is the union of the bits, not a fourth number of its own.
// ---------------------------------------------------------------------------

static void check_mask_composition(void) {
    // Direct guard against the rate-bit swap that the 2026-12-05 correction undid: if either rate
    // bit is edited, this equality stops holding and says so here, independently of which row of
    // the matrix happens to exercise that rate. Note what this assertion does NOT catch - swapping
    // the two rate *values* keeps the union at 0x32, so that mutation is row 1 that fails.
    expect_long("[E] APTX_CFG_MASK is exactly stereo | 48 kHz | 44.1 kHz", APTX_CFG_MASK,
                (long)(APTX_CFG_STEREO | APTX_CFG_48 | APTX_CFG_441));
}

// ---------------------------------------------------------------------------
// T4: the media packet (spec 003 REQ-3, plan D-B/D-I/D-J; re-derived for the H = 0 wire by spec
// 010 T4). Its own counters, its own printed line.
// ---------------------------------------------------------------------------

static int pchecks;
static int pfails;

static void expect_packet(const char *what, long got, long want) {
    pchecks++;
    if (got != want) {
        printf("FAIL: [P] %s: got %ld, want %ld\n", what, got, want);
        pfails++;
    }
}

// Byte-for-byte comparison, reporting the FIRST differing octet. "the packet differs" without an
// index is not actionable, and a golden that cannot say where it broke cannot be fixed either.
static void expect_packet_bytes(const char *what, const uint8_t *got, const uint8_t *want, size_t n) {
    pchecks++;
    size_t i = 0;
    while (i < n && got[i] == want[i]) i++;
    if (i != n) {
        printf("FAIL: [P] %s: octet %zu of %zu is 0x%02x, want 0x%02x\n", what, i, n, got[i], want[i]);
        pfails++;
    }
}

// One counted assertion over BOTH packets, on one masked octet. The mask is kept because the knob
// build this suite no longer describes does pin two fields of one octet through it (payload type
// 0x7f, marker 0x80); in the default build only the full-octet payload use below remains.
static void expect_packet_octet(const char *what, const uint8_t *a, const uint8_t *b, size_t off, int mask,
                                int want) {
    pchecks++;
    if ((a[off] & mask) != want || (b[off] & mask) != want) {
        printf("FAIL: [P] %s: octet %zu is 0x%02x/0x%02x, want 0x%02x under mask 0x%02x\n", what, off, a[off],
               b[off], want, mask);
        pfails++;
    }
}

// The golden pair's fixed seed. Neither number is round and neither half is zero, so a counter that
// advances by the wrong amount, skips a field or wraps at 8 bits shows up as a mismatch instead of
// cancelling out. The state is handed to aptx_rtp_put() filled by the test, not by aptx_rtp_seed(),
// because a random base would make the pin uncheckable. In this build the two numbers are stream
// position only: no octet of the packet carries them (the byte-for-byte golden below is what proves
// that), and they are asserted through the struct aptx_rtp_put() advances.
#define kSeedSeq 0x1a2b
#define kSeedTs 0x0f1e2d3cu

// The timestamp after one packet, spelled out per the build knob rather than computed by the code
// under test: kSeedTs + N * 256 samples, i.e. 0x0f1e2d3c + 0x100 for N = 1 and + 0x300 for N = 3. A
// knob value nobody has worked the arithmetic for is a build error here rather than a golden that
// quietly agrees with the implementation.
#if APTX_FRAMES_PER_PACKET == 1
#define kGoldenTs2 0x0f1e2e3cu
#elif APTX_FRAMES_PER_PACKET == 3
#define kGoldenTs2 0x0f1e303cu
#else
#error "APTX_FRAMES_PER_PACKET: spell kGoldenTs2 for this N (spec 003 T4 goldens N = 1 and N = 3)"
#endif

// No header octet golden exists in this file any more, and that is the point rather than an omission
// (spec 010 REQ-7): APTX_RTP_HEADER_BYTES is 0, so `uint8_t kGoldenHdr[APTX_RTP_HEADER_BYTES]` would
// be an array of no octets holding the twelve values the 12 build wrote. Measured on the pre-T4 tree
// with -DAPTX_RTP_HEADER_BYTES=0, clang keeps the declaration alive with two
// -Wexcess-initializers warnings and the suite then reports 9 of its 18 packet assertions as
// failures, which is exactly the misleading state the re-derivation removes: the wire has no
// 0x80, no 0x60, no sequence, no timestamp and no SSRC to spell, so the golden below is the frames
// and the sentinel tail and nothing else.

#define kPacketPayload (APTX_FRAMES_PER_PACKET * APTX_FRAME_BYTES)
#define kPacketPad 8 // sentinel bytes past the packet: proves nothing is written beyond the length

static uint8_t g_frames[kPacketPayload];

// The encoded frames one packet carries, as a pattern rather than as aptX bits: this file links no
// encoder and must not. Two properties matter. The first octet is 0x4b and non-zero, so an
// implementation that inserted a payload-header byte - the LDAC adapter writes one at src/codec/
// ldac_rtp.c:90 - moves the whole payload and fails the golden instead of shifting a pattern nobody
// notices. And the value depends on i >> 8 as well as on i, so consecutive 256-byte frames hold
// different bytes: a packetiser that repeated one frame, or took the frames from the wrong offset,
// cannot pass.
static void fill_frames(void) {
    for (size_t i = 0; i < sizeof g_frames; i++) g_frames[i] = (uint8_t)(0x4b + i * 131 + (i >> 8) * 7);
}

static void check_packet_constants(void) {
    // 1: the default build puts NO RTP header on the wire (spec 010 REQ-7, closing spec 003 BG-4).
    // The approved path is the packet the ear accepted; the RFC 3550 fixed part survives only as the
    // APTX_H=12 knob that reproduces the negative control spec 003 measured, and it is that knob's
    // value this constant takes. Deliberately its own constant, separate from the payload header
    // below and removable on its own (plan D-I, the E9 annex). Unit: bytes.
    expect_packet("[P] APTX_RTP_HEADER_BYTES is 0 - no RTP header in the default build",
                  APTX_RTP_HEADER_BYTES, 0);
    // 2: no codec header before the frames either. Unit: bytes.
    // source: AOSP system/stack/a2dp/a2dp_vendor_aptx.cc:304-308 (the hook does nothing), and IETF
    // draft-ietf-payload-rtp-aptx-05 section 5.2 (samples packed contiguously).
    expect_packet("[P] APTX_PAYLOAD_HEADER_BYTES is zero - aptX classic has no payload header",
                  APTX_PAYLOAD_HEADER_BYTES, 0);
    // 3: with both at 0 the packet is the audio and nothing else. Stated against the literal 256
    // rather than against the other macros, so a change to either is reported here. This is the
    // number the vtable's max_packet carries and the number the media MTU has to hold. Unit: bytes.
    expect_packet("[P] APTX_RTP_MAX_PACKET is N * 256 - 256 at N = 1, no header added",
                  APTX_RTP_MAX_PACKET, APTX_FRAMES_PER_PACKET * 256);
    // 4: one whole packet has to fit the media MTU (plan D-B), which is why the vtable's
    // min_media_mtu and max_packet carry the same number. Unit: bytes.
    expect_packet("[P] APTX_RTP_MIN_MTU is one whole packet", APTX_RTP_MIN_MTU, APTX_RTP_MAX_PACKET);
    // 5: the payload type is still defined, because the APTX_H=12 control writes it into octet 1 of
    // its header (src/codec/aptx_rtp.c, under the #if). In this build no octet carries it, which is
    // precisely why it is pinned as a constant here and no longer as a wire byte.
    // source: AOSP system/bta/av/bta_av_aact.cc:2219 `uint8_t m_pt = 0x60;`, and IETF
    // draft-ietf-payload-rtp-aptx-05 section 5.1 "PT - A dynamic payload type, MUST be used".
    expect_packet("[P] APTX_RTP_PAYLOAD_TYPE stays 96 although no octet of this wire carries it",
                  APTX_RTP_PAYLOAD_TYPE, 96);
}

static void check_packet_golden(void) {
    fill_frames();
    aptx_rtp_state st = {.seq = kSeedSeq, .timestamp = kSeedTs};
    uint8_t p1[APTX_RTP_MAX_PACKET + kPacketPad];
    uint8_t p2[APTX_RTP_MAX_PACKET + kPacketPad];
    memset(p1, kSentinel, sizeof p1);
    memset(p2, kSentinel, sizeof p2);

    // 6, 7: the first packet, length and every octet. The expected buffer is the frames at
    // APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES - which is out[0] in this build - plus the
    // untouched sentinel tail, so a packetiser that wrote a header, wrote past its returned length or
    // took the frames from the wrong offset fails here. The length is pinned against the literal
    // N * 256 rather than against APTX_RTP_MAX_PACKET so a build that grew the packet cannot agree
    // with the golden by moving both sides together.
    int n1 = aptx_rtp_put(&st, g_frames, p1, sizeof p1);
    const aptx_rtp_state after1 = st; // captured between the two puts: what 12 and 14 assert on
    expect_packet("[P] packet 1 length is N * 256 - nothing is added in front of the audio", n1,
                  APTX_FRAMES_PER_PACKET * 256);
    uint8_t want1[APTX_RTP_MAX_PACKET + kPacketPad];
    memset(want1, kSentinel, sizeof want1);
    memcpy(want1 + APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES, g_frames, kPacketPayload);
    expect_packet_bytes("[P] packet 1 byte for byte: the frames, no header octet before them, none after",
                        p1, want1, sizeof p1);

    // 8, 9: the second packet of the same stream, same frames, state carried in the seed struct. Its
    // length again against the literal, and then the octet-for-octet comparison against packet 1:
    // with no header the two packets are indistinguishable on the wire. That is the consequence of
    // H = 0 a reader must not have to infer - there is no sequence number, no timestamp, no payload
    // type and no marker in what the sink receives, and nothing (no SPF container, no marker, no
    // payload counter) takes their place. The sink's own synchronisation is the E29/E32 question
    // this build answers, not a defect of it.
    int n2 = aptx_rtp_put(&st, g_frames, p2, sizeof p2);
    expect_packet("[P] packet 2 length is N * 256 too", n2, APTX_FRAMES_PER_PACKET * 256);
    expect_packet_bytes("[P] packet 2 is packet 1 octet for octet: no stream field reaches the wire", p2, p1,
                        sizeof p1);

    // 10: the first payload octet is the first octet of the first frame. aptX classic has no
    // frame-counting byte like LDAC's out[RTP_HEADER] (src/codec/ldac_rtp.c:90) and this build has no
    // header in front of it, so the offset the constants declare is 0.
    // source: AOSP a2dp_vendor_aptx.cc:304-308, IETF draft-ietf-payload-rtp-aptx-05 section 5.2.
    expect_packet_octet("[P] the payload starts at the first aptX frame - no header octet before it", p1, p2,
                        APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES, 0xff, g_frames[0]);

    // 11: the named negative, because a reader who looks for 0x80 in the packet would otherwise think
    // the framing is broken: the two octets the 12-octet build opened with are audio here. g_frames
    // starts 0x4b, 0xce, so this is a real comparison and not the same check written twice.
    expect_packet("[P] neither packet opens with the 0x80 0x60 pair the APTX_H=12 build writes",
                  (p1[0] == 0x80 && p1[1] == 0x60) + (p2[0] == 0x80 && p2[1] == 0x60), 0);

    // 12..15: the stream position, now an internal fact rather than a wire field.
    // aptx_rtp_put() still advances seq by 1 per packet and timestamp by
    // APTX_FRAMES_PER_PACKET * APTX_FRAME_SAMPLES per packet (the ldac_rtp.c:91-93 rule with LDAC's
    // frame-count octet removed); nothing of it goes to the air, and the counters are what a future
    // framing that needs them would start from.
    expect_packet("[P] put #1 advanced the sequence counter by one (one per PACKET, the payload has none)",
                  (long)after1.seq - (long)kSeedSeq, 1);
    expect_packet("[P] put #2 advanced it by one more", (long)st.seq - (long)kSeedSeq, 2);
    expect_packet("[P] put #1 left the timestamp at the spelled kGoldenTs2 for this N",
                  (long)after1.timestamp, (long)kGoldenTs2);
    expect_packet("[P] put #2 advanced the timestamp by N * APTX_FRAME_SAMPLES samples again",
                  (long)st.timestamp - (long)after1.timestamp,
                  (long)APTX_FRAMES_PER_PACKET * APTX_FRAME_SAMPLES);

    // 16: and the whole payload of the second packet is its input, verbatim, N frames long.
    expect_packet_bytes("[P] packet 2's payload is the encoded frames verbatim",
                        p2 + APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES, g_frames, kPacketPayload);
}

// 17: a buffer one octet short refuses - returns -1, writes nothing, and leaves the stream state
// alone. Same policy as aptx_config_select() and as the adapter's capacity gate
// (tests/test_aptx_encode.c assertion 8): a call the caller got wrong is an error, not a partial
// packet on the wire.
static void check_packet_capacity(void) {
    fill_frames();
    aptx_rtp_state st = {.seq = kSeedSeq, .timestamp = kSeedTs};
    uint8_t buf[APTX_RTP_MAX_PACKET + kPacketPad];
    memset(buf, kSentinel, sizeof buf);
    uint8_t saved[sizeof buf];
    memcpy(saved, buf, sizeof saved);
    aptx_rtp_state before = st;

    pchecks++;
    int r = aptx_rtp_put(&st, g_frames, buf, APTX_RTP_MAX_PACKET - 1);
    if (r != -1 || memcmp(buf, saved, sizeof buf) != 0 || st.seq != before.seq ||
        st.timestamp != before.timestamp) {
        printf("FAIL: [P] out_cap one short of the packet: got %d, want -1, with the buffer, the "
               "sequence and the timestamp untouched\n",
               r);
        pfails++;
    }
}

int main(void) {
    // The geometry this binary was compiled with, printed before a single assertion (spec 010
    // REQ-7, spec 003 BG-2): a command-line knob is not a prerequisite, so a warm tree can hand back
    // a binary that predates the flag it is being run with. The line makes that visible instead of
    // silent; the $(BUILD)/aptx-geo stamp in the Makefile is what forces the rebuild behind it.
    printf("aptx build: H=%d N=%d max_packet=%d\n", (int)APTX_RTP_HEADER_BYTES,
           (int)APTX_FRAMES_PER_PACKET, (int)APTX_RTP_MAX_PACKET);

    check_constants();
    check_config_len();
    check_matrix();
    check_refusal_writes_nothing();
    check_reason_matches_verdict();
    check_mask_composition();

    // Self-counting guard, same shape as tests/test_channel_retry.c:59-66, with one difference
    // declared here on purpose: the guard does not count itself, so the number printed is the 24
    // checks this file makes about aptX configuration and not 25. It still fails the run, and it
    // still catches a regression that skips a whole group while every executed check passed.
    if (checks != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", checks, kExpectedAssertions);
        failures++;
    }
    printf("%s: aptx config: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);

    // The packet group (spec 003 T4), counted and printed on its own line so the 24 above stay the
    // number the T1 golden quotes. The config line is already out when these run, which is why a
    // mutation of the packetiser reads as a failing `aptx packet` line plus a failing exit status
    // rather than as a config regression.
    check_packet_constants();
    check_packet_golden();
    check_packet_capacity();
    if (pchecks != kExpectedPacketAssertions) {
        printf("FAIL: [meta] packet assertions executed %d != kExpectedPacketAssertions %d\n", pchecks,
               kExpectedPacketAssertions);
        pfails++;
    }
    printf("%s: aptx packet: %d assertions, %d failures\n", pfails ? "FAIL" : "OK", pchecks, pfails);
    return failures != 0 || pfails != 0;
}
