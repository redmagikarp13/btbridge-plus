// SPDX-License-Identifier: GPL-3.0-only
// Offline unit tests for the pure-C AVCTP/AVRCP volume protocol module.

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "avrcp.h"

#define kExpectedAssertions 213

static int checks;
static int failures;

static void expect_true(const char *what, int cond) {
    checks++;
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void expect_u64(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %llu, want %llu\n", what, (unsigned long long)got,
               (unsigned long long)want);
        failures++;
    }
}

static void expect_bytes(const char *what, const uint8_t *got, size_t got_len,
                         const uint8_t *want, size_t want_len) {
    checks++;
    if (got_len != want_len || (want_len > 0 && memcmp(got, want, want_len) != 0)) {
        printf("FAIL: %s: len %zu (want %zu)\n", what, got_len, want_len);
        failures++;
    }
}

typedef struct {
    avrcp_msg msgs[16];
    uint8_t raw[16][AVRCP_MAX_FRAME];
    size_t raw_len[16];
    size_t count;
} rx_capture;

static void capture_cb(void *ctx, const avrcp_msg *msg, const uint8_t *raw, size_t len) {
    rx_capture *cap = (rx_capture *)ctx;
    if (cap->count >= 16) return;
    size_t idx = cap->count++;
    cap->msgs[idx] = *msg;
    cap->raw_len[idx] = len;
    if (len > 0 && len <= AVRCP_MAX_FRAME) {
        memcpy(cap->raw[idx], raw, len);
    }
}

static void test_wire_vectors(void) {
    const uint8_t kInitialRx[14] = {
        0x10, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03
    };
    const uint8_t kGetCapsTx[14] = {
        0x00, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03
    };
    const uint8_t kGetCapsRx[16] = {
        0x02, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x03, 0x03, 0x01, 0x0d
    };
    const uint8_t kRegVolTx[18] = {
        0x10, 0x11, 0x0e, 0x03, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0x00, 0x00, 0x05, 0x0d, 0x00, 0x00, 0x00, 0x00
    };
    const uint8_t kRegVolRx[15] = {
        0x12, 0x11, 0x0e, 0x0f, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0x00, 0x00, 0x02, 0x0d, 0x7f
    };
    const uint8_t kSetVolTx[14] = {
        0x30, 0x11, 0x0e, 0x00, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0x00, 0x00, 0x01, 0x40
    };
    const uint8_t kSetVolAccRx[14] = {
        0x32, 0x11, 0x0e, 0x09, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0x00, 0x00, 0x01, 0x40
    };
    const uint8_t kSetVolRejRx[14] = {
        0x32, 0x11, 0x0e, 0x0a, 0x48, 0x00, 0x00, 0x19, 0x58, 0x50, 0x00, 0x00, 0x01, 0x01
    };

    avrcp_msg msg;
    expect_true("parse initial RX", avrcp_parse(kInitialRx, sizeof(kInitialRx), &msg));
    expect_u64("initial RX tx_label", msg.tx_label, 1);
    expect_true("initial RX is command", !msg.is_response && !msg.ipid);
    expect_u64("initial RX profile", msg.profile_id, AVRCP_PROFILE_ID);
    expect_u64("initial RX ctype", msg.ctype_or_rsp, AVRCP_CTYPE_STATUS);
    expect_u64("initial RX subunit", msg.subunit, AVRCP_SUBUNIT_PANEL);
    expect_u64("initial RX opcode", msg.opcode, AVRCP_OP_VENDOR_DEPENDENT);
    expect_u64("initial RX company", msg.company_id, AVRCP_COMPANY_ID);
    expect_u64("initial RX pdu", msg.pdu_id, AVRCP_PDU_GET_CAPABILITIES);
    expect_u64("initial RX params_len", msg.params_len, 1);
    expect_u64("initial RX cap_id", msg.params[0], AVRCP_CAP_EVENTS_SUPPORTED);

    uint8_t built[32];
    expect_u64("build GetCaps small cap", avrcp_build_get_capabilities(0, AVRCP_CAP_EVENTS_SUPPORTED, built, 13), 0);
    size_t blen = avrcp_build_get_capabilities(0, AVRCP_CAP_EVENTS_SUPPORTED, built, sizeof(built));
    expect_bytes("GetCaps TX vector", built, blen, kGetCapsTx, sizeof(kGetCapsTx));

    expect_true("parse getCaps RX", avrcp_parse(kGetCapsRx, sizeof(kGetCapsRx), &msg));
    expect_u64("getCaps RX tx_label", msg.tx_label, 0);
    expect_true("getCaps RX is response", msg.is_response);
    expect_u64("getCaps RX rsp", msg.ctype_or_rsp, AVRCP_RSP_IMPLEMENTED);

    uint8_t cap_id = 0;
    const uint8_t *items = NULL;
    size_t count = 0;
    expect_true("parse getCaps rsp", avrcp_parse_get_capabilities_rsp(&msg, &cap_id, &items, &count));
    expect_u64("getCaps rsp cap_id", cap_id, AVRCP_CAP_EVENTS_SUPPORTED);
    expect_u64("getCaps rsp count", count, 1);
    expect_true("has EVENT_VOLUME_CHANGED", avrcp_has_event(items, count, AVRCP_EVENT_VOLUME_CHANGED));
    expect_true("does not have event 0x01", !avrcp_has_event(items, count, 0x01));

    // Truncated GetCapabilities responses must be rejected without OOB reads.
    const uint8_t kCapsTruncEvents[16] = {
        0x02, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x03, 0x03, 0x03, 0x0d
    };
    expect_true("parse GetCaps trunc events frame", avrcp_parse(kCapsTruncEvents, sizeof(kCapsTruncEvents), &msg));
    expect_true("reject trunc GetCaps events rsp", !avrcp_parse_get_capabilities_rsp(&msg, &cap_id, &items, &count));

    const uint8_t kCapsTruncCid[17] = {
        0x02, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x04, 0x02, 0x01, 0x00, 0x19
    };
    expect_true("parse GetCaps trunc cid frame", avrcp_parse(kCapsTruncCid, sizeof(kCapsTruncCid), &msg));
    expect_true("reject trunc GetCaps cid rsp", !avrcp_parse_get_capabilities_rsp(&msg, &cap_id, &items, &count));

    const uint8_t kCapsUnknownId[15] = {
        0x02, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x02, 0x99, 0x00
    };
    expect_true("parse GetCaps unknown cap_id frame", avrcp_parse(kCapsUnknownId, sizeof(kCapsUnknownId), &msg));
    expect_true("reject unknown cap_id rsp", !avrcp_parse_get_capabilities_rsp(&msg, &cap_id, &items, &count));

    expect_u64("build RegVol small cap", avrcp_build_register_notification(1, AVRCP_EVENT_VOLUME_CHANGED, 0, built, 17), 0);
    blen = avrcp_build_register_notification(1, AVRCP_EVENT_VOLUME_CHANGED, 0, built, sizeof(built));
    expect_bytes("RegVol TX vector", built, blen, kRegVolTx, sizeof(kRegVolTx));

    expect_true("parse regVol RX", avrcp_parse(kRegVolRx, sizeof(kRegVolRx), &msg));
    uint8_t rsp = 0, vol = 0;
    expect_true("parse volume interim", avrcp_parse_volume_notification(&msg, &rsp, &vol));
    expect_u64("volume interim rsp", rsp, AVRCP_RSP_INTERIM);
    expect_u64("volume interim vol", vol, 0x7f);

    uint8_t chg_rx[15] = {0x22, 0x11, 0x0e, 0x0d, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0x00, 0x00, 0x02, 0x0d, 0xc0};
    expect_true("parse CHANGED RX", avrcp_parse(chg_rx, sizeof(chg_rx), &msg));
    expect_true("parse volume CHANGED masks bit7",
                avrcp_parse_volume_notification(&msg, &rsp, &vol) && rsp == AVRCP_RSP_CHANGED && vol == 0x40);

    expect_u64("build SetVol small cap", avrcp_build_set_absolute_volume(3, 0x40, built, 13), 0);
    blen = avrcp_build_set_absolute_volume(3, 0x40, built, sizeof(built));
    expect_bytes("SetVol TX vector", built, blen, kSetVolTx, sizeof(kSetVolTx));
    expect_true("build SetVol masks bit7",
                avrcp_build_set_absolute_volume(3, 0xff, built, sizeof(built)) == 14 && built[13] == 0x7f);

    bool accepted = false;
    expect_true("parse SetVol ACCEPTED", avrcp_parse(kSetVolAccRx, sizeof(kSetVolAccRx), &msg));
    expect_true("parse SetVol rsp ACCEPTED", avrcp_parse_set_volume_rsp(&msg, &accepted, &vol));
    expect_true("SetVol accepted == true", accepted);
    expect_u64("SetVol accepted vol", vol, 0x40);

    expect_true("parse SetVol REJECTED", avrcp_parse(kSetVolRejRx, sizeof(kSetVolRejRx), &msg));
    expect_true("parse SetVol rsp REJECTED", avrcp_parse_set_volume_rsp(&msg, &accepted, &vol));
    expect_true("SetVol accepted == false", !accepted);
}

