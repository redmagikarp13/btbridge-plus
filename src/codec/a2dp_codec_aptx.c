// SPDX-License-Identifier: GPL-3.0-only
// aptX classic adapter: the FFmpeg `aptx` encoder behind the codec vtable (spec 003 T3, REQ-1,
// REQ-2, REQ-7; plan D-D, D-E). Identity, geometry and the configuration octet come from
// src/codec/aptx_rtp.h and aptx_rtp.c; this file adds the one thing that needs libavcodec, and it
// is the only translation unit in the repo that links it (plan D-C'), which is why `make test`
// still works without Homebrew and the product binary still has no avcodec in otool -L.
//
// The real-time rule this file is organised around (constitution Art. VI, a2dp_codec.h:126-142):
// encode() runs in the pacing loop and must not allocate, block, log or take a lock. A plain
// libavcodec encode does all four - it asks its own buffer allocator for a packet per frame, and
// its default get_encode_buffer is av_malloc. The way out is documented and measured, not
// guessed: the aptx encoder advertises AV_CODEC_CAP_DR1, and AVCodecContext has a
// get_encode_buffer hook (libavcodec/avcodec.h:1872, contract at :1841-1871) that lets the caller
// supply the packet's memory. So every FFmpeg object, and every byte of memory the encoder will
// ever write into, is created here in create() and released in destroy().
//
// The measurement that shaped the loop (spec 003 E25, re-measured on FFmpeg 9.0.1 while writing
// this): the encoder's frame_size is 1024 samples per channel, and it accepts a shorter frame
// exactly once - a 256, 512 or 768 sample avcodec_send_frame returns a packet of that many bytes
// and then every further send answers AVERROR(EINVAL), while a 1024 sample send returns one 1024
// byte packet every time. The vtable hands this adapter 256 samples per call, so the adapter
// accumulates four wire groups, gives the encoder one 1024 sample frame, and hands back the four
// 256 byte frames that packet contains, one per call. What that costs, stated plainly because it
// is what a reader will otherwise assume away: the first three encode() calls return 0 while the
// accumulator fills, the calls after that are strictly one packet per call, and up to three
// groups are still buffered when destroy() runs. That tail is dropped rather than emitted, and the
// drop is a decision of this task resting on the measurement above, not an instruction from the
// plan: D-D leaves the choice open (plan.md:188-191, accumulate delay or discard) and frame_size =
// 1024 with a short frame accepted once, AVERROR(EINVAL) for every send after it, is what closes
// it - there is no partial-frame flush to be had at destroy(). Nothing is ever emitted as a
// partial frame, and no group is reordered: the payload stream still starts at input sample 0.
//
// One more measured detail, because the plan worded it optimistically: the packet the encoder
// hands back does NOT carry the AVBufferRef object create() made. av_buffer_ref() returns a
// recycled AVBufferRef out of libavutil's pool (observed alternating between two pool slots), so
// `pkt->buf == x->buf` is false even in the correct case. What is stable, and what
// tests/test_aptx_encode.c pins, is that the reference points at our allocation: pkt->buf->data
// == pktbuf, pkt->buf->size == pktbuf_len, and pkt->data == pktbuf + APTX_RTP_HEADER_BYTES.
//
// Since spec 003 T4 the RTP octets themselves are not this file's business: aptx_rtp_put() in
// src/codec/aptx_rtp.c writes the header and advances the sequence and the timestamp, and the golden
// in tests/test_codec_aptx.c pins those bytes one by one. What stays here is the FFmpeg half.

#include "a2dp_codec_aptx.h"

#include <stdlib.h>
#include <string.h>

#include <libavutil/channel_layout.h>
#include <libavutil/error.h>

#include "aptx_rtp.h"
#include "aptx_scale.h"
#include "avdtp.h"

