// SPDX-License-Identifier: GPL-3.0-only
// Cumulative frame pacing and catch-up reconciliation tests (spec 012 T1).
//
// Exercises src/engine/engine_pacing.h at 1.0x real-time sample rate using exact integer
// frame-to-microsecond arithmetic, plus priming and catch-up jump integration against
// media_tx_write_packet() over a non-blocking socketpair(AF_UNIX, SOCK_STREAM).

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "engine_pacing.h"
#include "ldac_rtp.h"
#include "media_tx.h"

#define kLdacFramesPerCall LDAC_RTP_FRAMES
#define kAptxFramesPerCall 256
#define kAptxRate 48000

// Total assertions main() must execute, including the [meta] self-check:
//   A. LDAC 1.0x table (12) + nf==0 (8) + cumulative deadlines (12) = 32
//   B. aptX priming (4,1,1,1) with media_tx_write_packet             = 17
//   C. Catch-up jump (simple 15 + calls=2 15 + edge 3 + no-jump 6) = 39
//   D. poll_timeout_ms & saturating arithmetic edges                = 13
//   E. Negative controls / permanent mutation guards                =  5
//   F. 1200-frame pacing/catch-up (12) & jitter headroom (10)       = 22
//   G. variable frame pacing (29) + catch-up/clamp/multi-call (18)  = 47
//   [meta] self-count                                               =  1
#define kExpectedAssertions 176

static int checks;
static int failures;

static void expect_eq_u64(const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %llu, want %llu\n", what, (unsigned long long)got,
               (unsigned long long)want);
        failures++;
    }
}

static void expect_eq_i(const char *what, int got, int want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %d, want %d\n", what, got, want);
        failures++;
    }
}

static void expect_true(const char *what, int cond) {
    checks++;
    if (!cond) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static int structural_calls(int nf, int rate) {
    int frame_samples = rate > 48000 ? kLdacFramesPerCall * 2 : kLdacFramesPerCall;
    return nf * frame_samples / kLdacFramesPerCall;
}

static uint64_t expected_ldac_us_1x(int calls, int rate) {
    return (uint64_t)calls * (uint64_t)kLdacFramesPerCall * 1000000ULL / (uint64_t)rate;
}

static int setup_capped_pair(int sv[2], size_t pkt_len, media_tx_counts *c) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) return -1;
    int fl0 = fcntl(sv[0], F_GETFL, 0);
    int fl1 = fcntl(sv[1], F_GETFL, 0);
    if (fl0 < 0 || fl1 < 0) goto fail;
    if (fcntl(sv[0], F_SETFL, fl0 | O_NONBLOCK) != 0) goto fail;
    if (fcntl(sv[1], F_SETFL, fl1 | O_NONBLOCK) != 0) goto fail;
    memset(c, 0, sizeof *c);
    if (media_tx_cap_apply(sv[0], pkt_len, &c->cap_requested, &c->cap_effective) != 0) goto fail;
    if (c->cap_effective != pkt_len) goto fail;
    return 0;
fail:
    close(sv[0]);
    close(sv[1]);
    sv[0] = -1;
    sv[1] = -1;
    return -1;
}

static void drain_peer(int peer_fd) {
    uint8_t sink[1024];
    while (read(peer_fd, sink, sizeof sink) > 0) {
    }
}

