// SPDX-License-Identifier: GPL-3.0-only
// tone: take over the headphones, play a 440 Hz sine over a chosen codec (LDAC or aptX classic),
// then hand them back. A minimal end-to-end check of the Bluetooth side without system audio capture.
//
//   tone <aa:bb:cc:dd:ee:ff> [seconds=5] [rate=48000] [quality 0=HQ 1=SQ 2=MQ] [codec ldac|aptx]
//
// Spec 003 (D-A) makes this the aptX validation route: the codec, the packet geometry and the keepalive
// dither all come from the codec vtable rather than being hard-wired to LDAC. Without the fifth
// argument the LDAC path is byte-identical to what this tool always did.

#import <Foundation/Foundation.h>

#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h> // spec 011 T3: mach_absolute_time + mach_wait_until, the absolute clock and wait
#include <math.h>
#include <stdlib.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#import "A2DPLink.h"
#import "ClassicSession.h"
#include "a2dp_codec.h"
#include "media_tx.h" // src/engine: send-queue cap, absolute deadlines and counters; the tone uses
                      // all three (spec 011 REQ-1 cap, REQ-4 deadline pacing and drop policy)

// The aptX adapter drags in <libavcodec/*>, so it is compiled only into a tone that linked FFmpeg
// (spec 003 plan D-C': a machine without pkg-config libavcodec still builds this tool, LDAC-only).
#ifdef BTBRIDGE_HAVE_APTX
#include "a2dp_codec_aptx.h"
#endif

#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
extern void btbridge_register_extra_codecs(void);
#endif

// Largest frames_per_call any codec this tool can select consumes per encode(): LDAC 128
// (src/codec/ldac_rtp.h:21), aptX classic 256 (src/codec/aptx_rtp.h:31), and registered external
// codecs with up to 1200 samples per call. The PCM staging buffer is sized for the widest so one
// array serves every codec without a per-codec literal.
#define TONE_MAX_FRAMES 1200

// Keepalive dither, copied verbatim from src/engine/BridgeEngine.m:39-53 with the same amplitude
// constant (BridgeEngine.m:37). Spec 003 D-A requires the aptX validation route to exercise the same
// lever that today keeps the LDAC sink awake, and D-I forbids touching BridgeEngine.m in this spec, so
// the tone carries its own copy of the exact TPDF/xorshift routine rather than a shared TU. Same
// state transition, same scaling: two uniform u16 draws summed into a triangular distribution, scaled
// by kSilenceDitherAmplitude, added only where the engine adds it - digital silence. The xorshift
// constants and the 0x9e3779b9 seed are copied, not re-derived (source: BridgeEngine.m:40-50).
static const float kSilenceDitherAmplitude = 3.0e-5f;

static void applySilenceKeepaliveDither(float *pcm, int sampleCount, uint32_t *rngState) {
    uint32_t s = *rngState ? *rngState : 0x9e3779b9u;
    for (int i = 0; i < sampleCount; i++) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        float u1 = (float)(s & 0xffffu) * (1.0f / 65536.0f);
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        float u2 = (float)(s & 0xffffu) * (1.0f / 65536.0f);
        pcm[i] += (u1 - u2) * kSilenceDitherAmplitude;
    }
    *rngState = s;
}

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// 011-T3CLK-BEGIN: the pacing clock and the absolute wait, sed-extracted verbatim by the T3 drop-case
// harness so it runs THESE bytes, not a copy that could drift.
//
// Spec 011 T3 (REQ-4) needs integer microseconds and an ABSOLUTE wait. Chosen primitive:
// mach_wait_until over mach_absolute_time. macOS has no clock_nanosleep, and usleep()/nanosleep()
// take a relative duration -- a relative sleep is exactly the shape that let the old pacing
// re-base "next write = now + factor * period" on the current instant every packet. The two
// timebase factors convert ticks <-> nanoseconds and are read once, on first use.
static uint64_t tbNumer = 0, tbDenom = 1;

static uint64_t nowUs(void) {
    if (tbNumer == 0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        tbNumer = tb.numer;
        tbDenom = tb.denom;
    }
    // ticks -> ns -> us. Safe multiply order for this tool: uptime ticks are seconds times the
    // tick rate, and even a run measured in days stays far from 2^64 through ns.
    return mach_absolute_time() * tbNumer / tbDenom / 1000ULL;
}

// Sleep until an absolute microsecond deadline (from the same clock as nowUs). Returns
// immediately in the past; saturates instead of wrapping for the absurd UINT64_MAX deadline
// media_tx_deadline_us can hand back, which means "not due this side of the heat death".
static void waitUntilUs(uint64_t deadlineUs) {
    if (tbNumer == 0) (void)nowUs(); // prime the timebase before the us-to-ticks conversion
    uint64_t ticks;
    if (deadlineUs > UINT64_MAX / (1000ULL * tbDenom)) ticks = UINT64_MAX;
    else ticks = deadlineUs * 1000ULL * tbDenom / tbNumer;
    mach_wait_until(ticks);
}
// 011-T3CLK-END

