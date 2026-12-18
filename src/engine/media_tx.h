// SPDX-License-Identifier: GPL-3.0-only
// Send-side queue discipline for the A2DP media stream: one media packet in the socket at a time,
// and one absolute deadline per packet instead of a spacing recomputed from the current instant.
//
// Why a send cap and not a sleep: the media fd is a SOCK_STREAM, so the reader on the other end
// decides where each of its reads stops. We measured that reader taking at most its path MTU per
// cycle (895 B for the route we run, and never more than one chunk per cycle), while our LDAC 48 kHz
// packets are 673 B. Two packets in the queue at once is therefore not "two SDUs" -- it is one read
// of 895 B, i.e. one SDU carrying one and a bit packets, and the rest of them in the next. A sink
// that expects one RTP packet per SDU loses frame sync on the first such event and does not regain
// it inside the same stream (BridgeEngine.m:465-468 says the same thing from the capture side).
//
// So the bound is capacity, which is what makes it hold without timing: cap SO_SNDBUF at exactly
// one packet and the second packet cannot be queued at all -- a non-blocking write then returns
// EAGAIN with 0 bytes taken, which is the only producer-side signal that sees the queue on this
// socket family. Measured, the signals that look right do not work here: SO_NWRITE, ioctl(FIONWRITE)
// and FIONREAD on our own fd all report 0 with kilobytes queued, because in a stream socketpair the
// data lives in the peer's buffer; tools/tone.m waited on one of them for a whole run and the run's
// own counter showed 14 us per packet, i.e. it never once saw anything. floor(SO_SNDBUF / packet) is
// the real capacity, and a cap of exactly `packet` is the only value where that is 1 with no leftover
// room: 673 -> 1 packet + 0 slack, 1345 -> 1 + 672 slack (a fragment of the next packet fits, and a
// fragment fuses just as well as a whole packet does), 1346 -> 2. This header takes the length as an
// argument and knows no codec, no rate and no constant of its own; the number comes from what
// encode() returned.
//
// The other half is the clock. Pacing that recomputes "next write = now + factor * period" runs at a
// fixed percentage above wall-clock time and slowly re-creates the queue the cap removed, and when it
// is late it pursues, writing two packets back to back. Both are avoided by deriving every deadline
// from one start instant and an integer packet index, and by discarding a packet that arrives past
// its budget instead of emitting it late: a gap in the audio, counted, beats an SDU the sink cannot
// parse. The caller owns the clock (it passes `now_us` in) so all of this is testable as a table; see
// tests/test_media_tx.c.
//
// No Foundation, no globals, no I/O beyond the setsockopt/write wrappers. Start the counters with
// `media_tx_counts c = {0}` (or memset) and keep one per send loop.

#pragma once

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

// How far past its deadline a packet may still be written, in packet periods. One period, so a
// producer that misses a slot once still delivers it, and one that is behind by more has already
// lost the beat and should skip ahead rather than rebuild the queue. Named because it is a policy
// the summary output reports on, not a tuning number to tune blindly.
#define MEDIA_TX_LATENESS_BUDGET_PACKETS 1

typedef enum {
    MEDIA_TX_ACCEPTED = 0, // the whole packet is in the send queue
    MEDIA_TX_SHORT,        // part of it is; call again with the remainder (see pending)
    MEDIA_TX_EAGAIN,       // the queue still holds the previous packet; 0 bytes taken
    MEDIA_TX_DROPPED_LATE, // past the budget; discarded, the socket was not touched
    MEDIA_TX_CAP_MISMATCH, // a re-cap did not read back as asked; nothing was written, errno = ERANGE
    MEDIA_TX_ERROR         // syscall failed, errno set
} media_tx_result;

