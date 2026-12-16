// SPDX-License-Identifier: GPL-3.0-only
// Pure-C AVCTP (1.4) / AVRCP (1.6) absolute volume protocol framing, PDUs,
// restore planning, echo guard, and L2CAP PSM 0x0017 channel handshake.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Public Bluetooth SIG AVRCP 1.6 / AVCTP 1.4 constants.
#define AVRCP_PROFILE_ID 0x110eu      // Assigned Numbers: AV Remote Control UUID 0x110E
#define AVRCP_COMPANY_ID 0x001958u    // AVRCP 1.6 §4.5: Bluetooth SIG Company ID
#define AVRCP_SUBUNIT_PANEL 0x48u     // AV/C Panel subunit type (9 << 3) | subunit id 0
#define AVRCP_MAX_FRAME 512u          // AVRCP 1.6 §4.5: AV/C frame limit (512 octets)
#define AVRCP_ECHO_WINDOW_MS 400ULL
#define AVRCP_ECHO_SLOTS 8u

// AV/C ctype and response codes (AVRCP 1.6 §4.5, AV/C Digital Interface 4.2).
enum {
    AVRCP_CTYPE_CONTROL = 0x00,
    AVRCP_CTYPE_STATUS = 0x01,
    AVRCP_CTYPE_NOTIFY = 0x03,
    AVRCP_RSP_NOT_IMPLEMENTED = 0x08,
    AVRCP_RSP_ACCEPTED = 0x09,
    AVRCP_RSP_REJECTED = 0x0a,
    AVRCP_RSP_IMPLEMENTED = 0x0c,
    AVRCP_RSP_CHANGED = 0x0d,
    AVRCP_RSP_INTERIM = 0x0f,
};

// AV/C opcodes (AV/C Panel Subunit / AVRCP 1.6 §4.5).
enum {
    AVRCP_OP_VENDOR_DEPENDENT = 0x00,
    AVRCP_OP_PASS_THROUGH = 0x7c,
};

// AVRCP Vendor Dependent PDU IDs (AVRCP 1.6 Table 4.5).
enum {
    AVRCP_PDU_GET_CAPABILITIES = 0x10,
    AVRCP_PDU_REGISTER_NOTIFICATION = 0x31,
    AVRCP_PDU_SET_ABSOLUTE_VOLUME = 0x50,
};

// AVRCP capability and event IDs (AVRCP 1.6 §6.4.1, §6.7.2).
enum {
    AVRCP_CAP_COMPANY_ID = 0x02,
    AVRCP_CAP_EVENTS_SUPPORTED = 0x03,
    AVRCP_EVENT_VOLUME_CHANGED = 0x0d,
};

// AVRCP status/error codes (AVRCP 1.6 §6.15.3).
enum {
    AVRCP_ERR_INVALID_COMMAND = 0x00,
    AVRCP_ERR_INVALID_PARAMETER = 0x01,
};

typedef enum {
    AVRCP_FRAME_OK = 0,
    AVRCP_FRAME_INCOMPLETE = 1,
    AVRCP_FRAME_INVALID = -1,
} avrcp_frame_status;

typedef enum {
    AVRCP_OFF_NONE = 0,
    AVRCP_OFF_IDLE = 1,
    AVRCP_OFF_PSM17_OPEN = 2,
    AVRCP_OFF_NO_VOL_EVENT = 3,
    AVRCP_OFF_TIMEOUT = 4,
    AVRCP_OFF_REJECTED = 5,
    AVRCP_OFF_CLOSED = 6,
} avrcp_off_reason;

typedef struct {
    uint8_t tx_label;
    bool is_response;
    bool ipid;
    uint16_t profile_id;
    uint8_t ctype_or_rsp;
    uint8_t subunit;
    uint8_t opcode;
    uint32_t company_id;
    uint8_t pdu_id;
    uint8_t packet_type;
    const uint8_t *params;
    size_t params_len;
    uint8_t op_id;
    const uint8_t *op_data;
    size_t op_data_len;
} avrcp_msg;

