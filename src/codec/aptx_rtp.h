// SPDX-License-Identifier: GPL-3.0-only
// aptX classic over A2DP: frame geometry, the codec information octet we send in SET_CONFIGURATION,
// and the media packet aptx_rtp_put() builds (spec 003 REQ-1, REQ-3, REQ-4). Pure decisions only -
// this header and src/codec/aptx_rtp.c include no <libavcodec/*>, which is what keeps `make test`
// runnable on a machine without FFmpeg (spec 003 plan D-C'). The encoder adapter that calls
// libavcodec is a separate file.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The vtable contract (a2dp_codec_vtable, a2dp_codec_caps) and the refusal reasons this file
// reports. Header-only for the structs; a2dp_codec_match_ids lives in src/codec/a2dp_codec.c.
#include "a2dp_codec.h"

// --- frame geometry --------------------------------------------------------
// Bytes one encoded aptX classic frame occupies, and samples per channel in that same frame.
// Source: measured against the FFmpeg 9.0.1 `aptx` encoder, which emits exactly 256 bytes for a
// frame of 256 samples per channel (spec 003 evidence E3; VERIFICADO by byte count, not inferred).
// The two numbers are cross-checked by arithmetic that does not depend on the measurement: 256
// samples per channel at 48 kHz is 187.5 frames per second, and 256 bytes * 8 bits * 187.5 is
// 384000 bits per second, the 384 kbps this spec states. Units: bytes, and samples per channel.

// Bytes of encoded audio in one frame. A media packet carries a whole number of frames.
#define APTX_FRAME_BYTES 256

// Samples per channel in one frame. The input of one encode() call is this many samples per
// channel, interleaved stereo, i.e. 2 * APTX_FRAME_SAMPLES floats.
#define APTX_FRAME_SAMPLES 256

// --- codec information octet ------------------------------------------------
// aptX classic sends ONE octet of codec information. The layout is a rate nibble above a channel
// mode nibble, and all four values below are from AOSP
// system/stack/include/a2dp_vendor_aptx_constants.h (Apache-2.0, public; transcribed by the
// spec 003 T0), which names them A2DP_APTX_CHANNELS_STEREO, A2DP_APTX_SAMPLERATE_44100 and
// A2DP_APTX_SAMPLERATE_48000. Unit for all four: the bit(s) inside that octet.

// Channel mode: stereo. A2DP_APTX_CHANNELS_STEREO.
#define APTX_CFG_STEREO 0x02

// Sampling frequency: 44.1 kHz. A2DP_APTX_SAMPLERATE_44100.
#define APTX_CFG_441 0x20

// Sampling frequency: 48 kHz. A2DP_APTX_SAMPLERATE_48000. Not 0x20 - the two rate bits have been
// swapped once before and the correction is pinned by tests/test_codec_aptx.c.
#define APTX_CFG_48 0x10

// The bits this build understands: stereo | 48 kHz | 44.1 kHz. It is applied to the octet read
// from the sink before anything is decided from it, and it is the only reason an advertised 0xff
// cannot come back out as 0xff: the same AOSP block also defines mono (0x01), 32 kHz (0x04) and
// 16 kHz (0x08), and a bit we cannot decode is not a bit we may send.
#define APTX_CFG_MASK 0x32

// Bytes of codec information select_config writes: one octet, because aptX classic has exactly
// one. Fits A2DP_CODEC_MAX_CONFIG (src/codec/a2dp_codec.h:22) without raising it.
#define APTX_MAX_CONFIG_LEN 1

_Static_assert(APTX_MAX_CONFIG_LEN <= A2DP_CODEC_MAX_CONFIG,
               "aptX information element exceeds A2DP_CODEC_MAX_CONFIG");