static void test_section_a_ldac(void) {
    static const int rates[] = {44100, 48000, 88200, 96000};

    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        int rate = rates[r];
        for (int nf = 1; nf <= 3; nf++) {
            int calls = structural_calls(nf, rate);
            char label[96];
            snprintf(label, sizeof label, "LDAC 1.0x rate=%d nf=%d calls=%d", rate, nf, calls);
            expect_eq_u64(label, engine_packet_us(calls, kLdacFramesPerCall, rate),
                          expected_ldac_us_1x(calls, rate));
        }
    }

    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++) {
        int rate = rates[r];
        int calls = structural_calls(1, rate);
        char label[96];
        snprintf(label, sizeof label, "LDAC nf=0 calls >= 1 rate=%d", rate);
        expect_true(label, calls >= 1);
        snprintf(label, sizeof label, "LDAC calls=0 clamp rate=%d", rate);
        expect_eq_u64(label, engine_packet_us(0, kLdacFramesPerCall, rate),
                      expected_ldac_us_1x(1, rate));
    }

    const uint64_t t0 = 1000000ULL;

    // 48000 Hz q0 (2 calls/pkt): 3rd packet = t0 + 16000 us (no drift)
    uint64_t sched = 0, period = 0, last = 0;
    uint64_t d1 = engine_pacing_deadline_us(t0, &sched, 2, kLdacFramesPerCall, 48000, 0, last, &period);
    expect_eq_u64("LDAC 48k q0 pkt 1", d1, t0 + 5333ULL);
    uint64_t d2 = engine_pacing_deadline_us(t0, &sched, 2, kLdacFramesPerCall, 48000, 1, d1, &period);
    expect_eq_u64("LDAC 48k q0 pkt 2", d2, t0 + 10666ULL);
    uint64_t d3 = engine_pacing_deadline_us(t0, &sched, 2, kLdacFramesPerCall, 48000, 1, d2, &period);
    expect_eq_u64("LDAC 48k q0 pkt 3 (no drift)", d3, t0 + 16000ULL);

    // 48000 Hz q1 (3 calls/pkt): 1st = t0 + 8000, 2nd = t0 + 16000
    sched = 0;
    d1 = engine_pacing_deadline_us(t0, &sched, 3, kLdacFramesPerCall, 48000, 0, 0, &period);
    expect_eq_u64("LDAC 48k q1 pkt 1", d1, t0 + 8000ULL);
    d2 = engine_pacing_deadline_us(t0, &sched, 3, kLdacFramesPerCall, 48000, 1, d1, &period);
    expect_eq_u64("LDAC 48k q1 pkt 2", d2, t0 + 16000ULL);

    // 48000 Hz q2 (6 calls/pkt): 1st = t0 + 16000, 2nd = t0 + 32000
    sched = 0;
    d1 = engine_pacing_deadline_us(t0, &sched, 6, kLdacFramesPerCall, 48000, 0, 0, &period);
    expect_eq_u64("LDAC 48k q2 pkt 1", d1, t0 + 16000ULL);
    d2 = engine_pacing_deadline_us(t0, &sched, 6, kLdacFramesPerCall, 48000, 1, d1, &period);
    expect_eq_u64("LDAC 48k q2 pkt 2", d2, t0 + 32000ULL);

    // 96000 Hz (2 calls/frame, nf=1): period = 2666, 3rd pkt = t0 + 8000
    sched = 0;
    d1 = engine_pacing_deadline_us(t0, &sched, 2, kLdacFramesPerCall, 96000, 0, 0, &period);
    expect_eq_u64("LDAC 96k nf=1 period", period, 2666ULL);
    expect_eq_u64("LDAC 96k nf=1 pkt 1", d1, t0 + 2666ULL);
    d2 = engine_pacing_deadline_us(t0, &sched, 2, kLdacFramesPerCall, 96000, 1, d1, &period);
    expect_eq_u64("LDAC 96k nf=1 pkt 2", d2, t0 + 5333ULL);
    d3 = engine_pacing_deadline_us(t0, &sched, 2, kLdacFramesPerCall, 96000, 1, d2, &period);
    expect_eq_u64("LDAC 96k nf=1 pkt 3", d3, t0 + 8000ULL);

    // 44100 Hz, 441 packets (nf=1): exact t0 + 1280000 us
    sched = 0;
    last = 0;
    int closed = 0;
    uint64_t d_last = 0;
    for (int i = 0; i < 441; i++) {
        d_last = engine_pacing_deadline_us(t0, &sched, 1, kLdacFramesPerCall, 44100, closed, last, &period);
        last = d_last;
        closed = 1;
    }
    expect_eq_u64("LDAC 44.1k 441 pkts exact", d_last, t0 + 1280000ULL);
}