// Streams the tone until `seconds` pass or the headphones end the stream, driving every codec through
// the vtable: encode() hands back one media packet per call (or 0 while a codec primes, or -1 to stop),
// and the write spacing comes from the codec's own geometry rather than from a byte of the packet we
// just built (spec 003 D-H).
//
// Two properties matter: the socket is non-blocking with a stall deadline, so a wedged sink becomes
// a named error instead of a hang; and since spec 011 T3 the write side paces by ABSOLUTE deadlines
// (REQ-4) -- a packet not accepted by its deadline plus the named lateness budget is dropped and
// counted (media_tx.h dropped_late/worst_lateness_us), never chased with a second write, because
// chasing is what rebuilt the queue the send cap removes. The production side is unchanged here:
// legacy lead/maxLead still bound how far ahead audio is generated, and the maxLead cut is still
// the production discard. The sink appears to need real-time pacing to decode, so bursting faster
// than real time is not an option.
static BOOL playTone(A2DPLink *link, const a2dp_codec_vtable *codec, a2dp_codec *e, int rate, double seconds) {
    float pcm[2 * TONE_MAX_FRAMES];
    // Sized to hold the padding path, not just one codec's cap: BTBRIDGE_PAD_TO_MTU can pad an LDAC
    // packet up to the channel's outMTU (895 measured), which libldac's own 679-byte cap never reaches
    // on its own, and the aptX classic packet is smaller still (APTX_RTP_MAX_PACKET: 256 at the
    // default H = 0 and N = 1, 768 at N = 3 -- src/codec/aptx_rtp.h). One fixed 1024-byte buffer serves
    // both, and the codec's own max_packet is checked below so a future, wider codec fails loudly
    // instead of overrunning.
    uint8_t pkt[1024];
    if ((size_t)codec->max_packet > sizeof pkt) {
        fprintf(stderr, "FAIL: %s max_packet %d exceeds the tone's %zu-byte buffer\n",
                codec->name, codec->max_packet, sizeof pkt);
        return NO;
    }
    if (codec->frames_per_call <= 0 || codec->frames_per_call > TONE_MAX_FRAMES) {
        fprintf(stderr, "FAIL: %s frames_per_call %d exceeds TONE_MAX_FRAMES %d\n",
                codec->name, codec->frames_per_call, TONE_MAX_FRAMES);
        return NO;
    }
    int fd = link.mediaFd;
    if (fd < 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        fprintf(stderr, "FAIL: could not make the media socket non-blocking\n");
        return NO;
    }
    // What kind of socket did bluetoothd hand us? This decides whether a write() is one L2CAP SDU
    // or just bytes in a stream that bluetoothd cuts wherever it likes -- A2DP carries at most one
    // media packet per SDU, so a stream socket makes framing a guess instead of a fact.
    int sotype = 0;
    socklen_t sotypeLen = sizeof sotype;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &sotype, &sotypeLen) == 0) {
        const char *name = sotype == SOCK_STREAM ? "SOCK_STREAM (bluetoothd cuts the SDUs)"
                          : sotype == SOCK_SEQPACKET ? "SOCK_SEQPACKET (one write = one SDU)"
                          : sotype == SOCK_DGRAM ? "SOCK_DGRAM" : "unknown";
        int sndbuf = 0;
        socklen_t sndbufLen = sizeof sndbuf;
        getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, &sndbufLen);
        printf("media socket: type=%d %s, SO_SNDBUF=%d\n", sotype, name, sndbuf);
    } else {
        printf("media socket: SO_TYPE unavailable (%s)\n", strerror(errno));
    }
    // One media packet in the send queue, bounded by capacity instead of by waiting for the queue to
    // look empty. The fd is a SOCK_STREAM (line above), and the signals that would let us watch the
    // queue on it are blind here: the queued-byte socket options and FIONREAD on our own fd all report
    // 0 with kilobytes still queued, because in a stream socketpair the data lives in the peer's buffer
    // (measured, src/engine/media_tx.h) -- so the drain loop this replaces never once saw a byte and
    // paced nothing. The bound that does hold without timing is SO_SNDBUF = the length we write: the
    // next packet then cannot be queued at all, and the non-blocking write below returns EAGAIN with 0
    // bytes taken (measured here with a non-blocking socketpair: capped at 673 the second write returns
    // EAGAIN with 673 queued; uncapped, both writes are taken and 1346 sit in the queue). The cap is
    // applied to the length actually written (so a BTBRIDGE_PAD_TO_MTU run is capped at the padded
    // length, not at what the codec returned), on the first packet that has one, before any byte goes
    // out -- and an empty queue is the only place a read-back is unambiguous, which is why that first
    // cap is the one judged for exact agreement.
    media_tx_counts tx = {0};
    // Measured on this sink: with a 40 ms lead the socket went idle between packets and stalled
    // for 1010 ms; unpaced it never idled and stalled at most 135 ms. So keep a real-time-rate
    // stream but always have packets ready: 300 ms ahead, at most 1 s buffered.
    // Spec 011 T4 (D-E) flips the default. The clean-start path (send cap + absolute-deadline
    // pacing) now ALWAYS runs, so a measurement reflects the bounded queue without the operator
    // having to remember a gate; the old 300 ms burst is an explicit opt-out via BTBRIDGE_BURST=1,
    // which restores the pre-011 pacing (lead 0.300 / maxLead 1.000, cap off, no deadline, raw
    // spin-until-fit write -- see the 011-T4LEGACY block below). The former opt-in name
    // BTBRIDGE_NO_BURST is now the default, so it only earns a note, never a behaviour change.
    // `noBurst` is kept as the clean-path alias (!legacyBurst): the 011-T3 send block branches on
    // it for waitUntilUs, and the T3 harness sed-extracts that block verbatim.
    // 011-T4MODE-BEGIN: the mode decision, sed-extracted VERBATIM by the T4 harness (mode.inc) so the
    // harness picks clean-vs-legacy from THESE lines under the same env, making a flipped default
    // detectable. Two booleans only; lead/maxLead below stay out of the harness's slot-driven loop.
    const int legacyBurst = getenv("BTBRIDGE_BURST") != NULL;
    const int noBurst = !legacyBurst;            // clean path == the old no-burst path, now the default
    // 011-T4MODE-END
    const double lead = legacyBurst ? 0.300 : 0.016;    // keep this much audio ahead of real time
    const double maxLead = legacyBurst ? 1.000 : 0.064; // never buffer more than this; beyond it we are only late
    const double stallLimit = 2.0;  // seconds without any accepted packet before we call it a dead socket
    if (rate <= 0) { // the deadline period is integer µs arithmetic on rate; refuse the divide by zero here
        fprintf(stderr, "FAIL: invalid rate %d\n", rate);
        return NO;
    }

    double phase = 0, phaseR = 0, step = 2 * M_PI * 440 / rate;
    const int split = getenv("TONE_SPLIT") != NULL;
    // TONE_PCM=<file> streams real audio instead of a synthesized sine: raw interleaved float32LE
    // stereo at the same rate the stream uses (ffmpeg -f f32le -acodec pcm_f32le -ar 48000 -ac 2).
    // Two reasons this matters: a 0.2-amplitude sine at 440 Hz is painful over many runs, and a
    // constant tone never exercises libldac's bitrate control the way real program material does.
    const char *pcmpath = getenv("TONE_PCM");
    FILE *pcmf = NULL;
    if (pcmpath) {
        pcmf = fopen(pcmpath, "rb");
        if (!pcmf) {
            fprintf(stderr, "FAIL: TONE_PCM set but %s can't be read: %s\n", pcmpath, strerror(errno));
            return NO;
        }
        printf("streaming real audio from %s (f32le interleaved stereo, %d Hz)\n", pcmpath, rate);
    }
    long framesSent = 0, bytes = 0;
    long blocksTotal = 0;  // sum of the per-packet encode-call counts, for the geometry-derived summary
    uint32_t ditherState = 0;
    double t0 = now();               // legacy wall clock: the untouched production pacing (lead/maxLead)
    // Spec 011 T4 (REQ-5): the run prints one fixed summary line whose fields never go missing.
    // On the clean path every queue/framing field comes out of the header's media_tx_counts (tx);
    // on the legacy-burst path the run deliberately bypasses media_tx_write_packet (option A), so
    // the header owns none of those bytes and the raw-write loop keeps its own tally below. Fields
    // a mode cannot produce print 0 rather than being omitted: legacy has no cap, so no split, no
    // recap and no header-owned late drop; clean has the header's. The pad knob is read once here
    // so the summary can name it when a run padded, and packet-constancy is observed empirically
    // because the codec vtable carries no fixed-length flag (src/codec/a2dp_codec.h:60-147).
    const char *padEnvRun = getenv("BTBRIDGE_PAD_TO_MTU");
    unsigned long long legacyPackets = 0, legacyEagain = 0, legacyWorstStallUs = 0;
    size_t firstLen = 0; int constLen = 1; // toWrite of the first packet, and whether any later one differed
    // Deadline pacing state (spec 011 REQ-4). t0Us is the single epoch every deadline is measured
    // from; scheduledFrames accumulates blocks * frames_per_call across every packet (emitted or
    // dropped) so deadlines advance monotonically with cumulative scheduled audio even when priming
    // gives the first packet a larger block count; callsSinceEmit follows the engine's counter
    // contract (src/engine/engine_pacing.h:21-22): incremented on EVERY encode() call and reset on
    // every emission, so at an emission it is >= 1; lastAcceptUs anchors the dead-socket detector
    // (progress = the queue took a whole packet).
    const uint64_t t0Us = nowUs();
    uint64_t scheduledFrames = 0, lastAcceptUs = t0Us;
    int callsSinceEmit = 0;
    while (now() - t0 < seconds && !link.interrupted) {
        double due = (now() - t0 + lead) * rate;
        if (framesSent > (now() - t0 + maxLead) * rate) { // too far behind to catch up: drop the gap
            framesSent = (long)((now() - t0 + maxLead) * rate);
        }
        while (framesSent < due) {
            if (pcmf) {
                // One block of real audio, looping at end of file so a run longer than the clip still
                // shows whether the sink keeps playing rather than starting and going quiet.
                size_t want = (size_t)codec->frames_per_call * 2, got = fread(pcm, sizeof *pcm, want, pcmf);
                if (got < want) {
                    rewind(pcmf);
                    got += fread(pcm + got, sizeof *pcm, want - got, pcmf);
                }
                while (got < want) pcm[got++] = 0.f; // a clip shorter than one block: pad silence
            } else {
                for (int i = 0; i < codec->frames_per_call; i++) {
                    float vl = 0.2f * (float)sin(phase);
                    phase += step;
                    // TONE_SPLIT puts a different pitch in each channel (440 Hz left, 880 Hz right) so
                    // the sink's channel handling becomes observable: one pitch per ear means both
                    // channels arrive, one pitch only means a channel is dropped or swapped.
                    if (split) {
                        float vr = 0.2f * (float)sin(phaseR);
                        phaseR += step * 2;
                        pcm[2 * i] = vl;
                        pcm[2 * i + 1] = vr;
                    } else {
                        pcm[2 * i] = pcm[2 * i + 1] = vl;
                    }
                }
            }
            // The same keepalive lever the engine runs: a block whose peak is digital silence gets the
            // TPDF dither so a sink does not stall on byte-identical zero frames (BridgeEngine.m:408).
            // The synthesized sine is never silent (peak ~0.2), so the default run is untouched; this
            // only fires on genuinely silent blocks, e.g. a TONE_PCM tail padded with zeros.
            float peak = 0;
            for (int i = 0; i < 2 * codec->frames_per_call; i++) peak = fmaxf(peak, fabsf(pcm[i]));
            if (peak < 1e-6f) applySilenceKeepaliveDither(pcm, 2 * codec->frames_per_call, &ditherState);
            framesSent += codec->frames_per_call;
            callsSinceEmit++; // engine contract (engine_pacing.h:21-22): EVERY call counts, including
                              // the one that emits. Counting only the n == 0 calls would leave the
                              // counter at 0 for a codec that emits on most calls and zero the period.
            int n = codec->encode(e, pcm, pkt, sizeof pkt);
            if (n < 0) {
                fprintf(stderr, "FAIL: %s encoder error\n", codec->name);
                if (pcmf) fclose(pcmf);
                return NO;
            }
            if (n == 0) continue;  // still buffering (aptX primes for its first frames): not an error

            // Frames this packet spans, in units of one encode() call: the call count since the last
            // emission replaces the frame-count-octet sniff entirely (spec 011 REQ-4; spec 010 REQ-3
            // deleted the engine's equivalent). Measured against the wire for LDAC 48 kHz at all three
            // qualities, every emission, counter == the sniffed octet (T3 blocks-equivalence run), so
            // blocksTotal and the cadence summary are identical to the old runs. For aptX no special
            // case is needed either: after priming the adapter emits one packet per call, so the
            // counter sits at exactly 1 on every steady-state emission, the value
            // APTX_FRAMES_PER_PACKET carried; its first emission additionally counts the priming calls
            // (measured 4), which is the engine's own contract and is where the pacing clock really
            // stands. The wire is never read -- the E23 defect class spec 003 D-H exists to prevent
            // stays closed.
            int blocks = callsSinceEmit; // >= 1 by construction; no clamp needed
            callsSinceEmit = 0;

            // Measurement gate, off by default. The media fd is a SOCK_STREAM, so bluetoothd -- not
            // us -- decides where the L2CAP SDUs are cut. A write of exactly outMTU bytes becomes
            // exactly one SDU under a greedy segmenter, a fill-and-flush one, or an MPS-sized one,
            // so BTBRIDGE_PAD_TO_MTU=<bytes> takes framing out of the picture in a single run.
            size_t toWrite = (size_t)n;
            const char *padEnv = getenv("BTBRIDGE_PAD_TO_MTU");
            if (padEnv) {
                size_t want = strtoul(padEnv, NULL, 0);
                if (want > (size_t)n && want <= sizeof pkt) {
                    memset(pkt + n, 0, want - (size_t)n);
                    toWrite = want;
                }
            }

            // REQ-5 geometry constancy, observed for every packet encode produced (whether it is
            // sent, re-capped or dropped): the length we would put on the wire, padding included.
            // 011-T4GEO-BEGIN (sed-extracted by the T4 harness): decides packet=...constant=yes|no.
            if (firstLen == 0) firstLen = toWrite;
            else if (toWrite != firstLen) constLen = 0;
            // 011-T4GEO-END

            // 011-T4LEGACY-BEGIN: BTBRIDGE_BURST=1 negative control (spec 011 T4, option A). This is
            // the pre-011 send path restored from tools/tone.m @ 4b6a404 for the four parameters that
            // define the old pacing: lead 0.300 / maxLead 1.000, send cap OFF, no absolute deadline,
            // and a raw write() that spins until the bytes fit (bounded only by the 2 s stallLimit).
            // It is kept as its own code so the legacy knob exercises the SAME write() shape the old
            // bursts did, not the capped header path -- a negative control that goes through
            // media_tx_write_packet would not be the control T6/T7 compare against. Because
            // media_tx_write_packet never runs here, the header books nothing for this mode: the
            // counters below are the run's only account and the cap-owned summary fields (splits,
            // recaps, dropped_late, worst_lateness) print 0. See the note after the packet accounting:
            // the old between-packets send-queue drain is the ONE thing here not restored from 4b6a404.
            if (legacyBurst) {
                size_t loff = 0;
                double stallStart = now();
                while (loff < toWrite) {
                    ssize_t w = write(fd, pkt + loff, toWrite - loff);
                    if (w > 0) { loff += (size_t)w; continue; }
                    if (w < 0 && errno == EINTR) continue;
                    if (w < 0 && errno == EAGAIN) {
                        legacyEagain++;
                        struct pollfd p = {fd, POLLOUT, 0};
                        poll(&p, 1, 100);
                        double waited = now() - stallStart;
                        if (waited * 1e6 > (double)legacyWorstStallUs) legacyWorstStallUs = (uint64_t)(waited * 1e6);
                        if (waited > stallLimit) {
                            fprintf(stderr, "FAIL: the media socket stopped accepting audio for %.0f ms\n", waited * 1000);
                            if (pcmf) fclose(pcmf);
                            return NO;
                        }
                        continue;
                    }
                    fprintf(stderr, "FAIL: write on the media socket: %s\n", strerror(errno));
                    if (pcmf) fclose(pcmf);
                    return NO;
                }
                legacyPackets++;
                bytes += (long)toWrite;
                blocksTotal += blocks; // blocks was computed from callsSinceEmit above (both paths share it)
                // The ONE deliberate difference from 4b6a404 in the write loop itself: the old
                // between-packets send-queue drain
                // (a getsockopt(SOL_SOCKET, ...) read-back of the outbound queue that slept until it hit
                // zero) is not restored here. It was proven blind on this socket by our own traffic: the
                // read-back returned zero queued bytes on every packet across a full run, so the loop
                // broke on its first test and never slept (measured ~14 us per packet over 1440 packets,
                // 0.02 s total -- pure write-cost, no waiting). Re-measured on an AF_UNIX/SOCK_STREAM
                // socketpair, the sender's queue read-back stayed 0 while 2019 bytes sat unread at the
                // peer, i.e. on this socket shape the send side never sees its own backlog. Dropping it
                // is behaviourally identical -- packet count, queue depth, EAGAIN and inter-packet
                // spacing are unchanged -- and it keeps a retired socket-queue token out of this path.
                continue; // the legacy path fully handled this packet; the cap/deadline path below is clean-only
            }
            // 011-T4LEGACY-END

            if (tx.cap_requested == 0) {
                // First packet, empty queue: the one place where the read-back means what it says. A
                // socket that will not come back at exactly the length we are about to write is a
                // queue we cannot bound, so this run stops here rather than streaming into it.
                if (media_tx_cap_apply(fd, toWrite, &tx.cap_requested, &tx.cap_effective) != 0) {
                    fprintf(stderr, "FAIL: could not cap the media socket at %zu bytes: %s\n",
                            toWrite, strerror(errno));
                    if (pcmf) fclose(pcmf);
                    return NO;
                }
                printf("tx cap: requested %zu, effective %zu, packet %zu\n",
                       tx.cap_requested, tx.cap_effective, toWrite);
                if (tx.cap_effective != toWrite) {
                    fprintf(stderr, "FAIL: tx cap not applied (effective %zu != %zu)\n",
                            tx.cap_effective, toWrite);
                    if (pcmf) fclose(pcmf);
                    return NO;
                }
            }
            // The manual re-cap branch T2 kept here is gone: routing the write through
            // media_tx_write_packet makes the header the one owner of the re-cap policy (it re-caps
            // itself when cap_effective != len and books the paired recaps/splits exactly the way the
            // deleted block did -- see the note at the bottom of this loop). Only the FIRST cap
            // stays here, because REQ-1 is a promise about this call site: stop before the first
            // byte when the empty-queue read-back disagrees with the packet.
            // 011-T3-BEGIN: cap-decision + deadline pacing + bounded send, sed-extracted verbatim
            // by the T3 drop-case harness into its build. Variables it needs from the
            // caller: fd, tx, pkt, toWrite, blocks, codec, rate, noBurst, stallLimit, pcmf, t0Us,
            // and the running state scheduledFrames / lastAcceptUs / bytes / blocksTotal.
            {
                // Pacing (spec 011 REQ-4, D-D): every packet's deadline is derived from the
                // cumulative scheduled audio frames since t0Us (scheduledFrames += blocks *
                // codec->frames_per_call), converted to integer microseconds once from the total
                // rather than multiplying a per-packet truncated period by a slot counter. No now()
                // in the formula and no factor: the removed minNextWrite re-based itself on the
                // current instant every packet and ran 18 % ahead of wall-clock time, rebuilding
                // the queue the cap removes.
                //
                // Cumulative frame pacing preserves exact 8000 / 16000 us steps on LDAC q1/q2 at
                // 48 kHz (384 / 768 frames/pkt), eliminates fractional truncation drift on LDAC q0
                // (256 frames/pkt -> 5333.33... us, hitting 16000 us exact at packet 3 instead of
                // 15999 us), and handles codecs with priming (e.g. aptX: first packet spans
                // blocks=4 -> 21333 us, followed by steady-state blocks=1 -> 5333 us) without
                // shrinking deadlines back below last_deadline_us and triggering slot_closed drops
                // on packets 2..4.
                const uint64_t pktFrames = (uint64_t)blocks * (uint64_t)codec->frames_per_call;
                const uint64_t periodUs = (pktFrames <= UINT64_MAX / 1000000ULL)
                                              ? (pktFrames * 1000000ULL / (uint64_t)rate)
                                              : ((pktFrames / (uint64_t)rate) * 1000000ULL +
                                                 (pktFrames % (uint64_t)rate) * 1000000ULL / (uint64_t)rate);
                scheduledFrames = (pktFrames <= UINT64_MAX - scheduledFrames)
                                      ? (scheduledFrames + pktFrames)
                                      : UINT64_MAX;
                uint64_t audioUs;
                if (scheduledFrames <= UINT64_MAX / 1000000ULL) {
                    audioUs = scheduledFrames * 1000000ULL / (uint64_t)rate;
                } else {
                    const uint64_t q = scheduledFrames / (uint64_t)rate;
                    const uint64_t r = scheduledFrames % (uint64_t)rate;
                    const uint64_t remUs = r * 1000000ULL / (uint64_t)rate;
                    audioUs = (q > (UINT64_MAX - remUs) / 1000000ULL)
                                  ? UINT64_MAX
                                  : (q * 1000000ULL + remUs);
                }
                const uint64_t deadlineUs = media_tx_deadline_us(t0Us, 1, audioUs);
                // Absolute wait, noBurst only: the legacy path keeps its lead/maxLead production
                // pacing and relies on the cap plus the bounded send loop below (the default flip
                // is T4's). waiting on a deadline in the past returns immediately, so a producer
                // that fell behind never sleeps its way deeper.
                if (noBurst) waitUntilUs(deadlineUs);
                // Lateness policy, named: MEDIA_TX_LATENESS_BUDGET_PACKETS periods past the deadline
                // (default 1, src/engine/media_tx.h:50; REQ-4 first sketched this under the name
                // kLatenessBudgetPackets and the spec adopted the header constant). The EAGAIN loop
                // is bounded by THIS packet's deadline + budget, not by "spin until it fits": past
                // that instant media_tx_write_packet discards the packet itself -- dropped_late++,
                // worst_lateness_us, the socket not touched -- and the loop moves on. The clock
                // advances with the slots; the stream follows the packet due at the current instant
                // instead of chasing one already past. stallLimit keeps its old job and only that
                // one: a socket that has accepted NOTHING for 2 s is dead, named as a FAIL.
                // Ordinary EAGAIN within the budget is pacing, not an error.
                size_t off = 0;
                int dropped = 0;
                for (;;) {
                    media_tx_result r = media_tx_write_packet(fd, pkt + off,
                                                              tx.pending ? tx.pending : toWrite - off,
                                                              deadlineUs, periodUs, nowUs(), &tx);
                    if (r == MEDIA_TX_ACCEPTED) break;
                    if (r == MEDIA_TX_SHORT) { // POSIX-allowed, never measured on this kernel: owe
                        off = toWrite - tx.pending;  // exactly tx.pending more bytes of this packet
                        continue;                    // and nothing else (the header refuses a length change)
                    }
                    if (r == MEDIA_TX_DROPPED_LATE) { dropped = 1; break; }
                    if (r == MEDIA_TX_EAGAIN) {
                        uint64_t nu = nowUs();
                        if ((double)(nu - lastAcceptUs) / 1e6 > stallLimit) {
                            fprintf(stderr, "FAIL: the media socket stopped accepting audio for %.0f ms\n",
                                    (double)(nu - lastAcceptUs) / 1000.0);
                            if (pcmf) fclose(pcmf);
                            return NO;
                        }
                        struct pollfd p = {fd, POLLOUT, 0};
                        // Timeout rule: the remaining budget in ms capped at the 100 ms tick,
                        // and 0 once the budget instant has passed -- a passed instant is retried
                        // immediately, so the drop is decided at deadline + budget plus wake
                        // jitter, never up to a full poll tick after the instant.
                        uint64_t budget = (uint64_t)MEDIA_TX_LATENESS_BUDGET_PACKETS * periodUs;
                        uint64_t limit = deadlineUs > UINT64_MAX - budget ? UINT64_MAX : deadlineUs + budget;
                        uint64_t remMs = nu < limit ? (limit - nu) / 1000ULL : 0;
                        int ms = remMs < 100ULL ? (int)remMs : 100;
                        poll(&p, 1, ms);
                        continue;
                    }
                    if (r == MEDIA_TX_CAP_MISMATCH) {
                        // A re-cap the socket clamped below one packet: the queue is unbounded again,
                        // the same state the first cap refuses to enter, so the run stops with the
                        // same named failure (no syscall failed -- errno is the header's ERANGE).
                        fprintf(stderr, "FAIL: tx cap not applied (re-cap read back short: %s)\n",
                                strerror(errno));
                        if (pcmf) fclose(pcmf);
                        return NO;
                    }
                    fprintf(stderr, "FAIL: write on the media socket: %s\n", strerror(errno));
                    if (pcmf) fclose(pcmf);
                    return NO;
                }
                if (!dropped) {
                    bytes += (long)toWrite;
                    blocksTotal += blocks; // emitted packets only: the summary describes packets the
                                           // queue actually took, same accounting basis as before T3
                    lastAcceptUs = nowUs();
                }
            }
            // 011-T3-END

            // The ledger, as it stands after T3 and the T4 default flip: every media byte on the
            // CLEAN path goes through media_tx_write_packet, so the header owns its counters -- recaps
            // and the splits they pair with, eagain, worst_stall_us, and the drop ledger
            // dropped_late / worst_lateness_us. A packet past deadline + MEDIA_TX_LATENESS_BUDGET_
            // PACKETS periods is discarded, counted, and the clock moves on -- this tool no longer
            // pursues. The legacy-burst path above does NOT reach this block (it raw-writes and
            // continues), so those header counters stay zero there by design; the fixed summary at
            // the end of the function is T4's REQ-5 report for both modes.
        }
        usleep(noBurst ? 500 : 1000);
    }
    if (pcmf) fclose(pcmf);
    double elapsed = now() - t0;
    // spec 011 T4 (REQ-5): one fixed summary line, every field present in both modes. A field the
    // selected mode cannot produce prints 0, never blanks. Legacy-burst runs the raw write() loop
    // (option A), so the header owns none of its bytes and the cap-owned ledger (splits, recaps,
    // dropped_late, worst_lateness) is 0 by construction there; clean-start reads all of it off
    // media_tx_counts, which media_tx_write_packet booked. pkt/s is the measured rate; the reference
    // real-time rate for the geometry prints on the next line, on the same screen, so the deficit
    // between the two is read off together.
    // 011-T4SUM-BEGIN: sed-extracted VERBATIM by the T4 summary harness so it prints THESE bytes,
    // not a copy. Names it needs from the caller: legacyBurst, noBurst, legacyPackets, legacyEagain,
    // legacyWorstStallUs, tx, firstLen, constLen, elapsed, bytes, blocksTotal, padEnvRun, pcmf,
    // split, rate, codec, link.
    uint64_t sPackets = legacyBurst ? legacyPackets : tx.packets;
    uint64_t sEagain  = legacyBurst ? legacyEagain  : tx.eagain;
    uint64_t sStallUs = legacyBurst ? legacyWorstStallUs : tx.worst_stall_us;
    uint64_t sSplits  = legacyBurst ? 0 : tx.splits;
    uint64_t sRecaps  = legacyBurst ? 0 : tx.recaps;
    uint64_t sDropped = legacyBurst ? 0 : tx.dropped_late;
    uint64_t sLateUs  = legacyBurst ? 0 : tx.worst_lateness_us;
    size_t sCapReq    = legacyBurst ? 0 : tx.cap_requested;
    size_t sCapEff    = legacyBurst ? 0 : tx.cap_effective;
    // packet=<n> is the length that governed the run: on the clean path the send cap (cap_effective,
    // the padded length when BTBRIDGE_PAD_TO_MTU raised toWrite); on the legacy path there is no cap,
    // so it names the first observed packet length. constant=yes|no is observed, not a vtable flag.
    size_t sPacket = sCapEff ? sCapEff : firstLen;
    printf("summary: mode=%s tx_cap_requested=%zu tx_cap_effective=%zu packet=%zu constant=%s "
           "packets=%llu pkt/s=%.1f splits=%llu recaps=%llu dropped_late=%llu worst_lateness_us=%llu "
           "eagain=%llu worst_stall_us=%llu%s\n",
           legacyBurst ? "legacy-burst" : "clean-start", sCapReq, sCapEff, sPacket,
           constLen ? "yes" : "no", (unsigned long long)sPackets,
           (double)sPackets / (elapsed > 0 ? elapsed : 1e-9),
           (unsigned long long)sSplits, (unsigned long long)sRecaps,
           (unsigned long long)sDropped, (unsigned long long)sLateUs,
           (unsigned long long)sEagain, (unsigned long long)sStallUs,
           link.interrupted ? " (headphones ended the stream)" : "");
    // Context the older logs carried (elapsed, bitrate), kept so a burst-vs-clean comparison reads the
    // same units; not part of the fixed REQ-5 field set on the line above.
    printf("run: %.2f s, %.0f kbps\n", elapsed, bytes * 8 / 1000.0 / (elapsed > 0 ? elapsed : 1e-9));
    // The knobs that shaped this run, named when active (they drove the earlier burst runs).
    if (padEnvRun) printf("BTBRIDGE_PAD_TO_MTU=%s: every packet padded up to that length\n", padEnvRun);
    if (pcmf) printf("TONE_PCM active\n");
    if (split) printf("TONE_SPLIT active\n");
    // The reference real-time rate for the geometry we just ran, derived from the same constants the
    // pacing used instead of a hard-coded figure: packets per second is the sample rate divided by the
    // average frames per packet (frames_per_call * blocks), with blocks the encode-call count of each
    // packet. LDAC varies with bitrate (its per-packet block count does), aptX classic is fixed --
    // for it this lands on 187.5 pkt/s at N=1 and 62.5 at N=3 (spec 003 D-B).
    double avgFramesPerPkt = sPackets > 0 ? (double)blocksTotal * codec->frames_per_call / (double)sPackets
                                          : (double)codec->frames_per_call;
    printf("real time at this geometry is ~%.1f pkt/s (avg %.0f frames/packet, %s)\n",
           rate / avgFramesPerPkt, avgFramesPerPkt, codec->name);
    // 011-T4SUM-END
    return !link.interrupted;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <aa:bb:cc:dd:ee:ff> [seconds] [rate] [quality 0-2] [codec ldac|aptx|<name>]\n", argv[0]);
            return 2;
        }
