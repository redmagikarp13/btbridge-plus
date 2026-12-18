// SPDX-License-Identifier: GPL-3.0-only
// Queue discipline of the media sender: does one RTP packet really become one SDU, with no radio
// involved? Exercises src/engine/media_tx.h over a socketpair, offline.
//
// What is being reproduced here, and why it is worth a test instead of a comment: the media fd is a
// SOCK_STREAM, so the consumer on the other end -- not us -- decides where each read stops. That
// consumer takes at most 895 bytes per cycle, and never more than one chunk in a cycle. 895 is a
// number this tree already owns and can cite: tools/tone.m:82 records the channel's outMTU as
// "895 measured", src/codec/aptx_rtp.h:209 sizes a packet against "the 895-byte media MTU this
// headset reported", SDUs of exactly 895 bytes are in our own captures of this link, and
// src/engine/BridgeEngine.m:465-468 states the consequence this harness exists to avoid
// ("measured: coalesced SDUs silence the sink"). So the read size below is not a choice made to
// make a test pass, it is the reader we have to satisfy.
// Our packets are 673 B. Whenever two packets sit in the send queue at once, one read of 895 takes
// part of a second one with it and two RTP packets leave as a single SDU; the sink loses frame sync
// and goes quiet.
//
// The fix under test is capacity, not timing: cap SO_SNDBUF at exactly one packet and the queue
// physically cannot hold the second packet a fusion needs. The producer-side signals that would
// otherwise be used for this (SO_NWRITE, ioctl(FIONWRITE), FIONREAD on our own fd) all read 0 on
// this socket family -- measured, which is why tools/tone.m used to spin on one of them believing it
// saw the queue. write() returning EAGAIN with 0 bytes accepted is the only signal here that sees
// what is queued, so media_tx.h turns it into the gate.
//
// Geometry, kept out of the header on purpose: 673 is a *test input* here because that is the
// length our LDAC 48 kHz packets had in every capture (12 B RTP + 1 B media header + 6/3/2 frames of
// 110/220/330 B, i.e. 330/660/990 kbps alike). It is not a production constant, and the same cases
// run again at 64 B to prove the behaviour belongs to "one packet" and not to that number. The
// encoder's ceiling LDAC_RTP_MAX_PACKET = 692 (src/codec/ldac_rtp.h:28) is a buffer bound, not a
// cap: capping at 692 leaves 19 B of slack, and slack is the failure mode (case 4).
//
// Timing is deliberately NOT asserted anywhere below. Byte counts per read, errno and bytes accepted
// per write are invariants that hold even when a thread is descheduled. The negative control is
// staged -- fill the queue while the reader is held, then release it -- for exactly that reason:
// fusion follows from capacity, so the control must fail on purpose, by construction, not by luck.

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "media_tx.h"

#define kPacketBytes 673      // measured wire length of our LDAC 48 kHz packet; a test input only
#define kSmallPacket 64       // same cases again at a length nothing in this tree hard-codes
#define kReaderChunk 895      // the largest read the consumer we measured ever asks for, per cycle
#define kReaderSleepUs 8000   // that consumer's observed cycle; the producer runs faster than it
#define kPeriodUs 16000       // one packet at 48 kHz, 6 frames of 128: 16 ms, ~62.5 pkt/s
#define kCappedPackets 24     // packets pushed through a capped pair per run
#define kUncappedPackets 40   // writes attempted in the uncapped control before giving up
#define kCappedRuns 5         // case 2 runs: 3 at kPacketBytes + 2 at kSmallPacket
#define kControlRuns 2        // case 3 runs
#define kMaxReads 512         // ring of observed read lengths (40 * 673 / 895 < 31)
#define kWaitBudgetUs 5000000L // hard ceiling for any loop that waits for the consumer

// Total assertions main() must execute, counting the [meta] self-check. Breakdown:
//   case 1 whole-or-nothing    22 (11 per length, 2 lengths)
//   case 2 one SDU per packet  25 (5 per run, 5 runs)
//   case 3 negative control    10 (5 per run, 2 runs)
//   case 4 2n-1 unsafe         32 (16 per length, 2 lengths)
//   case 5 re-cap              28 (14 per length, 2 lengths)
//   case 6 deadline/drop       17 (13 as before + 4 pinning what worst_stall_us means)
//   case 6b saturated budget    4 (deadline + budget must saturate, never wrap)
//   case 7 clock               11
//   case 8 caller guards        4
//   case 9 re-cap round trip   22 (11 per length, 2 lengths: a re-cap that reads back short is refused
//                                  before write and books nothing, and a legitimate busy-queue re-cap
//                                  is booked once instead of once per packet)
//   case 10 drop before re-cap   5 (closed-slot and over-budget drops fire before re-cap/setsockopt)
//   case 11 cumulative priming   6 (priming blocks=4,1,1,1 produces monotonic deadlines and 0 drops;
//                                  LDAC q0/q1/q2 frame accumulation stays exact)
//   case 12 first-cap refusal   12 (4 kernel clamp, 4 pre-occupied queue, 4 invalid inputs)
//   case 13 drain before recap  16 (5 ready-probe unit checks, 7 guarded 673<->669 alternation,
//                                   4 unguarded 673+669=1342 B fusion control)
//   [meta] self-count           1
// The number is pinned so a case that returns early, or a row silently skipped, trips the [meta]
// guard even when every check that did run passed. Each early return adds the assertions its case
// would have executed, so a bail reports the shortfall instead of hiding it.
#define kExpectedAssertions 215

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

static uint64_t monotonic_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

// Bytes waiting on the peer's side of the pair. Measured: the writer's own FIONREAD and SO_NWRITE
// both read 0 here while the peer sees every byte, so this is how the harness confirms "0 bytes
// accepted" instead of inferring it from a return value.
static int peer_queued(int fd) {
    int avail = -1;
    if (ioctl(fd, FIONREAD, &avail) != 0) return -1;
    return avail;
}

// Both ends non-blocking, always. The producer's fd has to be for EAGAIN to be the signal at all,
// and the reading end has to be because a hand-written read in a deterministic case must report an
// empty queue rather than park the harness: an assertion that blocks forever is not an assertion.
// (The first version of this file hung exactly there: a drain read on a blocking fd, at the point
// where the queue had already emptied.)
static int open_pair(int sv[2]) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        printf("FAIL: socketpair: %s\n", strerror(errno));
        return -1;
    }
    fcntl(sv[0], F_SETFL, O_NONBLOCK); // the producer's fd, as in the tool
    fcntl(sv[1], F_SETFL, O_NONBLOCK); // the consumer's fd, so a drain read cannot park the harness
    return 0;
}

// The consumer being emulated: one read of at most kReaderChunk bytes per cycle, which is what the
// pipe feeding the sink actually does with our stream. `paused` holds it without closing the fd, so
// the staged cases get a queue depth that is a consequence of capacity rather than of scheduling.
typedef struct {
    int fd;
    size_t chunk;
    useconds_t sleep_us;
    atomic_int stop;
    atomic_int paused;
    size_t len[kMaxReads];
    int count;
    int overflow;
    size_t merges; // returns longer than one packet: more than one RTP packet in a single read
    size_t exact;  // returns of exactly one packet
    size_t shorts; // returns shorter than one packet but > 0
    size_t bytes;
    size_t max_len;
} reader;

static void *reader_main(void *arg) {
    reader *r = (reader *)arg;
    unsigned char buf[kReaderChunk];
    for (;;) {
        if (atomic_load(&r->stop)) break;
        if (atomic_load(&r->paused)) { usleep(200); continue; }
        ssize_t got = read(r->fd, buf, r->chunk);
        if (got > 0) {
            if (r->count < kMaxReads) r->len[r->count] = (size_t)got;
            else r->overflow = 1;
            r->count++;
            r->bytes += (size_t)got;
            if ((size_t)got > r->max_len) r->max_len = (size_t)got;
        } else if (got == 0) {
            break; // writer closed
        } else if (errno == EAGAIN || errno == EINTR) {
            usleep(200);
            continue;
        } else {
            printf("FAIL: reader read: %s\n", strerror(errno));
            break;
        }
        usleep(r->sleep_us);
    }
    return NULL;
}

// cap_len == 0 leaves the machine's default send buffer alone: that is the uncapped control.
// Anything else applies the cap before the first write, which is the order the tool must use too.
typedef struct {
    int sv[2];
    media_tx_counts counts;
    reader r;
    pthread_t th;
    int started;
} harness;

static void harness_close(harness *h);