// The codec information octet for SET_CONFIGURATION, decided by intersecting what the sink
// advertises with what was asked for - never a default, and never the sink's byte echoed back.
//
// `sample_rate` in Hz; the aptX profile over A2DP defines 44100 and 48000 only, so anything else
// is refused as A2DP_REFUSE_NO_MODE even where the encoder would accept it (the FFmpeg `aptx`
// encoder takes 8000..48000 - spec 003 E2 - and we do not send a rate the profile lacks).
//
// On success writes APTX_MAX_CONFIG_LEN bytes to `out`, sets *out_len to that length, sets *why to
// A2DP_REFUSE_NONE, and returns true. The octet written is `caps->info[0] & APTX_CFG_MASK &
// (rate | APTX_CFG_STEREO)`: the rate bit for the requested sample_rate plus stereo, taken only
// from what the sink advertised.
//
// On refusal it returns false and **writes nothing**: `out`, `*out_len` and the bytes around them
// keep whatever the caller left, exactly as src/codec/a2dp_codec.h:106-125 requires of every
// adapter, so an empty intersection can never reach the wire. `why` names the reason and is
// optional (NULL is allowed, then it is simply not written):
//   - A2DP_REFUSE_CAPS_TOO_SHORT: `caps` is NULL, or the element holds no octet to read. Soft -
//     the endpoint scan skips such an endpoint (src/codec/a2dp_codec.h:48-53).
//   - A2DP_REFUSE_BUFFER_SMALL: `out` or `out_len` is NULL, or `cap` is below
//     APTX_MAX_CONFIG_LEN. The caller's mistake is reported before the sink's.
//   - A2DP_REFUSE_NO_MODE: no aptX profile mode for `sample_rate`.
//   - A2DP_REFUSE_SINK_RATE: the sink does not advertise the rate bit asked for.
//   - A2DP_REFUSE_SINK_CHANNELS: it advertises that rate but no channel mode we can use.
// The rate is tested before the channels, the order src/codec/a2dp_codec.h fixes for adapters and
// the one the LDAC adapter follows (src/codec/a2dp_codec_ldac.c:56-59).
//
// Identity is not checked here: whether an endpoint is an aptX sink at all is the vtable's
// .matches, the same split the LDAC adapter uses.
bool aptx_config_select(const a2dp_codec_caps *caps, int sample_rate, uint8_t *out, size_t cap,
                        size_t *out_len, a2dp_refusal *why);

// --- media packet geometry ---------------------------------------------------
// What one AVDTP media packet of aptX classic looks like. These are the numbers plan D-I assigns to
// this header, and they are the numbers the vtable's max_packet and min_media_mtu carry; the
// adapter in src/codec/a2dp_codec_aptx.c does not keep its own copy of any of them (one owner per
// constant), it calls aptx_rtp_put() below.

// Octets of codec header between the RTP header and the encoded frames. aptX classic has NONE: the
// frames start at the first payload octet.
// source: AOSP system/stack/a2dp/a2dp_vendor_aptx.cc:304-308, where the codec-header hook body is
// the comment "Nothing to do" followed by `return true`, and the frames_per_packet argument is
// discarded - there is no frame counter to write either, unlike LDAC
// (src/codec/ldac_rtp.c:90 writes one).
// source: IETF draft-ietf-payload-rtp-aptx-05 section 5.2, "coded samples are packed contiguously
// into payload octets ... in network byte order", with no prefix and no padding before them.
// Unit: bytes.
#define APTX_PAYLOAD_HEADER_BYTES 0

// Octets of RTP header in front of the payload. The default is 0, and 0 means what it says: this
// build puts NO RTP header on the wire. There is no version octet, no payload type, no marker bit, no
// sequence number, no timestamp and no SSRC in an aptX media packet as this repo sends it - the
// packet is the encoded frames, from out[0] to the last one, and nothing else. 12 is RFC 3550's fixed
// part (no padding, no extension, no CSRC list: octet 0 = 0x80, CC = 0) and is reachable only as the
// build knob below.
//
// Why 0 is the default rather than 12 with an opt-out (spec 010 REQ-7, closing spec 003 BG-4): the
// ear decided the A/B, in one session and at the same write rate. Run 1 (H_rtp = 12, 268 B per
// packet) came back as noise/static/robotic; run 2 (H_rtp = 0, 256 B) as "440 Hz tone, clean and
// normal" - spec 003 E29..E32, attested by the user's ear and never by us. A default that hands
// the user static is not a product. The source-side reading agrees: AOSP
// system/stack/a2dp/a2dp_vendor_aptx.cc:192-196 answers "no RTP header for aptX classic".
//
// Two limits of that measurement stay on the record with it. It was the tone path, not the app, and
// the app's own on-air run is spec 010 REQ-8; and it was one headset, so whether the host's flag
// means the same for another sink is still DESCONHECIDO (spec 003 BG-5), while the mechanism - which
// byte of the host stack decides this - remains INFERIDO from the audible effect.
//
// What the 12 knob is still for, and what it is not: it reproduces the negative control that
// measurement rests on, so the A/B stays reversible (deleting it would have made E32 unauditable). It
// is NOT a second approved path - `make -s test APTX_H=12` fails seven of this build's 17 packet
// assertions on purpose. Three binaries name the geometry they carry, printing
// `aptx build: H=.. N=.. max_packet=..` before their first assertion: tests/test_codec_aptx.c,
// tests/test_aptx_encode.c and tools/tone.m - the artifacts that run the packetiser or encoder
// assertions, which is where a knob-built binary could otherwise be read as the default. The aptX app
// flavor prints no such line (measured: `strings` on the binary inside
// build/$(CONFIG)/BTBridge-aptx.app reports 0 occurrences of "aptx build:"). That flavor is stamped
// indirectly instead: the -DAPTX_RTP_HEADER_BYTES sits on its own compile line, and the aptx-geo stamp
// in the Makefile removes the bundle whenever H or N differs from what it was last built at. That
// silence is T4's contract, not an oversight: app/ is out of this task's scope, and
// `git diff --stat -- src/engine app` is empty for this commit.
//
// What flipping it does, so the contract cannot be oversold: the header-octet block of
// aptx_rtp_put() (src/codec/aptx_rtp.c) is compiled in only when this is above 0, and the payload
// copy offset is APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES. At 0 no header octet is written
// anywhere, the frames start at out[0], and APTX_RTP_MAX_PACKET is
// APTX_FRAMES_PER_PACKET * APTX_FRAME_BYTES (256 at the default N = 1). At 12 the packet is 268 bytes
// and byte for byte the shape the pre-010 tree built. Only two values are supported - 0, and RFC
// 3550's 12-octet fixed part - and the #error below refuses anything else: the octets written are
// spelled for a 12-octet header, so a shorter non-zero value would put header bytes over audio, which
// is the defect this knob exists to make testable. Unit: bytes.
#ifndef APTX_RTP_HEADER_BYTES
#define APTX_RTP_HEADER_BYTES 0
#endif