static void test_framing_and_fuzz(void) {
    const uint8_t f0[14] = {0x10, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03};
    const uint8_t f1[16] = {0x02, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x03, 0x03, 0x01, 0x0d};
    const uint8_t f2[15] = {0x12, 0x11, 0x0e, 0x0f, 0x48, 0x00, 0x00, 0x19, 0x58, 0x31, 0x00, 0x00, 0x02, 0x0d, 0x7f};
    const uint8_t f3[8]  = {0x40, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0x44, 0x00};
    const uint8_t f4[3]  = {0x23, 0x11, 0x0c};

    const uint8_t *frames[5] = {f0, f1, f2, f3, f4};
    const size_t flens[5] = {sizeof(f0), sizeof(f1), sizeof(f2), sizeof(f3), sizeof(f4)};

    uint8_t coalesced[64];
    size_t total = 0;
    for (size_t i = 0; i < 5; i++) {
        memcpy(coalesced + total, frames[i], flens[i]);
        total += flens[i];
    }

    avrcp_channel ch;
    avrcp_channel_init(&ch, -1);
    rx_capture cap = {0};
    int dispatched = avrcp_rx_push(&ch, coalesced, total, capture_cb, &cap);
    expect_u64("coalesced rx_push count", (uint64_t)dispatched, 5);
    expect_u64("coalesced cap count", cap.count, 5);
    expect_u64("coalesced leftover rx_len", ch.rx_len, 0);
    for (size_t i = 0; i < 5; i++) {
        expect_bytes("coalesced frame match", cap.raw[i], cap.raw_len[i], frames[i], flens[i]);
    }

    avrcp_channel_init(&ch, -1);
    memset(&cap, 0, sizeof(cap));
    int total_disp = 0;
    for (size_t b = 0; b < total; b++) {
        total_disp += avrcp_rx_push(&ch, &coalesced[b], 1, capture_cb, &cap);
    }
    expect_u64("byte-by-byte rx_push count", (uint64_t)total_disp, 5);
    expect_u64("byte-by-byte cap count", cap.count, 5);
    expect_u64("byte-by-byte leftover rx_len", ch.rx_len, 0);
    for (size_t i = 0; i < 5; i++) {
        expect_bytes("byte-by-byte frame match", cap.raw[i], cap.raw_len[i], frames[i], flens[i]);
    }

    int trunc_ok = 1;
    for (size_t i = 0; i < 5; i++) {
        for (size_t k = 0; k < flens[i]; k++) {
            size_t out_len = 999;
            if (avrcp_next_frame(frames[i], k, &out_len) != AVRCP_FRAME_INCOMPLETE) {
                trunc_ok = 0;
            }
        }
    }
    expect_true("all truncated prefixes return INCOMPLETE", trunc_ok);

    size_t flen = 0;
    expect_true("empty buf -> INCOMPLETE", avrcp_next_frame(f0, 0, &flen) == AVRCP_FRAME_INCOMPLETE);
    expect_true("null buf -> INVALID", avrcp_next_frame(NULL, 4, &flen) == AVRCP_FRAME_INVALID);
    expect_true("null frame_len -> INVALID", avrcp_next_frame(f0, sizeof(f0), NULL) == AVRCP_FRAME_INVALID);

    const uint8_t bad_rsp_pid[3] = {0x22, 0x11, 0x0c}; // cr=1, ipid=0, pid != 0x110e
    expect_true("rsp non-AVRCP pid with ipid=0 -> INVALID",
                avrcp_next_frame(bad_rsp_pid, sizeof(bad_rsp_pid), &flen) == AVRCP_FRAME_INVALID);

    uint8_t bad_pkt[14];
    memcpy(bad_pkt, f0, sizeof(f0));
    bad_pkt[0] = 0x04; // pkt_type = 1
    expect_true("pkt_type != 0 -> INVALID", avrcp_next_frame(bad_pkt, sizeof(bad_pkt), &flen) == AVRCP_FRAME_INVALID);

    bad_pkt[0] = 0x01; // cr=0, ipid=1
    expect_true("cmd with ipid=1 -> INVALID", avrcp_next_frame(bad_pkt, sizeof(bad_pkt), &flen) == AVRCP_FRAME_INVALID);

    uint8_t bad_opcode[14];
    memcpy(bad_opcode, f0, sizeof(f0));
    bad_opcode[5] = 0x55;
    expect_true("opcode 0x55 -> INVALID", avrcp_next_frame(bad_opcode, sizeof(bad_opcode), &flen) == AVRCP_FRAME_INVALID);

    uint8_t bad_plen[14];
    memcpy(bad_plen, f0, sizeof(f0));
    bad_plen[11] = 0xff;
    bad_plen[12] = 0xff;
    expect_true("param_len 0xffff -> INVALID", avrcp_next_frame(bad_plen, sizeof(bad_plen), &flen) == AVRCP_FRAME_INVALID);

    uint8_t bad_cid[14];
    memcpy(bad_cid, f0, sizeof(f0));
    bad_cid[8] = 0x59;
    expect_true("bad company id -> INVALID", avrcp_next_frame(bad_cid, sizeof(bad_cid), &flen) == AVRCP_FRAME_INVALID);

    uint8_t bad_vd_pt[14];
    memcpy(bad_vd_pt, f0, sizeof(f0));
    bad_vd_pt[10] = 0x01;
    expect_true("vendor pkt_type != 0 -> INVALID", avrcp_next_frame(bad_vd_pt, sizeof(bad_vd_pt), &flen) == AVRCP_FRAME_INVALID);

    // Invalid frame resets rx_len so subsequent valid frame still delivers.
    avrcp_channel_init(&ch, -1);
    memset(&cap, 0, sizeof(cap));
    expect_u64("invalid rx_push count", (uint64_t)avrcp_rx_push(&ch, bad_opcode, sizeof(bad_opcode), capture_cb, &cap), 0);
    expect_u64("invalid rx_push clears rx_len", ch.rx_len, 0);
    expect_u64("recovery after invalid", (uint64_t)avrcp_rx_push(&ch, f0, sizeof(f0), capture_cb, &cap), 1);

    // 100,000 random/mutated buffers for bounds and progress verification under ASan/UBSan.
    srand(1);
    int fuzz_ok = 1;
    for (int iter = 0; iter < 100000; iter++) {
        uint8_t buf[600];
        size_t n = (size_t)(rand() % (int)sizeof(buf));
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)rand();
        if (iter & 1) {
            size_t pick = (size_t)(rand() % 5);
            size_t keep = flens[pick] < n ? flens[pick] : n;
            memcpy(buf, frames[pick], keep);
            if (keep > 0 && (rand() % 4 == 0)) {
                buf[rand() % (int)keep] ^= (uint8_t)(1u << (rand() % 8));
            }
        }
        size_t off = 0;
        while (off < n) {
            size_t step = 0;
            avrcp_frame_status st = avrcp_next_frame(buf + off, n - off, &step);
            if (st == AVRCP_FRAME_OK) {
                if (step == 0 || step > n - off) {
                    fuzz_ok = 0;
                    break;
                }
                avrcp_msg parsed;
                (void)avrcp_parse(buf + off, step, &parsed);
                off += step;
            } else {
                break;
            }
        }
        avrcp_channel fch;
        avrcp_channel_init(&fch, -1);
        int cnt = avrcp_rx_push(&fch, buf, n, NULL, NULL);
        if (cnt < 0 || fch.rx_len >= sizeof(fch.rx)) {
            fuzz_ok = 0;
            break;
        }
    }
    expect_true("100000 fuzz buffers safe and bounded", fuzz_ok);
}