#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
        btbridge_register_extra_codecs();
#endif
        // spec 011 T4 (REQ-5, D-E): name the pacing mode on the program's FIRST line, before any other
        // output (including the aptx build line) and before any Bluetooth side effect, so every run
        // records which pacing produced its numbers. clean-start is now the default; BTBRIDGE_BURST=1
        // opts back into the pre-011 burst; BTBRIDGE_NO_BURST only earns a note -- it is the default,
        // so a forgotten gate can never silently change behaviour.
        if (getenv("BTBRIDGE_BURST") != NULL) {
            printf("pacing: legacy-burst (BTBRIDGE_BURST=1)\n");
        } else {
            printf("pacing: clean-start (default)\n");
            if (getenv("BTBRIDGE_NO_BURST") != NULL)
                printf("note: BTBRIDGE_NO_BURST is now the default; use BTBRIDGE_BURST=1 for the old pacing\n");
        }
        // Flush so the mode line is physically first even when stdout is a block-buffered pipe and a
        // later stderr write (the lookupAddress FAIL) would otherwise interleave ahead of it.
        fflush(stdout);
        double seconds = argc > 2 ? atof(argv[2]) : 5;
        int rate = argc > 3 ? atoi(argv[3]) : 48000;
        int quality = argc > 4 ? atoi(argv[4]) : 0;

        // Fifth argument selects the codec vtable; the default is LDAC so the tool behaves exactly as it
        // did before this argument existed (spec 003 REQ-5). Checked before any Bluetooth side effect so
        // an unsupported choice fails without taking over the headphones.
        const char *codecName = argc > 5 ? argv[5] : "ldac";
        const a2dp_codec_vtable *codec;
        if (strcmp(codecName, "ldac") == 0) {
            codec = &a2dp_codec_ldac;
        } else if (strcmp(codecName, "aptx") == 0) {
#ifdef BTBRIDGE_HAVE_APTX
            codec = &a2dp_codec_aptx;
            // Which build this binary is (spec 010 REQ-7, closing spec 003 BG-2): the packet geometry is
            // a compile-time knob pair, so a run's log has to name the H and N it actually used. Printed
            // before any Bluetooth side effect, and taken from the macros rather than the vtable so it
            // reports the build even if the vtable were later changed to disagree.
            printf("aptx build: H=%d N=%d max_packet=%d\n", (int)APTX_RTP_HEADER_BYTES,
                   (int)APTX_FRAMES_PER_PACKET, (int)APTX_RTP_MAX_PACKET);
            // aptX classic has no quality knob: it is fixed-rate at 384 kbps (spec 003 E3).
            printf("aptX classic is CBR 384 kbps; the quality argument is ignored\n");
#else
            // Explicit failure, never a silent fall back to LDAC (spec 003 D-C'). Names the missing tool
            // so the operator knows what to install rather than guessing why aptX is unavailable.
            fprintf(stderr, "FAIL: codec=aptx needs libavcodec, but this tone was built without it "
                            "(pkg-config libavcodec libavutil not found -- install ffmpeg)\n");
            return 1;
#endif
        } else {
            const a2dp_codec_vtable *ext = a2dp_codec_find_by_name(codecName);
            if (ext) {
                codec = ext;
            } else {
                fprintf(stderr, "usage: %s <aa:bb:cc:dd:ee:ff> [seconds] [rate] [quality 0-2] [codec ldac|aptx|<name>]\n", argv[0]);
                return 2;
            }
        }

        NSError *err;
        ClassicSession *s = [[ClassicSession alloc] initWithName:@"btbridge.tone" error:&err];
        NSUUID *dev = s ? [s lookupAddress:@(argv[1]) connected:NULL error:&err] : nil;
        if (!dev) {
            fprintf(stderr, "FAIL: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        // From here on the headphones may be ours, so every path ends with a handback.
        BOOL ok = NO;
        a2dp_codec *e = NULL;
        L2CAPChannel *sig = [s takeOverAVDTP:dev error:&err];
        A2DPLink *link = sig ? [[A2DPLink alloc] initWithDevice:dev signaling:sig] : nil;
        link.signalingOwner = s; // only used with BTBRIDGE_MEDIA_SAME_SESSION=1
        if (link && [link startWithCodec:codec atRate:rate error:&err]) {
            printf("streaming %s %d Hz, quality %d, media MTU %u\n", codec->name, rate, quality, link.mediaMTU);
            e = codec->create(rate, quality, link.mediaMTU);
            if (e) ok = playTone(link, codec, e, rate, seconds);
            else fprintf(stderr, "FAIL: couldn't set up the %s encoder\n", codec->name);
        } else {
            fprintf(stderr, "FAIL: %s\n", err.localizedDescription.UTF8String);
        }

        codec->destroy(e);
        [link stop]; // joins the signaling thread: after this the probe lines are final
        for (NSString *p in link.sinkProbe) printf("sink probe: %s\n", p.UTF8String);
        [s closeChannelTo:dev psm:kPSMAVDTP];
        link = nil;
        sig = nil;
        printf("%s\n", [s handBack:dev] ? "handed back to macOS" : "WARNING: macOS didn't report the headphones reconnected");
        return ok ? 0 : 1;
    }
}
