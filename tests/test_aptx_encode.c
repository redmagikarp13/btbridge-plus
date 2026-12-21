// SPDX-License-Identifier: GPL-3.0-only
// aptX classic encoder adapter over libavcodec, and the offline round-trip oracle
// (spec 003 T3, REQ-1/REQ-2/REQ-7, plan D-D/D-E).
//
// Why this file is in `make test-aptx` and not in `make test`. Everything here needs the real
// FFmpeg `aptx` encoder: the adapter calls libavcodec, and the oracle calls libavcodec's decoder.
// Plan D-C' keeps that dependency in one opt-in target so `make test` stays runnable on a machine
// without Homebrew. This is the only test binary in the repo that links -lavcodec; the app never
// does, and `otool -L` on the product binary is the guard for that.
//
// What the oracle does prove, and what it must not be read as proving (plan D-E "nota honesta").
// It feeds a known tone through OUR encode() - so the sample scale (f2s32), the planar geometry
// and the group framing are all in the path - and decodes the result with FFmpeg's `aptx` decoder,
// which is a second implementation of the same format written from the same public description.
// Agreement between the two is strong evidence the bits are aptX classic bits at the right level.
// The oracle decodes the RAW PAYLOAD only, taking the APTX_FRAME_BYTES bytes at
// out + APTX_RTP_HEADER_BYTES out of each packet - which at the default H = 0 is out[0], the whole
// packet: aptX classic has no payload header (spec 003 T0 closed that, H_payload = 0), so
// there is nothing for the decoder to skip. That means the oracle says NOTHING about the wire
// framing - the version octet, the payload type, the marker, the timestamp unit or the sequence
// base. Those are pinned in tests/test_codec_aptx.c, as constants and packetiser state rather than
// as octets since spec 010 T4 made the header-less build the default, and a green run here must
// not be read as covering them.
//
// Two measurements this file had to make before it could assert, both recorded here because they
// contradict what the plan assumed:
//   - The FFmpeg 9.0.1 `aptx` encoder's AVCodecContext.frame_size is 1024 samples per channel, not
//     256, and it accepts a short frame exactly ONCE: measured, a 256, 512 or 768 sample send
//     returns a packet of that many bytes and then every further send returns AVERROR(EINVAL) (-22),
//     while a 1024 sample send returns one 1024 byte packet every time. The vtable contract feeds
//     256 samples per call, so the adapter accumulates four groups and hands the encoder one
//     1024 sample frame, then emits the four 256 byte frames it contains one per call. Cost,
//     measured and asserted below: the first three encode() calls return 0 (the encoder is priming),
//     and up to three groups are still held when destroy() runs. A stream is therefore complete in
//     whole groups only, with nothing partial about it.
//   - av_buffer_ref() does NOT return the AVBufferRef object it was handed: libavutil hands out a
//     recycled AVBufferRef from its own pool, so `pkt->buf == create's ref` is false even when the
//     packet is backed by exactly the buffer create() allocated (measured: the two addresses
//     alternate between two pool slots). The identity proof is therefore the one below - the
//     reference's data pointer and size are ours, and the packet's data pointer is the payload
//     window inside our allocation - which is the same fact, stated in terms libavutil cannot
//     change under us.
//
// Assertion inventory (kExpectedAssertions 13): identity (1), step_quality NULL (2), the two
// geometry groups (3,4), the split min_caps_info_len refusal (5), matches() over four endpoints
// (6), create at the two profile rates (7), create refused at a rate outside them (8),
// destroy(NULL) (9), the capacity gate (10), the 200 call geometry (11), the no-allocation
// structural pin (12) and the round-trip oracle (13). Four numbers are printed: the payload count,
// the SNR, the DC offset and the impulse group delay. The [meta] guard at the end of main() is
// not counted; as in tests/test_codec_aptx.c it only proves those 13 ran.

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>

#include "a2dp_codec.h"
#include "a2dp_codec_aptx.h"
#include "aptx_rtp.h"
#include "avdtp.h"

// Total assertions main() must execute. Breakdown in the header comment above; the [meta] guard
// below is what proves this number, not this comment.
#define kExpectedAssertions 13

#define kSentinel 0x5c // fills every output buffer before a call that must not write

// --- oracle parameters (spec 003 REQ-7, plan D-E) --------------------------------
// 1 kHz sine at -20 dBFS, 48 kHz, stereo, 2 s. -20 dBFS is 10^(-20/20) = 0.1 in amplitude, and
// the two channels are in ANTIPHASE (R = -L) on purpose: with L == R a planar collapse, a channel
// duplication or a stereo image swap can still decode to something that correlates with the
// reference, while R == -L makes any of those failures put the negated signal on the wrong channel
// and drop the SNR by tens of dB. Rate, level and length are the ones plan D-E names.
#define kOracleRate 48000
#define kOracleSeconds 2
#define kOracleFrames ((size_t)kOracleRate * kOracleSeconds) // 96000 frames = 375 groups
#define kOracleHz 1000.0
#define kOracleLevel 0.1 // -20 dBFS