static void test_command_replies_and_names(void) {
    uint8_t reply[AVRCP_MAX_FRAME];
    avrcp_msg cmd, rsp;

    // GetCapabilities(0x03) -> 15 B IMPLEMENTED [0x03, 0x00] preserving tx_label=1
    const uint8_t cmd_caps3[14] = {0x10, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03};
    const uint8_t want_caps3[15] = {0x12, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x02, 0x03, 0x00};
    expect_true("parse cmd caps3", avrcp_parse(cmd_caps3, sizeof(cmd_caps3), &cmd));
    size_t rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply GetCaps(0x03)", reply, rlen, want_caps3, sizeof(want_caps3));

    // GetCapabilities(0x02) -> 18 B IMPLEMENTED [0x02, 0x01, 0x00, 0x19, 0x58]
    const uint8_t cmd_caps2[14] = {0x40, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x02};
    const uint8_t want_caps2[18] = {0x42, 0x11, 0x0e, 0x0c, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x05, 0x02, 0x01, 0x00, 0x19, 0x58};
    expect_true("parse cmd caps2", avrcp_parse(cmd_caps2, sizeof(cmd_caps2), &cmd));
    rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply GetCaps(0x02)", reply, rlen, want_caps2, sizeof(want_caps2));
    expect_true("parse reply GetCaps(0x02)", avrcp_parse(reply, rlen, &rsp));
    uint8_t cid = 0;
    const uint8_t *items = NULL;
    size_t cnt = 0;
    expect_true("decode reply GetCaps(0x02)", avrcp_parse_get_capabilities_rsp(&rsp, &cid, &items, &cnt));
    expect_u64("reply GetCaps(0x02) cid", cid, AVRCP_CAP_COMPANY_ID);
    expect_u64("reply GetCaps(0x02) cnt", cnt, 1);

    // GetCapabilities(0x99) -> 14 B REJECTED [0x01]
    const uint8_t cmd_caps99[14] = {0x50, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x99};
    const uint8_t want_caps99[14] = {0x52, 0x11, 0x0e, 0x0a, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x01};
    expect_true("parse cmd caps99", avrcp_parse(cmd_caps99, sizeof(cmd_caps99), &cmd));
    rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply GetCaps(0x99)", reply, rlen, want_caps99, sizeof(want_caps99));

    // Other VENDOR_DEPENDENT -> 13 B NOT_IMPLEMENTED
    const uint8_t cmd_other[14] = {0x60, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x20, 0x00, 0x00, 0x01, 0x00};
    const uint8_t want_other[13] = {0x62, 0x11, 0x0e, 0x08, 0x48, 0x00, 0x00, 0x19, 0x58, 0x20, 0x00, 0x00, 0x00};
    expect_true("parse cmd other", avrcp_parse(cmd_other, sizeof(cmd_other), &cmd));
    rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply other vendor", reply, rlen, want_other, sizeof(want_other));

    // PID = 0x110c -> 3 B IPID=1 (0x23 0x11 0x0c for tx_label=2)
    const uint8_t cmd_pid[6] = {0x20, 0x11, 0x0c, 0x00, 0x00, 0x00};
    const uint8_t want_pid[3] = {0x23, 0x11, 0x0c};
    expect_true("parse cmd pid 0x110c", avrcp_parse(cmd_pid, sizeof(cmd_pid), &cmd));
    rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply PID 0x110c IPID=1", reply, rlen, want_pid, sizeof(want_pid));
    expect_true("parse IPID=1 reply", avrcp_parse(reply, rlen, &rsp));
    expect_true("IPID=1 fields", rsp.is_response && rsp.ipid && rsp.tx_label == 2 && rsp.profile_id == 0x110c);

    // PASS THROUGH Play (0x44) and Pause release (0xc6)
    const uint8_t cmd_play[8] = {0x60, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0x44, 0x00};
    const uint8_t want_play[8] = {0x62, 0x11, 0x0e, 0x08, 0x48, 0x7c, 0x44, 0x00};
    expect_true("parse Play", avrcp_parse(cmd_play, sizeof(cmd_play), &cmd));
    rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply Play NOT_IMPLEMENTED", reply, rlen, want_play, sizeof(want_play));

    const uint8_t cmd_pause_rel[10] = {0x70, 0x11, 0x0e, 0x00, 0x48, 0x7c, 0xc6, 0x02, 0xaa, 0xbb};
    const uint8_t want_pause_rel[10] = {0x72, 0x11, 0x0e, 0x08, 0x48, 0x7c, 0xc6, 0x02, 0xaa, 0xbb};
    expect_true("parse Pause rel", avrcp_parse(cmd_pause_rel, sizeof(cmd_pause_rel), &cmd));
    rlen = avrcp_build_command_reply(&cmd, reply, sizeof(reply));
    expect_bytes("reply Pause rel NOT_IMPLEMENTED", reply, rlen, want_pause_rel, sizeof(want_pause_rel));

    expect_true("op 0x41 VolUp", strcmp(avrcp_passthrough_op_name(0x41), "VolUp") == 0);
    expect_true("op 0x42 VolDown", strcmp(avrcp_passthrough_op_name(0x42), "VolDown") == 0);
    expect_true("op 0x44 Play", strcmp(avrcp_passthrough_op_name(0x44), "Play") == 0);
    expect_true("op 0x45 Stop", strcmp(avrcp_passthrough_op_name(0x45), "Stop") == 0);
    expect_true("op 0x46 Pause", strcmp(avrcp_passthrough_op_name(0x46), "Pause") == 0);
    expect_true("op 0xc6 Pause rel", strcmp(avrcp_passthrough_op_name(0xc6), "Pause") == 0);
    expect_true("op 0x48 Rewind", strcmp(avrcp_passthrough_op_name(0x48), "Rewind") == 0);
    expect_true("op 0x49 FastForward", strcmp(avrcp_passthrough_op_name(0x49), "FastForward") == 0);
    expect_true("op 0x4b Forward", strcmp(avrcp_passthrough_op_name(0x4b), "Forward") == 0);
    expect_true("op 0x4c Backward", strcmp(avrcp_passthrough_op_name(0x4c), "Backward") == 0);
    expect_true("op 0x00 Unknown", strcmp(avrcp_passthrough_op_name(0x00), "Unknown") == 0);
}

