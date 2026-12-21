// SPDX-License-Identifier: GPL-3.0-only
#include "ldac_rtp.h"

#include <stdlib.h>
#include <string.h>

#include "ldacBT.h"
// Undocumented intermediate EQMIDs (Q0 = 492 kbps, Q1 = 396 kbps) from libldac internal table.
#include "../../third_party/libldac/src/ldacBT_ex.h"
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "../../third_party/libldac/src/ldacBT_internal.h"
#pragma clang diagnostic pop

#define RTP_HEADER 12
#define LDAC_MEDIA_HEADER 1
#define RTP_PAYLOAD_TYPE 96
#define LDAC_EXP_798_FRMLEN_TX 266
#define LDAC_EXP_798_NFRM 2

enum { LDAC_TIER_MAX = 4 }; // 0=HQ, 1=SQ, 2=Q0, 3=Q1, 4=MQ

struct ldac_rtp {
    HANDLE_LDAC_BT h;
    uint16_t seq;
    uint32_t timestamp;
    uint32_t pending_frames; // PCM frames encoded since the last emitted packet
    int sample_rate;
    int current_tier;        // 0..4 (libldac active/requested tier)
    int target_tier;         // 0..4 (desired tier; applied when pending_frames == 0)
    bool experimental_fixed; // true for non-standard fixed frame sizes (no EQMID stepping)
};

bool ldac_rtp_config(int sample_rate, uint8_t out[2]) {
    switch (sample_rate) {
    case 44100:
        out[0] = LDACBT_SAMPLING_FREQ_044100;
        break;
    case 48000:
        out[0] = LDACBT_SAMPLING_FREQ_048000;
        break;
    case 88200:
        out[0] = LDACBT_SAMPLING_FREQ_088200;
        break;
    case 96000:
        out[0] = LDACBT_SAMPLING_FREQ_096000;
        break;
    default:
        return false;
    }
    out[1] = LDACBT_CHANNEL_MODE_STEREO;
    // Measurement gate, off by default. libldac's internal channel constants are STEREO=0x01,
    // DUAL=0x02, MONO=0x04, and we write that value straight into the A2DP capability octet. If
    // the A2DP LDAC convention numbers them the other way (0x01 mono, 0x02 stereo), we announce
    // mono while encoding stereo -- which would explain a sink playing one side only.
    // BTBRIDGE_LDAC_CHANNEL_OCTET=<n> overrides the octet so the question can be settled on air.
    const char *octet = getenv("BTBRIDGE_LDAC_CHANNEL_OCTET");
    if (octet) out[1] = (uint8_t)strtoul(octet, NULL, 0);
    return true;
}

ldac_rtp *ldac_rtp_create(int sample_rate, int quality, int media_mtu) {
    uint8_t cfg[2];
    if (!ldac_rtp_config(sample_rate, cfg) || media_mtu < LDAC_RTP_MIN_MTU) return NULL;
    ldac_rtp *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->h = ldacBT_get_handle();
    static const int eqmids[] = {LDACBT_EQMID_HQ, LDACBT_EQMID_SQ, LDACBT_EQMID_MQ};
    static const int init_tiers[] = {0, 1, 4}; // 0=HQ, 1=SQ, 2=MQ -> tiers 0, 1, 4
    bool exp798 = (quality == LDAC_RTP_QUALITY_EXP_798);
    int q = (quality < 0 || quality > 2) ? (exp798 ? 1 : 0) : quality;
    int eqmid = eqmids[q];
    if (!e->h || ldacBT_init_handle_encode(e->h, media_mtu, eqmid, LDACBT_CHANNEL_MODE_STEREO, LDACBT_SMPL_FMT_F32,
                                           sample_rate) != 0) {
        ldac_rtp_free(e);
        return NULL;
    }
    if (exp798) {
        // Experimental intermediate bitrate (~798 kbps at 48/96 kHz, 2 frames x 266 B = 545 B RTP,
        // 187.5 pkt/s). Uses the same 12-subband ldaclib setting as SQ 660 kbps but bypasses
        // libldac's fixed 2-DH5 EQMID table to stay well below HQ 990's byte-rate ceiling.
        HANDLE_LDAC_BT h = e->h;
        int frmlen = LDAC_EXP_798_FRMLEN_TX - LDACBT_FRMHDRBYTES;
        int fl_per_ch = LDAC_EXP_798_FRMLEN_TX / 2;
        int nb = 0, gm = 0, gq_l = 0, gq_h = 0, go_l = 0, go_h = 0, abc = 0;
        if (LDAC_FAILED(ldaclib_get_encode_setting(fl_per_ch, h->sfid, &nb, &gm, &gq_l, &gq_h, &go_l, &go_h, &abc)) ||
            LDAC_FAILED(ldaclib_set_encode_info(h->hLDAC, nb, gm, gq_l, gq_h, go_l, go_h, abc)) ||
            LDAC_FAILED(ldaclib_set_encode_frame_length(h->hLDAC, frmlen))) {
            ldac_rtp_free(e);
            return NULL;
        }
        h->tx.tx_size = LDAC_EXP_798_NFRM * LDAC_EXP_798_FRMLEN_TX;
        h->frmlen = frmlen;
        h->frmlen_tx = LDAC_EXP_798_FRMLEN_TX;
        h->tx.nfrm_in_pkt = LDAC_EXP_798_NFRM;
        h->tgt_nfrm_in_pkt = LDAC_EXP_798_NFRM;
        h->tgt_frmlen = frmlen;
        h->bitrate = (LDAC_EXP_798_FRMLEN_TX * 8 * sample_rate) / LDAC_RTP_FRAMES;
        e->experimental_fixed = true;
    }
    e->sample_rate = sample_rate;
    e->current_tier = init_tiers[q];
    e->target_tier = init_tiers[q];
    e->seq = (uint16_t)arc4random();
    e->timestamp = arc4random();
    return e;
}

