// SPDX-License-Identifier: GPL-3.0-only
// aptX classic over A2DP: frame geometry and the codec information octet we send in
// SET_CONFIGURATION. Pure decisions only - this header and src/codec/aptx_rtp.c include no
// <libavcodec/*>, which is what keeps `make test` runnable on a machine without FFmpeg
// (spec 003 plan D-C'). The encoder adapter that calls libavcodec is a separate file.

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

// Bytes of encoded audio in one frame. An RTP packet carries a whole number of frames.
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