static void test_section_b_aptx_priming(void) {
    int sv[2] = {-1, -1};
    media_tx_counts c;
    uint8_t pkt[kAptxFramesPerCall];
    memset(pkt, 0x5a, sizeof pkt);

    int ok = setup_capped_pair(sv, sizeof pkt, &c);
    expect_true("aptX priming socketpair + cap", ok == 0);
    if (ok != 0) {
        checks += 16;
        failures += 16;
        return;
    }

    static const int blocks[4] = {4, 1, 1, 1};
    static const uint64_t want_rel[4] = {21333ULL, 26666ULL, 32000ULL, 37333ULL};
    const uint64_t t0 = 5000000ULL;
    uint64_t sched = 0;
    uint64_t prev_deadline = 0;

    for (int i = 0; i < 4; i++) {
        uint64_t period = 0;
        uint64_t dl = engine_pacing_deadline_us(t0, &sched, blocks[i], kAptxFramesPerCall,
                                                kAptxRate, c.slot_closed, c.last_deadline_us, &period);
        char label[96];
        snprintf(label, sizeof label, "aptX priming pkt %d deadline rel", i + 1);
        expect_eq_u64(label, dl - t0, want_rel[i]);
        snprintf(label, sizeof label, "aptX priming pkt %d monotonic", i + 1);
        expect_true(label, dl > prev_deadline);
        prev_deadline = dl;

        media_tx_result r = media_tx_write_packet(sv[0], pkt, sizeof pkt, dl, period, dl, &c);
        snprintf(label, sizeof label, "aptX priming pkt %d accepted", i + 1);
        expect_eq_i(label, (int)r, (int)MEDIA_TX_ACCEPTED);
        drain_peer(sv[1]);
    }

    expect_eq_u64("aptX priming c.packets", c.packets, 4ULL);
    expect_eq_u64("aptX priming c.dropped_late", c.dropped_late, 0ULL);
    expect_eq_i("aptX priming c.slot_closed", c.slot_closed, 1);
    expect_eq_u64("aptX priming c.last_deadline_us", c.last_deadline_us, t0 + 37333ULL);

    close(sv[0]);
    close(sv[1]);
}

