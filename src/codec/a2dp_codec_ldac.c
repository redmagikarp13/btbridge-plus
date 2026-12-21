// SPDX-License-Identifier: GPL-3.0-only
// LDAC adapter: exposes src/codec/ldac_rtp.c through the codec vtable. ldac_rtp.{h,c} is
// untouched - every value here is either a constant from its header or a call into it.

#include "a2dp_codec.h"

#include <stdlib.h>

#include "avdtp.h"
#include "ldac_rtp.h"

// LDAC's codec information element is two octets: rate bits, then channel modes
// (src/codec/ldac_rtp.h:35-37 - ldac_rtp_config takes uint8_t out[2]).
#define LDAC_MAX_CONFIG_LEN 2

// Compile-time half of the invariant tests/test_codec_vtable.c checks at runtime: what the
// adapter returns must fit the buffer a caller sizes with A2DP_CODEC_MAX_CONFIG (plan D-5).
_Static_assert(LDAC_MAX_CONFIG_LEN <= A2DP_CODEC_MAX_CONFIG, "LDAC information element exceeds A2DP_CODEC_MAX_CONFIG");

// struct a2dp_codec is defined once for the whole program, in a2dp_codec.h: an adapter must not
// redefine the tag, or a second adapter would give it a second incompatible layout
// (C11 6.2.7p2, merged silently by the release build's -flto). LDAC's state hangs behind `impl`;
// ldac_rtp.{h,c} stays untouched and no cast between unrelated struct types happens.
static inline ldac_rtp *ldac_impl(const a2dp_codec *e) { return (ldac_rtp *)e->impl; }

// The sink intersection, with the reason for refusing. Every branch mirrors one mask
// A2DPLink.m tests today; the reason names which one, so the link can build that line's error
// text without learning what LDAC's rate bits mean (plan D-9b).
//
// `self` is read by the gates, and that is only half the story: the element LDAC writes is
// LDAC_MAX_CONFIG_LEN bytes, a property of ldac_rtp_config, not of this vtable. So the capacity
// gate checks BOTH numbers - if a caller declared a smaller max_config_len, the store would
// still write two bytes, and gating on the field alone would let a one-byte buffer through.
static bool ldac_select_config(const a2dp_codec_vtable *self, const a2dp_codec_caps *caps, int sample_rate,
                               uint8_t *out, size_t cap, size_t *out_len, a2dp_refusal *why) {
    uint8_t wanted[LDAC_MAX_CONFIG_LEN] = {0, 0};
    // A2DP_REFUSE_NONE is the only way out that reports success, so no path can return true
    // while the reason is stale, and none can return false without one.
    a2dp_refusal reason = A2DP_REFUSE_NONE;

    // A missing caps has no information bytes to read, which is what CAPS_TOO_SHORT names; a
    // missing out/out_len has nowhere to put the element, which is BUFFER_SMALL.
    if (!caps || !out || !out_len) {
        reason = caps ? A2DP_REFUSE_BUFFER_SMALL : A2DP_REFUSE_CAPS_TOO_SHORT;
    } else if (cap < LDAC_MAX_CONFIG_LEN || cap < self->max_config_len) {
        // The caller's own buffer first (a2dp_codec.h, select_config): the caller's mistake is
        // reported before the sink's, and the test pins that order.
        reason = A2DP_REFUSE_BUFFER_SMALL;
    } else if (caps->info_len < LDAC_MAX_CONFIG_LEN || caps->info_len < a2dp_codec_min_caps_len(self)) {
        // The endpoint scan screens this too (A2DPLink.m:152, a `continue` with no message);
        // restating it keeps the adapter safe when called on a caps that never went through
        // that loop.
        reason = A2DP_REFUSE_CAPS_TOO_SHORT;
    } else if (!ldac_rtp_config(sample_rate, wanted)) {
        reason = A2DP_REFUSE_NO_MODE; // predicate A2DPLink.m:166, text :167
    } else if ((caps->info[0] & wanted[0]) == 0) {
        reason = A2DP_REFUSE_SINK_RATE; // predicate :170, text :172
    } else if ((caps->info[1] & wanted[1]) == 0) {
        reason = A2DP_REFUSE_SINK_CHANNELS; // predicate :175, text :176
    } else {
        // REQ-5: ldac_rtp_config sets exactly one rate bit (ldac_rtp.c:22-33) and one channel
        // bit (:37), so each test above leaves either `wanted` untouched or zero - and zero has
        // already returned false. Writing the intersection is therefore byte-identical to
        // A2DPLink.m:193 writing `wanted`, and an empty intersection can never be sent as two
        // zeroed octets. The length the caller gets back is the length actually written.
        out[0] = (uint8_t)(caps->info[0] & wanted[0]);
        out[1] = (uint8_t)(caps->info[1] & wanted[1]);
        *out_len = LDAC_MAX_CONFIG_LEN;
    }

    // why is optional (a caller that does not care about the reason passes NULL).
    if (why) *why = reason;
    return reason == A2DP_REFUSE_NONE;
}

static a2dp_codec *ldac_create(int sample_rate, int quality, int media_mtu) {
    ldac_rtp *rtp = ldac_rtp_create(sample_rate, quality, media_mtu);
    if (!rtp) return NULL;
    a2dp_codec *e = calloc(1, sizeof *e);
    if (!e) {
        ldac_rtp_free(rtp);
        return NULL;
    }
    e->impl = rtp;
    return e;
}

static int ldac_encode(a2dp_codec *e, const float *pcm, uint8_t *out, size_t out_cap) {
    if (!e || !e->impl || !pcm || !out) return -1;
    // ldac_rtp_encode has no length argument of its own (src/codec/ldac_rtp.h:30-33), so
    // the room must be checked before it writes; -1 is the value it returns for its own
    // failures (ldac_rtp.c:68,71).
    if (out_cap < (size_t)LDAC_RTP_MAX_PACKET) return -1;
    return ldac_rtp_encode(ldac_impl(e), pcm, out);
}

static void ldac_destroy(a2dp_codec *e) {
    if (!e) return;
    ldac_rtp_free(ldac_impl(e)); // NULL-safe (ldac_rtp.c:60)
    free(e);
}

static int ldac_step_quality(a2dp_codec *e, int steps) {
    if (!e || !e->impl) return -1;
    return ldac_rtp_step_quality(ldac_impl(e), steps);
}

const a2dp_codec_vtable a2dp_codec_ldac = {
    .name = "LDAC",
    .codec_type = A2DP_CODEC_VENDOR,           // avdtp.h:44
    .vendor_id = A2DP_VENDOR_SONY,             // avdtp.h:47
    .vendor_codec_id = A2DP_CODEC_LDAC,        // avdtp.h:48
    .frames_per_call = LDAC_RTP_FRAMES,        // ldac_rtp.h:21
    .min_media_mtu = LDAC_RTP_MIN_MTU,         // ldac_rtp.h:24
    .max_packet = LDAC_RTP_MAX_PACKET,         // ldac_rtp.h:28
    .max_config_len = LDAC_MAX_CONFIG_LEN,     // ldac_rtp.h:37
    .min_caps_info_len = LDAC_MAX_CONFIG_LEN,  // ldac_rtp.h:37
    // The shared matcher, assigned directly: no shim binds &a2dp_codec_ldac here, so the ids the
    // decision uses are the caller's, whatever vtable it is (plan D-9a, src/codec/a2dp_codec.c).
    .matches = a2dp_codec_match_ids,
    .select_config = ldac_select_config,
    .create = ldac_create,
    .encode = ldac_encode,
    .destroy = ldac_destroy,
    .step_quality = ldac_step_quality,
};