#if APTX_RTP_HEADER_BYTES != 0 && APTX_RTP_HEADER_BYTES != 12
#error "APTX_RTP_HEADER_BYTES: 0 (no RTP header) or 12 (RFC 3550 fixed part) only"
#endif

// Frames of aptX audio carried by one packet. A build knob, not a decision: plan D-B of spec 003
// leaves N to an on-air run, because N = 1 and N = 3 are the two hypotheses about why LDAC at
// 660/990 kbps failed (packet rate versus packet content). The default is 1, the value that run
// measured clean at the ear (spec 003 E31), and it is what the adapter's emission schedule is
// written for (src/codec/a2dp_codec_aptx.c asserts N == 1).
//
// The packet-size axis, re-measured for this build (spec 003 D-B had it at 268 B because the default
// carried the header): at H_rtp = 0 and N = 1 one packet is 256 bytes, and 48000 samples/s divided by
// APTX_FRAME_SAMPLES = 256 is 187,5 packets/s, so the stream is 256 * 187,5 = 48000 B/s = 384000
// bit/s - the codec's own CBR exactly, with no octets of framing on top of it. The APTX_H=12 knob
// puts 268 B out at the same 187,5 packets/s, i.e. 50250 B/s ≈ 402 kbps of wire for 384 kbps of
// audio. That the packet rate is unchanged by the knob is worth saying: the 003 gate that separated
// N = 1 from N = 3 was about rate, and H_rtp moved only content. N = 3 is the shape closest to the
// public 4 ms packetisation interval at the encoder's granularity (IETF
// draft-ietf-payload-rtp-aptx-05 section 5.3, which the FFmpeg frame of 256 bytes = 5,33 ms cannot
// satisfy exactly); it was deferred by the user, not refuted (spec 003 BG-1). Override on the
// compiler line: -DAPTX_FRAMES_PER_PACKET=3. Unit: frames per packet, whole frames only.
//
// Note what raising this knob does NOT do on its own: the encoder adapter asserts
// APTX_FRAMES_PER_PACKET == 1 (src/codec/a2dp_codec_aptx.c), because its emission schedule - one
// frame handed back per encode() call, four groups per encoder frame - is written for that value.
// Building the packetiser at N = 3 is what spec 003 T4 requires and is supported here; building the
// ADAPTER at N = 3 is a later task's change, not a flag.
#ifndef APTX_FRAMES_PER_PACKET
#define APTX_FRAMES_PER_PACKET 1
#endif

// The payload type this codec would name, if the build put an RTP header on the wire. In the default
// build (APTX_RTP_HEADER_BYTES = 0) NO OCTET of a packet carries it: the value exists so the 12-octet
// control build has something to write into octet 1, and is pinned as a constant, never as a byte, in
// tests/test_codec_aptx.c. 96, the dynamic range's first value, and the same number this fork already
// sends for LDAC (src/codec/ldac_rtp.c:11).
// source: AOSP system/bta/av/bta_av_aact.cc:2219, `uint8_t m_pt = 0x60;` - one default for every
// A2DP source stream, not one per codec.
// source: IETF draft-ietf-payload-rtp-aptx-05 section 5.1, "PT - A dynamic payload type, MUST be
// used. [RFC3551]". Unit: the 7 low bits of RTP octet 1; the marker bit is left clean, because
// AOSP system/stack/a2dp/a2dp_vendor_aptx.cc:384 returns false from useRtpHeaderMarkerBit().
#define APTX_RTP_PAYLOAD_TYPE 96