static void test_volume_conversion_and_restore(void) {
    expect_u64("muted 0.5f -> 0", avrcp_volume_from_scalar(0.5f, true), 0);
    expect_u64("0.0f -> 0", avrcp_volume_from_scalar(0.0f, false), 0);
    expect_u64("1.0f -> 127", avrcp_volume_from_scalar(1.0f, false), 127);
    expect_u64("-0.5f -> 0", avrcp_volume_from_scalar(-0.5f, false), 0);
    expect_u64("1.5f -> 127", avrcp_volume_from_scalar(1.5f, false), 127);
    expect_u64("NaN -> 0", avrcp_volume_from_scalar(NAN, false), 0);
    expect_u64("+Inf -> 0", avrcp_volume_from_scalar(INFINITY, false), 0);
    expect_u64("-Inf -> 0", avrcp_volume_from_scalar(-INFINITY, false), 0);

    static const uint8_t kSteps[15] = {8, 16, 24, 32, 40, 48, 56, 64, 71, 79, 87, 95, 103, 111, 119};
    for (int k = 1; k <= 15; k++) {
        expect_u64("1/16 step", avrcp_volume_from_scalar((float)k * 0.0625f, false), kSteps[k - 1]);
    }

    int rt_ok = 1;
    for (uint8_t v = 0; v <= 127; v++) {
        if (avrcp_volume_from_scalar(avrcp_volume_to_scalar(v), false) != v) {
            rt_ok = 0;
        }
    }
    expect_true("round-trip 0..127", rt_ok);

    avrcp_restore_plan p0 = avrcp_plan_restore(true, 0.0f, true, false);
    expect_true("restore preserves 0.0f and mute=false",
                p0.write_vol && p0.vol == 0.0f && p0.write_mute && !p0.mute && !p0.mute_first);

    avrcp_restore_plan p1 = avrcp_plan_restore(true, 0.5f, true, true);
    expect_true("restore mute_first when muted",
                p1.write_vol && p1.vol == 0.5f && p1.write_mute && p1.mute && p1.mute_first);

    avrcp_restore_plan p2 = avrcp_plan_restore(true, 1.5f, false, false);
    expect_true("restore clamps >1.0f", p2.write_vol && p2.vol == 1.0f && !p2.write_mute && !p2.mute_first);

    avrcp_restore_plan p3 = avrcp_plan_restore(true, NAN, true, true);
    expect_true("restore filters NaN", !p3.write_vol && p3.write_mute && p3.mute && p3.mute_first);
}

