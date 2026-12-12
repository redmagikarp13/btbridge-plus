// SPDX-License-Identifier: GPL-3.0-only
// aptX classic configuration selection (spec 003 REQ-1, REQ-4, plan D-F). Pure logic: no
// libavcodec, no allocation, no I/O, so `make test` runs it without FFmpeg installed.

#include "aptx_rtp.h"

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