typedef struct {
    bool write_vol;
    float vol;
    bool write_mute;
    bool mute;
    bool mute_first;
} avrcp_restore_plan;

typedef struct {
    bool active;
    uint8_t sent_vol;
    uint8_t accepted_vol;
    bool has_accepted;
    uint64_t expires_ms;
} avrcp_echo_slot;

typedef struct {
    bool initialized;
    uint8_t current_vol;
    uint8_t last_mac_vol;
    avrcp_echo_slot slots[AVRCP_ECHO_SLOTS];
    size_t next_slot;
} avrcp_vol_guard;

typedef struct {
    int fd;
    uint8_t next_tx_label;
    uint8_t rx[2 * AVRCP_MAX_FRAME];
    size_t rx_len;
    bool trace;
} avrcp_channel;

typedef void (*avrcp_frame_cb)(void *ctx, const avrcp_msg *msg, const uint8_t *raw, size_t len);

// Framing and parsing.
avrcp_frame_status avrcp_next_frame(const uint8_t *buf, size_t n, size_t *frame_len);
bool avrcp_parse(const uint8_t *frame, size_t len, avrcp_msg *out);

// PDU builders, parsers, and automatic sink-command replies.
size_t avrcp_build_get_capabilities(uint8_t tx_label, uint8_t cap_id, uint8_t *out, size_t out_cap);
size_t avrcp_build_register_notification(uint8_t tx_label, uint8_t event_id, uint32_t interval,
                                         uint8_t *out, size_t out_cap);
size_t avrcp_build_set_absolute_volume(uint8_t tx_label, uint8_t vol, uint8_t *out, size_t out_cap);
size_t avrcp_build_ipid_response(uint8_t tx_label, uint16_t profile_id, uint8_t *out, size_t out_cap);
bool avrcp_parse_get_capabilities_rsp(const avrcp_msg *msg, uint8_t *cap_id, const uint8_t **items, size_t *count);
bool avrcp_has_event(const uint8_t *events, size_t count, uint8_t event_id);
bool avrcp_parse_volume_notification(const avrcp_msg *msg, uint8_t *out_rsp, uint8_t *out_vol);
bool avrcp_parse_set_volume_rsp(const avrcp_msg *msg, bool *out_accepted, uint8_t *out_vol);
size_t avrcp_build_command_reply(const avrcp_msg *cmd, uint8_t *out, size_t out_cap);
const char *avrcp_passthrough_op_name(uint8_t op_id);

// Volume conversion, restore plan, and anti-echo guard.
uint8_t avrcp_volume_from_scalar(float scalar, bool muted);
float avrcp_volume_to_scalar(uint8_t vol);
avrcp_restore_plan avrcp_plan_restore(bool has_vol, float vol, bool has_mute, bool mute);
void avrcp_guard_init(avrcp_vol_guard *g, uint8_t initial_hs_vol, uint8_t initial_mac_vol);
void avrcp_guard_set_mac_baseline(avrcp_vol_guard *g, uint8_t actual_mac_vol);
bool avrcp_guard_on_mac_volume(avrcp_vol_guard *g, uint8_t mac_vol, uint64_t now_ms, uint8_t *out_send_vol);
void avrcp_guard_on_set_response(avrcp_vol_guard *g, bool accepted, uint8_t rsp_vol);
bool avrcp_guard_on_changed(avrcp_vol_guard *g, uint8_t hs_vol, uint64_t now_ms, uint8_t *out_apply_vol);

// Channel I/O and handshake.
void avrcp_channel_init(avrcp_channel *ch, int fd);
uint8_t avrcp_alloc_tx_label(avrcp_channel *ch);
bool avrcp_send_frame(avrcp_channel *ch, const uint8_t *frame, size_t len);
int avrcp_rx_push(avrcp_channel *ch, const uint8_t *data, size_t len, avrcp_frame_cb cb, void *ctx);
int avrcp_read_frames(avrcp_channel *ch, avrcp_frame_cb cb, void *ctx);
bool avrcp_handshake(avrcp_channel *ch, int timeout_ms, uint8_t *out_vol, avrcp_off_reason *out_reason);
