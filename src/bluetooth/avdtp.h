// SPDX-License-Identifier: GPL-3.0-only
// Minimal AVDTP (Bluetooth A/V Distribution Transport Protocol) signaling for an
// A2DP source talking to one sink over an L2CAP socket.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    AVDTP_DISCOVER = 0x01,
    AVDTP_GET_CAPABILITIES = 0x02,
    AVDTP_SET_CONFIGURATION = 0x03,
    AVDTP_GET_CONFIGURATION = 0x04,
    AVDTP_RECONFIGURE = 0x05,
    AVDTP_OPEN = 0x06,
    AVDTP_START = 0x07,
    AVDTP_CLOSE = 0x08,
    AVDTP_SUSPEND = 0x09,
    AVDTP_ABORT = 0x0a,
    AVDTP_SECURITY_CONTROL = 0x0b,
    AVDTP_GET_ALL_CAPABILITIES = 0x0c,
    AVDTP_DELAY_REPORT = 0x0d,
};

enum {
    AVDTP_MSG_COMMAND = 0,
    AVDTP_MSG_GENERAL_REJECT = 1,
    AVDTP_MSG_ACCEPT = 2,
    AVDTP_MSG_REJECT = 3,
};

// Service categories inside capability / configuration payloads.
enum {
    AVDTP_CAT_MEDIA_TRANSPORT = 0x01,
    AVDTP_CAT_MEDIA_CODEC = 0x07,
    AVDTP_CAT_DELAY_REPORTING = 0x08,
};

enum {
    A2DP_CODEC_SBC = 0x00,
    A2DP_CODEC_AAC = 0x02,
    A2DP_CODEC_VENDOR = 0xff,
};

#define A2DP_VENDOR_SONY 0x0000012du
#define A2DP_CODEC_LDAC 0x00aa
#define A2DP_VENDOR_APTX 0x0000004fu
#define A2DP_CODEC_APTX 0x0001
#define A2DP_VENDOR_APTX_HD 0x000000d7u
#define A2DP_CODEC_APTX_HD 0x0024

#define AVDTP_MAX_SIGNAL 1024

typedef struct {
    uint8_t label;
    uint8_t type;
    uint8_t signal;
    const uint8_t *payload;
    size_t len;
} avdtp_msg;

typedef struct {
    uint8_t seid;
    bool in_use;
    uint8_t media_type; // 0 = audio
    bool is_sink;
} avdtp_sep;

// One media codec capability as advertised by a sink endpoint.
typedef struct {
    uint8_t codec_type; // A2DP_CODEC_*
    uint32_t vendor_id; // vendor codecs only
    uint16_t vendor_codec_id;
    uint8_t info[32]; // codec-specific bytes after the type (and vendor ids)
    size_t info_len;
    bool delay_reporting;
} a2dp_codec_caps;

// Called for commands the sink sends us while we're waiting for a response; it
// writes the response payload into resp and returns the message type to answer with.
typedef uint8_t (*avdtp_command_handler)(void *ctx, const avdtp_msg *cmd, uint8_t *resp, size_t *resp_len);

typedef struct {
    int fd;
    uint8_t next_label;
    avdtp_command_handler on_command;
    void *ctx;
    bool trace;
    // The channel is a byte stream, so one read can hold several messages; the
    // ones not consumed yet wait here.
    uint8_t rx[2 * AVDTP_MAX_SIGNAL];
    size_t rx_len;
} avdtp_signaling;

bool avdtp_parse(const uint8_t *buf, size_t n, avdtp_msg *out);

// Length of the first message in buf. AVDTP has no length field, so this follows the
// protocol's grammar for each signal and message type (see avdtp.c).
size_t avdtp_message_length(const uint8_t *buf, size_t n);

// Sends a command and blocks until its response arrives (or timeout_ms passes).
// The response payload is copied into resp, which must hold AVDTP_MAX_SIGNAL bytes.
// Returns the response message type, or -1 on I/O error / timeout.
int avdtp_request(avdtp_signaling *s, uint8_t signal, const uint8_t *payload, size_t len, uint8_t *resp,
                  size_t *resp_len, int timeout_ms);

// Waits up to timeout_ms for one incoming command and answers it. Returns false on
// I/O error (the channel is gone).
bool avdtp_service(avdtp_signaling *s, int timeout_ms);