static void test_section_c_catchup(void) {
    const uint64_t t0 = 2000000ULL;
    const int rate = 48000;
    const int fpc = 128;
    const uint64_t max_behind = 2400ULL;
    uint8_t pkt[256];
    memset(pkt, 0x3c, sizeof pkt);

    // Case 1: simple catch-up jump (0 calls pending before stall)
    {
        int sv[2] = {-1, -1};
        media_tx_counts c;
        int ok = setup_capped_pair(sv, sizeof pkt, &c);
        expect_true("catchup simple socketpair + cap", ok == 0);
        if (ok != 0) {
            checks += 14;
            failures += 14;
        } else {
            uint64_t consumed = fpc;
            uint64_t sched = 0;
            uint64_t period = 0;
            uint64_t dl = engine_pacing_deadline_us(t0, &sched, 1, fpc, rate, c.slot_closed,
                                                    c.last_deadline_us, &period);
            (void)media_tx_write_packet(sv[0], pkt, sizeof pkt, dl, period, dl, &c);
            drain_peer(sv[1]);

            uint64_t now = t0 + 200000ULL;
            uint64_t due = engine_us_to_frames(now - t0, rate); // 9600
            int jumped = engine_pacing_catchup(due, &consumed, &sched, max_behind, fpc, rate,
                                               c.slot_closed, c.last_deadline_us, t0);
            expect_eq_i("catchup simple jumped", jumped, 1);
            expect_eq_u64("catchup simple consumed == due - 128", consumed, due - (uint64_t)fpc);
            expect_eq_u64("catchup simple sched == consumed", sched, consumed);

            for (int i = 0; i < 5; i++) {
                consumed += (uint64_t)fpc;
                uint64_t prev = c.last_deadline_us;
                dl = engine_pacing_deadline_us(t0, &sched, 1, fpc, rate, c.slot_closed,
                                               c.last_deadline_us, &period);
                now = dl;
                char label[96];
                snprintf(label, sizeof label, "catchup simple post pkt %d > last_deadline", i + 1);
                expect_true(label, dl > prev);
                media_tx_result r = media_tx_write_packet(sv[0], pkt, sizeof pkt, dl, period, now, &c);
                snprintf(label, sizeof label, "catchup simple post pkt %d accepted", i + 1);
                expect_eq_i(label, (int)r, (int)MEDIA_TX_ACCEPTED);
                drain_peer(sv[1]);
            }
            expect_true("catchup simple 0 drops and 6 packets", c.dropped_late == 0 && c.packets == 6);
            close(sv[0]);
            close(sv[1]);
        }
    }

    // Case 2: callsSinceEmit = 2 pending before stall (consumed - sched == 256)
    {
        int sv[2] = {-1, -1};
        media_tx_counts c;
        int ok = setup_capped_pair(sv, sizeof pkt, &c);
        expect_true("catchup calls=2 socketpair + cap", ok == 0);
        if (ok != 0) {
            checks += 14;
            failures += 14;
        } else {
            uint64_t consumed = 2ULL * (uint64_t)fpc;
            uint64_t sched = 0;
            uint64_t period = 0;
            uint64_t dl = engine_pacing_deadline_us(t0, &sched, 2, fpc, rate, c.slot_closed,
                                                    c.last_deadline_us, &period);
            (void)media_tx_write_packet(sv[0], pkt, sizeof pkt, dl, period, dl, &c);
            drain_peer(sv[1]);

            // Two silent encode calls before the stall
            int calls_since_emit = 2;
            consumed += 2ULL * (uint64_t)fpc;

            uint64_t now = t0 + 200000ULL;
            uint64_t due = engine_us_to_frames(now - t0, rate); // 9600
            int jumped = engine_pacing_catchup(due, &consumed, &sched, max_behind, fpc, rate,
                                               c.slot_closed, c.last_deadline_us, t0);
            expect_eq_i("catchup calls=2 jumped", jumped, 1);
            expect_eq_u64("catchup calls=2 consumed == due - 128", consumed, due - (uint64_t)fpc);
            expect_eq_u64("catchup calls=2 pending preserved (256)", consumed - sched, 256ULL);

            // Next call emits with calls_since_emit = 3, then 4 more packets with calls = 2
            for (int i = 0; i < 5; i++) {
                int calls = (i == 0) ? (calls_since_emit + 1) : 2;
                consumed += (uint64_t)(i == 0 ? 1 : 2) * (uint64_t)fpc;
                uint64_t prev = c.last_deadline_us;
                dl = engine_pacing_deadline_us(t0, &sched, calls, fpc, rate, c.slot_closed,
                                               c.last_deadline_us, &period);
                now = dl;
                char label[96];
                snprintf(label, sizeof label, "catchup calls=2 post pkt %d > last_deadline", i + 1);
                expect_true(label, dl > prev);
                media_tx_result r = media_tx_write_packet(sv[0], pkt, sizeof pkt, dl, period, now, &c);
                snprintf(label, sizeof label, "catchup calls=2 post pkt %d accepted", i + 1);
                expect_eq_i(label, (int)r, (int)MEDIA_TX_ACCEPTED);
                drain_peer(sv[1]);
            }
            expect_true("catchup calls=2 0 drops and 6 packets", c.dropped_late == 0 && c.packets == 6);
            close(sv[0]);
            close(sv[1]);
        }
    }

    // Case 3: edge case where last_deadline_us is ahead of scheduled_frames
    {
        uint64_t consumed = 1000ULL;
        uint64_t sched = 500ULL;
        uint64_t last_dl = t0 + 300000ULL; // 14400 frames @ 48kHz
        uint64_t due = 10000ULL;
        int jumped = engine_pacing_catchup(due, &consumed, &sched, max_behind, fpc, rate, 1, last_dl, t0);
        expect_eq_i("catchup edge jumped", jumped, 1);
        expect_eq_u64("catchup edge sched floored to min_frames", sched, 14400ULL);
        uint64_t period = 0;
        uint64_t dl = engine_pacing_deadline_us(t0, &sched, 1, fpc, rate, 1, last_dl, &period);
        expect_true("catchup edge next deadline > last_deadline_us", dl > last_dl);
    }

    // Case 4: no jump (due <= consumed + max_behind)
    {
        uint64_t consumed = 1000ULL;
        uint64_t sched = 872ULL;
        int j1 = engine_pacing_catchup(consumed + max_behind - 1ULL, &consumed, &sched, max_behind,
                                       fpc, rate, 1, t0 + 18000ULL, t0);
        expect_eq_i("catchup below limit returns 0", j1, 0);
        expect_eq_u64("catchup below limit consumed unchanged", consumed, 1000ULL);
        expect_eq_u64("catchup below limit sched unchanged", sched, 872ULL);

        int j2 = engine_pacing_catchup(consumed + max_behind, &consumed, &sched, max_behind,
                                       fpc, rate, 1, t0 + 18000ULL, t0);
        expect_eq_i("catchup at limit returns 0", j2, 0);
        expect_eq_u64("catchup at limit consumed unchanged", consumed, 1000ULL);
        expect_eq_u64("catchup at limit sched unchanged", sched, 872ULL);
    }
}