static int harness_open(harness *h, size_t cap_len, int start_paused) {
    memset(h, 0, sizeof *h);
    // -1 before anything is opened. harness_close is the only closer and failure paths use it too; a
    // pair left at {0,0} by the memset would have it close stdin.
    h->sv[0] = h->sv[1] = -1;
    if (open_pair(h->sv) != 0) return -1;
    if (cap_len != 0) {
        size_t req = 0, eff = 0;
        if (media_tx_cap_apply(h->sv[0], cap_len, &req, &eff) != 0) {
            printf("FAIL: cap_apply(%zu): %s\n", cap_len, strerror(errno));
            harness_close(h); // the pair is open and no thread exists yet: not the caller's to close
            return -1;
        }
        h->counts.cap_requested = req;
        h->counts.cap_effective = eff;
    }
    h->r.fd = h->sv[1];
    h->r.chunk = kReaderChunk;
    h->r.sleep_us = kReaderSleepUs;
    atomic_init(&h->r.stop, 0);
    atomic_init(&h->r.paused, start_paused ? 1 : 0);
    if (pthread_create(&h->th, NULL, reader_main, &h->r) != 0) {
        printf("FAIL: pthread_create: %s\n", strerror(errno));
        harness_close(h); // both fds are live here; returning -1 used to leak the pair
        return -1;
    }
    h->started = 1;
    return 0;
}

static void harness_close(harness *h) {
    if (h->started) {
        atomic_store(&h->r.stop, 1);
        pthread_join(h->th, NULL);
        h->started = 0;
    }
    if (h->sv[0] >= 0) close(h->sv[0]);
    if (h->sv[1] >= 0) close(h->sv[1]);
    h->sv[0] = h->sv[1] = -1;
}

static void reader_tally(reader *r, size_t packet) {
    r->merges = r->exact = r->shorts = 0;
    int n = r->count < kMaxReads ? r->count : kMaxReads;
    for (int i = 0; i < n; i++) {
        if (r->len[i] > packet) r->merges++;
        else if (r->len[i] == packet) r->exact++;
        else r->shorts++;
    }
}

static int wait_until_drained(harness *h) {
    long waited = 0;
    while (waited < kWaitBudgetUs) {
        if (peer_queued(h->sv[1]) <= 0) return 0;
        usleep(200);
        waited += 200;
    }
    return 1;
}

static void fill_packet(unsigned char *dst, size_t len) {
    for (size_t i = 0; i < len; i++) dst[i] = (unsigned char)(0x5C + (i & 0x3f));
}

// ---------------------------------------------------------------------------
// Case 1: cap == packet is whole-or-nothing. No consumer, so the queue depth is set entirely by
// the cap: one whole packet in, and the next packet refused with 0 bytes taken.
// ---------------------------------------------------------------------------
static void case_whole_or_nothing(size_t packet) {
    char label[128];
    static unsigned char pkt[4096];
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 11; failures += 11;
        return;
    }

    // MUTATION TARGET. `cap` is what gets requested of SO_SNDBUF. At cap == packet the queue holds
    // one whole packet and no fragment of the next; change it to 2 * packet and this case must go
    // red, because that is the claim the cap is built on.
    size_t cap = packet;
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    size_t req = 0, eff = 0;
    int rc = media_tx_cap_apply(sv[0], cap, &req, &eff);
    snprintf(label, sizeof label, "case1 packet=%zu cap_apply succeeds", packet);
    expect_true(label, rc == 0);
    snprintf(label, sizeof label, "case1 packet=%zu cap requested equals one packet", packet);
    expect_u64(label, req, packet);
    snprintf(label, sizeof label, "case1 packet=%zu cap effective == requested (read back)", packet);
    expect_u64(label, eff, req);
    c.cap_requested = req;
    c.cap_effective = eff;

    uint64_t t0 = monotonic_us();
    media_tx_result r1 = media_tx_write_packet(sv[0], pkt, packet, t0, kPeriodUs, t0, &c);
    snprintf(label, sizeof label, "case1 packet=%zu first write accepted whole", packet);
    expect_true(label, r1 == MEDIA_TX_ACCEPTED);
    snprintf(label, sizeof label, "case1 packet=%zu packets == 1", packet);
    expect_u64(label, c.packets, 1);
    snprintf(label, sizeof label, "case1 packet=%zu queue holds exactly one packet", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet);

    // The second packet, offered without waiting: refused, and nothing at all was taken.
    errno = 0;
    ssize_t raw = write(sv[0], pkt, packet);
    int raw_errno = errno;
    snprintf(label, sizeof label, "case1 packet=%zu 2nd raw write returns -1", packet);
    expect_true(label, raw == -1);
    snprintf(label, sizeof label, "case1 packet=%zu 2nd raw write errno == EAGAIN", packet);
    expect_true(label, raw_errno == EAGAIN);
    snprintf(label, sizeof label, "case1 packet=%zu 2nd raw write accepted 0 bytes", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet);

    uint64_t d1 = media_tx_deadline_us(t0, 1, kPeriodUs);
    media_tx_result r2 = media_tx_write_packet(sv[0], pkt, packet, d1, kPeriodUs, t0, &c);
    snprintf(label, sizeof label, "case1 packet=%zu 2nd write_packet reports EAGAIN", packet);
    expect_true(label, r2 == MEDIA_TX_EAGAIN);
    snprintf(label, sizeof label, "case1 packet=%zu eagain counted, packets unchanged", packet);
    expect_true(label, c.eagain == 1 && c.packets == 1);

    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 2: cap == packet with the consumer running. Every read returns exactly one packet: no
// merge, no fragment, bytes conserved. Retries live on EAGAIN, so the run cannot depend on how the
// scheduler splits the 8 ms cycle.
// ---------------------------------------------------------------------------
static void case_one_sdu_per_packet(size_t packet, int run) {
    char label[128];
    harness h;
    static unsigned char pkt[4096];
    fill_packet(pkt, sizeof pkt);
    if (harness_open(&h, packet, 0) != 0) {
        checks += 4; failures += 4; // + the expect below = the 5 this run would have made
        snprintf(label, sizeof label, "case2 packet=%zu run=%d harness set up", packet, run);
        expect_true(label, 0);
        return;
    }

    uint64_t t0 = monotonic_us();
    uint64_t k = 0;
    int sent = 0;
    long waited = 0;
    while (sent < kCappedPackets && waited < kWaitBudgetUs) {
        uint64_t deadline = media_tx_deadline_us(t0, k, kPeriodUs);
        uint64_t now = monotonic_us();
        media_tx_result r = media_tx_write_packet(h.sv[0], pkt, packet, deadline, kPeriodUs, now,
                                                 &h.counts);
        if (r == MEDIA_TX_ACCEPTED) {
            sent++;
            k++;
        } else if (r == MEDIA_TX_EAGAIN || r == MEDIA_TX_SHORT) {
            usleep(200); // same slot, same deadline: waiting for the consumer, not pursuing
            waited += 200;
        } else if (r == MEDIA_TX_DROPPED_LATE) {
            // Late means the clock already belongs to a later slot: move it there. Never emit two
            // packets for one period to "catch up".
            k = (now - t0) / kPeriodUs + 1;
            usleep(200);
            waited += 200;
        } else {
            printf("FAIL: case2 write_packet error: %s\n", strerror(errno));
            break;
        }
    }
    int stuck = wait_until_drained(&h);
    harness_close(&h);
    reader_tally(&h.r, packet);

    snprintf(label, sizeof label, "case2 packet=%zu run=%d all %d packets queued", packet, run,
             kCappedPackets);
    expect_true(label, sent == kCappedPackets);
    snprintf(label, sizeof label, "case2 packet=%zu run=%d merges == 0 (no read longer than a packet)",
             packet, run);
    expect_u64(label, h.r.merges, 0);
    snprintf(label, sizeof label, "case2 packet=%zu run=%d no read shorter than a packet", packet, run);
    expect_u64(label, h.r.shorts, 0);
    snprintf(label, sizeof label,
             "case2 packet=%zu run=%d every read is one packet, bytes conserved (max %zu)", packet,
             run, h.r.max_len);
    expect_true(label, h.r.exact == (size_t)h.r.count && h.r.count >= kCappedPackets &&
                  h.r.bytes == h.r.exact * packet && h.r.max_len == packet && !h.r.overflow &&
                  !stuck);
    // The gate has to be seen closing: with the cap in place only the consumer empties the queue,
    // so a producer faster than the 8 ms cycle must be refused at least once.
    snprintf(label, sizeof label, "case2 packet=%zu run=%d EAGAIN fired (the cap really adhered: %llu)",
             packet, run, (unsigned long long)h.counts.eagain);
    expect_true(label, h.counts.eagain >= 1);
}