// The acceptance thresholds. These are the executable form of REQ-7, so they live in the test, not
// in a document (plan D-E: "o limiar fica no teste").
#define APTX_ORACLE_SNR_MIN_DB 60.0
#define APTX_ORACLE_DC_MAX 1e-4

// Measured, not guessed, and the reason the window is not the whole file: the encoder's analysis
// filterbank needs startup samples. Per 256-sample group, the error of group 0 against the input
// was 4.4 dB, then 50.1, 56.7, 63.1, and from group 4 onward it sits at 66..68 dB. Comparing from
// sample 0 would report ~30 dB for a pipeline that is correct, so the first APTX_ORACLE_SKIP
// samples of the decoded stream are excluded from the SNR and DC figures, and the excluded part is
// what the impulse run below measures instead. 1024 samples = 4 groups = one encoder frame.
#define APTX_ORACLE_SKIP 1024
// Lag search: a 1 kHz tone at 48 kHz repeats every 48 samples, so the correlation peak is only
// defined modulo 48 and several lags score identically; any of them gives the same SNR (measured).
// Searching up to 1023 samples covers any plausible group delay with room.
#define kMaxLag 1023
#define kWinStart 20000 // correlation window, well inside the steady part of the signal
#define kWinLen 8192

// The reference the decoded s32 samples are divided by is 2^31, the full scale of a signed 32-bit
// sample - deliberately NOT APTX_FULL_SCALE from aptx_scale.h. APTX_FULL_SCALE is the knob the
// sensitivity test moves, and normalising by it would cancel the mutation in arithmetic and make
// the oracle blind to exactly the defect plan D-E requires it to catch.
#define kS32FullScale 2147483648.0

static int checks;
static int failures;

static void expect_true(const char *what, int got) {
    checks++;
    if (!got) {
        printf("FAIL: [E] %s\n", what);
        failures++;
    }
}

static void expect_long(const char *what, long got, long want) {
    checks++;
    if (got != want) {
        printf("FAIL: [E] %s: got %ld, want %ld\n", what, got, want);
        failures++;
    }
}

// ---------------------------------------------------------------------------
// The static buffers. Sizes are the measured geometry, every one of them derived from a pinned
// constant rather than repeated as a literal.
// ---------------------------------------------------------------------------
static float g_tone[2 * kOracleFrames];               // interleaved stereo, what encode() consumes
static float g_impulse[2 * kOracleFrames];            // one impulse, for the group delay
static uint8_t g_payload[kOracleFrames];              // 1 byte per sample per channel, measured
static double g_decL[kOracleFrames], g_decR[kOracleFrames];
static double g_impL[kOracleFrames], g_impR[kOracleFrames];
static size_t g_payload_len;

static void build_signals(void) {
    for (size_t i = 0; i < kOracleFrames; i++) {
        double s = kOracleLevel * sin(2.0 * M_PI * kOracleHz * (double)i / (double)kOracleRate);
        g_tone[2 * i] = (float)s;      // left
        g_tone[2 * i + 1] = (float)-s; // right, in antiphase: see the comment above
    }
    memset(g_impulse, 0, sizeof g_impulse);
    g_impulse[0] = 0.5f; // one sample of one channel; the delay is read from this
    g_impulse[1] = 0.5f;
}