static void test_anti_echo_guard(void) {
    avrcp_vol_guard g;
    avrcp_guard_init(&g, 127, 127);

    uint8_t send_vol = 0, apply_vol = 0;
    expect_true("F11 1st -> send 119", avrcp_guard_on_mac_volume(&g, 119, 1000, &send_vol) && send_vol == 119);
    expect_true("F11 2nd dup -> suppressed", !avrcp_guard_on_mac_volume(&g, 119, 1005, &send_vol));
    expect_true("F11 3rd dup -> suppressed", !avrcp_guard_on_mac_volume(&g, 119, 1010, &send_vol));

    avrcp_guard_on_set_response(&g, true, 120);
    expect_true("CHANGED quantized accepted 120 within 400ms -> suppressed",
                !avrcp_guard_on_changed(&g, 120, 1150, &apply_vol));

    // Also verify sent_vol echo suppression directly.
    avrcp_guard_init(&g, 127, 127);
    expect_true("send 119", avrcp_guard_on_mac_volume(&g, 119, 1000, &send_vol));
    avrcp_guard_on_set_response(&g, true, 120);
    expect_true("CHANGED sent 119 within 400ms -> suppressed",
                !avrcp_guard_on_changed(&g, 119, 1150, &apply_vol));

    // Rapid F11 sequence: delayed echoes suppressed.
    avrcp_guard_init(&g, 127, 127);
    expect_true("rapid F11 111", avrcp_guard_on_mac_volume(&g, 111, 2000, &send_vol));
    expect_true("rapid F11 103", avrcp_guard_on_mac_volume(&g, 103, 2050, &send_vol));
    expect_true("rapid F11 95",  avrcp_guard_on_mac_volume(&g, 95,  2100, &send_vol));
    avrcp_guard_on_set_response(&g, true, 111);
    avrcp_guard_on_set_response(&g, true, 103);
    avrcp_guard_on_set_response(&g, true, 95);
    expect_true("delayed echo 111 suppressed", !avrcp_guard_on_changed(&g, 111, 2200, &apply_vol));
    expect_true("delayed echo 103 suppressed", !avrcp_guard_on_changed(&g, 103, 2210, &apply_vol));
    expect_true("delayed echo 95 suppressed",  !avrcp_guard_on_changed(&g, 95,  2220, &apply_vol));

    // Allowed after 400ms expiration.
    expect_true("send 80", avrcp_guard_on_mac_volume(&g, 80, 3000, &send_vol));
    expect_true("CHANGED 80 after 400ms -> allowed",
                avrcp_guard_on_changed(&g, 80, 3401, &apply_vol) && apply_vol == 80);

    // Allowed on different physical headset value within 400ms.
    expect_true("send 70", avrcp_guard_on_mac_volume(&g, 70, 4000, &send_vol));
    expect_true("CHANGED 42 within 400ms -> allowed",
                avrcp_guard_on_changed(&g, 42, 4050, &apply_vol) && apply_vol == 42);

    // Baseline update after CoreAudio read-back.
    avrcp_guard_set_mac_baseline(&g, 43);
    expect_true("read-back baseline 43 suppressed", !avrcp_guard_on_mac_volume(&g, 43, 4060, &send_vol));

    // Rejected SetAbsoluteVolume clears the echo slot so a subsequent CHANGED is allowed.
    avrcp_guard_init(&g, 50, 50);
    expect_true("send 60 before reject", avrcp_guard_on_mac_volume(&g, 60, 5000, &send_vol));
    avrcp_guard_on_set_response(&g, false, 0);
    expect_true("CHANGED 60 after reject allowed",
                avrcp_guard_on_changed(&g, 60, 5050, &apply_vol) && apply_vol == 60);

    // Exact 399 ms (suppressed) vs 400 ms (expired) boundaries.
    avrcp_guard_init(&g, 50, 50);
    expect_true("send 80 at 1000", avrcp_guard_on_mac_volume(&g, 80, 1000, &send_vol));
    expect_true("CHANGED 80 at +399 ms -> suppressed", !avrcp_guard_on_changed(&g, 80, 1399, &apply_vol));
    expect_true("send 81 at 2000", avrcp_guard_on_mac_volume(&g, 81, 2000, &send_vol));
    expect_true("CHANGED 81 at +400 ms -> expired/allowed",
                avrcp_guard_on_changed(&g, 81, 2400, &apply_vol) && apply_vol == 81);

    // UINT64_MAX modular wraparound: 399 ms suppresses, 400 ms expires.
    const uint64_t t_wrap = UINT64_MAX - 100ULL;
    avrcp_guard_init(&g, 50, 50);
    expect_true("send 60 near UINT64_MAX", avrcp_guard_on_mac_volume(&g, 60, t_wrap, &send_vol));
    expect_true("CHANGED 60 at +399 ms across wrap -> suppressed",
                !avrcp_guard_on_changed(&g, 60, t_wrap + 399ULL, &apply_vol));
    expect_true("send 61 near UINT64_MAX", avrcp_guard_on_mac_volume(&g, 61, t_wrap, &send_vol));
    expect_true("CHANGED 61 at +400 ms across wrap -> allowed",
                avrcp_guard_on_changed(&g, 61, t_wrap + 400ULL, &apply_vol) && apply_vol == 61);

    // Ring wraparound (> 8 steps) with repeated volume 100 -> 90 -> 100:
    // older 100 sits at slot 6 (expires 1400), newer 100 sits at slot 0 (expires 1500).
    // FIFO order must consume slot 6 at t=1150, keeping slot 0 active until t=1500.
    avrcp_guard_init(&g, 127, 127);
    for (uint8_t step = 1; step <= 6; step++) {
        (void)avrcp_guard_on_mac_volume(&g, step, 100ULL + step * 10ULL, &send_vol);
    }
    expect_true("ring wrap 1st 100 at slot 6", avrcp_guard_on_mac_volume(&g, 100, 1000, &send_vol));
    expect_true("ring wrap 90 at slot 7", avrcp_guard_on_mac_volume(&g, 90, 1050, &send_vol));
    expect_true("ring wrap 2nd 100 at slot 0", avrcp_guard_on_mac_volume(&g, 100, 1100, &send_vol));
    expect_true("ring wrap old echo 100 at 1150 suppressed",
                !avrcp_guard_on_changed(&g, 100, 1150, &apply_vol));
    expect_true("ring wrap newer 100 at 1450 still suppressed (FIFO)",
                !avrcp_guard_on_changed(&g, 100, 1450, &apply_vol));
}