// ---------------------------------------------------------------------------
// Case 3: the negative control, i.e. the teeth. Same reader, same 895-byte request, cap left off.
// Staged so the damage is a property of capacity: hold the consumer, fill the queue, release it.
// This case asserts damage exists. If it ever comes back clean, nothing above it proved anything.
// ---------------------------------------------------------------------------
static void case_negative_control(size_t packet, int run) {
    char label[128];
    harness h;
    static unsigned char pkt[4096];
    fill_packet(pkt, sizeof pkt);
    if (harness_open(&h, 0, 1) != 0) { // no cap, reader started paused: the machine default stands
        checks += 4; failures += 4; // + the expect below = the 5 this run would have made
        snprintf(label, sizeof label, "case3 run=%d harness set up", run);
        expect_true(label, 0);
        return;
    }

    int held = 0;
    for (int i = 0; i < kUncappedPackets; i++) {
        ssize_t w = write(h.sv[0], pkt, packet);
        if (w == (ssize_t)packet) { held++; continue; }
        break; // EAGAIN: the queue is full
    }
    int queued = peer_queued(h.sv[1]);

    snprintf(label, sizeof label, "case3 run=%d uncapped queue holds >= 2 packets (a fusion needs 2)",
             run);
    expect_true(label, held >= 2);
    snprintf(label, sizeof label, "case3 run=%d %d bytes queued at once (%d packets)", run, queued,
             held);
    expect_true(label, queued >= 2 * (int)packet);

    atomic_store(&h.r.paused, 0); // release the consumer
    int stuck = wait_until_drained(&h);
    harness_close(&h);
    reader_tally(&h.r, packet);

    snprintf(label, sizeof label, "case3 run=%d damage reproduced offline: merges > 0 (%zu of %d)",
             run, h.r.merges, h.r.count);
    expect_true(label, h.r.merges >= 1 && !stuck);
    snprintf(label, sizeof label, "case3 run=%d a read of exactly %d B appears (two packets glued)",
             run, kReaderChunk);
    int saw_fuse = 0;
    int nread = h.r.count < kMaxReads ? h.r.count : kMaxReads;
    for (int i = 0; i < nread; i++) if ((int)h.r.len[i] == kReaderChunk) saw_fuse = 1;
    expect_true(label, saw_fuse);
    snprintf(label, sizeof label, "case3 run=%d no bytes lost or invented (held=%d, read=%zu)", run,
             held, h.r.bytes);
    expect_true(label, h.r.bytes == (size_t)held * packet && !h.r.overflow);
}

