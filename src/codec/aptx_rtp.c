// SPDX-License-Identifier: GPL-3.0-only
// aptX classic configuration selection and media packetiser (spec 003 T1/T4, REQ-1, REQ-3, REQ-4;
// plan D-F, D-I, D-J). Pure logic: no libavcodec, no allocation, no I/O, so `make test` runs it
// without FFmpeg installed.

#include "aptx_rtp.h"

#include <stdlib.h> // arc4random (Darwin declares it here; ldac_rtp.c uses the same seed source)
#include <string.h> // memcpy, memset

// The rate bit the aptX profile over A2DP defines for a sample rate, or 0 when it defines none.
// Two rates only: 48 kHz and 44.1 kHz. The FFmpeg `aptx` encoder accepts 8000..48000 (spec 003
// E2, measured with `ffmpeg -h encoder=aptx`), but the profile carried by A2DP defines the two
// rates below, so a rate the encoder would take and the profile does not is refused here rather
// than sent. 0 is a caller bug and lands in the same branch: no mode, not a default.
static uint8_t aptx_rate_bit(int sample_rate) {
    switch (sample_rate) {
    case 48000:
        return APTX_CFG_48;
    case 44100:
        return APTX_CFG_441;
    default:
        return 0;
    }
}

// The sink intersection, with the reason for refusing. There is no default value in here: the
// octet that reaches SET_CONFIGURATION is what the sink advertised, restricted to the bits this
// build understands and to the rate that was asked for (plan D-F). The LDAC adapter follows the
// same shape and the same gate order (src/codec/a2dp_codec_ldac.c:34-74); the difference is that
// aptX classic carries its rate and channel mode in ONE octet, so the two masks are tested on the
// same byte instead of on info[0] and info[1].
bool aptx_config_select(const a2dp_codec_caps *caps, int sample_rate, uint8_t *out, size_t cap,
                        size_t *out_len, a2dp_refusal *why) {
    // A2DP_REFUSE_NONE is the only way out that reports success, so no path can return true while
    // the reason is stale, and none can return false without one.
    a2dp_refusal reason = A2DP_REFUSE_NONE;

    // A missing caps has no information bytes to read, which is what CAPS_TOO_SHORT names; a
    // missing out or out_len has nowhere to put the element, which is BUFFER_SMALL. When both are
    // missing, CAPS_TOO_SHORT wins: there is no element to read (src/codec/a2dp_codec.h:121-123).
    if (!caps || !out || !out_len) {
        reason = caps ? A2DP_REFUSE_BUFFER_SMALL : A2DP_REFUSE_CAPS_TOO_SHORT;
    } else if (cap < APTX_MAX_CONFIG_LEN) {
        // The caller's own buffer before the sink's (src/codec/a2dp_codec.h:120-121). There is no
        // vtable field to consult here - aptx_config_select has no `self` - so the capacity it
        // checks against is the length this file writes, which is the same number the adapter's
        // max_config_len has to carry.
        reason = A2DP_REFUSE_BUFFER_SMALL;
    } else if (caps->info_len < APTX_MAX_CONFIG_LEN) {
        // An element with no octet cannot be intersected with. The endpoint scan screens this too
        // (a `continue` with no message); restating it keeps this function safe when it is called
        // on a caps that never went through that loop.
        reason = A2DP_REFUSE_CAPS_TOO_SHORT;
    } else {
        uint8_t rate = aptx_rate_bit(sample_rate);
        // Only the bits we can decode, applied before anything is decided: an advertised 0xff must
        // not come back as 0xff, and a rate bit the sink set for a rate this profile lacks
        // (32 kHz, 16 kHz) must not be readable as one we do offer.
        uint8_t advertised = (uint8_t)(caps->info[0] & APTX_CFG_MASK);
        if (!rate) {
            reason = A2DP_REFUSE_NO_MODE; // the profile has no mode for this rate
        } else if ((advertised & rate) == 0) {
            reason = A2DP_REFUSE_SINK_RATE; // the sink lacks the rate bit; rate first, as LDAC
        } else if ((advertised & APTX_CFG_STEREO) == 0) {
            reason = A2DP_REFUSE_SINK_CHANNELS; // it has the rate but no channel mode we use
        } else {
            // Every bit of `rate | APTX_CFG_STEREO` was just verified present in `advertised`, so
            // the intersection is exactly that octet and never the empty one: an empty element
            // cannot reach the wire (src/codec/a2dp_codec.h:110-112).
            out[0] = (uint8_t)(advertised & (uint8_t)(rate | APTX_CFG_STEREO));
            *out_len = APTX_MAX_CONFIG_LEN;
        }
    }

    // why is optional (a caller that does not care about the reason passes NULL).
    if (why) *why = reason;
    return reason == A2DP_REFUSE_NONE;
}

// --- media packet (spec 003 REQ-3, plan D-B/D-I/D-J) -------------------------