size_t avdtp_parse_discover(const uint8_t *payload, size_t len, avdtp_sep *seps, size_t max);
bool avdtp_parse_codec(const uint8_t *caps, size_t len, a2dp_codec_caps *out);
const char *a2dp_codec_name(const a2dp_codec_caps *c);

// Inverse of avdtp_parse_codec: builds a SET_CONFIGURATION request payload (the AVDTP message
// body, without the 2-byte signal header) for one media codec category.
//
// remote_seid / local_seid are endpoint ids as they appear in an AVDTP_DISCOVER /
// avdtp_parse_discover response (avdtp.h:64-69); on the wire each is shifted left by 2 into an
// ACP/ICI octet, exactly as A2DPLink.m did inline before spec 002 T3.
// codec_type is an A2DP_CODEC_* value (avdtp.h:41-45). vendor_id is the 4-byte Bluetooth SIG
// company id and vendor_codec_id the vendor's own number; both are read little-endian back by
// avdtp_parse_codec (avdtp.c:253-255) and are only written when codec_type == A2DP_CODEC_VENDOR.
// info / info_len are the codec's own information bytes, past the vendor header - what
// a2dp_codec_caps describes after the ids (avdtp.h:71-79) and what an a2dp_codec_vtable's
// select_config produces (src/codec/a2dp_codec.h).
//
// Writes out[0..total) and returns total, the length to hand to avdtp_request:
//   2 SEIDs + 2 MEDIA_TRANSPORT (category + zero length) + 2 MEDIA_CODEC (category + length)
//   + that length, which is 2 (audio octet + codec type) + 6 (vendor header, vendor codecs only)
//   + info_len. LDAC with its 2-byte element gives 16 bytes and a category length of 10.
// Returns 0, writing nothing, when out_cap cannot hold that, when info is NULL with a non-zero
// info_len, or when the category length would not fit its single length octet. No caller can be
// handed a partial payload.
size_t avdtp_build_set_configuration(uint8_t remote_seid, uint8_t local_seid, uint8_t codec_type,
                                     uint32_t vendor_id, uint16_t vendor_codec_id, const uint8_t *info,
                                     size_t info_len, uint8_t *out, size_t out_cap);

// The same payload without the two SEID octets: one media codec CAPABILITY element, which is what an
// endpoint is asked for and what it answers with. avdtp_build_set_configuration above is this function
// with the SEIDs in front of it (spec 003 T5, plan D-G), so the two cannot disagree about the length
// octet or about the byte order of the vendor ids.
//
// Arguments and their sources are the builder's: codec_type is an A2DP_CODEC_* value (avdtp.h:41-45),
// the two ids are written little-endian and only when codec_type == A2DP_CODEC_VENDOR, and info /
// info_len are the codec's own information bytes. A non-vendor codec gets no vendor header, so its
// media codec body is 2 + info_len; for a vendor codec it is 2 + 6 + info_len.
//
// Writes out[0..total) and returns total: 2 MEDIA_TRANSPORT octets (category + zero length) + 2
// MEDIA_CODEC octets (category + length) + that length. LDAC with its 2-byte element gives 14 bytes
// and a category length of 10; aptX classic with one octet gives 13 and 9. Returns 0, writing nothing,
// when out_cap cannot hold that, when info is NULL with a non-zero info_len, or when the length would
// not fit its single length octet - the same three rules as the builder above, which calls this one.
size_t avdtp_build_local_capability(uint8_t codec_type, uint32_t vendor_id, uint16_t vendor_codec_id,
                                    const uint8_t *info, size_t info_len, uint8_t *out, size_t out_cap);

// Whether a bluetoothd L2CAP channel-open result deserves another attempt inside the
// media open's bounded window (ClassicSession.m openMediaChannelTo:psm:error:).
// Transient: 454 (refused, and transient - not macOS holding PSM 25: bluetoothd's own
// AVDTP connect took the same 454 mid-stream and OI_OK ~8 s later; docs/protocol.md:50-82,
// "What 454 is") and 1804 (no ACL to the device yet, kResultNoLink at ClassicSession.m:29).
// Success (0) and every other result are terminal. Pure policy in C so a test binary can
// pin it (tests/test_channel_retry.c) - no test binary links Obj-C.
bool avdtp_channel_open_retryable(int64_t result);