void ldac_rtp_free(ldac_rtp *e) {
    if (!e) return;
    if (e->h) ldacBT_free_handle(e->h);
    free(e);
}

// Nominal bitrates in kbps per tier (HQ, SQ, Q0, Q1, MQ).
// Sources: third_party/libldac/inc/ldacBT.h:143-145, third_party/libldac/src/ldacBT_internal.c:30-35.
static int ldac_tier_kbps(int sample_rate, int tier) {
    static const int kKbps48[5] = {990, 660, 492, 396, 330};
    static const int kKbps44[5] = {909, 606, 452, 363, 303};
    if (tier < 0 || tier > LDAC_TIER_MAX) return -1;
    if (sample_rate == 44100 || sample_rate == 88200) return kKbps44[tier];
    if (sample_rate == 48000 || sample_rate == 96000) return kKbps48[tier];
    return -1;
}

static int apply_target_tier(ldac_rtp *e) {
    // Tier-to-EQMID table matching third_party/libldac/src/ldacBT_internal.c:29-35.
    static const int kTierEqmid[5] = {
        LDACBT_EQMID_HQ, LDACBT_EQMID_SQ, LDACBT_EQMID_Q0, LDACBT_EQMID_Q1, LDACBT_EQMID_MQ,
    };
    while (e->current_tier != e->target_tier) {
        int step = (e->target_tier < e->current_tier) ? -1 : 1;
        int priority = (step < 0) ? LDACBT_EQMID_INC_QUALITY : LDACBT_EQMID_INC_CONNECTION;
        int next_tier = e->current_tier + step;
        if (ldacBT_alter_eqmid_priority(e->h, priority) != 0) {
            e->target_tier = e->current_tier;
            return -1;
        }
        if (ldacBT_get_eqmid(e->h) != kTierEqmid[next_tier]) {
            e->target_tier = e->current_tier;
            return -1;
        }
        e->current_tier = next_tier;
    }
    return 0;
}

int ldac_rtp_step_quality(ldac_rtp *e, int steps) {
    if (!e || !e->h || e->experimental_fixed) return -1;
    int desired;
    if (steps > LDAC_TIER_MAX) {
        desired = 0;
    } else if (steps < -LDAC_TIER_MAX) {
        desired = LDAC_TIER_MAX;
    } else {
        desired = e->target_tier - steps;
        if (desired < 0) desired = 0;
        if (desired > LDAC_TIER_MAX) desired = LDAC_TIER_MAX;
    }
    e->target_tier = desired;
    if (e->pending_frames == 0 && e->current_tier != e->target_tier) {
        if (apply_target_tier(e) != 0) return -1;
    }
    return ldac_tier_kbps(e->sample_rate, e->target_tier);
}

int ldac_rtp_encode(ldac_rtp *e, const float *pcm, uint8_t *out) {
    if (!e || !e->h || !pcm || !out) return -1;
    uint8_t *stream = out + RTP_HEADER + LDAC_MEDIA_HEADER;
    int used = 0, written = 0, frames = 0;
    if (ldacBT_encode(e->h, (void *)pcm, &used, stream, &written, &frames) != 0 || used <= 0) return -1;
    e->pending_frames += LDAC_RTP_FRAMES;
    if (written <= 0) return 0;
    if (written > LDAC_RTP_MAX_PACKET - RTP_HEADER - LDAC_MEDIA_HEADER) return -1; // can't happen per libldac

    // Packet boundary (written > 0): libldac just flushed ptfbuf, so ptfbuf->nfrm_in == 0 and
    // altering the EQMID here takes ldacBT_api.c:431-434's immediate-update branch. FLASH is
    // unreachable at this point by arithmetic, not by convention: every ladder step fits whole
    // frames into the buffer (ldacBT_api.c:232, nfrm_in_pkt = tx_size / frmlen_tx) with
    // n * frmlen_tx <= 660 < tx_size = 661, so the packet that triggers the flush always ends
    // with nfrm_in == 0 (ldacBT_api.c:605-621) -- the FLASH branches (ldacBT_api.c:435-461 and
    // :478-495) only guard a partially filled packet, which never survives this boundary.
    // Applied BEFORE the header write and the seq/timestamp/pending_frames bump so a -1 here
    // cannot discard a packet that was already stamped as emitted.
    if (e->current_tier != e->target_tier) {
        if (apply_target_tier(e) != 0) return -1;
    }
    out[0] = 0x80; // RTP version 2
    out[1] = RTP_PAYLOAD_TYPE;
    out[2] = (uint8_t)(e->seq >> 8);
    out[3] = (uint8_t)e->seq;
    out[4] = (uint8_t)(e->timestamp >> 24);
    out[5] = (uint8_t)(e->timestamp >> 16);
    out[6] = (uint8_t)(e->timestamp >> 8);
    out[7] = (uint8_t)e->timestamp;
    memset(out + 8, 0, 3);
    out[11] = 1; // SSRC
    out[RTP_HEADER] = (uint8_t)(frames & 0x0f);
    e->seq++;
    e->timestamp += e->pending_frames;
    e->pending_frames = 0;
    return RTP_HEADER + LDAC_MEDIA_HEADER + written;
}