typedef struct {
    // What the cap is right now. cap_effective is what getsockopt read back, so the numbers a run is
    // judged on came off the socket rather than out of the request.
    size_t cap_requested;
    size_t cap_effective;
    // Bytes of a packet already partly queued, only non-zero between MEDIA_TX_SHORT and its resume.
    size_t pending;
    // The summary a run is read from.
    uint64_t packets;
    uint64_t eagain;
    // Counted in exactly two places, and only one of them is a packet that came apart on the way:
    // the re-cap in media_tx_write_packet (the standing cap described another length, so the packet
    // that crossed the change is not trustworthy even though all of it went out in one syscall) and
    // a short write (part of one packet is queued, and `pending` holds the rest). The wording here
    // used to be "packets that needed more than one write for the same bytes", which is the
    // definition the review rejected: it is contradicted by the re-cap site. Read it together with
    // `recaps` -- `splits - recaps` is the only real division signal, because every re-cap adds one
    // to both. The on-air gate reads `splits == 0`, and that has to mean "the geometry never moved
    // and nothing was cut", not the different claim the old definition would have attached to the
    // same zero.
    uint64_t splits;
    uint64_t recaps;       // send cap re-applied because the packet length changed
    uint64_t dropped_late; // packets discarded rather than pursued
    // Worst lateness among packets that were DISCARDED. Only the two drop branches move it; a
    // packet that went out late lands in `worst_stall_us` instead, so the two never describe the
    // same event.
    uint64_t worst_lateness_us;
    // The longest gap between a packet's deadline and an attempt to write it that was actually
    // made: recorded in the EAGAIN branch (the queue was full, so that packet did NOT go out at
    // that moment) and in the accepted branch (it went out late). It is the queue's number, not a
    // delivery number, and deliberately not restricted to packets that were delivered: each
    // packet's fate is already counted by `packets` and `dropped_late`, and a run that stalls 900
    // ms and then drops is exactly the run a reader must see, so keeping only the delivered half
    // would hide the worst backpressure. The on-air summary prints this as `worst stall` and the
    // field above as `worst lateness`.
    uint64_t worst_stall_us;
    uint64_t last_deadline_us;
    int slot_closed;         // last_deadline_us refers to a slot already served
} media_tx_counts;

// Applies SO_SNDBUF = packet and reads it back. Both numbers come out (pass the counter's fields to
// keep them, or locals to just look), and the caller decides what to do when they disagree with the
// packet length: a cap that did not adhere is no cap, so a producer must stop before its first write
// rather than proceed on a queue it cannot bound. Returns 0 on success, -1 with errno on failure:
// EINVAL for an unusable argument (no fd, zero length, or a length too large for the int this option
// takes), otherwise whatever setsockopt/getsockopt reported.
static inline int media_tx_cap_apply(int fd, size_t packet, size_t *requested, size_t *effective) {
    if (fd < 0 || packet == 0) {
        errno = EINVAL;
        return -1;
    }
    // SO_SNDBUF takes an int, and `packet` arrives as a size_t from a length the codec returned. A
    // value that does not fit would be handed over as a negative number, which this socket rejects
    // with EINVAL anyway but another kernel might read as a huge unsigned cap; either way the cap
    // would stop meaning "one packet". Refuse it here, where the caller can still say what happened.
    if (packet > (size_t)INT_MAX) {
        errno = EINVAL;
        return -1;
    }
    int want = (int)packet;
    if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &want, sizeof want) != 0) return -1;
    int got = 0;
    socklen_t len = sizeof got;
    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &got, &len) != 0) return -1;
    if (requested) *requested = packet;
    if (effective) *effective = (size_t)(got < 0 ? 0 : got);
    return 0;
}

// Non-blocking drain-before-recap probe (Spec 015 REQ-3): checks whether the socket send queue
// can accept a write (POLLOUT) or hit a terminal error (POLLERR | POLLHUP | POLLNVAL) so a
// mid-stream SO_SNDBUF re-cap never runs while the previous packet is still sitting in the queue.
// Returns 1 if ready or terminal error, 0 if queue is still occupied or poll returned EINTR,
// and -1 if fd < 0 or poll failed with an error other than EINTR.
static inline int media_tx_recap_ready(int fd) {
    if (fd < 0) {
        errno = EINVAL;
        return -1;
    }
    struct pollfd p = {
        .fd = fd,
        .events = POLLOUT,
        .revents = 0,
    };
    int rc = poll(&p, 1, 0);
    if (rc < 0) {
        return (errno == EINTR) ? 0 : -1;
    }
    if (rc == 0) return 0;
    return (p.revents & (POLLOUT | POLLERR | POLLHUP | POLLNVAL)) ? 1 : 0;
}