// ---------------------------------------------------------------------------
// Decode a raw aptX classic payload with FFmpeg's decoder. The payload is fed in APTX_FRAME_BYTES
// sized pieces - one frame per send - which is also what the sink sees on the wire, so a stream
// whose frame boundaries are wrong fails here rather than decoding "well enough". Measured against
// the decoder's capabilities (spec 003 E5): AV_SAMPLE_FMT_S32P, stereo, and it returns exactly
// APTX_FRAME_SAMPLES per frame with initial_padding 0.
// Returns the number of samples per channel written, or -1 on a decoder error.
// ---------------------------------------------------------------------------
static long decode_payload(const uint8_t *pay, size_t len, double *outL, double *outR) {
    long written = 0;
    size_t off = 0;
    const AVCodec *dec = avcodec_find_decoder(AV_CODEC_ID_APTX);
    if (!dec) return -1;
    AVCodecContext *ctx = avcodec_alloc_context3(dec);
    if (!ctx) return -1;
    ctx->sample_rate = kOracleRate;
    ctx->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    int ret = avcodec_open2(ctx, dec, NULL);
    AVFrame *f = av_frame_alloc();
    AVPacket *p = av_packet_alloc();
    if (ret < 0 || !f || !p) {
        written = -1;
    }
    while (written >= 0 && written < (long)kOracleFrames) {
        // The byte cursor is its own variable rather than derived from `written`: aptX's 384 kbps
        // makes one byte per sample per channel (E3), so the two coincide at 48 kHz and would hide
        // an error if one of them ever changed.
        if (off + APTX_FRAME_BYTES > len) break; // whole frames only, by construction
        p->data = (uint8_t *)(pay + off);
        p->size = APTX_FRAME_BYTES;
        off += APTX_FRAME_BYTES;
        p->buf = NULL; // a decoder input packet may reference caller memory (avcodec.h:582-605)
        ret = avcodec_send_packet(ctx, p);
        if (ret < 0) {
            printf("FAIL: [E] oracle: avcodec_send_packet = %d (%s) at frame %ld\n", ret, av_err2str(ret),
                   written);
            written = -1;
            break;
        }
        while ((ret = avcodec_receive_frame(ctx, f)) == 0) {
            if (f->format != AV_SAMPLE_FMT_S32P || f->ch_layout.nb_channels != 2) {
                printf("FAIL: [E] oracle: decoder returned format %d, %d channels\n", f->format,
                       f->ch_layout.nb_channels);
                written = -1;
                break;
            }
            const int32_t *L = (const int32_t *)f->data[0];
            const int32_t *R = (const int32_t *)f->data[1];
            for (int i = 0; i < f->nb_samples && written < (long)kOracleFrames; i++) {
                outL[written] = (double)L[i] / kS32FullScale;
                outR[written] = (double)R[i] / kS32FullScale;
                written++;
            }
        }
        if (written < 0) break;
        if (ret != AVERROR_EOF && ret != AVERROR(EAGAIN)) {
            printf("FAIL: [E] oracle: avcodec_receive_frame = %d (%s) at frame %ld\n", ret, av_err2str(ret),
                   written);
            written = -1;
            break;
        }
    }
    av_packet_free(&p);
    av_frame_free(&f);
    avcodec_free_context(&ctx);
    return written;
}

// Align by maximising the correlation of the left channel over a steady window, then measure SNR
// and DC over the whole aligned signal, per channel, reporting the worst channel.
static void measure(const float *ref, double *outL, double *outR, size_t n, int *bestlag, double *bestsnr,
                    double *bestdc) {
    double bestc = -2.0;
    int lag = 0;
    for (int d = 0; d <= kMaxLag && (size_t)(kWinStart + d + kWinLen) <= n; d++) {
        double sxy = 0, sxx = 0, syy = 0;
        for (int i = 0; i < kWinLen; i++) {
            double x = (double)ref[2 * (kWinStart + d + i)];
            double y = outL[kWinStart + i];
            sxy += x * y;
            sxx += x * x;
            syy += y * y;
        }
        double c = (sxx > 0 && syy > 0) ? sxy / sqrt(sxx * syy) : -2.0;
        if (c > bestc) {
            bestc = c;
            lag = d;
        }
    }
    double worst_snr = 1e30, worst_dc = 0.0;
    size_t len = n > (size_t)APTX_ORACLE_SKIP + (size_t)lag
                     ? n - (size_t)APTX_ORACLE_SKIP - (size_t)lag
                     : 0;
    for (int ch = 0; ch < 2; ch++) {
        double sse = 0, ssx = 0, sum_e = 0;
        for (size_t i = 0; i < len; i++) {
            double x = ch ? (double)ref[2 * (APTX_ORACLE_SKIP + lag + i) + 1]
                          : (double)ref[2 * (APTX_ORACLE_SKIP + lag + i)];
            double y = ch ? outR[APTX_ORACLE_SKIP + i] : outL[APTX_ORACLE_SKIP + i];
            double e = x - y;
            sse += e * e;
            ssx += x * x;
            sum_e += e;
        }
        double snr = (sse > 0) ? 10.0 * log10(ssx / sse) : 1e30;
        double dc = len ? fabs(sum_e / (double)len) : 0.0;
        if (snr < worst_snr) worst_snr = snr;
        if (dc > worst_dc) worst_dc = dc;
    }
    *bestlag = lag;
    *bestsnr = worst_snr;
    *bestdc = worst_dc;
}

