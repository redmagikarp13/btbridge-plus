// SPDX-License-Identifier: GPL-3.0-only
// LDAC encoder + A2DP media packetizer: PCM in, RTP packets ready for the AVDTP
// media channel out.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct ldac_rtp ldac_rtp;

// Quality: 0 = HQ (990/909 kbps), 1 = SQ (660/606), 2 = MQ (330/303),
// 4 = LDAC_RTP_QUALITY_EXP_798 (experimental 266 B x 2 frames = 545 B RTP, 798 kbps at 48/96 kHz).
// (3 is reserved by BridgeEngine for BRIDGE_QUALITY_AUTO.)
// sample_rate: 44100, 48000, 88200 or 96000. Input is interleaved stereo float32.
// Returns NULL for an unsupported rate, an MTU below LDAC_RTP_MIN_MTU, or if libldac
// can't be initialised.
#define LDAC_RTP_QUALITY_EXP_798 4

ldac_rtp *ldac_rtp_create(int sample_rate, int quality, int media_mtu);
void ldac_rtp_free(ldac_rtp *e);

// Number of frames (samples per channel) ldac_rtp_encode consumes per call.
#define LDAC_RTP_FRAMES 128

// Smallest media MTU libldac accepts (its 2-DH5 packet size).
#define LDAC_RTP_MIN_MTU 679

// Largest packet ldac_rtp_encode produces: RTP + LDAC headers + libldac's maximum
// transport-frame payload. Output buffers must hold this much.
#define LDAC_RTP_MAX_PACKET (12 + 1 + LDAC_RTP_MIN_MTU)

// Encodes exactly LDAC_RTP_FRAMES frames. When a packet is complete it is written to
// out (which must hold LDAC_RTP_MAX_PACKET bytes) and its length returned; otherwise 0.
// Returns -1 on encoder failure.
int ldac_rtp_encode(ldac_rtp *e, const float *pcm, uint8_t *out);

// LDAC codec-information bytes for SET_CONFIGURATION (sample rate + stereo).
// Returns false for a sample rate LDAC doesn't have.
bool ldac_rtp_config(int sample_rate, uint8_t out[2]);

// Five-step quality ladder (0=HQ, 1=SQ, 2=Q0, 3=Q1, 4=MQ) aligned to packet boundaries.
// steps > 0 raises quality, steps < 0 lowers quality, steps == 0 queries the target's nominal
// bitrate without changing the target. A query is not side-effect-free: an already-requested
// step that was deferred mid-packet may be materialized by the query itself when the call lands
// on a packet boundary (pending_frames == 0). The return value is the TARGET's kbps, including
// while a step is still deferred (the packet in flight was produced on the old tier) -- callers
// such as the UI read the requested end state, not the in-flight one. Defers libldac updates
// while a packet is in flight (pending_frames != 0) to avoid LDACBT_ALTER_OP__FLASH.
// Returns nominal kbps > 0, or -1 on error.
int ldac_rtp_step_quality(ldac_rtp *e, int steps);