// ---------------------------------------------------------------------------
// Case 4: why the cap is n and not "under one extra packet". At SO_SNDBUF = 2n-1 two whole packets
// do not fit, so the fusion mode is gone -- measured on this machine a non-blocking write is refused
// whole rather than cut -- but the n-1 bytes of slack are not: they admit a FRAGMENT of the next
// packet, and a fragment is the other damage mode. Our captures show both: 895 = 673 + 222 leaves
// 451 behind, and 451 is one of the odd SDU lengths that were recorded.
// ---------------------------------------------------------------------------
static void case_two_n_minus_one(size_t packet) {
    char label[128];
    static unsigned char pkt[4096];
    static unsigned char rd[kReaderChunk];
    fill_packet(pkt, sizeof pkt);
    size_t chunk = 2 * packet - 1 < kReaderChunk ? 2 * packet - 1 : kReaderChunk;
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 16; failures += 16;
        return;
    }
    size_t req = 0, eff = 0;
    media_tx_cap_apply(sv[0], 2 * packet - 1, &req, &eff);
    snprintf(label, sizeof label, "case4 packet=%zu SO_SNDBUF = 2n-1 reads back as 2n-1", packet);
    expect_u64(label, eff, 2 * packet - 1);

    ssize_t first = write(sv[0], pkt, packet);
    snprintf(label, sizeof label, "case4 packet=%zu first packet accepted at 2n-1 (%zd)", packet, first);
    expect_true(label, first == (ssize_t)packet);

    errno = 0;
    ssize_t whole = write(sv[0], pkt, packet);
    int whole_errno = errno;
    snprintf(label, sizeof label, "case4 packet=%zu a 2nd WHOLE packet is still refused at 2n-1 (%zd)",
             packet, whole);
    expect_true(label, whole == -1 && whole_errno == EAGAIN);
    snprintf(label, sizeof label, "case4 packet=%zu refusal queued 0 bytes", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet);

    // The hole is the slack: n-1 bytes of the NEXT packet go in, so 0 < w < n is an accepted partial
    // write. Measured on this machine, a non-blocking write of n bytes into n-1 of room is refused
    // whole rather than cut, which is why the claim below is the fragment and not the whole packet.
    errno = 0;
    ssize_t frag = write(sv[0], pkt, packet - 1);
    int frag_errno = errno; // snapshot before snprintf: snprintf may set errno and would mask it
    snprintf(label, sizeof label, "case4 packet=%zu a fragment is accepted into the slack (w=%zd, "
             "errno=%d, 0 < w < n)", packet, frag, frag_errno);
    expect_true(label, frag > 0 && (size_t)frag < packet && frag_errno == 0);
    snprintf(label, sizeof label, "case4 packet=%zu queue now holds a packet PLUS a fragment", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet + (packet - 1));

    ssize_t g1 = read(sv[1], rd, (size_t)chunk);
    snprintf(label, sizeof label, "case4 packet=%zu consumer read #1 returns %zd B, longer than a "
             "packet (%zu): fused", packet, g1, packet);
    expect_true(label, g1 == (ssize_t)chunk && (size_t)g1 > packet);
    ssize_t g2 = read(sv[1], rd, sizeof rd);
    int g2_errno = errno; // snapshot before the label's snprintf, cf. case 1
    size_t left = 2 * packet - 1 - (size_t)chunk; // 450 at 673, 0 at 64
    snprintf(label, sizeof label, "case4 packet=%zu consumer read #2 returns %zd B (left of the "
             "fragment: %zu), never a whole packet", packet, g2, left);
    // Two shapes, both pinned. At 673 the 2n-1 queue leaves a 450-byte fragment behind, so read #2 is
    // exactly that non-packet length; at 64 the first read of exactly 2n-1 drained the queue, so read
    // #2 must report an empty one. The old form, (size_t)(g2 > 0 ? g2 : 0) != packet, was satisfied by
    // g2 <= 0 of any kind, so it could not fail on an empty queue and proved nothing about the 64 B row.
    int g2_ok = left > 0 ? (g2 == (ssize_t)left && (size_t)g2 != packet)
                         : (g2 == -1 && g2_errno == EAGAIN);
    expect_true(label, g2_ok);
    snprintf(label, sizeof label, "case4 packet=%zu nothing else is left in the queue", packet);
    expect_true(label, peer_queued(sv[1]) == 0);
    close(sv[0]);
    close(sv[1]);

    // Contrast at cap == n: the same fragment request is refused. That single difference is why the
    // cap sits on n and not anywhere below 2n.
    if (open_pair(sv) != 0) {
        checks += 7; failures += 7; // 3 contrast + 4 api checks still owed
        return;
    }
    media_tx_cap_apply(sv[0], packet, &req, &eff);
    ssize_t w1 = write(sv[0], pkt, packet);
    errno = 0;
    ssize_t frag2 = write(sv[0], pkt, packet - 1);
    int frag2_errno = errno; // snapshot before the two label snprintfs below
    snprintf(label, sizeof label, "case4 contrast packet=%zu at cap n the first write takes the "
             "packet (%zd)", packet, w1);
    expect_true(label, w1 == (ssize_t)packet);
    snprintf(label, sizeof label, "case4 contrast packet=%zu at cap n the same fragment is refused "
             "(%zd, errno=%d)", packet, frag2, frag2_errno);
    expect_true(label, frag2 == -1 && frag2_errno == EAGAIN);
    snprintf(label, sizeof label, "case4 contrast packet=%zu queue holds one packet only", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet);
    close(sv[0]);
    close(sv[1]);

    // And the sender refuses to run a cap that does not describe its packet: handed a queue capped
    // for 2n-1, write_packet re-caps to the length it is given and books the crossing, then the
    // fragment hole above is closed. Self-healing, but a counted one.
    if (open_pair(sv) != 0) {
        checks += 4; failures += 4;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    media_tx_cap_apply(sv[0], 2 * packet - 1, &req, &eff);
    c.cap_requested = req;
    c.cap_effective = eff;
    uint64_t t0 = monotonic_us();
    media_tx_result r1 = media_tx_write_packet(sv[0], pkt, packet, t0, kPeriodUs, t0, &c);
    snprintf(label, sizeof label, "case4 api packet=%zu write_packet re-caps a 2n-1 queue to the "
             "packet", packet);
    expect_true(label, r1 == MEDIA_TX_ACCEPTED && c.cap_effective == packet);
    snprintf(label, sizeof label, "case4 api packet=%zu the crossing is counted, not silent", packet);
    expect_true(label, c.recaps == 1 && c.splits == 1);
    errno = 0;
    ssize_t frag3 = write(sv[0], pkt, packet - 1);
    int frag3_errno = errno; // snapshot before the label's snprintf
    snprintf(label, sizeof label, "case4 api packet=%zu after re-capping the fragment is refused "
             "(%zd, errno=%d)", packet, frag3, frag3_errno);
    expect_true(label, frag3 == -1 && frag3_errno == EAGAIN);
    snprintf(label, sizeof label, "case4 api packet=%zu one packet, no fragment, queued", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 5: the packet length changing mid-run. Constant-bit-rate LDAC re-caps nothing; one injected
// change must produce exactly one re-cap and one accounted split, and the changed packet must still
// leave whole -- visible in the counters rather than a silently cut SDU.
// ---------------------------------------------------------------------------
static void case_recap(size_t packet) {
    char label[128];
    static unsigned char pkt[4096];
    static unsigned char rd[kReaderChunk + 64];
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 14; failures += 14;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    uint64_t t0 = monotonic_us();

    // Adoption: with no cap applied yet the first call establishes it from the packet length. That
    // is not a re-cap -- nothing was queued before it, so there is nothing that could be cut.
    media_tx_result r0 = media_tx_write_packet(sv[0], pkt, packet, t0, kPeriodUs, t0, &c);
    snprintf(label, sizeof label, "case5 packet=%zu first packet accepted with no cap applied by the "
             "caller", packet);
    expect_true(label, r0 == MEDIA_TX_ACCEPTED);
    snprintf(label, sizeof label, "case5 packet=%zu adoption applies the cap, counts no recap", packet);
    expect_true(label, c.cap_effective == packet && c.recaps == 0 && c.splits == 0);
    ssize_t g0 = read(sv[1], rd, sizeof rd);
    snprintf(label, sizeof label, "case5 packet=%zu adopted cap still yields one whole packet", packet);
    expect_u64(label, (uint64_t)(g0 > 0 ? g0 : 0), packet);

    // CBR: the same length every time, so recaps stay 0.
    int cbr_ok = 1;
    for (int i = 0; i < 5; i++) {
        uint64_t d = media_tx_deadline_us(t0, (uint64_t)i + 1, kPeriodUs);
        if (media_tx_write_packet(sv[0], pkt, packet, d, kPeriodUs, d, &c) != MEDIA_TX_ACCEPTED)
            cbr_ok = 0;
        ssize_t g = read(sv[1], rd, sizeof rd);
        if (g != (ssize_t)packet) cbr_ok = 0;
    }
    snprintf(label, sizeof label, "case5 packet=%zu CBR: 5 packets queued and delivered whole", packet);
    expect_true(label, cbr_ok);
    snprintf(label, sizeof label, "case5 packet=%zu CBR: recaps == 0", packet);
    expect_u64(label, c.recaps, 0);
    snprintf(label, sizeof label, "case5 packet=%zu CBR: splits == 0 (nothing was cut)", packet);
    expect_u64(label, c.splits, 0);
    snprintf(label, sizeof label, "case5 packet=%zu CBR: 6 packets counted", packet);
    expect_u64(label, c.packets, 6);

    // Injected geometry change: a wider packet (another quality, or a padded packet under a
    // measurement knob).
    size_t wider = packet + 13;
    uint64_t d7 = media_tx_deadline_us(t0, 6, kPeriodUs);
    media_tx_result rw = media_tx_write_packet(sv[0], pkt, wider, d7, kPeriodUs, d7, &c);
    snprintf(label, sizeof label, "case5 packet=%zu changed length accepted after re-capping to %zu",
             packet, wider);
    expect_true(label, rw == MEDIA_TX_ACCEPTED);
    expect_u64("case5 exactly one re-cap counted", c.recaps, 1);
    expect_u64("case5 exactly one split counted for one change", c.splits, 1);
    expect_u64("case5 the standing cap now describes the new length", c.cap_effective, wider);
    ssize_t gw = read(sv[1], rd, sizeof rd);
    expect_u64("case5 the changed packet still leaves whole", (uint64_t)(gw > 0 ? gw : 0), wider);

    uint64_t d8 = media_tx_deadline_us(t0, 7, kPeriodUs);
    media_tx_result r8 = media_tx_write_packet(sv[0], pkt, wider, d8, kPeriodUs, d8, &c);
    expect_true("case5 a second packet at the new length adds no re-cap", r8 == MEDIA_TX_ACCEPTED &&
                c.recaps == 1);
    expect_true("case5 ...and no extra split", c.splits == 1);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 6: the lateness budget. Consumer held off so the queue stays capped-full; an over-budget
// packet must be discarded without touching the socket, the slot must stay closed, and the clock
// must advance instead of pursuing.
// ---------------------------------------------------------------------------
static void case_deadline_drop(size_t packet) {
    char label[128];
    static unsigned char pkt[4096];
    static unsigned char rd[kReaderChunk];
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 17; failures += 17; // the whole case, the 4-row stall table below included
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);

    // Synthetic clock: the header takes now from its caller, so the drop path is a table, not a race.
    const uint64_t t0 = 1000000;
    uint64_t d0 = media_tx_deadline_us(t0, 0, kPeriodUs);
    media_tx_result r0 = media_tx_write_packet(sv[0], pkt, packet, d0, kPeriodUs, d0, &c);
    expect_true("case6 slot 0 accepted", r0 == MEDIA_TX_ACCEPTED);
    expect_u64("case6 queue holds that one packet", (uint64_t)peer_queued(sv[1]), packet);

    // Slot 1 arrives two periods late against a one-period budget: discard, and no syscall at all.
    uint64_t d1 = media_tx_deadline_us(t0, 1, kPeriodUs);
    uint64_t late1 = d1 + 2 * kPeriodUs;
    media_tx_result r1 = media_tx_write_packet(sv[0], pkt, packet, d1, kPeriodUs, late1, &c);
    expect_true("case6 over-budget packet reports DROPPED_LATE", r1 == MEDIA_TX_DROPPED_LATE);
    expect_u64("case6 dropped_late counted", c.dropped_late, 1);
    expect_u64("case6 no packet counted for it", c.packets, 1);
    expect_u64("case6 the socket received 0 bytes for it", (uint64_t)peer_queued(sv[1]), packet);
    expect_u64("case6 worst lateness recorded", c.worst_lateness_us, 2 * kPeriodUs);

    // Re-offering a closed slot cannot slip a second packet in, however fresh the clock is: "never
    // write two packets for one period" is enforced here, not left to the loop.
    media_tx_result r1b = media_tx_write_packet(sv[0], pkt, packet, d1, kPeriodUs, late1, &c);
    expect_true("case6 the same slot is refused again", r1b == MEDIA_TX_DROPPED_LATE);
    expect_u64("case6 the repeat is counted too", c.dropped_late, 2);
    expect_u64("case6 and still one packet reached the queue", c.packets, 1);

    // Advancing instead of pursuing: the slot for the current instant has a strictly later deadline,
    // and once the consumer drains, that one goes through.
    uint64_t k2 = (late1 - t0) / kPeriodUs + 1;
    uint64_t d2 = media_tx_deadline_us(t0, k2, kPeriodUs);
    snprintf(label, sizeof label, "case6 advanced deadline (%llu) is later than the dropped one "
             "(%llu)", (unsigned long long)d2, (unsigned long long)d1);
    expect_true(label, d2 > d1);
    ssize_t g = read(sv[1], rd, sizeof rd);
    expect_u64("case6 the consumer drains the queued packet", (uint64_t)g, packet);
    media_tx_result r2 = media_tx_write_packet(sv[0], pkt, packet, d2, kPeriodUs, d2, &c);
    expect_true("case6 the advanced slot is accepted: no pursuit, no double write",
                r2 == MEDIA_TX_ACCEPTED && c.packets == 2 && c.dropped_late == 2);
    close(sv[0]);
    close(sv[1]);

    // What worst_stall_us actually means. The header updates it in the EAGAIN branch as well, where
    // the packet did NOT go out, so it cannot be described as "sat past its deadline and still went
    // out": it is the longest an offer that reached the socket met a full queue, whether or not that
    // packet ever landed. Table case -- cap n, one packet queued, then the next slot offered late but
    // inside the budget, so the write is attempted and refused.
    if (open_pair(sv) != 0) {
        checks += 4; failures += 4;
        return;
    }
    media_tx_counts s;
    memset(&s, 0, sizeof s);
    uint64_t dA = media_tx_deadline_us(t0, 0, kPeriodUs);
    media_tx_result rA = media_tx_write_packet(sv[0], pkt, packet, dA, kPeriodUs, dA, &s);
    expect_true("case6 stall: the stall table starts with one packet accepted into a capped queue",
                rA == MEDIA_TX_ACCEPTED && s.worst_stall_us == 0);
    uint64_t dB = media_tx_deadline_us(t0, 1, kPeriodUs);
    uint64_t nowB = dB + kPeriodUs - 1000; // late by 15 ms of a 16 ms budget: still inside it
    media_tx_result rB = media_tx_write_packet(sv[0], pkt, packet, dB, kPeriodUs, nowB, &s);
    expect_true("case6 stall: a late-but-in-budget offer to a full queue is refused, not dropped",
                rB == MEDIA_TX_EAGAIN);
    expect_u64("case6 stall: worst_stall_us holds the lateness of a packet that never went out",
               s.worst_stall_us, nowB - dB);
    expect_true("case6 stall: one delivery, one refusal, no lateness booked for an undelivered packet",
                s.packets == 1 && s.eagain == 1 && s.worst_lateness_us == 0 && s.dropped_late == 0);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 6b: the lateness budget added to a deadline that saturated. media_tx_deadline_us clamps at
// UINT64_MAX instead of wrapping (case 7 proves it), so a long run with a big index legitimately
// hands write_packet a deadline of UINT64_MAX. The budget comparison has to saturate the same way:
// `deadline + budget` wraps to a small number, `now > wrapped_limit` is then true for any real clock,
// and the packet is discarded as late while `now - deadline` underflows into worst_lateness_us. The
// run would report a huge lateness for a packet that was never late at all, and would drop audio it
// could have written. Pure table: the clock is an argument, no waiting.
// ---------------------------------------------------------------------------
static void case_budget_saturation(size_t packet) {
    char label[128];
    static unsigned char pkt[4096];
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 4; failures += 4;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    uint64_t sat = UINT64_MAX;
    uint64_t now = monotonic_us(); // any real instant is far below a saturated deadline
    media_tx_result r = media_tx_write_packet(sv[0], pkt, packet, sat, kPeriodUs, now, &c);
    snprintf(label, sizeof label, "case6b packet=%zu a saturated deadline is not past its budget (%d)",
             packet, (int)r);
    expect_true(label, r == MEDIA_TX_ACCEPTED);
    expect_u64("case6b no drop was counted against a saturated deadline", c.dropped_late, 0);
    expect_u64("case6b and no lateness was invented by an underflow", c.worst_lateness_us, 0);
    expect_u64("case6b the packet really reached the queue", (uint64_t)peer_queued(sv[1]), packet);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 7: the producer clock. deadline = t0 + k * period, integral, linear, and with no now() in
// it, which is what makes a pacing regression testable in the first place.
// ---------------------------------------------------------------------------
static void case_clock(void) {
    const uint64_t t0 = 1000000;
    expect_u64("clock k=0 is t0", media_tx_deadline_us(t0, 0, kPeriodUs), t0);
    expect_u64("clock k=1 is t0 + period", media_tx_deadline_us(t0, 1, kPeriodUs), t0 + kPeriodUs);
    expect_u64("clock k=7 exact", media_tx_deadline_us(t0, 7, kPeriodUs), t0 + 7 * kPeriodUs);
    expect_u64("clock k=1000 exact", media_tx_deadline_us(t0, 1000, kPeriodUs),
               t0 + 1000 * (uint64_t)kPeriodUs);
    uint64_t step01 = media_tx_deadline_us(t0, 1, kPeriodUs) - media_tx_deadline_us(t0, 0, kPeriodUs);
    uint64_t step61 = media_tx_deadline_us(t0, 62, kPeriodUs) - media_tx_deadline_us(t0, 61, kPeriodUs);
    expect_u64("clock linear: the first step is the period", step01, kPeriodUs);
    expect_u64("clock linear: a step late in the run is still the period", step61, kPeriodUs);

    // No now() inside: identical arguments, identical answer, across real elapsed wall time. If the
    // formula ever grows a clock read, this stops holding.
    uint64_t a = media_tx_deadline_us(t0, 5, kPeriodUs);
    usleep(3000);
    uint64_t b = media_tx_deadline_us(t0, 5, kPeriodUs);
    expect_true("clock is pure in (t0, k, period): same result across 3 ms of wall time", a == b);
    expect_true("clock monotonic in k", media_tx_deadline_us(t0, 6, kPeriodUs) > a);
    expect_u64("clock period=0 degenerates to t0 (write_packet refuses it separately)",
               media_tx_deadline_us(t0, 5, 0), t0);
    expect_u64("clock k=1e6 exact: integer arithmetic, no float, no drift",
               media_tx_deadline_us(t0, 1000000, kPeriodUs),
               t0 + 1000000 * (uint64_t)kPeriodUs);
    expect_true("clock saturates at UINT64_MAX instead of wrapping",
                media_tx_deadline_us(UINT64_MAX - 10, 10, kPeriodUs) == UINT64_MAX);
}

// ---------------------------------------------------------------------------
// Case 8: caller bugs must not turn into a zero spacing or a phantom write.
//
// Scope note, stated rather than implied by a green row: this case asserts the four input rejections
// and nothing else. The MEDIA_TX_SHORT branch of media_tx_write_packet and the `pending` resume above
// it are POSIX defence and have no assertion anywhere in this file, because this kernel refuses a
// capped write whole instead of cutting it -- measured, and the reason the resume path cannot be
// reached without injecting a fault the harness has no hook for. Declared and not mutated: like the
// kernel with no SO_SNDBUF ceiling in case 9, the branch exists, is unreachable here, and is reported
// as such instead of being quietly counted as coverage.
// ---------------------------------------------------------------------------
static void case_caller_guards(size_t packet) {
    char label[128];
    // Sized from the longest length main() hands this case (kPacketBytes), like every other case here.
    // It was 128 bytes against a len of 673: harmless only because both calls are rejected by the
    // validation at the top of media_tx_write_packet before write() reads the buffer, so an ordering
    // change in that validation -- or the ASan counterpart of this binary -- turns it into a read past
    // the end of a static object. That is a test bug, not a finding, and it is now impossible.
    static unsigned char pkt[4096];
    _Static_assert((size_t)kPacketBytes <= sizeof pkt, "guard buffer must cover its longest len");
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 4; failures += 4;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    uint64_t t0 = monotonic_us();
    errno = 0;
    expect_true("guard: a zero-length packet is rejected, not silently accepted",
                media_tx_write_packet(sv[0], pkt, 0, t0, kPeriodUs, t0, &c) == MEDIA_TX_ERROR);
    expect_true("guard: a zero period is rejected (it would collapse every slot onto one deadline)",
                media_tx_write_packet(sv[0], pkt, packet, t0, 0, t0, &c) == MEDIA_TX_ERROR);
    expect_u64("guard: a rejected call queues nothing and counts no packet", c.packets, 0);
    snprintf(label, sizeof label, "guard: counters stay clean after the rejects (eagain %llu, eff %zu)",
             (unsigned long long)c.eagain, c.cap_effective);
    expect_true(label, c.eagain == 0 && c.splits == 0 && c.recaps == 0 && c.dropped_late == 0 &&
                  c.cap_effective == 0);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 9: the re-cap round trip. On a length change media_tx.h applies the cap itself, which makes
// this the one cap in the file that no caller ever sees before write() runs -- the first cap is the
// caller's decision (REQ-1 wants the tool to stop when effective != packet), a re-cap is the header's,
// so a value that does not read back short has to be refused here rather than written into a queue the
// header no longer bounds. Unmutability was not acceptable: a shortfall left unchecked would turn into
// setsockopt+getsockopt+recaps/splits on every packet of the run, because the stored value could never
// again equal the length.
//
// Provoked by the kernel, not faked. Measured on this machine with a socketpair probe: SO_SNDBUF reads
// back exactly what was asked from 1 B through 8388608 B and clamps to 8388608 above it, so a length
// past that ceiling is a genuine round-trip shortfall and no fault injection is needed. Two more
// readings from the same probe shape this case:
//   - on a socket that already holds q bytes the read-back is q + the request (cap 673, 673 queued, ask
//     700 -> 1373; ask 8388609 -> 8389281), so a re-cap in the middle of a run *looks* like a mismatch
//     under a test that asked for equality. That is why the refusal below is provoked on a drained
//     queue, where the reading is unambiguous, and why the accepted re-cap records the length rather
//     than the inflated number;
//   - raising an already-huge cap again can fail outright (8912896 after 8388609 -> ENOBUFS), so the
//     probe pair is throwaway and each length is offered once.
//
// If a kernel clamps nothing in range the branch is unreachable by a legitimate request, and the
// case says so with the same number of assertions -- declared and not exercised, the way case 8's
// short-write defence is -- instead of passing silently on both readings.
// ---------------------------------------------------------------------------
static void case_recap_mismatch(size_t packet) {
    char label[128];
    static unsigned char pkt[4096];
    static unsigned char big[9000000]; // covers every rung below, so the call is well-formed
    static unsigned char rd[kReaderChunk + 64];
    static const size_t ladder[] = {8388609u, 8912896u};
    _Static_assert(sizeof ladder / sizeof *ladder > 0 && sizeof big >= ladder[0],
                   "case 9 buffer must cover its own ladder");
    fill_packet(pkt, sizeof pkt);
    fill_packet(big, sizeof big);
    int sv[2], pv[2];
    if (open_pair(sv) != 0) {
        checks += 11; failures += 11;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    uint64_t t0 = monotonic_us();
    media_tx_result r0 = media_tx_write_packet(sv[0], pkt, packet, t0, kPeriodUs, t0, &c);
    snprintf(label, sizeof label, "case9 packet=%zu a standing cap delivers one packet first", packet);
    expect_true(label, r0 == MEDIA_TX_ACCEPTED && c.recaps == 0 && c.splits == 0);
    snprintf(label, sizeof label, "case9 packet=%zu the queue holds that packet only", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet);

    // The consequence the review asked to neutralize, measured on the busy queue. A legitimate re-cap
    // whose read-back is inflated by what is queued must not be refused as a mismatch (there is at
    // least one packet of room), and must be booked once; the next packet at that length must not
    // re-apply anything at all. This is the row that fails if the stored value becomes the inflated
    // reading instead of the length: every following packet would pay a setsockopt/getsockopt and add
    // a recap and a split.
    //
    // Measured on this kernel with a throwaway socketpair, and asserted below as measured: raising
    // the cap from 673 to 700 while 673 bytes are queued reads back 1373 and the crossing 700-byte
    // write is ACCEPTED, leaving 1373 in the socket -- two packets in the queue, which is the fusion
    // event this spec exists to prevent. The cap never constrains bytes already queued, so a re-cap
    // performed on a non-empty queue is not a safe move by the producer, and that is precisely what
    // booking the crossing packet as a split is for. The third packet at the same length is refused
    // (700 of 700 used), so the new cap does bound from there on.
    size_t alt = packet + 27; // > packet, so the standing cap does not describe it
    uint64_t d1 = media_tx_deadline_us(t0, 1, kPeriodUs);
    media_tx_result ra = media_tx_write_packet(sv[0], pkt, alt, d1, kPeriodUs, d1, &c);
    snprintf(label, sizeof label, "case9 packet=%zu a re-cap on a busy queue (asked %zu, read back %zu) "
             "is not refused as a mismatch and is booked once (%d)", packet, alt, c.cap_effective,
             (int)ra);
    expect_true(label, ra == MEDIA_TX_ACCEPTED && c.recaps == 1 && c.splits == 1 && c.pending == 0);
    // The next slot, at the length the standing cap now describes. Re-offering d1 here would be refused
    // by the served-slot rule before the cap question came up at all (measured: that is what the first
    // version of this row hit), and the row is about the cap.
    media_tx_result rb = media_tx_write_packet(sv[0], pkt, alt, media_tx_deadline_us(t0, 2, kPeriodUs),
                                               kPeriodUs, media_tx_deadline_us(t0, 2, kPeriodUs), &c);
    snprintf(label, sizeof label, "case9 packet=%zu the same length again adds no recap and no split "
             "(%llu/%llu, drop %llu) and the cap block is not entered (%d)", packet,
             (unsigned long long)c.recaps, (unsigned long long)c.splits,
             (unsigned long long)c.dropped_late, (int)rb);
    expect_true(label, rb == MEDIA_TX_EAGAIN && c.recaps == 1 && c.splits == 1 && c.dropped_late == 0);
    snprintf(label, sizeof label, "case9 packet=%zu the crossing packet is what the split names: the "
             "queue holds it on top of the standing one (%d)", packet, peer_queued(sv[1]));
    expect_u64(label, (uint64_t)peer_queued(sv[1]), packet + alt);

    // Drain, so the reading below is the cap and not the cap plus a queue.
    for (int i = 0; i < 64; i++) {
        ssize_t g = read(sv[1], rd, sizeof rd);
        if (g <= 0) break;
    }
    snprintf(label, sizeof label, "case9 packet=%zu the queue is drained: the round trip below is "
             "unambiguous", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), 0);

    // Probe the ceiling on a throwaway pair, so the socket under test keeps its standing cap and the
    // probe cannot be what made the later assertions come true.
    size_t bad = 0, bad_eff = 0, probed = 0;
    int ladder_ok = (open_pair(pv) == 0);
    if (ladder_ok) {
        for (unsigned i = 0; i < sizeof ladder / sizeof *ladder; i++) {
            size_t req = 0, eff = 0;
            if (media_tx_cap_apply(pv[0], ladder[i], &req, &eff) != 0) continue;
            probed++;
            if (eff != ladder[i]) { bad = ladder[i]; bad_eff = eff; break; }
        }
        close(pv[0]);
        close(pv[1]);
    }

    if (bad == 0) {
        // No divergence found: the refused-recap branch is unreachable here. State the gap with the
        // same number of assertions rather than hiding it.
        snprintf(label, sizeof label, "case9 packet=%zu kernel clamps nothing in the ladder (%zu "
                 "rungs probed): refusal declared, not exercised", packet, probed);
        expect_true(label, ladder_ok && probed == sizeof ladder / sizeof *ladder && bad == 0);
        size_t req = 0, eff = 0;
        int rc = media_tx_cap_apply(sv[0], alt, &req, &eff);
        snprintf(label, sizeof label, "case9 packet=%zu a length in range still round-trips exactly on "
                 "this socket (%d/%zu)", packet, rc, eff);
        expect_true(label, rc == 0 && eff == alt);
        rc = media_tx_cap_apply(sv[0], ladder[sizeof ladder / sizeof *ladder - 1], &req, &eff);
        snprintf(label, sizeof label, "case9 packet=%zu the longest rung either round-trips or is "
                 "refused outright, never silently clamped (%d/%zu)", packet, rc, eff);
        expect_true(label, rc != 0 || eff == ladder[sizeof ladder / sizeof *ladder - 1]);
        snprintf(label, sizeof label, "case9 packet=%zu the probe booked nothing on the counters",
                 packet);
        expect_true(label, c.recaps == 1 && c.splits == 1 && c.packets == 2);
        snprintf(label, sizeof label, "case9 packet=%zu and wrote nothing into the drained queue",
                 packet);
        expect_u64(label, (uint64_t)peer_queued(sv[1]), 0);
        close(sv[0]);
        close(sv[1]);
        return;
    }

    // A real shortfall is reachable: hand write_packet that length on the drained queue. The slot is a
    // fresh one (index 3), so the call actually reaches the cap question -- and a version of this file
    // that offered the already-served d1 instead was shown by the mutation run to come back
    // DROPPED_LATE, which passes the byte-count rows for the wrong reason.
    //
    // Without the refusal the same sequence writes 8388608 of 8388609 bytes and leaves 1 byte pending:
    // measured directly on a throwaway pair (write(8388609) -> 8388608, 8389281 queued) and again in the
    // mutation run below. That is a torn SDU on the wire and a MEDIA_TX_SHORT the caller cannot turn
    // back into a whole packet.
    errno = 0;
    uint64_t d3 = media_tx_deadline_us(t0, 3, kPeriodUs);
    media_tx_result r = media_tx_write_packet(sv[0], big, bad, d3, kPeriodUs, d3, &c);
    int r_errno = errno; // snapshot before the label snprintfs, same reason as case 1 and case 4
    snprintf(label, sizeof label, "case9 packet=%zu a re-cap reading back %zu for %zu is refused by "
             "name (%d)", packet, bad_eff, bad, (int)r);
    expect_true(label, r == MEDIA_TX_CAP_MISMATCH);
    snprintf(label, sizeof label, "case9 packet=%zu errno names a value out of range (%d)", packet,
             r_errno);
    expect_true(label, r_errno == ERANGE);
    snprintf(label, sizeof label, "case9 packet=%zu the refused packet wrote 0 bytes", packet);
    expect_u64(label, (uint64_t)peer_queued(sv[1]), 0);
    snprintf(label, sizeof label, "case9 packet=%zu a refused re-cap adds no recap and no split and "
             "keeps the raw clamped value (%zu)", packet, c.cap_effective);
    expect_true(label, c.recaps == 1 && c.splits == 1 && c.cap_effective == bad_eff);
    snprintf(label, sizeof label, "case9 packet=%zu and counts no packet for it", packet);
    expect_u64(label, c.packets, 2);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 10: drop checks run before re-cap. A packet arriving on an already-closed slot or past its
// lateness budget with a changed length must be discarded without touching setsockopt/getsockopt,
// changing cap_effective/cap_requested, or booking recaps/splits.
// ---------------------------------------------------------------------------
static void case_drop_before_recap(size_t packet) {
    static unsigned char pkt[4096];
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 5; failures += 5;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    const uint64_t t0 = 1000000;
    const size_t alt = packet + 27;

    media_tx_result r0 = media_tx_write_packet(sv[0], pkt, packet, t0, kPeriodUs, t0, &c);
    expect_true("case10 initial packet accepted and caps at packet",
                r0 == MEDIA_TX_ACCEPTED && c.cap_effective == packet && c.slot_closed == 1);

    // Closed slot with changed length: must drop before touching cap.
    media_tx_result r1 = media_tx_write_packet(sv[0], pkt, alt, t0, kPeriodUs, t0, &c);
    expect_true("case10 closed slot with changed length returns DROPPED_LATE",
                r1 == MEDIA_TX_DROPPED_LATE);
    expect_true("case10 closed-slot drop did not re-cap, split, or queue",
                c.cap_effective == packet && c.cap_requested == packet && c.recaps == 0 &&
                c.splits == 0 && c.dropped_late == 1 && c.packets == 1 &&
                peer_queued(sv[1]) == (int)packet);

    // Over-budget slot with changed length: must also drop before touching cap.
    uint64_t d1 = media_tx_deadline_us(t0, 1, kPeriodUs);
    uint64_t late1 = d1 + 2 * kPeriodUs;
    media_tx_result r2 = media_tx_write_packet(sv[0], pkt, alt, d1, kPeriodUs, late1, &c);
    expect_true("case10 over-budget slot with changed length returns DROPPED_LATE",
                r2 == MEDIA_TX_DROPPED_LATE);
    expect_true("case10 over-budget drop did not re-cap, split, or queue",
                c.cap_effective == packet && c.cap_requested == packet && c.recaps == 0 &&
                c.splits == 0 && c.dropped_late == 2 && c.packets == 1 &&
                c.last_deadline_us == d1 && c.worst_lateness_us == 2 * kPeriodUs &&
                peer_queued(sv[1]) == (int)packet);

    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 11: cumulative scheduled-frame deadlines handle priming (blocks = 4, 1, 1, 1) with zero
// slot_closed drops, and keep LDAC q0/q1/q2 exact.
// ---------------------------------------------------------------------------
static uint64_t frames_to_us_safe(uint64_t frames, uint64_t rate) {
    if (frames <= UINT64_MAX / 1000000ULL) return frames * 1000000ULL / rate;
    uint64_t q = frames / rate;
    uint64_t r = frames % rate;
    uint64_t rem = r * 1000000ULL / rate;
    return (q > (UINT64_MAX - rem) / 1000000ULL) ? UINT64_MAX : (q * 1000000ULL + rem);
}

static void case_cumulative_priming(void) {
    const uint64_t t0 = 1000000;
    const uint64_t rate = 48000;

    // Pure arithmetic checks: LDAC q0 (256 frames/pkt) avoids 1 us drift by pkt 3; q1/q2 stay exact.
    expect_u64("case11 LDAC q0 3rd packet cumulative deadline avoids drift",
               media_tx_deadline_us(t0, 1, frames_to_us_safe(3ULL * 256ULL, rate)), t0 + 16000);
    expect_u64("case11 LDAC q1 2nd packet cumulative deadline stays exact",
               media_tx_deadline_us(t0, 1, frames_to_us_safe(2ULL * 384ULL, rate)), t0 + 16000);
    expect_u64("case11 LDAC q2 2nd packet cumulative deadline stays exact",
               media_tx_deadline_us(t0, 1, frames_to_us_safe(2ULL * 768ULL, rate)), t0 + 32000);

    static unsigned char pkt[256];
    static unsigned char rd[kReaderChunk];
    fill_packet(pkt, sizeof pkt);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 3; failures += 3;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);

    const int blocks_seq[4] = {4, 1, 1, 1};
    const uint64_t frames_per_call = 256;
    uint64_t scheduled = 0;
    uint64_t deadlines[4];
    int all_accepted = 1;

    for (int i = 0; i < 4; i++) {
        uint64_t pkt_frames = (uint64_t)blocks_seq[i] * frames_per_call;
        uint64_t period_us = frames_to_us_safe(pkt_frames, rate);
        scheduled += pkt_frames;
        deadlines[i] = media_tx_deadline_us(t0, 1, frames_to_us_safe(scheduled, rate));
        if (media_tx_write_packet(sv[0], pkt, sizeof pkt, deadlines[i], period_us, deadlines[i],
                                  &c) != MEDIA_TX_ACCEPTED) {
            all_accepted = 0;
        }
        (void)read(sv[1], rd, sizeof rd);
    }

    expect_true("case11 priming 4,1,1,1 produces strictly increasing deadlines",
                deadlines[0] == t0 + 21333 && deadlines[1] == t0 + 26666 &&
                deadlines[2] == t0 + 32000 && deadlines[3] == t0 + 37333);
    expect_true("case11 priming 4,1,1,1 accepts all 4 packets with 0 drops",
                all_accepted && c.packets == 4 && c.dropped_late == 0);
    expect_true("case11 priming 4,1,1,1 closes last deadline cleanly",
                c.slot_closed == 1 && c.last_deadline_us == t0 + 37333);

    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 12: first-cap divergence pre-write refusal (REQ-1). Before the first packet is written,
// the producer calls media_tx_cap_apply and refuses to call media_tx_write_packet if
// `rc != 0 || eff != packet`. Covers: (A) kernel clamp above ceiling, (B) pre-occupied queue
// inflating getsockopt(SO_SNDBUF) read-back, and (C) invalid arguments (fd=-1, packet=0).
// ---------------------------------------------------------------------------
static void case_first_cap_divergence_refusal(void) {
    char label[128];
    int sv[2];

    // Subcase A: kernel clamp above ceiling (8388609 -> 8388608 on macOS).
    if (open_pair(sv) != 0) {
        checks += 12; failures += 12;
        return;
    }
    media_tx_counts c;
    memset(&c, 0, sizeof c);
    const size_t over_cap = 8388609u;
    size_t req = 0, eff = 0;
    int rc_a = media_tx_cap_apply(sv[0], over_cap, &req, &eff);
    if (rc_a == 0 && eff == over_cap) {
        // Same declarative rule as case 9 if a kernel accepts 8388609 without clamping.
        expect_true("case12a no-clamp kernel: cap_apply succeeds (clamp refusal declared, not exercised)",
                    rc_a == 0 && req == over_cap);
        expect_true("case12a no-clamp kernel: effective equals requested", eff == req);
        expect_true("case12a no-clamp kernel: refusal predicate stays false and c.packets == 0",
                    !(rc_a != 0 || eff != over_cap) && c.packets == 0);
        expect_u64("case12a no-clamp kernel: 0 bytes queued", (uint64_t)peer_queued(sv[1]), 0);
    } else if (rc_a == 0) {
        snprintf(label, sizeof label,
                 "case12a clamp: cap_apply succeeds and reports requested=%zu", req);
        expect_true(label, rc_a == 0 && req == over_cap);
        snprintf(label, sizeof label,
                 "case12a clamp: effective (%zu) diverges from requested (%zu)", eff, req);
        expect_true(label, eff != req && eff < over_cap);
        int refuse = (rc_a != 0 || eff != over_cap);
        expect_true("case12a clamp: pre-write refusal triggers before media_tx_write_packet",
                    refuse && c.packets == 0);
        expect_u64("case12a clamp: 0 bytes written to socket", (uint64_t)peer_queued(sv[1]), 0);
    } else {
        expect_true("case12a rejected: cap_apply failed outright", rc_a != 0);
        expect_true("case12a rejected: out-parameters stayed zero", req == 0 && eff == 0);
        int refuse = (rc_a != 0 || eff != over_cap);
        expect_true("case12a rejected: pre-write refusal triggers before media_tx_write_packet",
                    refuse && c.packets == 0);
        expect_u64("case12a rejected: 0 bytes written to socket", (uint64_t)peer_queued(sv[1]), 0);
    }
    close(sv[0]);
    close(sv[1]);

    // Subcase B: pre-occupied queue diverges on read-back (1 sentinel byte -> eff == 674 != 673).
    if (open_pair(sv) != 0) {
        checks += 8; failures += 8;
        return;
    }
    memset(&c, 0, sizeof c);
    const unsigned char sentinel = 0xA5u;
    ssize_t sw = write(sv[0], &sentinel, 1);
    expect_true("case12b sentinel byte queued before cap_apply",
                sw == 1 && peer_queued(sv[1]) == 1);
    req = 0;
    eff = 0;
    int rc_b = media_tx_cap_apply(sv[0], kPacketBytes, &req, &eff);
    expect_true("case12b cap_apply succeeds and records requested",
                rc_b == 0 && req == kPacketBytes);
    expect_u64("case12b pre-occupied queue inflates read-back to 674 != 673",
               eff, (uint64_t)(kPacketBytes + 1));
    int refuse_b = (rc_b != 0 || eff != kPacketBytes);
    expect_true("case12b pre-write refusal leaves only sentinel byte and c.packets == 0",
                refuse_b && peer_queued(sv[1]) == 1 && c.packets == 0);
    close(sv[0]);
    close(sv[1]);

    // Subcase C: invalid arguments (fd = -1, packet = 673 and fd = sv[0], packet = 0).
    if (open_pair(sv) != 0) {
        checks += 4; failures += 4;
        return;
    }
    memset(&c, 0, sizeof c);
    req = 999;
    eff = 999;
    errno = 0;
    int rc_c1 = media_tx_cap_apply(-1, kPacketBytes, &req, &eff);
    int err_c1 = errno;
    expect_true("case12c fd=-1 returns -1 with errno == EINVAL",
                rc_c1 == -1 && err_c1 == EINVAL);

    errno = 0;
    int rc_c2 = media_tx_cap_apply(sv[0], 0, &req, &eff);
    int err_c2 = errno;
    expect_true("case12c packet=0 returns -1 with errno == EINVAL",
                rc_c2 == -1 && err_c2 == EINVAL);
    expect_true("case12c error leaves out-parameters untouched and c.packets == 0",
                req == 999 && eff == 999 && c.packets == 0);
    expect_u64("case12c nothing written to socket", (uint64_t)peer_queued(sv[1]), 0);
    close(sv[0]);
    close(sv[1]);
}

// ---------------------------------------------------------------------------
// Case 13: drain-before-recap guard (Spec 015 REQ-3). Alternating 673 -> 669 -> 673 while polling
// media_tx_recap_ready(fd) on POLLOUT keeps merges == 0, shorts == 0, and splits == recaps;
// without that guard, re-capping 673 -> 669 while 673 B is still queued lets 673 + 669 = 1342 B
// accumulate and fuse into an 895 B read on the consumer.
// ---------------------------------------------------------------------------
static void case_drain_before_recap(void) {
    static unsigned char pkt[4096];
    static unsigned char rd[kReaderChunk];
    fill_packet(pkt, sizeof pkt);

    // Part A: unit checks for media_tx_recap_ready(fd).
    expect_true("case13 media_tx_recap_ready(-1) returns -1", media_tx_recap_ready(-1) == -1);
    int sv[2];
    if (open_pair(sv) != 0) {
        checks += 15; failures += 15;
        return;
    }
    size_t req = 0, eff = 0;
    media_tx_cap_apply(sv[0], 673, &req, &eff);
    expect_true("case13 empty queue is ready for re-cap", media_tx_recap_ready(sv[0]) == 1);
    media_tx_counts uc;
    memset(&uc, 0, sizeof uc);
    uc.cap_requested = req;
    uc.cap_effective = eff;
    const uint64_t t0 = 1000000;
    media_tx_result ur = media_tx_write_packet(sv[0], pkt, 673, t0, kPeriodUs, t0, &uc);
    expect_true("case13 673 B queued", ur == MEDIA_TX_ACCEPTED && peer_queued(sv[1]) == 673);
    expect_true("case13 occupied queue reports not ready (0)", media_tx_recap_ready(sv[0]) == 0);
    ssize_t ug = read(sv[1], rd, sizeof rd);
    expect_true("case13 drained queue reports ready (1)",
                ug == 673 && media_tx_recap_ready(sv[0]) == 1);
    close(sv[0]);
    close(sv[1]);

    // Part B: guarded 673 -> 669 -> 673 sequence against the 895 B reader.
    static const size_t seq[] = {673, 669, 673, 669, 673, 669, 673, 669, 673, 669, 673, 669};
    const int count = (int)(sizeof seq / sizeof seq[0]);
    harness h;
    if (harness_open(&h, 673, 0) != 0) {
        checks += 11; failures += 11;
        return;
    }
    uint64_t poll_waits = 0;
    size_t expected_bytes = 0;
    long waited = 0;
    int sent = 0;
    for (int i = 0; i < count && waited < kWaitBudgetUs; i++) {
        size_t len = seq[i];
        expected_bytes += len;
        uint64_t d = media_tx_deadline_us(t0, (uint64_t)i, kPeriodUs);
        if (h.counts.cap_effective != 0 && h.counts.pending == 0 &&
            len != h.counts.cap_effective) {
            while (waited < kWaitBudgetUs) {
                int ready = media_tx_recap_ready(h.sv[0]);
                if (ready != 0) break;
                poll_waits++;
                struct pollfd p = {.fd = h.sv[0], .events = POLLOUT, .revents = 0};
                uint64_t w0 = monotonic_us();
                poll(&p, 1, 100);
                uint64_t w1 = monotonic_us();
                waited += (long)(w1 >= w0 ? (w1 - w0) : 0) + 1;
            }
        }
        while (waited < kWaitBudgetUs) {
            media_tx_result r = media_tx_write_packet(h.sv[0], pkt, len, d, kPeriodUs, d,
                                                      &h.counts);
            if (r == MEDIA_TX_ACCEPTED) {
                sent++;
                break;
            } else if (r == MEDIA_TX_EAGAIN) {
                struct pollfd p = {.fd = h.sv[0], .events = POLLOUT, .revents = 0};
                uint64_t w0 = monotonic_us();
                poll(&p, 1, 100);
                uint64_t w1 = monotonic_us();
                waited += (long)(w1 >= w0 ? (w1 - w0) : 0) + 1;
            } else {
                break;
            }
        }
    }
    int stuck = wait_until_drained(&h);
    harness_close(&h);

    size_t merges = 0, shorts = 0, exact = 0;
    int nread = h.r.count < kMaxReads ? h.r.count : kMaxReads;
    for (int i = 0; i < nread; i++) {
        size_t want = (i < count) ? seq[i] : 673;
        if (h.r.len[i] > want) merges++;
        else if (h.r.len[i] < want) shorts++;
        else exact++;
    }
    expect_u64("case13 guarded: all 12 alternating packets sent", (uint64_t)sent, (uint64_t)count);
    expect_u64("case13 guarded: reader observed 12 individual reads", (uint64_t)h.r.count,
               (uint64_t)count);
    expect_u64("case13 guarded: merges == 0", (uint64_t)merges, 0);
    expect_u64("case13 guarded: shorts == 0", (uint64_t)shorts, 0);
    expect_true("case13 guarded: every read matched expected 673/669 length and conserved bytes",
                exact == (size_t)count && !h.r.overflow && !stuck && h.r.bytes == expected_bytes);
    expect_true("case13 guarded: splits == recaps and recaps == 11",
                h.counts.recaps == (uint64_t)(count - 1) && h.counts.splits == h.counts.recaps);
    expect_true("case13 guarded: media_tx_recap_ready waited on POLLOUT when occupied",
                poll_waits >= 1);

    // Part C: negative control without media_tx_recap_ready while 673 B is held in the queue.
    harness ctrl;
    if (harness_open(&ctrl, 673, 1) != 0) {
        checks += 4; failures += 4;
        return;
    }
    media_tx_result cr0 = media_tx_write_packet(ctrl.sv[0], pkt, 673, t0, kPeriodUs, t0,
                                                &ctrl.counts);
    expect_true("case13 control: initial 673 B packet accepted",
                cr0 == MEDIA_TX_ACCEPTED && peer_queued(ctrl.sv[1]) == 673);
    uint64_t cd1 = media_tx_deadline_us(t0, 1, kPeriodUs);
    media_tx_result cr1 = media_tx_write_packet(ctrl.sv[0], pkt, 669, cd1, kPeriodUs, cd1,
                                                &ctrl.counts);
    expect_true("case13 control: unguarded 669 B re-cap accepted over occupied queue",
                cr1 == MEDIA_TX_ACCEPTED && ctrl.counts.recaps == 1 && ctrl.counts.splits == 1);
    expect_u64("case13 control: queue holds 673 + 669 = 1342 B at once",
               (uint64_t)peer_queued(ctrl.sv[1]), 673 + 669);
    atomic_store(&ctrl.r.paused, 0);
    int ctrl_stuck = wait_until_drained(&ctrl);
    harness_close(&ctrl);
    expect_true("case13 control: reader fused into 895 B chunk without drain guard",
                !ctrl_stuck && ctrl.r.count >= 2 && ctrl.r.len[0] == kReaderChunk &&
                    ctrl.r.bytes == 673 + 669);
}

int main(void) {
    // 1. whole-or-nothing, at the wire length and at a length nothing here is hard-coded for.
    case_whole_or_nothing(kPacketBytes);
    case_whole_or_nothing(kSmallPacket);

    // 2. one SDU per packet with the consumer running.
    for (int run = 1; run <= 3; run++) case_one_sdu_per_packet(kPacketBytes, run);
    for (int run = 4; run <= kCappedRuns; run++) case_one_sdu_per_packet(kSmallPacket, run);

    // 3. the control that must find damage.
    for (int run = 1; run <= kControlRuns; run++) case_negative_control(kPacketBytes, run);

    // 4-9. everything below is deterministic and single-threaded.
    case_two_n_minus_one(kPacketBytes);
    case_two_n_minus_one(kSmallPacket);
    case_recap(kPacketBytes);
    case_recap(kSmallPacket);
    case_deadline_drop(kPacketBytes);
    case_budget_saturation(kPacketBytes);
    case_clock();
    case_caller_guards(kPacketBytes);
    case_recap_mismatch(kPacketBytes);
    case_recap_mismatch(kSmallPacket);
    case_drop_before_recap(kPacketBytes);
    case_cumulative_priming();
    case_first_cap_divergence_refusal();
    case_drain_before_recap();

    // [meta] self-count, the guard tests/test_engine_pacing.c uses: a case that bailed out early
    // (socketpair failure, thread that would not start) trips here even when everything that did run
    // passed.
    int executed = checks + 1;
    checks++;
    if (executed != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", executed,
               kExpectedAssertions);
        failures++;
    }
    printf("%s: media tx: %d assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