static void test_section_d_poll_and_saturation(void) {
    expect_eq_i("poll now == limit -> 0",
                engine_pacing_poll_timeout_ms(116000ULL, 100000ULL, 16000ULL, 1, 5), 0);
    expect_eq_i("poll now > limit -> 0",
                engine_pacing_poll_timeout_ms(120000ULL, 100000ULL, 16000ULL, 1, 5), 0);
    expect_eq_i("poll rem=1us -> 1ms",
                engine_pacing_poll_timeout_ms(115999ULL, 100000ULL, 16000ULL, 1, 5), 1);
    expect_eq_i("poll rem=999us -> 1ms",
                engine_pacing_poll_timeout_ms(115001ULL, 100000ULL, 16000ULL, 1, 5), 1);
    expect_eq_i("poll rem=200ms -> max_slice_ms=5",
                engine_pacing_poll_timeout_ms(100000ULL, 284000ULL, 16000ULL, 1, 5), 5);
    expect_eq_i("poll rem=3500us -> 3ms",
                engine_pacing_poll_timeout_ms(100000ULL, 103500ULL, 0ULL, 0, 10), 3);
    expect_eq_i("poll max_slice_ms <= 0 -> 0",
                engine_pacing_poll_timeout_ms(0ULL, 100000ULL, 16000ULL, 1, 0), 0);
    expect_eq_i("poll deadline UINT64_MAX saturates -> max_slice_ms",
                engine_pacing_poll_timeout_ms(100000ULL, UINT64_MAX, 16000ULL, 1, 5), 5);
    expect_eq_u64("frames_to_us(UINT64_MAX, 48000) saturates",
                  engine_frames_to_us(UINT64_MAX, 48000), UINT64_MAX);
    expect_eq_u64("us_to_frames(UINT64_MAX, 48000) exact q/r path",
                  engine_us_to_frames(UINT64_MAX, 48000), 885443715538058477ULL);
    expect_eq_u64("us_to_frames(UINT64_MAX, 2000000) saturates",
                  engine_us_to_frames(UINT64_MAX, 2000000), UINT64_MAX);
    expect_eq_u64("frames_to_us(rate=0) -> 0", engine_frames_to_us(1000ULL, 0), 0ULL);
    expect_eq_u64("us_to_frames(rate=0) -> 0", engine_us_to_frames(1000ULL, 0), 0ULL);
}

