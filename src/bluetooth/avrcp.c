// SPDX-License-Identifier: GPL-3.0-only
#include "avrcp.h"

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static void trace_frame(const avrcp_channel *ch, const char *dir, const uint8_t *b, size_t n) {
    if (!ch || !ch->trace) return;
    fprintf(stderr, "avrcp %s", dir);
    for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", b[i]);
    fprintf(stderr, "\n");
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static size_t build_vendor_frame(uint8_t tx_label, bool is_response, uint8_t ctype_or_rsp,
                                 uint8_t subunit, uint8_t pdu_id, const uint8_t *params,
                                 size_t params_len, uint8_t *out, size_t out_cap) {
    if (!out || params_len > AVRCP_MAX_FRAME - 13u) return 0;
    size_t total = 13u + params_len;
    if (out_cap < total) return 0;
    if (params_len > 0 && !params) return 0;

    out[0] = (uint8_t)(((tx_label & 0x0fu) << 4) | (is_response ? 0x02u : 0x00u));
    out[1] = (uint8_t)(AVRCP_PROFILE_ID >> 8);
    out[2] = (uint8_t)(AVRCP_PROFILE_ID & 0xffu);
    out[3] = ctype_or_rsp;
    out[4] = subunit;
    out[5] = AVRCP_OP_VENDOR_DEPENDENT;
    out[6] = (uint8_t)((AVRCP_COMPANY_ID >> 16) & 0xffu);
    out[7] = (uint8_t)((AVRCP_COMPANY_ID >> 8) & 0xffu);
    out[8] = (uint8_t)(AVRCP_COMPANY_ID & 0xffu);
    out[9] = pdu_id;
    out[10] = 0x00u; // Single AVRCP packet
    out[11] = (uint8_t)((params_len >> 8) & 0xffu);
    out[12] = (uint8_t)(params_len & 0xffu);
    if (params_len > 0) memcpy(out + 13, params, params_len);
    return total;
}

avrcp_frame_status avrcp_next_frame(const uint8_t *buf, size_t n, size_t *frame_len) {
    if (frame_len) *frame_len = 0;
    if (!buf || !frame_len) return AVRCP_FRAME_INVALID;
    if (n == 0) return AVRCP_FRAME_INCOMPLETE;

    uint8_t pkt_type = (buf[0] >> 2) & 0x03u;
    uint8_t cr = (buf[0] >> 1) & 0x01u;
    uint8_t ipid = buf[0] & 0x01u;
    if (pkt_type != 0u || (!cr && ipid)) return AVRCP_FRAME_INVALID;

    if (n < 3) return AVRCP_FRAME_INCOMPLETE;
    uint16_t pid = ((uint16_t)buf[1] << 8) | buf[2];

    if (cr && ipid) {
        *frame_len = 3;
        return AVRCP_FRAME_OK;
    }

    if (pid != AVRCP_PROFILE_ID) {
        if (!cr) {
            if (n > AVRCP_MAX_FRAME) return AVRCP_FRAME_INVALID;
            *frame_len = n;
            return AVRCP_FRAME_OK;
        }
        return AVRCP_FRAME_INVALID;
    }

    if (n < 6) return AVRCP_FRAME_INCOMPLETE;
    uint8_t opcode = buf[5];

    if (opcode == AVRCP_OP_VENDOR_DEPENDENT) {
        if (n >= 9) {
            uint32_t cid = ((uint32_t)buf[6] << 16) | ((uint32_t)buf[7] << 8) | buf[8];
            if (cid != AVRCP_COMPANY_ID) return AVRCP_FRAME_INVALID;
        }
        if (n < 13) return AVRCP_FRAME_INCOMPLETE;
        if (buf[10] != 0x00u) return AVRCP_FRAME_INVALID;
        size_t param_len = ((size_t)buf[11] << 8) | buf[12];
        size_t total = 13u + param_len;
        if (total > AVRCP_MAX_FRAME) return AVRCP_FRAME_INVALID;
        if (n < total) return AVRCP_FRAME_INCOMPLETE;
        *frame_len = total;
        return AVRCP_FRAME_OK;
    }

    if (opcode == AVRCP_OP_PASS_THROUGH) {
        if (n < 8) return AVRCP_FRAME_INCOMPLETE;
        size_t total = 8u + (size_t)buf[7];
        if (total > AVRCP_MAX_FRAME) return AVRCP_FRAME_INVALID;
        if (n < total) return AVRCP_FRAME_INCOMPLETE;
        *frame_len = total;
        return AVRCP_FRAME_OK;
    }

    return AVRCP_FRAME_INVALID;
}

bool avrcp_parse(const uint8_t *frame, size_t len, avrcp_msg *out) {
    if (!out) return false;
    size_t flen = 0;
    if (avrcp_next_frame(frame, len, &flen) != AVRCP_FRAME_OK || flen != len) return false;

    memset(out, 0, sizeof(*out));
    out->tx_label = (frame[0] >> 4) & 0x0fu;
    out->is_response = ((frame[0] >> 1) & 0x01u) != 0u;
    out->ipid = (frame[0] & 0x01u) != 0u;
    out->profile_id = ((uint16_t)frame[1] << 8) | frame[2];

    if ((out->is_response && out->ipid) || out->profile_id != AVRCP_PROFILE_ID) {
        return true;
    }

    out->ctype_or_rsp = frame[3] & 0x0fu;
    out->subunit = frame[4];
    out->opcode = frame[5];

    if (out->opcode == AVRCP_OP_VENDOR_DEPENDENT) {
        out->company_id = ((uint32_t)frame[6] << 16) | ((uint32_t)frame[7] << 8) | frame[8];
        out->pdu_id = frame[9];
        out->packet_type = frame[10] & 0x03u;
        out->params_len = ((size_t)frame[11] << 8) | frame[12];
        out->params = frame + 13;
    } else if (out->opcode == AVRCP_OP_PASS_THROUGH) {
        out->op_id = frame[6];
        out->op_data_len = frame[7];
        out->op_data = frame + 8;
    }

    return true;
}

size_t avrcp_build_get_capabilities(uint8_t tx_label, uint8_t cap_id, uint8_t *out, size_t out_cap) {
    uint8_t params[1] = {cap_id};
    return build_vendor_frame(tx_label, false, AVRCP_CTYPE_STATUS, AVRCP_SUBUNIT_PANEL,
                              AVRCP_PDU_GET_CAPABILITIES, params, sizeof(params), out, out_cap);
}

size_t avrcp_build_register_notification(uint8_t tx_label, uint8_t event_id, uint32_t interval,
                                         uint8_t *out, size_t out_cap) {
    uint8_t params[5] = {
        event_id,
        (uint8_t)((interval >> 24) & 0xffu),
        (uint8_t)((interval >> 16) & 0xffu),
        (uint8_t)((interval >> 8) & 0xffu),
        (uint8_t)(interval & 0xffu),
    };
    return build_vendor_frame(tx_label, false, AVRCP_CTYPE_NOTIFY, AVRCP_SUBUNIT_PANEL,
                              AVRCP_PDU_REGISTER_NOTIFICATION, params, sizeof(params), out, out_cap);
}

size_t avrcp_build_set_absolute_volume(uint8_t tx_label, uint8_t vol, uint8_t *out, size_t out_cap) {
    uint8_t params[1] = {vol & 0x7fu};
    return build_vendor_frame(tx_label, false, AVRCP_CTYPE_CONTROL, AVRCP_SUBUNIT_PANEL,
                              AVRCP_PDU_SET_ABSOLUTE_VOLUME, params, sizeof(params), out, out_cap);
}

size_t avrcp_build_ipid_response(uint8_t tx_label, uint16_t profile_id, uint8_t *out, size_t out_cap) {
    if (!out || out_cap < 3u) return 0;
    out[0] = (uint8_t)(((tx_label & 0x0fu) << 4) | 0x03u); // CR=1, IPID=1
    out[1] = (uint8_t)(profile_id >> 8);
    out[2] = (uint8_t)(profile_id & 0xffu);
    return 3u;
}

bool avrcp_parse_get_capabilities_rsp(const avrcp_msg *msg, uint8_t *cap_id, const uint8_t **items, size_t *count) {
    if (!msg || !msg->is_response || msg->ipid || msg->profile_id != AVRCP_PROFILE_ID) return false;
    if (msg->opcode != AVRCP_OP_VENDOR_DEPENDENT || msg->pdu_id != AVRCP_PDU_GET_CAPABILITIES) return false;
    if (msg->ctype_or_rsp != AVRCP_RSP_IMPLEMENTED) return false;
    if (!msg->params || msg->params_len < 2u) return false;

    uint8_t cid = msg->params[0];
    size_t cnt = msg->params[1];
    size_t item_bytes = 0;
    if (cid == AVRCP_CAP_EVENTS_SUPPORTED) {
        item_bytes = 1u;
    } else if (cid == AVRCP_CAP_COMPANY_ID) {
        item_bytes = 3u;
    } else {
        return false;
    }

    if (msg->params_len < 2u + cnt * item_bytes) return false;

    if (cap_id) *cap_id = cid;
    if (items) *items = msg->params + 2;
    if (count) *count = cnt;
    return true;
}

bool avrcp_has_event(const uint8_t *events, size_t count, uint8_t event_id) {
    if (!events || count == 0u) return false;
    for (size_t i = 0; i < count; i++) {
        if (events[i] == event_id) return true;
    }
    return false;
}

bool avrcp_parse_volume_notification(const avrcp_msg *msg, uint8_t *out_rsp, uint8_t *out_vol) {
    if (!msg || !msg->is_response || msg->ipid || msg->profile_id != AVRCP_PROFILE_ID) return false;
    if (msg->opcode != AVRCP_OP_VENDOR_DEPENDENT || msg->pdu_id != AVRCP_PDU_REGISTER_NOTIFICATION) return false;
    if (msg->ctype_or_rsp != AVRCP_RSP_INTERIM && msg->ctype_or_rsp != AVRCP_RSP_CHANGED) return false;
    if (!msg->params || msg->params_len < 2u) return false;
    if (msg->params[0] != AVRCP_EVENT_VOLUME_CHANGED) return false;

    if (out_rsp) *out_rsp = msg->ctype_or_rsp;
    if (out_vol) *out_vol = msg->params[1] & 0x7fu;
    return true;
}

bool avrcp_parse_set_volume_rsp(const avrcp_msg *msg, bool *out_accepted, uint8_t *out_vol) {
    if (!msg || !msg->is_response || msg->ipid || msg->profile_id != AVRCP_PROFILE_ID) return false;
    if (msg->opcode != AVRCP_OP_VENDOR_DEPENDENT || msg->pdu_id != AVRCP_PDU_SET_ABSOLUTE_VOLUME) return false;

    if (msg->ctype_or_rsp == AVRCP_RSP_ACCEPTED) {
        if (!msg->params || msg->params_len < 1u) return false;
        if (out_accepted) *out_accepted = true;
        if (out_vol) *out_vol = msg->params[0] & 0x7fu;
        return true;
    }

    if (msg->ctype_or_rsp == AVRCP_RSP_REJECTED || msg->ctype_or_rsp == AVRCP_RSP_NOT_IMPLEMENTED) {
        if (out_accepted) *out_accepted = false;
        if (out_vol) *out_vol = 0;
        return true;
    }

    return false;
}

size_t avrcp_build_command_reply(const avrcp_msg *cmd, uint8_t *out, size_t out_cap) {
    if (!cmd || !out || cmd->is_response) return 0;

    if (cmd->profile_id != AVRCP_PROFILE_ID) {
        return avrcp_build_ipid_response(cmd->tx_label, cmd->profile_id, out, out_cap);
    }

    if (cmd->opcode == AVRCP_OP_PASS_THROUGH) {
        if (cmd->op_data_len > 255u || cmd->op_data_len > AVRCP_MAX_FRAME - 8u) return 0;
        size_t total = 8u + cmd->op_data_len;
        if (out_cap < total) return 0;
        if (cmd->op_data_len > 0u && !cmd->op_data) return 0;

        out[0] = (uint8_t)(((cmd->tx_label & 0x0fu) << 4) | 0x02u);
        out[1] = (uint8_t)(AVRCP_PROFILE_ID >> 8);
        out[2] = (uint8_t)(AVRCP_PROFILE_ID & 0xffu);
        out[3] = AVRCP_RSP_NOT_IMPLEMENTED;
        out[4] = cmd->subunit;
        out[5] = AVRCP_OP_PASS_THROUGH;
        out[6] = cmd->op_id;
        out[7] = (uint8_t)cmd->op_data_len;
        if (cmd->op_data_len > 0u) memcpy(out + 8, cmd->op_data, cmd->op_data_len);
        return total;
    }

    if (cmd->opcode == AVRCP_OP_VENDOR_DEPENDENT) {
        if (cmd->pdu_id == AVRCP_PDU_GET_CAPABILITIES) {
            if (cmd->params_len >= 1u && cmd->params && cmd->params[0] == AVRCP_CAP_EVENTS_SUPPORTED) {
                const uint8_t params[2] = {AVRCP_CAP_EVENTS_SUPPORTED, 0x00u};
                return build_vendor_frame(cmd->tx_label, true, AVRCP_RSP_IMPLEMENTED, cmd->subunit,
                                          AVRCP_PDU_GET_CAPABILITIES, params, sizeof(params), out, out_cap);
            }
            if (cmd->params_len >= 1u && cmd->params && cmd->params[0] == AVRCP_CAP_COMPANY_ID) {
                const uint8_t params[5] = {
                    AVRCP_CAP_COMPANY_ID,
                    0x01u,
                    (uint8_t)((AVRCP_COMPANY_ID >> 16) & 0xffu),
                    (uint8_t)((AVRCP_COMPANY_ID >> 8) & 0xffu),
                    (uint8_t)(AVRCP_COMPANY_ID & 0xffu),
                };
                return build_vendor_frame(cmd->tx_label, true, AVRCP_RSP_IMPLEMENTED, cmd->subunit,
                                          AVRCP_PDU_GET_CAPABILITIES, params, sizeof(params), out, out_cap);
            }
            const uint8_t err_params[1] = {AVRCP_ERR_INVALID_PARAMETER};
            return build_vendor_frame(cmd->tx_label, true, AVRCP_RSP_REJECTED, cmd->subunit,
                                      AVRCP_PDU_GET_CAPABILITIES, err_params, sizeof(err_params), out, out_cap);
        }

        return build_vendor_frame(cmd->tx_label, true, AVRCP_RSP_NOT_IMPLEMENTED, cmd->subunit,
                                  cmd->pdu_id, NULL, 0u, out, out_cap);
    }

    return 0;
}

const char *avrcp_passthrough_op_name(uint8_t op_id) {
    switch (op_id & 0x7fu) {
    case 0x41: return "VolUp";
    case 0x42: return "VolDown";
    case 0x44: return "Play";
    case 0x45: return "Stop";
    case 0x46: return "Pause";
    case 0x48: return "Rewind";
    case 0x49: return "FastForward";
    case 0x4b: return "Forward";
    case 0x4c: return "Backward";
    default: return "Unknown";
    }
}

uint8_t avrcp_volume_from_scalar(float scalar, bool muted) {
    if (muted || !isfinite(scalar) || scalar <= 0.0f) return 0u;
    if (scalar >= 1.0f) return 127u;
    return (uint8_t)lroundf(scalar * 127.0f);
}

float avrcp_volume_to_scalar(uint8_t vol) {
    return (float)(vol & 0x7fu) / 127.0f;
}

avrcp_restore_plan avrcp_plan_restore(bool has_vol, float vol, bool has_mute, bool mute) {
    avrcp_restore_plan plan = {0};
    if (has_vol && isfinite(vol)) {
        if (vol < 0.0f) vol = 0.0f;
        else if (vol > 1.0f) vol = 1.0f;
        plan.write_vol = true;
        plan.vol = vol;
    }
    if (has_mute) {
        plan.write_mute = true;
        plan.mute = mute;
    }
    plan.mute_first = (has_mute && mute);
    return plan;
}

void avrcp_guard_init(avrcp_vol_guard *g, uint8_t initial_hs_vol, uint8_t initial_mac_vol) {
    if (!g) return;
    memset(g, 0, sizeof(*g));
    g->initialized = true;
    g->current_vol = initial_hs_vol & 0x7fu;
    g->last_mac_vol = initial_mac_vol & 0x7fu;
}

void avrcp_guard_set_mac_baseline(avrcp_vol_guard *g, uint8_t actual_mac_vol) {
    if (!g || !g->initialized) return;
    g->last_mac_vol = actual_mac_vol & 0x7fu;
}

bool avrcp_guard_on_mac_volume(avrcp_vol_guard *g, uint8_t mac_vol, uint64_t now_ms, uint8_t *out_send_vol) {
    if (!g || !g->initialized) return false;
    mac_vol &= 0x7fu;
    if (mac_vol == g->last_mac_vol) return false;

    g->last_mac_vol = mac_vol;
    g->current_vol = mac_vol;

    avrcp_echo_slot *slot = &g->slots[g->next_slot];
    slot->active = true;
    slot->sent_vol = mac_vol;
    slot->accepted_vol = 0u;
    slot->has_accepted = false;
    slot->expires_ms = now_ms + AVRCP_ECHO_WINDOW_MS;
    g->next_slot = (g->next_slot + 1u) % AVRCP_ECHO_SLOTS;

    if (out_send_vol) *out_send_vol = mac_vol;
    return true;
}

void avrcp_guard_on_set_response(avrcp_vol_guard *g, bool accepted, uint8_t rsp_vol) {
    if (!g || !g->initialized) return;
    for (size_t i = 0; i < AVRCP_ECHO_SLOTS; i++) {
        size_t idx = (g->next_slot + i) % AVRCP_ECHO_SLOTS;
        avrcp_echo_slot *slot = &g->slots[idx];
        if (slot->active && !slot->has_accepted) {
            if (accepted) {
                slot->accepted_vol = rsp_vol & 0x7fu;
                slot->has_accepted = true;
                g->current_vol = slot->accepted_vol;
            } else {
                slot->active = false;
            }
            return;
        }
    }
}

bool avrcp_guard_on_changed(avrcp_vol_guard *g, uint8_t hs_vol, uint64_t now_ms, uint8_t *out_apply_vol) {
    if (!g || !g->initialized) return false;
    hs_vol &= 0x7fu;

    for (size_t i = 0; i < AVRCP_ECHO_SLOTS; i++) {
        size_t idx = (g->next_slot + i) % AVRCP_ECHO_SLOTS;
        avrcp_echo_slot *slot = &g->slots[idx];
        if (!slot->active) continue;
        uint64_t rem = slot->expires_ms - now_ms;
        if (rem == 0u || rem > AVRCP_ECHO_WINDOW_MS) {
            slot->active = false;
            continue;
        }
        if (hs_vol == slot->sent_vol || (slot->has_accepted && hs_vol == slot->accepted_vol)) {
            slot->active = false;
            g->current_vol = hs_vol;
            return false;
        }
    }

    g->current_vol = hs_vol;
    g->last_mac_vol = hs_vol;
    if (out_apply_vol) *out_apply_vol = hs_vol;
    return true;
}

void avrcp_channel_init(avrcp_channel *ch, int fd) {
    if (!ch) return;
    memset(ch, 0, sizeof(*ch));
    ch->fd = fd;
    if (fd >= 0) {
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
}

uint8_t avrcp_alloc_tx_label(avrcp_channel *ch) {
    if (!ch) return 0u;
    uint8_t label = ch->next_tx_label & 0x0fu;
    ch->next_tx_label = (uint8_t)((ch->next_tx_label + 1u) & 0x0fu);
    return label;
}

bool avrcp_send_frame(avrcp_channel *ch, const uint8_t *frame, size_t len) {
    if (!ch || ch->fd < 0 || !frame || len == 0u || len > AVRCP_MAX_FRAME) return false;
    trace_frame(ch, "tx", frame, len);

    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(ch->fd, frame + sent, len - sent);
        if (w > 0) {
            sent += (size_t)w;
            continue;
        }
        if (w == 0) return false;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pfd = { .fd = ch->fd, .events = POLLOUT };
            int pr;
            do {
                pr = poll(&pfd, 1, 200);
            } while (pr < 0 && errno == EINTR);
            if (pr <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) || !(pfd.revents & POLLOUT)) {
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

int avrcp_rx_push(avrcp_channel *ch, const uint8_t *data, size_t len, avrcp_frame_cb cb, void *ctx) {
    if (!ch) return 0;
    if (len > 0u && !data) return 0;

    int dispatched = 0;
    size_t offset = 0;

    do {
        if (offset < len) {
            size_t space = sizeof(ch->rx) - ch->rx_len;
            if (space == 0u) {
                ch->rx_len = 0u;
                break;
            }
            size_t chunk = (len - offset) < space ? (len - offset) : space;
            memcpy(ch->rx + ch->rx_len, data + offset, chunk);
            ch->rx_len += chunk;
            offset += chunk;
        }

        while (ch->rx_len > 0u) {
            size_t flen = 0;
            avrcp_frame_status st = avrcp_next_frame(ch->rx, ch->rx_len, &flen);
            if (st == AVRCP_FRAME_INCOMPLETE) break;
            if (st == AVRCP_FRAME_INVALID) {
                ch->rx_len = 0u;
                return dispatched;
            }
            avrcp_msg msg;
            if (avrcp_parse(ch->rx, flen, &msg)) {
                trace_frame(ch, "rx", ch->rx, flen);
                if (cb) cb(ctx, &msg, ch->rx, flen);
                dispatched++;
            }
            if (flen < ch->rx_len) {
                memmove(ch->rx, ch->rx + flen, ch->rx_len - flen);
            }
            ch->rx_len -= flen;
        }

        if (ch->rx_len == sizeof(ch->rx)) {
            ch->rx_len = 0u;
            break;
        }
    } while (offset < len);

    return dispatched;
}

int avrcp_read_frames(avrcp_channel *ch, avrcp_frame_cb cb, void *ctx) {
    if (!ch || ch->fd < 0) return -1;
    uint8_t tmp[2 * AVRCP_MAX_FRAME];
    ssize_t r = read(ch->fd, tmp, sizeof(tmp));
    if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        return -1;
    }
    if (r == 0) return -1;
    (void)avrcp_rx_push(ch, tmp, (size_t)r, cb, ctx);
    return 1;
}

#define AVRCP_HS_MIN_TX_GAP_MS 20ULL
#define AVRCP_HS_RETRY_DELAY_MS 100ULL
#define AVRCP_HS_MAX_CAPS_RETRIES 1u

typedef enum {
    HS_WAIT_CAPS = 0,
    HS_WAIT_REG = 1,
    HS_DONE = 2,
    HS_FAIL = 3,
} hs_state;

typedef struct {
    avrcp_channel *ch;
    hs_state state;
    uint8_t tx_caps;
    uint8_t tx_reg;
    uint8_t vol;
    avrcp_off_reason reason;
    uint64_t deadline_ms;
    uint64_t last_tx_ms;
    bool has_last_tx;
    uint8_t caps_retries;
    uint64_t retry_at_ms;
} hs_ctx;

// Enforce a minimum spacing between consecutive handshake TX frames to avoid
// back-to-back turnaround rejections without adding latency to live volume keys.
static bool hs_send_paced(hs_ctx *hs, const uint8_t *frame, size_t len) {
    if (hs->has_last_tx) {
        uint64_t now = monotonic_ms();
        uint64_t target = hs->last_tx_ms + AVRCP_HS_MIN_TX_GAP_MS;
        if (now < target && now < hs->deadline_ms) {
            uint64_t sleep_until = target < hs->deadline_ms ? target : hs->deadline_ms;
            usleep((useconds_t)((sleep_until - now) * 1000ULL));
        }
    }
    if (!avrcp_send_frame(hs->ch, frame, len)) return false;
    hs->last_tx_ms = monotonic_ms();
    hs->has_last_tx = true;
    return true;
}

static void handshake_frame_cb(void *ctx, const avrcp_msg *msg, const uint8_t *raw, size_t len) {
    (void)raw;
    (void)len;
    hs_ctx *hs = (hs_ctx *)ctx;
    if (hs->state == HS_FAIL) return;

    if (!msg->is_response) {
        uint8_t reply[AVRCP_MAX_FRAME];
        size_t rlen = avrcp_build_command_reply(msg, reply, sizeof(reply));
        if (rlen > 0u && !hs_send_paced(hs, reply, rlen)) {
            if (hs->state != HS_DONE) {
                hs->state = HS_FAIL;
                hs->reason = AVRCP_OFF_CLOSED;
            }
        }
        return;
    }

    if (hs->state == HS_DONE) return;

    if (hs->state == HS_WAIT_CAPS) {
        if (hs->retry_at_ms != 0u) return;
        if (msg->tx_label != hs->tx_caps || msg->ipid || msg->profile_id != AVRCP_PROFILE_ID ||
            msg->opcode != AVRCP_OP_VENDOR_DEPENDENT || msg->pdu_id != AVRCP_PDU_GET_CAPABILITIES) {
            return;
        }
        uint8_t cap_id = 0;
        const uint8_t *items = NULL;
        size_t count = 0;
        if (!avrcp_parse_get_capabilities_rsp(msg, &cap_id, &items, &count) ||
            cap_id != AVRCP_CAP_EVENTS_SUPPORTED ||
            !avrcp_has_event(items, count, AVRCP_EVENT_VOLUME_CHANGED)) {
            if (msg->ctype_or_rsp == AVRCP_RSP_REJECTED &&
                msg->params && msg->params_len >= 1u &&
                msg->params[0] == AVRCP_ERR_INVALID_COMMAND &&
                hs->caps_retries < AVRCP_HS_MAX_CAPS_RETRIES) {
                hs->caps_retries++;
                hs->retry_at_ms = monotonic_ms() + AVRCP_HS_RETRY_DELAY_MS;
                return;
            }
            hs->state = HS_FAIL;
            hs->reason = (msg->ctype_or_rsp == AVRCP_RSP_REJECTED)
                             ? AVRCP_OFF_REJECTED
                             : AVRCP_OFF_NO_VOL_EVENT;
            return;
        }
        hs->tx_reg = avrcp_alloc_tx_label(hs->ch);
        uint8_t reg_req[32];
        size_t reg_len = avrcp_build_register_notification(hs->tx_reg, AVRCP_EVENT_VOLUME_CHANGED, 0u,
                                                           reg_req, sizeof(reg_req));
        if (reg_len == 0u || !hs_send_paced(hs, reg_req, reg_len)) {
            hs->state = HS_FAIL;
            hs->reason = AVRCP_OFF_CLOSED;
            return;
        }
        hs->state = HS_WAIT_REG;
        return;
    }

    if (hs->state == HS_WAIT_REG) {
        if (msg->tx_label != hs->tx_reg || msg->ipid || msg->profile_id != AVRCP_PROFILE_ID ||
            msg->opcode != AVRCP_OP_VENDOR_DEPENDENT || msg->pdu_id != AVRCP_PDU_REGISTER_NOTIFICATION) {
            return;
        }
        uint8_t rsp = 0;
        uint8_t vol = 0;
        if (avrcp_parse_volume_notification(msg, &rsp, &vol)) {
            hs->vol = vol;
            hs->state = HS_DONE;
            hs->reason = AVRCP_OFF_NONE;
            return;
        }
        hs->state = HS_FAIL;
        hs->reason = AVRCP_OFF_REJECTED;
    }
}

bool avrcp_handshake(avrcp_channel *ch, int timeout_ms, uint8_t *out_vol, avrcp_off_reason *out_reason) {
    if (out_reason) *out_reason = AVRCP_OFF_NONE;
    if (!ch || ch->fd < 0) {
        if (out_reason) *out_reason = AVRCP_OFF_CLOSED;
        return false;
    }

    uint64_t deadline_ms = monotonic_ms() + (timeout_ms > 0 ? (uint64_t)timeout_ms : 0ULL);

    hs_ctx hs = {
        .ch = ch,
        .state = HS_WAIT_CAPS,
        .tx_caps = avrcp_alloc_tx_label(ch),
        .tx_reg = 0,
        .vol = 0,
        .reason = AVRCP_OFF_NONE,
        .deadline_ms = deadline_ms,
        .last_tx_ms = 0,
        .has_last_tx = false,
        .caps_retries = 0,
        .retry_at_ms = 0,
    };

    uint8_t req[32];
    size_t req_len = avrcp_build_get_capabilities(hs.tx_caps, AVRCP_CAP_EVENTS_SUPPORTED, req, sizeof(req));
    if (req_len == 0u || !hs_send_paced(&hs, req, req_len)) {
        if (out_reason) *out_reason = AVRCP_OFF_CLOSED;
        return false;
    }

    if (ch->rx_len > 0u) {
        (void)avrcp_rx_push(ch, NULL, 0u, handshake_frame_cb, &hs);
        if (hs.state == HS_DONE) {
            if (out_vol) *out_vol = hs.vol;
            return true;
        }
        if (hs.state == HS_FAIL) {
            if (out_reason) *out_reason = hs.reason;
            return false;
        }
    }

    for (;;) {
        uint64_t now = monotonic_ms();
        if (now >= hs.deadline_ms) {
            if (out_reason) *out_reason = AVRCP_OFF_TIMEOUT;
            return false;
        }
        if (hs.retry_at_ms != 0u && now >= hs.retry_at_ms) {
            hs.retry_at_ms = 0u;
            hs.tx_caps = avrcp_alloc_tx_label(ch);
            size_t retry_len = avrcp_build_get_capabilities(hs.tx_caps, AVRCP_CAP_EVENTS_SUPPORTED,
                                                            req, sizeof(req));
            if (retry_len == 0u || !hs_send_paced(&hs, req, retry_len)) {
                if (out_reason) *out_reason = AVRCP_OFF_CLOSED;
                return false;
            }
            now = monotonic_ms();
            if (now >= hs.deadline_ms) {
                if (out_reason) *out_reason = AVRCP_OFF_TIMEOUT;
                return false;
            }
        }
        uint64_t wake_ms = hs.deadline_ms;
        if (hs.retry_at_ms != 0u && hs.retry_at_ms < wake_ms) wake_ms = hs.retry_at_ms;
        uint64_t rem64 = wake_ms > now ? (wake_ms - now) : 0ULL;
        int rem = rem64 > 60000ULL ? 60000 : (int)rem64;

        struct pollfd pfd = { .fd = ch->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, rem);
        if (pr < 0) {
            if (errno == EINTR) continue;
            if (out_reason) *out_reason = AVRCP_OFF_CLOSED;
            return false;
        }
        if (pr == 0) {
            continue;
        }

        int rr = avrcp_read_frames(ch, handshake_frame_cb, &hs);
        if (rr < 0) {
            if (out_reason) *out_reason = AVRCP_OFF_CLOSED;
            return false;
        }
        if (hs.state == HS_DONE) {
            if (out_vol) *out_vol = hs.vol;
            return true;
        }
        if (hs.state == HS_FAIL) {
            if (out_reason) *out_reason = hs.reason;
            return false;
        }
    }
}