// The octets one packet must have, spelled as a NUMBER per supported geometry.
// This literal replaces the parent's assertion (55e0b36, this file :311) `vt->max_packet ==
// 12 + APTX_FRAME_BYTES`: a hardcoded 12 that equalled APTX_RTP_MAX_PACKET (src/codec/aptx_rtp.h:204)
// only while H = 12 was the compiled default. This commit flips that default to H = 0 (max_packet 256),
// so the old 12 no longer matched (268 != 256) and had to go. It is now a bare number per (H, N) pair
// rather than a right-hand side rebuilt from the same macros aptx_rtp.h uses to compute
// APTX_RTP_MAX_PACKET: re-derived from those macros the check would move in lockstep with production and
// could never disagree with it, so a geometry drift would re-derive silently instead of failing here.
// Measured counterexample against the real baseline: APTX_FRAMES_PER_PACKET = 3 makes production
// max_packet 768, where the parent literal expected 268 - a geometry FAIL, exactly what a re-derived
// form would hide. At this default such a build never reaches the assertion; N = 3 is refused three
// times first, all measured here: the #error in the #if below, the resulting undeclared
// kExpectedMaxPacket below, and the adapter's _Static_assert(N == 1) (src/codec/a2dp_codec_aptx.c:67).
// The two numbers: 256 = 1 frame of APTX_FRAME_BYTES with no header (the default the ear approved,
// spec 003 E29..E32 and spec 010 REQ-7), 268 = the same payload behind RFC 3550's 12-octet fixed part
// (the negative control, aptx_rtp.h). Anything else is not a geometry this suite has a golden for -
// the adapter refuses N != 1 by _Static_assert (src/codec/a2dp_codec_aptx.c:67), and aptx_rtp.h
// refuses any H other than 0 or 12, so the #error below is a third net, not the only one.
#if APTX_RTP_HEADER_BYTES == 0 && APTX_FRAMES_PER_PACKET == 1
#define kExpectedMaxPacket 256
#elif APTX_RTP_HEADER_BYTES == 12 && APTX_FRAMES_PER_PACKET == 1
#define kExpectedMaxPacket 268
#else
#error "kExpectedMaxPacket: no golden for this (APTX_RTP_HEADER_BYTES, APTX_FRAMES_PER_PACKET) pair"
#endif

// ---------------------------------------------------------------------------
// 1..3: identity and geometry, straight off the vtable.
// ---------------------------------------------------------------------------
static void check_identity(void) {
    const a2dp_codec_vtable *vt = &a2dp_codec_aptx;
    // The four identity fields, against src/bluetooth/avdtp.h rather than against the adapter:
    // A2DP_VENDOR_APTX = 0x0000004f (avdtp.h:49) and A2DP_CODEC_APTX = 0x0001 (avdtp.h:50) are the
    // Bluetooth SIG's own numbers, and A2DP_CODEC_VENDOR (avdtp.h:44) is what the media codec
    // category carries for any vendor codec. The display name is the one avdtp.c's
    // a2dp_codec_name() builds for the same pair, so the log line and the endpoint decision cannot
    // drift apart. matches is the shared matcher, not a shim with the address of this vtable baked
    // in (plan D-9a).
    expect_true("[E] identity: name \"aptX\", A2DP_CODEC_VENDOR, vendor 0x0000004f, codec 0x0001, "
                "matches = a2dp_codec_match_ids",
                strcmp(vt->name, "aptX") == 0 && vt->codec_type == A2DP_CODEC_VENDOR &&
                    vt->vendor_id == 0x0000004fu && vt->vendor_codec_id == 0x0001 &&
                    vt->matches == a2dp_codec_match_ids);
    expect_true("[E] step_quality is NULL for fixed-rate aptX classic", vt->step_quality == NULL);

    // samples per channel one encode() consumes (aptx_rtp.h, measured against the encoder's frame
    // emission) and the one octet of codec information select_config writes.
    // I3 from the T1 review, closed here: APTX_MAX_CONFIG_LEN (aptx_rtp.h) is what
    // src/codec/aptx_rtp.c's aptx_config_select writes, and max_config_len is what a caller sizes
    // its buffer with and what A2DPLink.m gates the sink element on. If the two ever stop being the
    // same number, the wrapper's capacity gate stops meaning anything, so the equality is pinned
    // rather than assumed - and the wrapper checks BOTH numbers (see aptx_select_config).
    // The last clause runs the wrapper itself, through the vtable rather than by calling
    // aptx_config_select directly, so the delegation cannot be silently broken: 48 kHz against an
    // element advertising 0x32 must come back as stereo|48 kHz = 0x12, one octet.
    uint8_t cfg[A2DP_CODEC_MAX_CONFIG];
    size_t cfg_len = 0;
    a2dp_refusal why = A2DP_REFUSE_NONE;
    a2dp_codec_caps sink = {0};
    sink.codec_type = A2DP_CODEC_VENDOR;
    sink.vendor_id = A2DP_VENDOR_APTX;
    sink.vendor_codec_id = A2DP_CODEC_APTX;
    sink.info[0] = APTX_CFG_STEREO | APTX_CFG_441 | APTX_CFG_48;
    sink.info_len = 1;
    memset(cfg, kSentinel, sizeof cfg);
    int cfg_ok = vt->select_config(vt, &sink, 48000, cfg, sizeof cfg, &cfg_len, &why) &&
                 cfg_len == APTX_MAX_CONFIG_LEN && cfg[0] == (APTX_CFG_STEREO | APTX_CFG_48) &&
                 why == A2DP_REFUSE_NONE;
    expect_true("[E] geometry: frames_per_call == APTX_FRAME_SAMPLES, max_config_len == "
                "APTX_MAX_CONFIG_LEN == 1, min_caps_info_len == APTX_MAX_CONFIG_LEN, and select_config writes that one octet (0x12 at 48 kHz)",
                vt->frames_per_call == APTX_FRAME_SAMPLES && vt->max_config_len == APTX_MAX_CONFIG_LEN &&
                    vt->min_caps_info_len == APTX_MAX_CONFIG_LEN &&
                    APTX_MAX_CONFIG_LEN == 1 && cfg_ok);

    // One aptX frame per packet (plan D-B, N = 1; the adapter asserts it), no payload header (spec 003
    // T0 closed H_payload = 0) and - since spec 010 T4 - no RTP header either in the default build, so
    // the packet is 256 bytes of audio and nothing else. The expected number is the literal above,
    // chosen by the (H, N) pair this binary was compiled at, so the same assertion stays green at the
    // APTX_H=12 control (where the packet is 268) without being an arithmetic copy of the definition it
    // checks (H is not the adapter's business; the octets are pinned in tests/test_codec_aptx.c).
    // min_media_mtu == max_packet is the D-B invariant: the packet must fit whole.
    expect_true("[E] geometry: max_packet == 256 at (H=0, N=1) / 268 at (H=12, N=1), a literal, and "
                "min_media_mtu == max_packet",
                vt->max_packet == kExpectedMaxPacket &&
                    vt->min_media_mtu == vt->max_packet);

    // Split min_caps_info_len gate: exercises the A2DP_REFUSE_CAPS_TOO_SHORT branch in
    // aptx_select_config when the sink advertises fewer bytes than min_caps_info_len.
    a2dp_codec_vtable splitVt = *vt;
    splitVt.min_caps_info_len = 2;
    splitVt.max_config_len = 1;
    uint8_t split_sentinel[A2DP_CODEC_MAX_CONFIG];
    memset(cfg, 0x5a, sizeof cfg);
    memset(split_sentinel, 0x5a, sizeof split_sentinel);
    cfg_len = 99;
    why = A2DP_REFUSE_NONE;
    int split_ret = splitVt.select_config(&splitVt, &sink, 48000, cfg, sizeof cfg, &cfg_len, &why);
    expect_true("[E] select_config refuses short sink caps against min_caps_info_len without writing",
                !split_ret && why == A2DP_REFUSE_CAPS_TOO_SHORT && cfg_len == 99 &&
                    memcmp(cfg, split_sentinel, sizeof cfg) == 0);
}