// The largest packet aptx_rtp_put() produces, and therefore the smallest out buffer a caller must
// supply: RTP header + payload header (zero) + N frames. At the default H = 0 the first term is zero
// and there is no payload header either, so a packet is N * APTX_FRAME_BYTES = 256 bytes exactly,
// all of it audio. Unit: bytes.
#define APTX_RTP_MAX_PACKET                                                             \
    (APTX_RTP_HEADER_BYTES + APTX_PAYLOAD_HEADER_BYTES +                                \
     APTX_FRAMES_PER_PACKET * APTX_FRAME_BYTES)

// Smallest media MTU that carries one packet whole, so a packet never has to be split across
// AVDTP segments (plan D-B). At the default geometry that is 256 bytes against the 895-byte media
// MTU this headset reported on both N = 1 runs (spec 003 E11 and the 2026-12-12 note on it), so the
// A2DPLink.m gate had 3.5x of slack and the header knob never came close to moving it. Unit: bytes.
#define APTX_RTP_MIN_MTU APTX_RTP_MAX_PACKET

// The arithmetic the rest of this header assumes, checked rather than asserted in prose: a frame is
// 256 bytes and 256 samples here, and a packet is one or more whole frames.
_Static_assert(APTX_FRAMES_PER_PACKET >= 1, "a packet carries at least one whole frame");
_Static_assert(APTX_RTP_MAX_PACKET > APTX_RTP_HEADER_BYTES, "a packet is more than its header");

// The stream position aptx_rtp_put() needs and nothing else: the sequence number and the timestamp
// the RTP header would carry. In the default build neither one reaches the wire - they are stream
// bookkeeping the packetiser keeps advancing and nothing transmits them (how a sink recovers order
// or timing without them is DESCONHECIDO here; it is the audible A/B of spec 003 E29..E32 that says
// it works on this headset) - but the fields advance identically either way, so the knob build needs
// no second code path. Kept as a value type with no lifetime, so both the encoder
// adapter (which stores one in its instance) and a test (which fills one by hand to get a
// deterministic golden) use the same fields. The unit of `timestamp` is samples since the first
// frame of the stream, per IETF draft-ietf-payload-rtp-aptx-05 section 5.1 with the clock of
// section 6.1 (the sampling rate).
typedef struct {
    uint16_t seq; // +1 per packet; octets 2..3 of the header only when APTX_RTP_HEADER_BYTES is 12
    uint32_t timestamp; // samples; octets 4..7 of the header only in that same build
} aptx_rtp_state;

// Seeds a stream's starting sequence number and timestamp, the way src/codec/ldac_rtp.c:61-62 does:
// a stream that starts at 0 is one a restarting source can be confused by, and neither number has
// to be predictable. Writes both fields; takes no other state; cannot fail.
void aptx_rtp_seed(aptx_rtp_state *st);

// Writes one media packet: the `APTX_RTP_HEADER_BYTES` octets of RTP header (none at the default 0,
// RFC 3550's 12 in the control build - see the knob above), then the `APTX_FRAMES_PER_PACKET` frames
// at `payload` (APTX_FRAMES_PER_PACKET * APTX_FRAME_BYTES bytes), with NOTHING between them - aptX
// classic has no payload header (APTX_PAYLOAD_HEADER_BYTES is 0). `out` receives exactly
// APTX_RTP_MAX_PACKET bytes, which is also the value returned on success.
//
// `st` is input and output. The packet carries the values it holds only in the 12-octet build; at the
// default 0 the packet carries neither sequence nor timestamp and the fields are pure stream position.
// Either way a successful call advances them for the next packet - sequence by
// 1 (one counter per PACKET, the payload carrying none) and timestamp by
// APTX_FRAMES_PER_PACKET * APTX_FRAME_SAMPLES (samples, i.e. the frames this packet carries). That
// is the ldac_rtp.c:91-93 rule with the LDAC frame-count octet removed.
//
// Returns -1 and writes nothing, leaving `st` untouched, when `st`, `payload` or `out` is NULL or
// `out_cap` is below APTX_RTP_MAX_PACKET: a call the caller sized wrong is an error, never a
// truncated packet on the wire. Pure: no allocation, no I/O, no libavcodec, so `make test` runs it
// without FFmpeg (plan D-C').
int aptx_rtp_put(aptx_rtp_state *st, const uint8_t *payload, uint8_t *out, size_t out_cap);