static void test_section_e_negative_controls(void) {
    uint64_t aptx_1 = engine_packet_us(1, kAptxFramesPerCall, kAptxRate);
    uint64_t scaled_85 = (256ULL * 1000000ULL * 85ULL) / (48000ULL * 100ULL);
    expect_eq_u64("neg: aptX 1 call == 5333 us", aptx_1, 5333ULL);
    expect_true("neg: aptX 1 call != 4533 us (no 85/100)", aptx_1 != 4533ULL && aptx_1 != scaled_85);
    expect_true("neg: 48k 1 call != 2 calls",
                engine_packet_us(1, kLdacFramesPerCall, 48000) !=
                    engine_packet_us(2, kLdacFramesPerCall, 48000));
    expect_true("neg: 96k 1 call != 2 calls",
                engine_packet_us(1, kLdacFramesPerCall, 96000) !=
                    engine_packet_us(2, kLdacFramesPerCall, 96000));

    uint64_t sched = 0;
    uint64_t d1 = engine_pacing_deadline_us(0ULL, &sched, 2, kLdacFramesPerCall, 48000, 0, 0ULL, NULL);
    uint64_t d2 = engine_pacing_deadline_us(0ULL, &sched, 2, kLdacFramesPerCall, 48000, 1, d1, NULL);
    uint64_t d3 = engine_pacing_deadline_us(0ULL, &sched, 2, kLdacFramesPerCall, 48000, 1, d2, NULL);
    expect_true("neg: q0 3rd cumulative deadline != 3 * period",
                d3 != 3ULL * engine_packet_us(2, kLdacFramesPerCall, 48000));
}