// Two geometry facts the rest of this file is written against. aptx_rtp.h's own static asserts
// cover the configuration octet and the packet's shape; these cover the emission schedule, so an
// edit to N or to the measured byte-per-sample rate fails the build instead of producing short
// packets at run time.
//
// APTX_FRAMES_PER_PACKET is a build knob (aptx_rtp.h) and the PACKET tests are written to be
// N-generic; this adapter is not. Its loop takes 256 samples per call, hands the encoder four groups
// and hands back one group per call, which only works out when N divides groups_per_send (measured
// 4) - N = 3 would leave a held count of 1 after a three-frame packet and read past the encoder
// packet on the next call. Raising the knob therefore means changing this schedule and the 1:1
// counts in tests/test_aptx_encode.c with it, and that is a deliberate later task, not a flag.
_Static_assert(APTX_FRAMES_PER_PACKET == 1,
               "plan D-B fixes N = 1 for this build; the packet geometry and the 1:1 claim in "
               "tests/test_aptx_encode.c are written for that value");
_Static_assert(APTX_FRAME_BYTES == APTX_FRAME_SAMPLES,
               "aptX emits one byte per sample per channel at 48 kHz (384 kbps, spec 003 E3)");

// The compile-time half of the I3 invariant (T1 review): the octets aptx_config_select writes and
// the octets this vtable advertises. The runtime half is assertion 2 of tests/test_aptx_encode.c,
// which compares the advertised field to the constant; both are needed because a field of a const
// struct is not an integer constant expression, so the vtable side cannot be checked here.
_Static_assert(APTX_MAX_CONFIG_LEN <= A2DP_CODEC_MAX_CONFIG,
               "aptX information element exceeds A2DP_CODEC_MAX_CONFIG");

// Payload type and the RTP shape are src/codec/aptx_rtp.c's aptx_rtp_put() now - version 2, no
// padding/extension/CSRC, sequence big-endian, timestamp in samples, SSRC 1, and nothing between the
// header and the audio (spec 003 T0: H = 0, so unlike LDAC's out[RTP_HEADER] frame-count octet at
// src/codec/ldac_rtp.c:90 there is no byte here at all). The octets are pinned byte by byte by the
// aptx packet golden in tests/test_codec_aptx.c; this file defines no RTP constant of its own.

// The buffer create() allocated is released by this callback rather than by a free() in destroy(),
// because after the last av_packet_unref this adapter does, libavcodec's internal packet may still
// hold a reference of its own. Letting the reference count decide when the memory goes removes the
// question of which unref has to happen first.
static void aptx_release_pktbuf(void *opaque, uint8_t *data) {
    (void)opaque;
    av_free(data);
}

// AVCodecContext.get_encode_buffer (libavcodec/avcodec.h:1841-1872). The contract says the hook
// fills pkt->data AND pkt->buf, that the caller may not read past pkt->size but that
// AV_INPUT_BUFFER_PADDING_SIZE bytes must exist after it, and that it is thread-safe - which it
// is here trivially: it writes nothing but the packet it was handed, from state no other thread
// touches, and create/encode/destroy of one instance are serialised (a2dp_codec.h:150-153).
//
// This is the function that keeps libavcodec's allocator out of the pacing loop: without it, an
// encoder advertising DR1 falls back to av_new_packet and every encode() mallocs.
static int aptx_get_encode_buffer(AVCodecContext *s, AVPacket *pkt, int flags) {
    (void)flags;
    aptx_enc *x = s ? (aptx_enc *)s->opaque : NULL;
    if (!x || !x->buf) return AVERROR(EINVAL);
    // A request larger than the window create() allocated is refused rather than satisfied by
    // allocating: encoding at a rate this build did not size for is an error, not a surprise.
    if ((size_t)pkt->size > x->payload_len) return AVERROR(ENOSPC);
    pkt->data = x->pktbuf + APTX_RTP_HEADER_BYTES;
    pkt->buf = av_buffer_ref(x->buf);
    if (!pkt->buf) return AVERROR(ENOMEM);
    return 0;
}