// ---------------------------------------------------------------------------
// 4: matches() over real endpoints. The aptX element mirrors the media codec category as avdtp.c
// parses it: codec type 0xff, vendor id little-endian 4f 00 00 00, codec id little-endian 01 00,
// then one octet of codec information advertising stereo, 44.1 and 48 kHz (0x32 - the bit values
// are AOSP system/stack/include/a2dp_vendor_aptx_constants.h, transcribed in aptx_rtp.h).
// ---------------------------------------------------------------------------
static void check_matches(void) {
    a2dp_codec_caps aptx = {0};
    aptx.codec_type = A2DP_CODEC_VENDOR;
    aptx.vendor_id = A2DP_VENDOR_APTX;
    aptx.vendor_codec_id = A2DP_CODEC_APTX;
    aptx.info[0] = APTX_CFG_STEREO | APTX_CFG_441 | APTX_CFG_48;
    aptx.info_len = 1;

    a2dp_codec_caps ldac = {0};
    ldac.codec_type = A2DP_CODEC_VENDOR;
    ldac.vendor_id = A2DP_VENDOR_SONY;
    ldac.vendor_codec_id = A2DP_CODEC_LDAC;
    ldac.info_len = 2;

    a2dp_codec_caps aac = {0};
    aac.codec_type = A2DP_CODEC_AAC;

    a2dp_codec_caps sbc = {0};
    sbc.codec_type = A2DP_CODEC_SBC;
    sbc.info_len = 4;

    // aptX also has to refuse the aptX HD ids (avdtp.h:51-52): same vendor family, different codec,
    // and spec 003 is classic only.
    a2dp_codec_caps hd = {0};
    hd.codec_type = A2DP_CODEC_VENDOR;
    hd.vendor_id = A2DP_VENDOR_APTX_HD;
    hd.vendor_codec_id = A2DP_CODEC_APTX_HD;
    hd.info_len = 4;

    expect_true("[E] matches(): aptX element accepted, LDAC/AAC/SBC/aptX-HD all refused",
                a2dp_codec_aptx.matches(&a2dp_codec_aptx, &aptx) &&
                    !a2dp_codec_aptx.matches(&a2dp_codec_aptx, &ldac) &&
                    !a2dp_codec_aptx.matches(&a2dp_codec_aptx, &aac) &&
                    !a2dp_codec_aptx.matches(&a2dp_codec_aptx, &sbc) &&
                    !a2dp_codec_aptx.matches(&a2dp_codec_aptx, &hd));
}