static void test_section_f_large_frame_and_jitter(void) {
    const uint64_t t0 = 3000000ULL;
    const int rate = 48000;
    const int fpc = 1200;
    const uint64_t period_want = 25000ULL;
    const uint64_t max_behind = 2400ULL; // 0.050 s @ 48 kHz

    // 1000 consecutive 1200-sample calls @ 48 kHz: exact zero drift
    uint64_t sched = 0, last = 0, period = 0;
    int closed = 0;
    int mismatches = 0;
    for (int k = 1; k <= 1000; k++) {
        uint64_t dl = engine_pacing_deadline_us(t0, &sched, 1, fpc, rate, closed, last, &period);
        if (dl != t0 + period_want * (uint64_t)k || period != period_want) mismatches++;
        last = dl;
        closed = 1;
    }
    expect_eq_u64("1200@48k period_us", period, period_want);
    expect_eq_i("1200@48k 1000 calls zero drift mismatches", mismatches, 0);
    expect_eq_u64("1200@48k 1000th deadline exact", last, t0 + period_want * 1000ULL);

    // Catch-up jump with frames=1200, max_behind=2400 (0.050 s)
    {
        uint64_t consumed = 1200ULL;
        uint64_t s = 0;
        uint64_t due = 9600ULL; // 200 ms > 1200 + 2400
        int jumped = engine_pacing_catchup(due, &consumed, &s, max_behind, fpc, rate, 0, 0, t0);
        expect_eq_i("1200@48k catchup jump", jumped, 1);
        expect_eq_u64("1200@48k catchup consumed == due - 1200", consumed, 8400ULL);
        expect_eq_u64("1200@48k catchup pending preserved (1200)", s, 7200ULL);
    }

    // No jump at limit (due == consumed + max_behind)
    {
        uint64_t consumed = 1200ULL;
        uint64_t s = 0;
        int jumped = engine_pacing_catchup(3600ULL, &consumed, &s, max_behind, fpc, rate, 0, 0, t0);
        expect_eq_i("1200@48k catchup at limit returns 0", jumped, 0);
        expect_eq_u64("1200@48k catchup at limit consumed unchanged", consumed, 1200ULL);
        expect_eq_u64("1200@48k catchup at limit sched unchanged", s, 0ULL);
    }

    // Catch-up slot_closed floor
    {
        uint64_t consumed = 1200ULL;
        uint64_t s = 0;
        uint64_t last_dl = t0 + 200000ULL; // 9600 frames @ 48 kHz
        uint64_t due = 9600ULL;
        int jumped = engine_pacing_catchup(due, &consumed, &s, max_behind, fpc, rate, 1, last_dl, t0);
        expect_eq_i("1200@48k catchup floor jumped", jumped, 1);
        expect_eq_u64("1200@48k catchup floor sched == 9600", s, 9600ULL);
        uint64_t next_dl = engine_pacing_deadline_us(t0, &s, 1, fpc, rate, 1, last_dl, NULL);
        expect_true("1200@48k catchup floor next deadline > last_dl", next_dl > last_dl);
    }

    // Jitter headroom sizing (20 ms floor after one frames_per_call read, clamped to max_queued)
    expect_eq_u64("jitter 128@48k base 1440 unchanged",
                  engine_pacing_jitter_frames(1440u, 128, 48000, 20000u, 12000u), 1440ULL);
    expect_eq_u64("jitter 256@48k base 1440 unchanged",
                  engine_pacing_jitter_frames(1440u, 256, 48000, 20000u, 12000u), 1440ULL);
    expect_eq_u64("jitter 128@96k base 2880 unchanged",
                  engine_pacing_jitter_frames(2880u, 128, 96000, 20000u, 24000u), 2880ULL);
    expect_eq_u64("jitter 1200@48k raised to 2160 (45 ms)",
                  engine_pacing_jitter_frames(1440u, 1200, 48000, 20000u, 12000u), 2160ULL);
    expect_eq_u64("jitter 1200@48k clamped to max_queued 1800",
                  engine_pacing_jitter_frames(1440u, 1200, 48000, 20000u, 1800u), 1800ULL);
    expect_eq_u64("jitter invalid frames=0 returns base",
                  engine_pacing_jitter_frames(1440u, 0, 48000, 20000u, 12000u), 1440ULL);
    expect_eq_u64("jitter invalid frames=-1 returns base",
                  engine_pacing_jitter_frames(1440u, -1, 48000, 20000u, 12000u), 1440ULL);
    expect_eq_u64("jitter invalid rate=0 returns base",
                  engine_pacing_jitter_frames(1440u, 1200, 0, 20000u, 12000u), 1440ULL);
    expect_eq_u64("jitter invalid rate=-48000 returns base",
                  engine_pacing_jitter_frames(1440u, 1200, -48000, 20000u, 12000u), 1440ULL);
    expect_eq_u64("jitter invalid frames=0 clamps base to max_queued",
                  engine_pacing_jitter_frames(5000u, 0, 48000, 20000u, 1800u), 1800ULL);
}