// The deadline of packet index k: t0 + k * period_us, integer arithmetic, no clock inside. Same
// arguments always give the same answer, which is the property that lets the pacing be tested as a
// table and lets a run be replayed from its own numbers. Saturates rather than wraps, so an absurd
// index cannot present a deadline in the past.
static inline uint64_t media_tx_deadline_us(uint64_t t0_us, uint64_t k, uint64_t period_us) {
    if (period_us == 0) return t0_us;
    if (k > (UINT64_MAX - t0_us) / period_us) return UINT64_MAX;
    return t0_us + k * period_us;
}

// Offers one whole media packet to the socket. One attempt per call: with the cap in force the
// result is all of it or none of it, and the caller waits or skips rather than pushing.
//
//   deadline_us  this packet's slot, from media_tx_deadline_us
//   period_us    one packet period; the lateness budget is MEDIA_TX_LATENESS_BUDGET_PACKETS of these
//   now_us       the caller's monotonic clock, in microseconds
//
// Order of the decisions matters and is the point: first, a slot that was already served is refused
// so two packets can never share a period, and a slot past its budget is dropped without touching
// the socket (not even setsockopt/getsockopt or booking a re-cap/split), so a drop costs audio
// and never framing; next, a length change re-caps BEFORE anything is written, and a re-cap that
// does not read back as asked stops the call there instead of writing into a queue the header no
// longer bounds. Only then does write() run.
static inline media_tx_result media_tx_write_packet(int fd, const void *buf, size_t len,
                                                   uint64_t deadline_us, uint64_t period_us,
                                                   uint64_t now_us, media_tx_counts *c) {
    if (fd < 0 || buf == NULL || c == NULL || len == 0 || period_us == 0) {
        errno = EINVAL;
        return MEDIA_TX_ERROR;
    }

    // Resume of a packet this function cut short (MEDIA_TX_SHORT). Those bytes are already in the
    // stream: no drop and no re-cap can un-queue them, so this branch finishes the packet and books
    // nothing new for it beyond the split already counted.
    //
    // Writing exactly `pending` more bytes is the only way out of a pending, and that is the whole
    // policy: abandoning one is not offered. A pending means the stream already carries the front
    // of a packet, so anything except finishing it leaves a torn SDU on the wire and puts the next
    // write in the middle of an SDU the sink is reading. The header cannot decide that for the
    // caller, so it refuses every other length with EINVAL and says nothing else. A caller that
    // cannot produce those bytes any more has to make the loss itself: zero `pending` (the struct is
    // the caller's to write), count the torn packet as a dropped frame in its own terms, and know
    // that from here the cap is describing an aligned boundary only if the consumer happens to have
    // drained to one. Unreachable on the geometry measured so far -- this kernel refuses a capped
    // write whole instead of cutting it -- so this is stated, not tested; see the short-write note in
    // tests/test_media_tx.c case 8.
    if (c->pending != 0) {
        if (len != c->pending) {
            errno = EINVAL; // the caller owes a different number of bytes than this packet had
            return MEDIA_TX_ERROR;
        }
        ssize_t w = write(fd, buf, len);
        if (w < 0) {
            if (errno == EAGAIN || errno == EINTR) {
                if (errno == EAGAIN) c->eagain++;
                return MEDIA_TX_EAGAIN;
            }
            return MEDIA_TX_ERROR;
        }
        if (w == 0) {
            // Symmetric with the normal branch below: 0 bytes written is backpressure, not progress
            // (without this guard `(size_t)w < len` would return MEDIA_TX_SHORT with pending unchanged).
            c->eagain++;
            return MEDIA_TX_EAGAIN;
        }
        if ((size_t)w < len) {
            c->pending = len - (size_t)w;
            return MEDIA_TX_SHORT;
        }
        c->pending = 0;
        c->packets++;
        c->last_deadline_us = deadline_us;
        c->slot_closed = 1;
        return MEDIA_TX_ACCEPTED;
    }

    // A slot already served stays served. Retrying the same packet after MEDIA_TX_EAGAIN is fine
    // because that left the slot open; presenting a deadline at or before the last closed one means
    // the producer is catching up, and catching up is exactly how two packets end up in one read.
    // Checked before any re-cap so an already-closed offer never touches setsockopt/getsockopt.
    if (c->slot_closed && deadline_us <= c->last_deadline_us) {
        uint64_t late = now_us > deadline_us ? now_us - deadline_us : 0;
        if (late > c->worst_lateness_us) c->worst_lateness_us = late;
        c->dropped_late++;
        return MEDIA_TX_DROPPED_LATE;
    }

    // The budget is added with the same saturation the deadline itself uses, for the same reason.
    // deadline_us can legitimately arrive as UINT64_MAX (media_tx_deadline_us clamps there instead of
    // wrapping, and the test pins that), and an unsaturated `deadline_us + budget` would then wrap to
    // a small number: `now_us > limit` would be true for any real clock, the packet would be
    // discarded as late, and `now_us - deadline_us` would underflow into worst_lateness_us -- a run
    // dropping audio it could have written while reporting a lateness of days. A saturated limit
    // cannot be exceeded by any representable now_us, which is the honest reading of "this slot is
    // not due yet". The multiply is exact while the budget is one period; raising
    // MEDIA_TX_LATENESS_BUDGET_PACKETS would need the same clamp on the multiply, and the UBSan
    // counterpart in test-asan traps it if that is done without one.
    uint64_t budget = (uint64_t)MEDIA_TX_LATENESS_BUDGET_PACKETS * period_us;
    uint64_t limit = deadline_us > UINT64_MAX - budget ? UINT64_MAX : deadline_us + budget;
    if (now_us > limit) {
        uint64_t late = now_us - deadline_us;
        if (late > c->worst_lateness_us) c->worst_lateness_us = late;
        c->dropped_late++;
        c->last_deadline_us = deadline_us;
        c->slot_closed = 1;
        return MEDIA_TX_DROPPED_LATE;
    }

    // The cap describes one length. A different length means it says nothing about this packet, so
    // re-apply it first and say so in the counters: recaps tells a run whether the geometry moved,
    // and the one packet that crossed the change is booked as a split rather than trusted. A cap
    // never applied at all is adoption, not a re-cap: nothing is queued yet, so nothing can be cut.
    //
    // Two things are checked here that no caller can see, and both came out of measuring rather
    // than reasoning. Measured on this kernel with a socketpair probe: getsockopt(SO_SNDBUF) on a
    // socket that already holds q bytes returns q + the value requested (q 673, ask 700, read 1373;
    // ask 681, read 1354), because the request reserves space *in addition to* what is queued; on
    // an empty socket the read-back is the request itself, which is what the first-cap numbers in a
    // run report. So `read-back != len` is not evidence of a cap that failed to adhere -- on a busy
    // queue that is what an adhering cap looks like. Acting on it would refuse every legitimate
    // mid-run re-cap and then re-apply the setsockopt on every packet after it, because the stored
    // value could never again equal len. A shortfall is the reading that can only mean a clamp: the
    // socket came back with less than one packet of room, so it capped below the packet. Recording
    // the confirmed length rather than the inflated read-back is what stops that per-packet churn
    // on kernels that clamp and on kernels that do not.
    //
    // The same probe says something unflattering about re-capping itself, and it is why the
    // crossing packet is booked as a split instead of trusted: raising the cap from 673 to 700
    // while 673 bytes are queued lets the next 700-byte write in whole, leaving 1373 in the socket
    // -- two packets in one queue, the fusion this header exists to prevent. A cap never constrains
    // bytes already queued. The producer's answer is not to re-cap over a full queue; the counters
    // are here so a run can see that it did.
    //
    // MEDIA_TX_CAP_MISMATCH rather than MEDIA_TX_ERROR with an errno: no syscall failed here, the
    // two of them just disagreed, and a caller switching on the result has to be able to tell "stop
    // the run, the queue is unbounded" from "the socket went away". errno is set to ERANGE as well,
    // for callers that log it: the requested value is outside what this socket accepts. Nothing is
    // written and nothing is booked by a refused re-cap -- splits counts packets that crossed (see
    // the field) -- but the counters keep the raw clamped value, because there is no one-packet cap
    // to name. Restoring the old cap behind the caller's back would be a second, silent policy.
    //
    // The limitation is stated rather than hidden: the offset also masks a clamp. Measured, 673
    // bytes queued and 8388609 asked reads back 8389281 -- no shortfall visible, because the queue
    // covers it. So this guard fires on the reading that can only mean a clamp, and not on every
    // clamp; it is why the test provokes the refusal on a drained queue, where the reading is
    // unambiguous, and it is why the unbounded queue is what the counters have to report on a run.
    // No length this tree can produce comes near the ceiling (LDAC_RTP_MAX_PACKET = 692,
    // src/codec/ldac_rtp.h:28), so the branch guards against an absurd length rather than describing
    // a live path.
    //
    // The first cap keeps its asymmetry on purpose: media_tx_cap_apply hands both numbers to the
    // caller, and REQ-1 wants the producer to stop before its first byte when they disagree with the
    // packet. Adoption inside this function is the same promise in the caller's hands -- a caller
    // that lets the header take the first cap on a length the socket will clamp gets the packet
    // written under a cap that does not bound it, and the raw value in cap_effective is where it can
    // be seen.
    if (c->cap_effective != len) {
        size_t req = 0, eff = 0;
        if (media_tx_cap_apply(fd, len, &req, &eff) != 0) return MEDIA_TX_ERROR;
        int had_cap = c->cap_requested != 0;
        c->cap_requested = req;
        if (eff < len) {
            c->cap_effective = eff; // the clamp, as read: there is no one-packet cap to name
            if (had_cap) {
                errno = ERANGE;
                return MEDIA_TX_CAP_MISMATCH;
            }
        } else {
            c->cap_effective = len; // the read-back confirms at least this much room
            if (had_cap) {
                c->recaps++;
                c->splits++;
            }
        }
    }

    ssize_t w = write(fd, buf, len);
    if (w < 0) {
        if (errno == EINTR) return MEDIA_TX_EAGAIN; // interrupted, not backpressure: not counted
        if (errno == EAGAIN) {
            c->eagain++;
            // Counted even though this packet did not go out: worst_stall_us is the queue's number,
            // not a delivery number (see the field). This is the branch that made the old comment on
            // it false, and the summary line `worst stall` is read against this meaning.
            uint64_t late = now_us > deadline_us ? now_us - deadline_us : 0;
            if (late > c->worst_stall_us) c->worst_stall_us = late;
            return MEDIA_TX_EAGAIN;
        }
        return MEDIA_TX_ERROR;
    }
    if (w == 0) {
        // write() took no byte at all. That is backpressure, not delivery, so it is counted with the
        // refusals and the slot stays open: the same deadline may be offered again once the consumer
        // reads. This line used to call it "a closed slot", which is the opposite of what the
        // `slot_closed` field means -- a slot already SERVED, and the thing that makes a re-offer be
        // refused. Nothing is served or closed here, and setting the flag would turn a retryable
        // refusal into a dropped packet.
        c->eagain++;
        return MEDIA_TX_EAGAIN;
    }
    if ((size_t)w < len) {
        // Not what a capped socket does on this machine (measured: it refuses the whole request),
        // but POSIX allows a stream write to be short, and if it ever happens the remainder must not
        // be mistaken for a packet. Book it, hand the rest back to the caller, and keep the slot.
        c->splits++;
        c->pending = len - (size_t)w;
        return MEDIA_TX_SHORT;
    }
    c->packets++;
    c->last_deadline_us = deadline_us;
    c->slot_closed = 1;
    uint64_t late = now_us > deadline_us ? now_us - deadline_us : 0;
    if (late > c->worst_stall_us) c->worst_stall_us = late;
    return MEDIA_TX_ACCEPTED;
}