// ---------------------------------------------------------------------------
// 5..7: create/destroy.
// ---------------------------------------------------------------------------
static void check_create(void) {
    const a2dp_codec_vtable *vt = &a2dp_codec_aptx;
    int mtu = vt->max_packet;

    // Both profile rates must open the encoder. 44100 is the interesting one: it is the rate the
    // FFmpeg encoder and the aptX profile agree on that this repo has never run on air, so a
    // create() that only works at 48 kHz would be a runtime surprise on a 44.1 kHz sink.
    a2dp_codec *c48 = vt->create(48000, 0, mtu);
    a2dp_codec *c441 = vt->create(44100, 0, mtu);
    expect_true("[E] create(48000) and create(44100) both succeed", c48 && c441);

    // E2 (spec 003): the FFmpeg `aptx` encoder tops out at 48 kHz and the aptX profile over A2DP
    // defines 44.1 and 48 only, so 96 kHz has no instance - refused here, not handed to the encoder
    // to fail in some other way. 32 kHz and 16 kHz would be accepted by the encoder and refused by
    // the profile (aptx_rtp.h's rate bits); the adapter refuses them the same way, which is the
    // branch aptx_config_select already pins in tests/test_codec_aptx.c.
    expect_long("[E] create(96000) is refused (encoder range and profile both lack it)",
                (long)(vt->create(96000, 0, mtu) == NULL), 1);

    // destroy(NULL) must be a no-op rather than a fault (a2dp_codec.h:154). What is observable here
    // is that it corrupts nothing: after the call, a fresh instance still opens. Darwin's ASan has
    // no leak detector, so pairing is by construction as in tests/test_codec_vtable.c.
    vt->destroy(NULL);
    a2dp_codec *after = vt->create(48000, 0, mtu);
    expect_true("[E] destroy(NULL) faults nothing and leaves create() usable", after != NULL);

    vt->destroy(after);
    vt->destroy(c441);
    vt->destroy(c48);
}

// ---------------------------------------------------------------------------
// 8: the capacity gate. -1 and no byte written, the same policy select_config and the LDAC adapter
// follow (a2dp_codec.h:126-142): a call the caller got wrong is an error, not a silent 0.
// ---------------------------------------------------------------------------
static void check_capacity_gate(void) {
    const a2dp_codec_vtable *vt = &a2dp_codec_aptx;
    a2dp_codec *c = vt->create(48000, 0, vt->max_packet);
    if (!c) {
        expect_true("[E] encode() refuses a too-small out: instance needed first", 0);
        return;
    }
    uint8_t out[APTX_RTP_MAX_PACKET + kSentinel];
    memset(out, kSentinel, sizeof out);
    int r = vt->encode(c, g_tone, out, APTX_RTP_MAX_PACKET - 1);
    int untouched = 1;
    for (size_t i = 0; i < sizeof out; i++)
        if (out[i] != kSentinel) untouched = 0;
    // The capacity is checked before anything is consumed, so the encoder state must not have
    // advanced either: the next well-formed call still has to be one of the priming zeros. That is
    // part of the assertion, not just a comment - on a fresh instance the first groups - 1 calls
    // return 0, so anything else here would mean the refused call had already fed the accumulator.
    memset(out, kSentinel, sizeof out);
    int r_next = vt->encode(c, g_tone, out, sizeof out);
    int next_untouched = 1;
    for (size_t i = 0; i < sizeof out; i++)
        if (out[i] != kSentinel) next_untouched = 0;
    expect_true("[E] encode(out_cap = max_packet - 1) returns -1 and writes no byte, and the next "
                "well-formed call is still a priming zero that writes no byte",
                r == -1 && untouched && r_next == 0 && next_untouched);
    vt->destroy(c);
}