typedef enum {
    PEER_SUCCESS_INTERLEAVED = 0,
    PEER_NO_VOL_EVENT = 1,
    PEER_REG_REJECTED = 2,
    PEER_EOF = 3,
    PEER_TIMEOUT = 4,
    PEER_MISMATCH_TX_LABEL = 5,
    PEER_CAPS_REJECT_ONCE = 6,
    PEER_CAPS_REJECT_TWICE = 7,
    PEER_CAPS_REJECT_INVALID_PARAM = 8,
    PEER_INTERLEAVED_TX_GAP = 9,
} peer_mode;

typedef struct {
    int fd;
    peer_mode mode;
    int saw_interleaved_reply;
    int saw_post_done_reply;
    int caps_req_count;
    int saw_retry_new_label;
    uint64_t retry_delay_ms;
    uint64_t tx_gap_ms;
} peer_ctx;

static uint64_t test_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int peer_read_msg(avrcp_channel *pch, avrcp_msg *out) {
    for (;;) {
        struct pollfd pfd = { .fd = pch->fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 500);
        if (pr <= 0) return -1;
        uint8_t buf[AVRCP_MAX_FRAME];
        ssize_t r = read(pch->fd, buf, sizeof(buf));
        if (r <= 0) return -1;
        size_t off = 0;
        while (off < (size_t)r) {
            if (pch->rx_len >= sizeof(pch->rx)) return -1;
            size_t avail = sizeof(pch->rx) - pch->rx_len;
            size_t take = ((size_t)r - off) < avail ? ((size_t)r - off) : avail;
            memcpy(pch->rx + pch->rx_len, buf + off, take);
            pch->rx_len += take;
            off += take;
            size_t flen = 0;
            avrcp_frame_status st = avrcp_next_frame(pch->rx, pch->rx_len, &flen);
            if (st == AVRCP_FRAME_INVALID) return -1;
            if (st == AVRCP_FRAME_OK) {
                bool ok = avrcp_parse(pch->rx, flen, out);
                if (flen < pch->rx_len) memmove(pch->rx, pch->rx + flen, pch->rx_len - flen);
                pch->rx_len -= flen;
                return ok ? 0 : -1;
            }
        }
    }
}

