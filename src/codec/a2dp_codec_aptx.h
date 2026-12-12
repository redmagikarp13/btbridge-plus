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
// Frames of aptX audio carried by one RTP packet. Plan D-B leaves the choice of N to an on-air
// run (N = 1 is 268 B at 187.5 packets/s, N = 3 is 780 B at 62.5/s), and the order it fixes is
// N = 1 first, so this build emits one frame per packet.
//
// The three names below are deliberately APTX_ENC_* rather than the APTX_RTP_* / APTX_FRAMES_PER_*
// names plan D-I lists: those belong to src/codec/aptx_rtp.h, which is T4's file to extend (T4 adds
// aptx_rtp_put and the byte-level golden). Defining them here as well, under the final names, would
// put two owners on one constant; T4 moves them and this adapter starts calling aptx_rtp_put.
#define APTX_ENC_FRAMES_PER_PACKET 1

// Bytes of RTP header in front of the payload: 12, the fixed part of an RFC 3550 header. No
// payload header in front of that: spec 003 T0 closed the question at H = 0, so the first byte
// after the RTP header is the first byte of the first aptX frame.
//
// Separate and removable on purpose (plan D-I, the E9 annex): whether those 12 octets are actually
// on the air for aptX classic over this sink is still unknown, and T4's run is what settles it.
#define APTX_ENC_HEADER_BYTES 12

// The largest packet encode() can return, and therefore the smallest out buffer a caller must
// supply. Units: bytes. a2dp_codec_vtable.max_packet and min_media_mtu both carry this number -
// the packet has to fit the media MTU whole (plan D-B).
#define APTX_ENC_MAX_PACKET \
    (APTX_ENC_HEADER_BYTES + APTX_ENC_FRAMES_PER_PACKET * APTX_FRAME_BYTES)

// The adapter's state. Everything in it is allocated in create() and released in destroy(), which
// is what lets encode() be allocation-free (plan D-D, constitution Art. VI).
typedef struct aptx_enc {
    AVCodecContext *ctx;   // avcodec_alloc_context3 + avcodec_open2, once
    AVFrame *in;           // av_frame_alloc, never av_frame_get_buffer; data[] point at planar
    AVPacket *out;         // av_packet_alloc, re-used for every frame
    AVBufferRef *buf;      // ONE av_buffer_create over pktbuf; the hook refs it per packet
    uint8_t *pktbuf;       // APTX_ENC_HEADER_BYTES + payload window + input padding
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
    int max_packet;        // APTX_ENC_MAX_PACKET, the gate encode() checks out_cap against
    uint16_t seq;          // RTP sequence number, seeded like ldac_rtp.c:61
    uint32_t timestamp;    // RTP timestamp in samples, seeded like ldac_rtp.c:62
} aptx_enc;

// The vtable instance. Declared here rather than in a2dp_codec.h because a2dp_codec.h is the
// shared contract and must not name one codec's adapter; src/codec/a2dp_codec.c does not either
// (plan D-9c), so only a caller that links this file can use this symbol.
extern const a2dp_codec_vtable a2dp_codec_aptx;

// The instance's state, for the structural pin in tests/test_aptx_encode.c. NULL is not accepted:
// a caller that has no instance has nothing to inspect.
static inline aptx_enc *aptx_enc_of(const a2dp_codec *e) { return (aptx_enc *)e->impl; }