// The sink intersection, delegated to the pure half in aptx_rtp.c. The null policy and the gate
// order are a2dp_codec.h:114-125's, and aptx_config_select implements them; what the wrapper adds
// is the second capacity number.
//
// I3 (T1 review): the capacity gate has to hold against BOTH APTX_MAX_CONFIG_LEN - the octets
// aptx_config_select will write, which is what would overflow the caller's buffer - and
// self->max_config_len, the number a caller sized that buffer with and the number A2DPLink.m
// screens the sink's element on. Checking only the vtable field would let a one-byte buffer through
// on a vtable that advertises less than the adapter writes. src/codec/a2dp_codec_ldac.c:45 closes
// the same hole for LDAC, and assertion 2 of tests/test_aptx_encode.c pins that the two numbers
// are equal for aptX.
static bool aptx_select_config(const a2dp_codec_vtable *self, const a2dp_codec_caps *caps, int sample_rate,
                               uint8_t *out, size_t cap, size_t *out_len, a2dp_refusal *why) {
    // A missing caps, out or out_len is decided by aptx_config_select, in the order a2dp_codec.h
    // fixes (CAPS_TOO_SHORT before BUFFER_SMALL); the wrapper only steps in once the pointers are
    // there, so it cannot reorder those refusals.
    if (!caps || !out || !out_len) {
        return aptx_config_select(caps, sample_rate, out, cap, out_len, why);
    }
    if (cap < APTX_MAX_CONFIG_LEN || (self && cap < self->max_config_len)) {
        if (why) *why = A2DP_REFUSE_BUFFER_SMALL;
        return false; // nothing written, so a refusal cannot reach the wire (a2dp_codec.h:110-112)
    }
    if (caps->info_len < a2dp_codec_min_caps_len(self)) {
        if (why) *why = A2DP_REFUSE_CAPS_TOO_SHORT;
        return false;
    }
    return aptx_config_select(caps, sample_rate, out, cap, out_len, why);
}

static void aptx_release_state(aptx_enc *x) {
    if (!x) return;
    // Order matters only in that the packet must be released before the buffer it references, so
    // the last reference to pktbuf is the one create() made. avcodec_free_context() releases
    // whatever reference the encoder still holds of its own; the buffer's own free callback then
    // runs exactly once, whenever that happens.
    if (x->out) av_packet_unref(x->out);
    av_frame_free(&x->in); // never had buffers of its own: data[] point into planar
    av_packet_free(&x->out);
    if (x->buf) {
        av_buffer_unref(&x->buf); // drops our ref; aptx_release_pktbuf frees pktbuf
    } else if (x->pktbuf) {
        // create() got the allocation but not the reference, so nothing else can own it.
        av_free(x->pktbuf);
    }
    if (x->ctx) avcodec_free_context(&x->ctx);
    free(x->planar);
    free(x->stage);
    free(x);
}