static void *peer_thread(void *arg) {
    peer_ctx *ctx = (peer_ctx *)arg;
    avrcp_channel pch;
    avrcp_channel_init(&pch, ctx->fd);

    if (ctx->mode == PEER_EOF) {
        close(ctx->fd);
        return NULL;
    }
    if (ctx->mode == PEER_TIMEOUT) {
        usleep(80000);
        close(ctx->fd);
        return NULL;
    }

    avrcp_msg req;
    if (peer_read_msg(&pch, &req) != 0) {
        close(ctx->fd);
        return NULL;
    }
    ctx->caps_req_count = 1;
    uint64_t first_req_ms = test_now_ms();

    if (ctx->mode == PEER_CAPS_REJECT_ONCE ||
        ctx->mode == PEER_CAPS_REJECT_TWICE ||
        ctx->mode == PEER_CAPS_REJECT_INVALID_PARAM) {
        uint8_t err = (ctx->mode == PEER_CAPS_REJECT_INVALID_PARAM)
                          ? AVRCP_ERR_INVALID_PARAMETER
                          : AVRCP_ERR_INVALID_COMMAND;
        uint8_t rej_caps[14] = {
            (uint8_t)((req.tx_label << 4) | 0x02),
            0x11, 0x0e, AVRCP_RSP_REJECTED, 0x48, 0x00, 0x00, 0x19, 0x58,
            AVRCP_PDU_GET_CAPABILITIES, 0x00, 0x00, 0x01, err
        };
        uint64_t rej_sent_ms = test_now_ms();
        avrcp_send_frame(&pch, rej_caps, sizeof(rej_caps));

        if (ctx->mode == PEER_CAPS_REJECT_ONCE) {
            // Send a sink command while the host is in retry backoff to ensure it stays responsive.
            uint8_t sink_cmd[14] = {0x60, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03};
            avrcp_send_frame(&pch, sink_cmd, sizeof(sink_cmd));
        }

        uint8_t first_label = req.tx_label;
        for (;;) {
            if (peer_read_msg(&pch, &req) != 0) {
                close(ctx->fd);
                return NULL;
            }
            if (req.is_response && req.tx_label == 6 &&
                req.ctype_or_rsp == AVRCP_RSP_IMPLEMENTED &&
                req.pdu_id == AVRCP_PDU_GET_CAPABILITIES) {
                ctx->saw_interleaved_reply = 1;
                continue;
            }
            break;
        }
        ctx->caps_req_count = 2;
        ctx->saw_retry_new_label = (req.tx_label != first_label);
        ctx->retry_delay_ms = test_now_ms() - rej_sent_ms;

        if (ctx->mode == PEER_CAPS_REJECT_TWICE) {
            uint8_t rej2[14] = {
                (uint8_t)((req.tx_label << 4) | 0x02),
                0x11, 0x0e, AVRCP_RSP_REJECTED, 0x48, 0x00, 0x00, 0x19, 0x58,
                AVRCP_PDU_GET_CAPABILITIES, 0x00, 0x00, 0x01, AVRCP_ERR_INVALID_COMMAND
            };
            avrcp_send_frame(&pch, rej2, sizeof(rej2));
            close(ctx->fd);
            return NULL;
        }
        if (ctx->mode == PEER_CAPS_REJECT_INVALID_PARAM) {
            close(ctx->fd);
            return NULL;
        }
    }

    if (ctx->mode == PEER_SUCCESS_INTERLEAVED || ctx->mode == PEER_INTERLEAVED_TX_GAP) {
        // Interleave sink GetCapabilities(0x03) command with tx_label=5 before answering host.
        uint8_t sink_cmd[14] = {0x50, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x03};
        avrcp_send_frame(&pch, sink_cmd, sizeof(sink_cmd));

        // Read host's automatic reply to our GetCapabilities(0x03).
        avrcp_msg auto_rsp;
        if (peer_read_msg(&pch, &auto_rsp) == 0 &&
            auto_rsp.is_response && auto_rsp.tx_label == 5 &&
            auto_rsp.ctype_or_rsp == AVRCP_RSP_IMPLEMENTED &&
            auto_rsp.pdu_id == AVRCP_PDU_GET_CAPABILITIES &&
            auto_rsp.params_len == 2 && auto_rsp.params[0] == 0x03 && auto_rsp.params[1] == 0x00) {
            ctx->saw_interleaved_reply = 1;
            ctx->tx_gap_ms = test_now_ms() - first_req_ms;
        }
    }

    if (ctx->mode == PEER_MISMATCH_TX_LABEL) {
        // Send a GetCapabilities response with mismatched tx_label and no 0x0d first;
        // host must discard it and wait for the matching tx_label response.
        uint8_t wrong_caps[16] = {
            (uint8_t)((((req.tx_label ^ 1u) & 0x0fu) << 4) | 0x02u),
            0x11, 0x0e, AVRCP_RSP_IMPLEMENTED, 0x48, 0x00, 0x00, 0x19, 0x58,
            AVRCP_PDU_GET_CAPABILITIES, 0x00, 0x00, 0x03, 0x03, 0x01, 0x01
        };
        avrcp_send_frame(&pch, wrong_caps, sizeof(wrong_caps));
    }

    uint8_t caps_rsp[16] = {
        (uint8_t)((req.tx_label << 4) | 0x02),
        0x11, 0x0e, AVRCP_RSP_IMPLEMENTED, 0x48, 0x00, 0x00, 0x19, 0x58,
        AVRCP_PDU_GET_CAPABILITIES, 0x00, 0x00, 0x03, 0x03, 0x01,
        (uint8_t)(ctx->mode == PEER_NO_VOL_EVENT ? 0x01 : AVRCP_EVENT_VOLUME_CHANGED)
    };
    avrcp_send_frame(&pch, caps_rsp, sizeof(caps_rsp));

    if (ctx->mode == PEER_NO_VOL_EVENT) {
        close(ctx->fd);
        return NULL;
    }

    if (peer_read_msg(&pch, &req) != 0) {
        close(ctx->fd);
        return NULL;
    }

    if (ctx->mode == PEER_MISMATCH_TX_LABEL) {
        // Send a RegisterNotification REJECTED with mismatched tx_label first;
        // host must discard it and accept the matching INTERIM 0x55.
        uint8_t wrong_reg[14] = {
            (uint8_t)((((req.tx_label ^ 1u) & 0x0fu) << 4) | 0x02u),
            0x11, 0x0e, AVRCP_RSP_REJECTED, 0x48, 0x00, 0x00, 0x19, 0x58,
            AVRCP_PDU_REGISTER_NOTIFICATION, 0x00, 0x00, 0x01, AVRCP_ERR_INVALID_PARAMETER
        };
        avrcp_send_frame(&pch, wrong_reg, sizeof(wrong_reg));
    }

    if (ctx->mode == PEER_REG_REJECTED) {
        uint8_t rej_rsp[14] = {
            (uint8_t)((req.tx_label << 4) | 0x02),
            0x11, 0x0e, AVRCP_RSP_REJECTED, 0x48, 0x00, 0x00, 0x19, 0x58,
            AVRCP_PDU_REGISTER_NOTIFICATION, 0x00, 0x00, 0x01, AVRCP_ERR_INVALID_PARAMETER
        };
        avrcp_send_frame(&pch, rej_rsp, sizeof(rej_rsp));
    } else {
        uint8_t interim_rsp[15] = {
            (uint8_t)((req.tx_label << 4) | 0x02),
            0x11, 0x0e, AVRCP_RSP_INTERIM, 0x48, 0x00, 0x00, 0x19, 0x58,
            AVRCP_PDU_REGISTER_NOTIFICATION, 0x00, 0x00, 0x02, AVRCP_EVENT_VOLUME_CHANGED, 0x55
        };
        if (ctx->mode == PEER_SUCCESS_INTERLEAVED) {
            // Coalesce a sink GetCapabilities(0x02) command (tx_label=9) right after INTERIM
            // in the same write to verify HS_DONE still replies to trailing commands.
            uint8_t post_cmd[14] = {0x90, 0x11, 0x0e, 0x01, 0x48, 0x00, 0x00, 0x19, 0x58, 0x10, 0x00, 0x00, 0x01, 0x02};
            uint8_t batch[29];
            memcpy(batch, interim_rsp, sizeof(interim_rsp));
            memcpy(batch + sizeof(interim_rsp), post_cmd, sizeof(post_cmd));
            avrcp_send_frame(&pch, batch, sizeof(batch));

            avrcp_msg post_rsp;
            if (peer_read_msg(&pch, &post_rsp) == 0 &&
                post_rsp.is_response && post_rsp.tx_label == 9 &&
                post_rsp.ctype_or_rsp == AVRCP_RSP_IMPLEMENTED &&
                post_rsp.pdu_id == AVRCP_PDU_GET_CAPABILITIES) {
                ctx->saw_post_done_reply = 1;
            }
        } else {
            avrcp_send_frame(&pch, interim_rsp, sizeof(interim_rsp));
        }
    }

    close(ctx->fd);
    return NULL;
}

static void run_handshake_case(peer_mode mode, int timeout_ms, bool want_ok, uint8_t want_vol,
                               avrcp_off_reason want_reason, peer_ctx *out_ctx) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        expect_true("socketpair", 0);
        return;
    }
    int one = 1;
    (void)setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    (void)setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    fcntl(sv[0], F_SETFL, O_NONBLOCK);

    peer_ctx ctx = { .fd = sv[1], .mode = mode };
    pthread_t th;
    pthread_create(&th, NULL, peer_thread, &ctx);

    avrcp_channel ch;
    avrcp_channel_init(&ch, sv[0]);
    uint8_t vol = 0;
    avrcp_off_reason reason = AVRCP_OFF_NONE;
    bool ok = avrcp_handshake(&ch, timeout_ms, &vol, &reason);

    pthread_join(th, NULL);
    close(sv[0]);

    expect_true("handshake outcome", ok == want_ok);
    if (want_ok) {
        expect_u64("handshake vol", vol, want_vol);
    }
    expect_u64("handshake reason", reason, want_reason);
    if (out_ctx) *out_ctx = ctx;
}

typedef struct {
    int fd;
    size_t total_read;
} drain_ctx;

static void *drain_peer_thread(void *arg) {
    drain_ctx *d = (drain_ctx *)arg;
    usleep(15000);
    uint8_t buf[512];
    for (;;) {
        ssize_t r = read(d->fd, buf, sizeof(buf));
        if (r > 0) {
            d->total_read += (size_t)r;
        } else if (r == 0 || (r < 0 && errno != EINTR)) {
            break;
        }
    }
    close(d->fd);
    return NULL;
}

