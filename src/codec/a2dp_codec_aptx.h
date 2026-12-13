// SPDX-License-Identifier: GPL-3.0-only
// The aptX classic encoder adapter: the vtable instance, and the geometry a caller has to know to
// read what encode() produced (spec 003 T3, plan D-D).
//
// This header includes <libavcodec/*>, because the instance type it exposes is made of FFmpeg
// objects. That is exactly why it is a separate header from src/codec/aptx_rtp.h: aptx_rtp.h stays
// FFmpeg-free so `make test` runs on a machine without Homebrew (plan D-C'), and only the targets
// that link libavcodec - src/codec/a2dp_codec_aptx.c and tests/test_aptx_encode.c, i.e. `make
// test-aptx` - may include this one. Nothing in app/, src/bluetooth/ or src/engine/ includes it.
//
// Why the struct is public at all. a2dp_codec.h gives every instance an opaque `void *impl`, and
// an adapter normally keeps its state private to its own .c. The encode() contract makes one claim
// that a black-box test cannot check: that the loop allocates nothing, because the packet the
// adapter returns is backed by memory create() allocated. Pinning that from the outside would mean
// trusting the adapter's word for it, which is the opposite of what spec 003 REQ-7 asks for. So the
// layout is exposed for tests/test_aptx_encode.c to assert the pointer identity, and the fields
// remain private in intent: no caller other than this adapter's own functions reads or writes them.
// ldac_rtp keeps the same information hidden only because its encoder is a third-party handle
// rather than an AVCodecContext the caller hands buffers to.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>

#include "a2dp_codec.h"
#include "aptx_rtp.h"

// --- packet geometry ---------------------------------------------------------
// No geometry constant is defined here any more. Spec 003 T4 moved them to src/codec/aptx_rtp.h,
// where they belong by plan D-I, and this adapter reads them from there: APTX_FRAMES_PER_PACKET (the
// build knob), APTX_RTP_HEADER_BYTES (0 at the default; a knob of its own that gates the header
// octets aptx_rtp_put() writes, so the adapter's pktbuf window and its pkt->data offset follow it),
// APTX_PAYLOAD_HEADER_BYTES (0) and APTX_RTP_MAX_PACKET (H + 0 + N*256, i.e. 256 at the default).
// Defining APTX_ENC_* copies of them here was T3's temporary bridge, and two owners of one constant
// is exactly what it was borrowing against.
//
// The packet this adapter hands back is written by aptx_rtp_put() in src/codec/aptx_rtp.c, so the
// octets are that file's decision too; this one only decides when to call it and what to put in the
// payload.
//
// No APTX_ENC_* alias survives: a second name for the same number is how two owners come back, and
// the only callers of these constants are this adapter and tests/test_aptx_encode.c.

// The adapter's state. Everything in it is allocated in create() and released in destroy(), which
// is what lets encode() be allocation-free (plan D-D, constitution Art. VI).
typedef struct aptx_enc {
    AVCodecContext *ctx;   // avcodec_alloc_context3 + avcodec_open2, once
    AVFrame *in;           // av_frame_alloc, never av_frame_get_buffer; data[] point at planar
    AVPacket *out;         // av_packet_alloc, re-used for every frame
    AVBufferRef *buf;      // ONE av_buffer_create over pktbuf; the hook refs it per packet
    uint8_t *pktbuf;       // APTX_RTP_HEADER_BYTES + payload window + input padding
    size_t pktbuf_len;     // bytes in the allocation above, as handed to av_buffer_create
    size_t payload_len;    // bytes of encoded audio in one encoder frame, measured 1024
    int32_t *stage;        // interleaved s32, 2 * send_samples words
    int32_t *planar;       // planar s32, 2 * send_samples words: L, then R at planar + send_samples
    int send_samples;      // ctx->frame_size as measured at open: samples per channel per encoder
                           // frame (FFmpeg 9.0.1 reports 1024, i.e. 4 wire groups of 256)
    int groups_per_send;   // send_samples / APTX_FRAME_SAMPLES, measured 4
    int fill;              // groups appended to stage since the last encoder frame was sent
    int held;              // frames of the current encoder packet not yet handed to a caller
    int slice;             // index of the next frame to hand over
    int max_packet;        // APTX_RTP_MAX_PACKET, the gate encode() checks out_cap against
    aptx_rtp_state rtp;    // RTP sequence and timestamp, seeded by aptx_rtp_seed(), advanced by the
                           // aptx_rtp_put() call that emits each packet
} aptx_enc;

// The vtable instance. Declared here rather than in a2dp_codec.h because a2dp_codec.h is the
// shared contract and must not name one codec's adapter; src/codec/a2dp_codec.c does not either
// (plan D-9c), so only a caller that links this file can use this symbol.
extern const a2dp_codec_vtable a2dp_codec_aptx;

// The instance's state, for the structural pin in tests/test_aptx_encode.c. NULL is not accepted:
// a caller that has no instance has nothing to inspect.
static inline aptx_enc *aptx_enc_of(const a2dp_codec *e) { return (aptx_enc *)e->impl; }