// ---------------------------------------------------------------------------
// 9..10: the 200 call loop. Length and geometry only; the RTP octets are T4's.
// ---------------------------------------------------------------------------
static void check_encode_loop(void) {
    const a2dp_codec_vtable *vt = &a2dp_codec_aptx;
    a2dp_codec *c = vt->create(48000, 0, vt->max_packet);
    if (!c) {
        expect_true("[E] encode loop: instance needed", 0);
        expect_true("[E] structural pin: instance needed", 0);
        return;
    }
    const aptx_enc *x = aptx_enc_of(c);
    int groups = x->groups_per_send; // measured 4; the expectation below is derived from it
    enum { kCalls = 200 };

    long packets = 0, zeros = 0, errors = 0, wrong_len = 0, short_out = 0, late_zero = 0;
    int identity = 1;
    uintptr_t first_pktbuf = 0;
    uint8_t out[APTX_RTP_MAX_PACKET + kSentinel];
    float pcm[2 * APTX_FRAME_SAMPLES];
    for (size_t s = 0; s < 2 * APTX_FRAME_SAMPLES; s++) {
        pcm[s] = 0.25f * (float)sin(0.0007 * (double)s);
    }

    for (int i = 0; i < kCalls; i++) {
        memset(out, kSentinel, sizeof out);
        int r = vt->encode(c, pcm, out, sizeof out);
        if (r == 0) {
            zeros++;
            // Every priming call has to come first: once the stream starts it is 1:1, and a zero
            // in the middle would mean the adapter lost a group.
            if (packets) late_zero++;
        } else if (r > 0) {
            packets++;
            if (r != APTX_RTP_MAX_PACKET) wrong_len++;
            if (out[r] != kSentinel) short_out++; // wrote past the packet it reported
            // The structural pin. While the adapter holds an encoder packet, that packet's bytes
            // live inside the buffer create() allocated: the payload window starts at
            // pktbuf + APTX_RTP_HEADER_BYTES, and the buffer reference the packet carries is our
            // allocation with the size create() gave it. libavutil may hand out a recycled
            // AVBufferRef object, so the proof is the data pointer and the length, not the object
            // address (see the header comment). Nothing here can be true if encode() allocated.
            if (x->out == NULL || x->out->buf == NULL || x->out->buf->size != x->pktbuf_len ||
                x->out->buf->data != x->pktbuf ||
                x->out->data != x->pktbuf + APTX_RTP_HEADER_BYTES ||
                (size_t)r < APTX_RTP_HEADER_BYTES + APTX_FRAME_BYTES) {
                identity = 0;
            }
            if (!first_pktbuf) {
                first_pktbuf = (uintptr_t)x->pktbuf;
            } else if ((uintptr_t)x->pktbuf != first_pktbuf) {
                identity = 0; // the staging buffer moved: something reallocated in the loop
            }
        } else {
            errors++;
        }
    }

    // groups - 1 priming calls, then one packet per call. Measured with groups = 4: 3 zeros and
    // 197 packets of exactly APTX_RTP_MAX_PACKET bytes (256 at the default H = 0; the run that first
    // measured this saw 268 because the header was the default then), the last three groups of the run
    // still held in the adapter when the loop ends (they are not lost, they are the tail destroy()
    // discards).
    checks++;
    if (!(zeros == groups - 1 && late_zero == 0 && packets == (long)(kCalls - (groups - 1)) &&
          errors == 0 && wrong_len == 0 && short_out == 0)) {
        printf("FAIL: [E] encode loop over %d calls of %d samples: %ld packets, %ld buffering, "
               "%ld late zeros, %ld errors, %ld wrong length, %ld short writes (want %d/%d/0/0/0/0, "
               "encoder granularity %d samples = %d groups)\n",
               kCalls, APTX_FRAME_SAMPLES, packets, zeros, late_zero, errors, wrong_len, short_out,
               kCalls - (groups - 1), groups - 1, groups * APTX_FRAME_SAMPLES, groups);
        failures++;
    }
    expect_true("[E] every emitted packet is backed by the create()-time buffer, at the same "
                "address for all calls (no allocation in encode())",
                identity);
    vt->destroy(c);
}