static a2dp_codec *aptx_create(int sample_rate, int quality, int media_mtu) {
    (void)quality; // aptX classic has no quality knob: the codec is fixed-rate at 384 kbps (E3).
    // Two refusals before anything is allocated. The rates are the ones the aptX profile over A2DP
    // defines (aptx_rtp.h's APTX_CFG_48 / APTX_CFG_441, from AOSP
    // a2dp_vendor_aptx_constants.h); the FFmpeg encoder would also take 8000..32000, and 96000 is
    // outside its range entirely (spec 003 E2), so a rate the profile lacks never reaches it.
    if (sample_rate != 48000 && sample_rate != 44100) return NULL;
    // The packet has to fit the media channel whole (plan D-B), which is why min_media_mtu equals
    // max_packet on this vtable.
    if (media_mtu < APTX_RTP_MAX_PACKET) return NULL;

    const AVCodec *cc = avcodec_find_encoder(AV_CODEC_ID_APTX);
    if (!cc) return NULL;

    // Process-wide, and set here rather than at load time because this file is not linked into the
    // product binary: libavcodec logs to stderr from inside avcodec_open2 and from its error
    // paths, and an unqualified stderr write has no business being in a real-time audio process.
    av_log_set_level(AV_LOG_QUIET);

    aptx_enc *x = calloc(1, sizeof *x);
    a2dp_codec *e = calloc(1, sizeof *e);
    if (!x || !e) {
        free(x);
        free(e);
        return NULL;
    }
    x->max_packet = APTX_RTP_MAX_PACKET;
    x->ctx = avcodec_alloc_context3(cc);
    x->in = av_frame_alloc();
    x->out = av_packet_alloc();
    if (!x->ctx || !x->in || !x->out) goto fail;

    x->ctx->sample_rate = sample_rate;
    // Stereo only, which is what the encoder supports (spec 003 E2) and the only channel mode this
    // build configures (aptx_rtp.h's APTX_CFG_STEREO). There is no mono branch to write.
    x->ctx->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    x->ctx->sample_fmt = AV_SAMPLE_FMT_S32P;
    // The hook, and the back-pointer it needs to find this instance. Set before avcodec_open2 so
    // nothing the encoder does at open can reach an allocator that is not ours.
    x->ctx->opaque = x;
    x->ctx->get_encode_buffer = aptx_get_encode_buffer;
    if (avcodec_open2(x->ctx, cc, NULL) < 0) goto fail;

    // The encoder's own granularity, read after open rather than hard-coded: create() fails if a
    // future build changes it into something that is not a whole number of wire frames, which is
    // a loud refusal instead of a stream of short packets.
    int fs = x->ctx->frame_size;
    if (fs <= 0 || fs % APTX_FRAME_SAMPLES) goto fail;
    x->send_samples = fs;
    x->groups_per_send = fs / APTX_FRAME_SAMPLES; // measured 4 on FFmpeg 9.0.1
    // aptX classic is fixed rate: 384 kbps, i.e. one byte per sample per channel (E3), so one
    // encoder frame of `fs` samples needs exactly `fs` bytes of output.
    x->payload_len = (size_t)fs * APTX_FRAME_BYTES / APTX_FRAME_SAMPLES;

    // One allocation for the whole packet: the RTP header's future home (unused by libavcodec,
    // which is handed the window after it), the payload the encoder writes, and the input padding
    // the hook's contract requires after pkt->size. av_malloc rather than malloc because
    // libavcodec's buffer API owns the memory, and because it guarantees the alignment the
    // encoder's SIMD paths expect.
    x->pktbuf_len = APTX_RTP_HEADER_BYTES + x->payload_len + AV_INPUT_BUFFER_PADDING_SIZE;
    x->pktbuf = av_malloc(x->pktbuf_len);
    if (!x->pktbuf) goto fail;
    x->buf = av_buffer_create(x->pktbuf, x->pktbuf_len, aptx_release_pktbuf, x, 0);
    if (!x->buf) goto fail;

    // Two int32 arrays of 2 * send_samples words each, and they never alias: `stage` is written by
    // the float conversion below and read by aptx_planar_split, `planar` is written by that split
    // and read by the encoder. The tap hands over interleaved float, so the two layouts cannot be
    // the same buffer (T2 review, non-aliasing).
    x->stage = calloc((size_t)2 * x->send_samples, sizeof(int32_t));
    x->planar = calloc((size_t)2 * x->send_samples, sizeof(int32_t));
    if (!x->stage || !x->planar) goto fail;

    // The frame the encoder reads. av_frame_get_buffer is never called - not here and not in
    // encode() - because it would allocate an AVBufferRef per frame; the data pointers go straight
    // at planar instead (plan D-D).
    //
    // Geometry, with aptx_scale.h's contract ("the caller sizes planar to exactly 2 * frames")
    // applied at the encoder's granularity rather than at one wire frame: left at planar[0], right
    // at planar[send_samples], which for send_samples = 1024 = 4 * APTX_FRAME_SAMPLES is the same
    // relation as planar + frames with frames counted per split.
    x->in->format = AV_SAMPLE_FMT_S32P;
    x->in->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_STEREO;
    x->in->sample_rate = sample_rate;
    x->in->nb_samples = x->send_samples;
    x->in->data[0] = (uint8_t *)x->planar;
    x->in->data[1] = (uint8_t *)(x->planar + x->send_samples);
    x->in->linesize[0] = x->in->linesize[1] = (int)(x->send_samples * (int)sizeof(int32_t));

    // Seeded by the packetiser, which owns those two numbers: aptx_rtp_seed() applies the same policy
    // as ldac_rtp.c:61-62 (a stream that starts at 0 is one a restarting source can be confused by,
    // and neither number has to be predictable) so that aptX and LDAC streams start the same way.
    aptx_rtp_seed(&x->rtp);

    e->impl = x;
    return e;

fail:
    aptx_release_state(x);
    free(e);
    return NULL;
}