static void test_send_frame_edges(void) {
    uint8_t dummy[AVRCP_MAX_FRAME + 1];
    memset(dummy, 0x42, sizeof(dummy));

    avrcp_channel bad_ch;
    avrcp_channel_init(&bad_ch, -1);
    expect_true("send_frame fd < 0 -> false", !avrcp_send_frame(&bad_ch, dummy, 14));
    expect_true("send_frame NULL frame -> false", !avrcp_send_frame(&bad_ch, NULL, 14));

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        avrcp_channel ch;
        avrcp_channel_init(&ch, sv[0]);
        expect_true("send_frame NULL with valid fd -> false", !avrcp_send_frame(&ch, NULL, 14));
        expect_true("send_frame len == 0 -> false", !avrcp_send_frame(&ch, dummy, 0));
        expect_true("send_frame len > AVRCP_MAX_FRAME -> false",
                    !avrcp_send_frame(&ch, dummy, AVRCP_MAX_FRAME + 1u));

        // EPIPE when peer is closed (SO_NOSIGPIPE prevents SIGPIPE termination).
        close(sv[1]);
        expect_true("send_frame EPIPE on closed peer -> false", !avrcp_send_frame(&ch, dummy, 14));
        close(sv[0]);
    } else {
        expect_true("socketpair send_frame guards", 0);
        checks += 3;
    }

    // EAGAIN -> POLLOUT -> write completion with delayed peer drain.
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        int one = 1;
        (void)setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        (void)setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        int sndbuf = 512;
        (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
        fcntl(sv[0], F_SETFL, O_NONBLOCK);

        avrcp_channel ch;
        avrcp_channel_init(&ch, sv[0]);

        size_t prefilled = 0;
        int hit_eagain = 0;
        uint8_t fill[256];
        memset(fill, 0xaa, sizeof(fill));
        for (int i = 0; i < 1024; i++) {
            ssize_t w = write(sv[0], fill, sizeof(fill));
            if (w > 0) {
                prefilled += (size_t)w;
            } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                hit_eagain = 1;
                break;
            } else {
                break;
            }
        }
        expect_true("filled socket to EAGAIN", hit_eagain == 1);

        drain_ctx dctx = { .fd = sv[1], .total_read = 0 };
        pthread_t dth;
        pthread_create(&dth, NULL, drain_peer_thread, &dctx);

        bool sent = avrcp_send_frame(&ch, dummy, AVRCP_MAX_FRAME);
        close(sv[0]);
        pthread_join(dth, NULL);

        expect_true("send_frame recovered from EAGAIN via POLLOUT", sent);
        expect_u64("peer drained prefilled + AVRCP_MAX_FRAME",
                   dctx.total_read, prefilled + AVRCP_MAX_FRAME);
    } else {
        expect_true("socketpair send_frame EAGAIN", 0);
        checks += 2;
    }
}

static void test_handshake_socketpair(void) {
    peer_ctx pc = {0};
    run_handshake_case(PEER_SUCCESS_INTERLEAVED, 1000, true, 0x55, AVRCP_OFF_NONE, &pc);
    expect_true("sink interleaved GetCaps got automatic reply", pc.saw_interleaved_reply == 1);
    expect_true("sink coalesced post-INTERIM command got reply", pc.saw_post_done_reply == 1);

    run_handshake_case(PEER_MISMATCH_TX_LABEL, 1000, true, 0x55, AVRCP_OFF_NONE, NULL);
    run_handshake_case(PEER_NO_VOL_EVENT, 1000, false, 0, AVRCP_OFF_NO_VOL_EVENT, NULL);
    run_handshake_case(PEER_REG_REJECTED, 1000, false, 0, AVRCP_OFF_REJECTED, NULL);
    run_handshake_case(PEER_EOF, 1000, false, 0, AVRCP_OFF_CLOSED, NULL);
    run_handshake_case(PEER_TIMEOUT, 30, false, 0, AVRCP_OFF_TIMEOUT, NULL);

    run_handshake_case(PEER_CAPS_REJECT_ONCE, 1000, true, 0x55, AVRCP_OFF_NONE, &pc);
    expect_true("caps reject once retried with new tx_label", pc.saw_retry_new_label == 1);
    expect_true("caps reject once waited backoff before retry", pc.retry_delay_ms >= 80ULL);
    expect_true("sink command answered during retry backoff", pc.saw_interleaved_reply == 1);

    run_handshake_case(PEER_CAPS_REJECT_TWICE, 1000, false, 0, AVRCP_OFF_REJECTED, &pc);
    expect_u64("caps reject twice sent exactly 2 requests", (uint64_t)pc.caps_req_count, 2);

    run_handshake_case(PEER_CAPS_REJECT_INVALID_PARAM, 1000, false, 0, AVRCP_OFF_REJECTED, &pc);
    expect_u64("caps invalid param did not retry", (uint64_t)pc.caps_req_count, 1);

    run_handshake_case(PEER_INTERLEAVED_TX_GAP, 1000, true, 0x55, AVRCP_OFF_NONE, &pc);
    expect_true("handshake paced consecutive TX frames (>=15ms)", pc.tx_gap_ms >= 15ULL);

    // Direct avrcp_read_frames check: EAGAIN -> 0, data -> 1, EOF -> -1.
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) {
        fcntl(sv[0], F_SETFL, O_NONBLOCK);
        avrcp_channel rch;
        avrcp_channel_init(&rch, sv[0]);
        rx_capture cap = {0};
        expect_true("read_frames EAGAIN -> 0", avrcp_read_frames(&rch, capture_cb, &cap) == 0);
        const uint8_t ping[3] = {0x23, 0x11, 0x0c};
        (void)write(sv[1], ping, sizeof(ping));
        expect_true("read_frames data -> 1", avrcp_read_frames(&rch, capture_cb, &cap) == 1 && cap.count == 1);
        close(sv[1]);
        expect_true("read_frames EOF -> -1", avrcp_read_frames(&rch, capture_cb, &cap) == -1);
        close(sv[0]);
    } else {
        expect_true("socketpair read_frames", 0);
        checks += 2;
    }

    test_send_frame_edges();
}

int main(void) {
    test_wire_vectors();
    test_framing_and_fuzz();
    test_command_replies_and_names();
    test_volume_conversion_and_restore();
    test_anti_echo_guard();
    test_handshake_socketpair();

    expect_u64("[meta] executed assertions", (uint64_t)(checks + 1), kExpectedAssertions);

    printf("%s: avrcp: %d assertions, %d failures\n",
           failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