// ---------------------------------------------------------------------------
// 11: the round-trip oracle.
// ---------------------------------------------------------------------------
static void check_oracle(void) {
    const a2dp_codec_vtable *vt = &a2dp_codec_aptx;
    a2dp_codec *c = vt->create(kOracleRate, 0, vt->max_packet);
    if (!c) {
        expect_true("[E] oracle: instance needed", 0);
        return;
    }
    uint8_t out[APTX_RTP_MAX_PACKET];
    size_t groups = kOracleFrames / APTX_FRAME_SAMPLES;
    long emitted = 0, zeros = 0, errors = 0, badlen = 0;
    g_payload_len = 0;
    for (size_t g = 0; g < groups; g++) {
        int r = vt->encode(c, g_tone + 2 * g * APTX_FRAME_SAMPLES, out, sizeof out);
        if (r == 0) {
            zeros++;
        } else if (r == APTX_RTP_MAX_PACKET) {
            emitted++;
            // The framing pin of REQ-7, in the strong form: every packet is exactly one frame of
            // payload, so the payload stream is a whole number of frames with no partial tail
            // (spec 003 E3''). The bytes copied here are the raw payload, the RTP header dropped,
            // which is what the decoder is fed below.
            if (g_payload_len + APTX_FRAME_BYTES > sizeof g_payload) {
                badlen++;
                break;
            }
            memcpy(g_payload + g_payload_len, out + APTX_RTP_HEADER_BYTES, APTX_FRAME_BYTES);
            g_payload_len += APTX_FRAME_BYTES;
        } else {
            errors++;
        }
    }

    long n = decode_payload(g_payload, g_payload_len, g_decL, g_decR);
    int lag = 0;
    double snr = -1.0, dc = 1.0;
    if (n > (long)(APTX_ORACLE_SKIP + 4096)) {
        measure(g_tone, g_decL, g_decR, (size_t)n, &lag, &snr, &dc);
    }
    // If the decoded run was too short to measure, snr and dc keep the values above, which the
    // assertion below rejects, and the printed line still shows the real counts.

    // (a) 256 B of payload per 256-sample group, whole frames only; (b) SNR >= the named threshold;
    // (c) DC <= 1e-4. Bundled as one assertion because they are one claim about one run: the bits
    // we emit are aptX at the level we intended. The printed line separates the three.
    checks++;
    int ok = badlen == 0 && errors == 0 && g_payload_len == (size_t)emitted * APTX_FRAME_BYTES &&
             n == (long)emitted * APTX_FRAME_SAMPLES && snr >= APTX_ORACLE_SNR_MIN_DB &&
             dc <= APTX_ORACLE_DC_MAX;
    if (!ok) {
        printf("FAIL: [E] oracle round trip: %ld packets, %ld B payload (want %ld), %ld decoded "
               "samples (want %ld), %ld errors, %ld bad length, SNR %.2f dB (min %.1f), DC %.3e "
               "(max %.1e)\n",
               emitted, (long)g_payload_len, emitted * APTX_FRAME_BYTES, n,
               emitted * APTX_FRAME_SAMPLES, errors, badlen, snr, APTX_ORACLE_SNR_MIN_DB, dc,
               APTX_ORACLE_DC_MAX);
        failures++;
    }

    // The four printed numbers: count, SNR, DC and the impulse group delay. The delay is measured
    // on its own instance so the tone run's state cannot colour it.
    printf("     oracle: %zu groups in (%zu frames), %ld packets out, %zu B payload, %ld decoded "
           "samples -> 1 byte per frame, whole frames only, %ld priming calls, %ld group(s) still "
           "held when the run ends (samples: %ld)\n",
           groups, kOracleFrames, emitted, g_payload_len, n, zeros,
           (long)((groups * APTX_FRAME_SAMPLES - (size_t)n) / APTX_FRAME_SAMPLES),
           (long)(groups * APTX_FRAME_SAMPLES - (size_t)n));
    printf("     oracle: SNR %.2f dB (min %.1f), DC %.3e (max %.1e), tone lag %d samples\n", snr,
           APTX_ORACLE_SNR_MIN_DB, dc, APTX_ORACLE_DC_MAX, lag);

    // Group delay, printed (plan D-E item 4). The emitted payload stream starts at input sample 0 -
    // the adapter only delays when a group is EMITTED, never reorders the stream - so the decoded
    // impulse index is the codec's own algorithmic delay. That is the input/output relation this
    // file declares: sample-for-sample 1:1 in content and in count, offset by the delay below.
    // Sixteen groups (4096 samples) are more than the impulse response needs.
    enum { kImpulseGroups = 16 };
    a2dp_codec *ci = vt->create(kOracleRate, 0, vt->max_packet);
    size_t imp_len = 0;
    if (ci) {
        for (size_t g = 0; g < kImpulseGroups; g++) {
            int r = vt->encode(ci, g_impulse + 2 * g * APTX_FRAME_SAMPLES, out, sizeof out);
            if (r == APTX_RTP_MAX_PACKET && imp_len + APTX_FRAME_BYTES <= sizeof g_payload) {
                memcpy(g_payload + imp_len, out + APTX_RTP_HEADER_BYTES, APTX_FRAME_BYTES);
                imp_len += APTX_FRAME_BYTES;
            }
        }
        vt->destroy(ci);
    }
    long m = decode_payload(g_payload, imp_len, g_impL, g_impR);
    int peak = -1;
    double pv = 0.0;
    for (long i = 0; m > 0 && i < m; i++) {
        if (fabs(g_impL[i]) > pv) {
            pv = fabs(g_impL[i]);
            peak = (int)i;
        }
    }
    printf("     oracle: impulse group delay %d samples (%.3f ms at %d Hz), peak %.6f; "
           "input/output relation: 1:1 per group, no resampling, stream not reordered\n",
           peak, peak * 1000.0 / (double)kOracleRate, kOracleRate, pv);

    vt->destroy(c);
}

int main(void) {
    // Which build this binary is, before any assertion (spec 010 REQ-7, closing spec 003 BG-2): both
    // geometry knobs are compile-time, so a green line means nothing without the H and N it was
    // produced with. The values come from the macros, not from the vtable, so a stale artifact cannot
    // disagree with the header it was compiled against.
    printf("aptx build: H=%d N=%d max_packet=%d\n", (int)APTX_RTP_HEADER_BYTES,
           (int)APTX_FRAMES_PER_PACKET, (int)APTX_RTP_MAX_PACKET);
    build_signals();
    check_identity();
    check_matches();
    check_create();
    check_capacity_gate();
    check_encode_loop();
    check_oracle();

    // Self-counting guard, the shape tests/test_codec_aptx.c and tests/test_aptx_scale.c use: the
    // guard does not count itself, so the number printed is the 13 checks this file makes about the
    // adapter and not 14.
    if (checks != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", checks,
               kExpectedAssertions);
        failures++;
    }
    printf("%s: aptx encode: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