static int aptx_encode(a2dp_codec *e, const float *pcm, uint8_t *out, size_t out_cap) {
    if (!e || !e->impl || !pcm || !out) return -1;
    aptx_enc *x = (aptx_enc *)e->impl;
    // The gate comes before anything is consumed, so a call the caller got wrong cannot leave the
    // accumulator half-filled: -1 without touching out, and without a byte of input taken (which
    // tests/test_aptx_encode.c pins by checking the sentinel and the priming count afterwards).
    if (out_cap < (size_t)x->max_packet) return -1;
    // The accumulator can only come in full if some earlier return path left it that way, and none
    // may: `stage` holds exactly groups_per_send slots, so a call that wrote at fill >= groups would
    // run past the calloc before any later check could stop it. In normal operation fill is always
    // in 0..groups_per_send-1 here (the send block below resets it at equality), so this gate is
    // the hard stop for the anomalous case the guards inside that block exist for, and it is what
    // makes those guards unable to leak an out-of-bounds write into the next call.
    if (x->fill >= x->groups_per_send) return -1;

    // 1. Scale this call's APTX_FRAME_SAMPLES frames into the interleaved staging buffer, at the
    // slot for the group being filled. f2s32 owns the value (clamping, rounding, the NaN policy)
    // and runs once per sample per channel; nothing here allocates, logs or locks.
    int32_t *slot = x->stage + (size_t)x->fill * APTX_FRAME_SAMPLES * 2u;
    for (int i = 0; i < 2 * APTX_FRAME_SAMPLES; i++) slot[i] = f2s32((double)pcm[i]);
    x->fill++;

    // 2. When the accumulator holds one encoder frame, de-interleave the whole run in one
    // aptx_planar_split call and hand it over. Held and fill cannot both be non-zero here: the
    // drain rate equals the fill rate after priming, so a packet is always exhausted before the
    // next one is requested.
    if (x->fill == x->groups_per_send) {
        // cannot happen per the invariant above; a hard stop if it ever does. fill is reset before
        // the -1 so the anomaly cannot leave a full accumulator behind either; the entry gate makes
        // even that unreachable from the next call.
        if (x->held) { x->fill = 0; return -1; }
        aptx_planar_split(x->stage, x->planar, (size_t)x->send_samples);
        x->fill = 0;
        // One unref per encoder frame, releasing the reference the previous get_encode_buffer took.
        // It is our own buffer behind it (aptx_release_pktbuf is the only thing that frees it), so
        // this neither frees memory the encoder still reads nor leaks one.
        av_packet_unref(x->out);
        int r = avcodec_send_frame(x->ctx, x->in);
        if (r < 0) return -1;
        r = avcodec_receive_packet(x->ctx, x->out);
        // Measured on FFmpeg 9.0.1: exactly one packet of exactly payload_len bytes per accepted
        // frame, with initial_padding 0 and no encoder-side queueing. The codec is fixed rate at
        // one byte per sample per channel (E3), so the expected size is payload_len exactly - not
        // merely a whole number of frames: a short packet (768 on a 1024-sample send) would pass a
        // divisibility check, drop an input group without signal, and walk the timestamps past the
        // audio that produced it. Any other answer - EAGAIN, a short or long read, any size other
        // than payload_len - means the geometry this file is built on stopped being true, which is
        // a hard stop rather than a silent 0: an encoder that buffers would desynchronise the
        // timestamps from the audio without any caller being able to notice, and Art. VI forbids
        // that kind of quiet. Equality is also what keeps held == groups_per_send, the invariant
        // the priming/drain counts and the entry gate rest on.
        if (r < 0) return -1;
        if (x->out->size != (int)x->payload_len) return -1;
        x->held = x->out->size / APTX_FRAME_BYTES; // == groups_per_send, by the check above
        x->slice = 0;
    }

    // 3. Nothing to hand over yet: the accumulator is still priming. 0 is the contract's value for
    // "still buffering", and the loop stays 1:1 from here on.
    if (x->held == 0) return 0;

    // 4. Emit one packet. The frames come from the create()-time window the encoder wrote (see the
    // structural pin in tests/test_aptx_encode.c), and aptx_rtp_put() copies them into the caller's
    // buffer behind the RTP header and advances the sequence number and the timestamp: this file
    // writes no RTP octet and holds no stream counter of its own, which is what keeps the packet
    // layout owned by one function with one golden (tests/test_codec_aptx.c). The copy is also what
    // lets one encoder frame become APTX_RTP_MAX_PACKET-sized packets without a second staging
    // buffer.
    int n = aptx_rtp_put(&x->rtp, x->out->data + (size_t)x->slice * APTX_FRAME_BYTES, out, out_cap);
    // Unreachable given the out_cap gate at the top of this function and the pointers it checks -
    // named anyway, because handing back a half-built packet would be worse than the -1 below.
    if (n < 0) return -1;
    x->slice += APTX_FRAMES_PER_PACKET;
    x->held -= APTX_FRAMES_PER_PACKET;
    return n;
}