static void test_section_g_variable_frames(void) {
    static const int seq[] = {576, 720, 912, 1200, 2400, 1200, 912, 720, 576};
    static const uint64_t want_periods[] = {
        12000ULL, 15000ULL, 19000ULL, 25000ULL, 50000ULL, 25000ULL, 19000ULL, 15000ULL, 12000ULL,
    };
    const int rate = 48000;
    const uint64_t t0 = 4000000ULL;
    uint64_t sched = 0;
    uint64_t prev = 0;
    uint64_t cum_us = 0;
    int closed = 0;

    for (size_t i = 0; i < sizeof seq / sizeof seq[0]; i++) {
        uint64_t period = 0;
        uint64_t dl = engine_pacing_deadline_us(t0, &sched, seq[i], 1, rate, closed, prev, &period);
        cum_us += want_periods[i];
        char label[96];
        snprintf(label, sizeof label, "var[%zu] frames=%d period_us", i, seq[i]);
        expect_eq_u64(label, period, want_periods[i]);
        snprintf(label, sizeof label, "var[%zu] frames=%d monotonic", i, seq[i]);
        expect_true(label, dl > prev);
        snprintf(label, sizeof label, "var[%zu] frames=%d cumulative deadline", i, seq[i]);
        expect_eq_u64(label, dl - t0, cum_us);
        prev = dl;
        closed = 1;
    }

    expect_eq_u64("var total scheduled frames == 9216", sched, 9216ULL);
    expect_eq_u64("var total elapsed us == 192000 (zero drift)", prev - t0, 192000ULL);

    // (a) catch-up with variable callFrames and pending un-emitted frames (n == 0 before stall)
    {
        static const struct {
            int call_frames;
            uint64_t pending;
            uint64_t max_behind;
        } cases[] = {
            {576, 576ULL, 2400ULL},
            {1200, 720ULL, 2400ULL},
            {2400, 912ULL, 4800ULL},
        };
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            int cf = cases[i].call_frames;
            uint64_t pending = cases[i].pending;
            uint64_t consumed = 2000ULL;
            uint64_t s = consumed - pending;
            uint64_t due = consumed + cases[i].max_behind + (uint64_t)cf + 1000ULL;
            int jumped = engine_pacing_catchup(due, &consumed, &s, cases[i].max_behind, cf, rate,
                                               0, 0ULL, t0);
            char label[96];
            snprintf(label, sizeof label, "var catchup cf=%d jumped", cf);
            expect_eq_i(label, jumped, 1);
            snprintf(label, sizeof label, "var catchup cf=%d consumed == due - cf", cf);
            expect_eq_u64(label, consumed, due - (uint64_t)cf);
            snprintf(label, sizeof label, "var catchup cf=%d pending preserved", cf);
            expect_eq_u64(label, consumed - s, pending);
            consumed += (uint64_t)cf;
            uint64_t dl = engine_pacing_deadline_us(t0, &s, (int)(pending + (uint64_t)cf), 1,
                                                    rate, 0, 0ULL, NULL);
            snprintf(label, sizeof label, "var catchup cf=%d next deadline at due", cf);
            expect_eq_u64(label, dl - t0, engine_frames_to_us(due, rate));
        }
    }

    // (b) slot_closed floor clamp with variable callFrames and pending frames
    {
        int cf = 1200;
        uint64_t pending = 576ULL;
        uint64_t consumed = 2000ULL;
        uint64_t s = consumed - pending;
        uint64_t last_dl = t0 + 250000ULL; // 12000 frames @ 48 kHz
        uint64_t due = 9600ULL;
        int jumped = engine_pacing_catchup(due, &consumed, &s, 2400ULL, cf, rate, 1, last_dl, t0);
        expect_eq_i("var catchup slot_closed jumped", jumped, 1);
        expect_eq_u64("var catchup slot_closed sched floored to 12000", s, 12000ULL);
        uint64_t next_dl = engine_pacing_deadline_us(t0, &s, (int)(pending + (uint64_t)cf), 1,
                                                     rate, 1, last_dl, NULL);
        expect_true("var catchup slot_closed next deadline > last_dl", next_dl > last_dl);
    }

    // (c) multi-call framesSinceEmit accumulation before emission: 576 + 720 = 1296 -> 27000 us
    {
        uint64_t s = 0;
        uint64_t period = 0;
        uint64_t frames_since_emit = 576ULL + 720ULL;
        uint64_t dl = engine_pacing_deadline_us(t0, &s, (int)frames_since_emit, 1, rate, 0, 0ULL,
                                                &period);
        expect_eq_u64("var multi-call period_us == 27000", period, 27000ULL);
        expect_eq_u64("var multi-call sched == 1296", s, 1296ULL);
        expect_eq_u64("var multi-call deadline rel == 27000", dl - t0, 27000ULL);
    }
}

int main(void) {
    test_section_a_ldac();
    test_section_b_aptx_priming();
    test_section_c_catchup();
    test_section_d_poll_and_saturation();
    test_section_e_negative_controls();
    test_section_f_large_frame_and_jitter();
    test_section_g_variable_frames();

    int executed = checks + 1;
    checks++;
    if (executed != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", executed,
               kExpectedAssertions);
        failures++;
    }
    printf("%s: engine pacing: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks,
           failures);
    return failures != 0;
}