// Where a stream starts. Same policy and the same source as src/codec/ldac_rtp.c:61-62, and for the
// same reason: sequence numbers and timestamps that begin at 0 make a restarted stream indistinguishable
// from a continued one, and neither field needs to be predictable to be useful. RFC 3550 leaves the
// initial value unspecified ("chosen at random"), which is the licence for this rather than any
// measurement of ours. At the default APTX_RTP_HEADER_BYTES = 0 neither number is transmitted, so
// this is a non-starting position kept for the packetiser's own counting and for the 12-octet control
// build; the policy is deliberately identical in both builds rather than one rule per knob.
void aptx_rtp_seed(aptx_rtp_state *st) {
    if (!st) return; // no state to seed, and this is not a call worth crashing a pacing loop for
    st->seq = (uint16_t)arc4random();
    st->timestamp = arc4random();
}

// The RTP header octets, then the frames - and the header octets are gated on APTX_RTP_HEADER_BYTES
// rather than written unconditionally, so the packet is exactly the shape that constant declares:
// at the default 0 the frames start at out[0] and no header octet is written at all, and at the 12 of
// the control build this is RFC 3550's fixed part followed by the frames at octet 12. Without the gate
// a 0 build would copy the payload to out[0] and then overwrite its first 12 octets with header bytes,
// i.e. destroy audio while APTX_RTP_MAX_PACKET still claimed 256.
// The 12-octet layout is the one src/codec/ldac_rtp.c:80-93 already writes for LDAC, with LDAC's
// frame-count octet at out[RTP_HEADER] (ldac_rtp.c:90) removed: aptX classic has no codec header and
// no counter in the payload, so octet 12 onward is audio.
// Everything below cites the public file:line the value comes from (rule 01).
int aptx_rtp_put(aptx_rtp_state *st, const uint8_t *payload, uint8_t *out, size_t out_cap) {
    // Refuse before reading or writing anything, so a short buffer cannot produce a half packet and
    // cannot move the stream position either. A caller that sized its buffer from
    // APTX_RTP_MAX_PACKET (as every caller must) never lands here.
    if (!st || !payload || !out || out_cap < (size_t)APTX_RTP_MAX_PACKET) return -1;

    const size_t payload_bytes = (size_t)APTX_FRAMES_PER_PACKET * APTX_FRAME_BYTES;
    // source: IETF draft-ietf-payload-rtp-aptx-05 section 5.2 - the coded samples go in contiguously.
    // The copy offset is the constant, not a literal, so the payload starts where APTX_RTP_MAX_PACKET
    // says it does: at out[0] at the default APTX_RTP_HEADER_BYTES = 0, and at
    // APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES = 12 in the control build. Either way this
    // copy is the whole of the payload.
    memcpy(out + APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES, payload, payload_bytes);

#if APTX_RTP_HEADER_BYTES > 0
    out[0] = 0x80; // RFC 3550: V = 2, P = 0, X = 0, CC = 0. Same octet as ldac_rtp.c:80.
    // source: AOSP system/bta/av/bta_av_aact.cc:2219 (`uint8_t m_pt = 0x60;`) for the number, and
    // AOSP system/stack/a2dp/a2dp_vendor_aptx.cc:384 (useRtpHeaderMarkerBit() is false) for the top
    // bit staying clear - so this octet IS the payload type, with no marker ORed into it.
    out[1] = (uint8_t)APTX_RTP_PAYLOAD_TYPE;
    // Sequence number, big-endian, one per packet. It is the only counter the packet has: the aptX
    // payload carries none (AOSP a2dp_vendor_aptx.cc:304-308 discards frames_per_packet).
    out[2] = (uint8_t)(st->seq >> 8);
    out[3] = (uint8_t)st->seq;
    // Timestamp, big-endian, in samples since the first frame of the stream.
    // source: IETF draft-ietf-payload-rtp-aptx-05 section 5.1 ("the instant at which the first audio
    // sample in the packet was sampled") with the clock of section 6.1 (equal to the sampling rate).
    // Applying an RTP/IP document to A2DP is spec 003's labelled INFERRED step, and it is the same
    // convention ldac_rtp.c:84-87 uses.
    out[4] = (uint8_t)(st->timestamp >> 24);
    out[5] = (uint8_t)(st->timestamp >> 16);
    out[6] = (uint8_t)(st->timestamp >> 8);
    out[7] = (uint8_t)st->timestamp;
    // No CSRC (already promised by CC = 0 in octet 0) and a constant SSRC, exactly as
    // src/codec/ldac_rtp.c:88-89 leaves these four octets.
    memset(out + 8, 0, 3);
    out[11] = 1; // SSRC
#endif

    // Advance for the next packet: +1 per packet, +samples per packet. Done only on the success
    // path, because the refusal above must leave the stream position where the caller had it.
    st->seq++;
    st->timestamp += (uint32_t)APTX_FRAMES_PER_PACKET * APTX_FRAME_SAMPLES;
    return APTX_RTP_MAX_PACKET;
}