static void aptx_destroy(a2dp_codec *e) {
    if (!e) return; // a2dp_codec.h:154 - destroy must tolerate NULL
    aptx_release_state((aptx_enc *)e->impl);
    free(e);
}

// The instance. .matches is the shared matcher rather than a shim with &a2dp_codec_aptx inside it
// (plan D-9a), and every geometry number carries its source, as rule 01 requires: the two vendor
// ids from src/bluetooth/avdtp.h:49-50, the frame numbers, the packet size and the MTU from
// aptx_rtp.h (spec 003 T0 for H = 0, T4 for the octets themselves, measured against the encoder for
// the frame: E3), and the configuration length from the same header.
const a2dp_codec_vtable a2dp_codec_aptx = {
    .name = "aptX",                        // the string avdtp.c's a2dp_codec_name() builds
    .codec_type = A2DP_CODEC_VENDOR,       // avdtp.h:44
    .vendor_id = A2DP_VENDOR_APTX,         // avdtp.h:49, 0x0000004f
    .vendor_codec_id = A2DP_CODEC_APTX,    // avdtp.h:50, 0x0001
    .frames_per_call = APTX_FRAME_SAMPLES, // aptx_rtp.h, 256 samples per channel
    .min_media_mtu = APTX_RTP_MIN_MTU,     // aptx_rtp.h: plan D-B, the packet must fit whole
    .max_packet = APTX_RTP_MAX_PACKET,     // aptx_rtp.h: H + 0 + N*256 = 0 + 256 at the default H,N
    .max_config_len = APTX_MAX_CONFIG_LEN, // aptx_rtp.h, one octet
    .min_caps_info_len = APTX_MAX_CONFIG_LEN, // aptx_rtp.h, one octet
    .matches = a2dp_codec_match_ids,
    .select_config = aptx_select_config, // delegates to aptx_config_select, with the I3 gate
    .create = aptx_create,
    .encode = aptx_encode,
    .destroy = aptx_destroy,
};
