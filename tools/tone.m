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
#include "media_tx.h" // src/engine: send-queue cap + counters, used here for the cap (spec 011 REQ-1)

// The aptX adapter drags in <libavcodec/*>, so it is compiled only into a tone that linked FFmpeg
// (spec 003 plan D-C': a machine without pkg-config libavcodec still builds this tool, LDAC-only).
#ifdef BTBRIDGE_HAVE_APTX
#include "a2dp_codec_aptx.h"
#endif

// Largest frames_per_call any codec this tool can select consumes per encode(): LDAC 128
// (src/codec/ldac_rtp.h:21) and aptX classic 256 (src/codec/aptx_rtp.h:31). The PCM staging buffer is
// sized for the wider of the two so one array serves every codec without a per-codec literal.
#define TONE_MAX_FRAMES 256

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

// Streams the tone until `seconds` pass or the headphones end the stream, driving every codec through
// the vtable: encode() hands back one media packet per call (or 0 while a codec primes, or -1 to stop),
// and the write spacing comes from the codec's own geometry rather than from a byte of the packet we
// just built (spec 003 D-H).
//
// Two properties matter and neither was true before: the socket is non-blocking with a stall deadline,
// so a wedged sink becomes a named error instead of a hang; and audio is produced at real time but
// never dropped when a write is late -- we keep catching up (bounded by `maxLead`, so a long stall
// cannot turn into an unbounded backlog). The sink appears to need real-time pacing to decode, so
// bursting faster than real time is not an option.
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
    if (codec->frames_per_call > TONE_MAX_FRAMES) {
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
    // Measurement gate, off by default: HCI traces showed the 300 ms startup burst mashing the
    // first ~45 media SDUs together in bluetoothd's SOCK_STREAM buffer right after AVDTP START.
    // BTBRIDGE_NO_BURST=1 starts with a 1-packet lead and paces every write so each SDU leaves alone.
    const int noBurst = getenv("BTBRIDGE_NO_BURST") != NULL;
    const double lead = noBurst ? 0.016 : 0.300;      // keep this much audio ahead of real time
    const double maxLead = noBurst ? 0.064 : 1.000;   // never buffer more than this; beyond it we are only late
    const double stallLimit = 2.0;  // seconds without progress before we call it a stall
    double minNextWrite = 0;

    // Does this codec report a per-packet frame count in the packet, or is the span a fixed constant?
    // LDAC writes one at pkt[12] (src/codec/ldac_rtp.c:90); aptX classic has no payload header and no
    // count octet (the APTX_PAYLOAD_HEADER_BYTES block of src/codec/aptx_rtp.h), so octet 12 of an aptX
    // packet is audio -- reading it would make the pace depend on frame content, which is the E23
    // defect D-H exists to prevent. The flag only exists where the aptX adapter was compiled in;
    // without FFmpeg the only codec is LDAC.
#ifdef BTBRIDGE_HAVE_APTX
    int isAptx = (codec == &a2dp_codec_aptx);
#endif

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
    long framesSent = 0, packets = 0, bytes = 0, eagains = 0;
    long blocksTotal = 0;  // sum of the per-packet frame-block count, for the geometry-derived summary
    uint32_t ditherState = 0;
    double worstStall = 0, t0 = now();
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
            int n = codec->encode(e, pcm, pkt, sizeof pkt);
            if (n < 0) { fprintf(stderr, "FAIL: %s encoder error\n", codec->name); return NO; }
            if (n == 0) continue;  // still buffering (aptX primes for its first frames): not an error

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

            if (tx.cap_requested == 0) {
                // First packet, empty queue: the one place where the read-back means what it says. A
                // socket that will not come back at exactly the length we are about to write is a
                // queue we cannot bound, so this run stops here rather than streaming into it.
                if (media_tx_cap_apply(fd, toWrite, &tx.cap_requested, &tx.cap_effective) != 0) {
                    fprintf(stderr, "FAIL: could not cap the media socket at %zu bytes: %s\n",
                            toWrite, strerror(errno));
                    return NO;
                }
                printf("tx cap: requested %zu, effective %zu, packet %zu\n",
                       tx.cap_requested, tx.cap_effective, toWrite);
                if (tx.cap_effective != toWrite) {
                    fprintf(stderr, "FAIL: tx cap not applied (effective %zu != %zu)\n",
                            tx.cap_effective, toWrite);
                    return NO;
                }
            } else if (tx.cap_effective != toWrite) {
                // The written length moved after the cap went on (a codec whose packet size varies, or
                // a BTBRIDGE_PAD_TO_MTU value under a packet that changed length). Re-apply before the
                // write, because the standing cap describes the old length only.
                //
                // Deliberately not the same test as the first cap: by now the queue may still hold the
                // previous packet, and a setsockopt on this kernel reserves space on top of what is
                // queued, so the read-back comes back queued+asked (measured: 673 in flight, ask 700,
                // read 1373). Only a shortfall can mean a clamp, and the value we keep is the confirmed
                // length rather than the inflated reading -- keeping the reading would make every later
                // packet look like another length change and re-cap forever.
                size_t req = 0, eff = 0;
                if (media_tx_cap_apply(fd, toWrite, &req, &eff) != 0) {
                    fprintf(stderr, "FAIL: could not re-cap the media socket at %zu bytes: %s\n",
                            toWrite, strerror(errno));
                    return NO;
                }
                if (eff < toWrite) {
                    fprintf(stderr, "FAIL: tx cap not applied (effective %zu != %zu)\n", eff, toWrite);
                    return NO;
                }
                tx.cap_requested = req;
                tx.cap_effective = toWrite;
                // Paired exactly as src/engine/media_tx.h pairs them: the one packet that crossed the
                // change is not trustworthy even though all of it went out in one syscall, so a re-cap
                // adds one to both counters and `splits - recaps` stays the only real division signal.
                tx.recaps++;
                tx.splits++;
            }

            if (noBurst && minNextWrite > 0) {
                double waitSec = minNextWrite - now();
                if (waitSec > 0) usleep((useconds_t)(waitSec * 1e6));
            }
            size_t off = 0;
            double stallStart = now();
            while (off < toWrite) {
                ssize_t w = write(fd, pkt + off, toWrite - off);
                if (w > 0) { off += (size_t)w; continue; }
                if (w < 0 && errno == EINTR) continue;
                if (w < 0 && errno == EAGAIN) {
                    eagains++;
                    struct pollfd p = {fd, POLLOUT, 0};
                    poll(&p, 1, 100);
                    double waited = now() - stallStart;
                    if (waited > worstStall) worstStall = waited;
                    if (waited > stallLimit) {
                        fprintf(stderr, "FAIL: the media socket stopped accepting audio for %.0f ms\n", waited * 1000);
                        return NO;
                    }
                    continue;
                }
                fprintf(stderr, "FAIL: write on the media socket: %s\n", strerror(errno));
                return NO;
            }
            packets++;
            bytes += (long)toWrite;

            // Frames this packet carries, in units of one encode() call's worth. LDAC reads its own
            // frame-count octet; aptX uses the fixed APTX_FRAMES_PER_PACKET the packetiser was built
            // with, so the spacing never depends on payload content (spec 003 D-H, E23).
            int blocks;
#ifdef BTBRIDGE_HAVE_APTX
            blocks = isAptx ? APTX_FRAMES_PER_PACKET : (pkt[12] & 0x0f);
#else
            blocks = pkt[12] & 0x0f;
#endif
            if (blocks < 1) blocks = 1;
            blocksTotal += blocks;

            // (The drain loop that used to sit here is gone: it polled this socket's queued-byte count,
            // which reports 0 on a stream socketpair no matter how much is queued, so it waited for
            // nothing. The one-packet send cap applied above is what keeps a second packet out of the
            // queue, and it needs no polling. The ledger, stated as it actually stands: the write
            // above is a plain write(), not media_tx_write_packet, so the only header counters this
            // file moves today are the re-cap's tx.recaps/tx.splits pair; dropped late and worst
            // lateness never move here, because this tool pursues through maxLead instead of
            // discarding. That pair is recorded but not printed yet -- spec 011 gives the printing to
            // the task that rewrites the summary -- and the header's full account arrives when the
            // send goes through media_tx_write_packet.)
            if (noBurst) {
                minNextWrite = now() + 0.85 * ((double)blocks * codec->frames_per_call / rate);
            }
        }
        usleep(noBurst ? 500 : 1000);
    }
    if (pcmf) fclose(pcmf);
    double elapsed = now() - t0;
    printf("sent %ld packets in %.2f s, %.1f pkt/s, %.0f kbps (EAGAIN %ld, worst stall %.0f ms)%s\n",
           packets, elapsed, packets / elapsed, bytes * 8 / 1000.0 / elapsed, eagains, worstStall * 1000,
           link.interrupted ? " (headphones ended the stream)" : "");
    // spec 011 REQ-1: report the length that governed the send cap, which is the bytes written
    // (toWrite) rather than the codec's raw encode() return. BTBRIDGE_PAD_TO_MTU (lines 224-231)
    // raises toWrite above the codec length; media_tx_cap_apply was called with that padded value,
    // so cap_effective names the padded length. Omit the line when no packet was sent: the cap was
    // never established, and a zero-byte "cap" would be a claim the socket never made.
    if (tx.cap_effective > 0) printf("packet=%zu\n", tx.cap_effective);
    // The reference real-time rate for the geometry we just ran, derived from the same constants the
    // pacing used instead of a hard-coded figure: packets per second is the sample rate divided by the
    // average frames per packet (frames_per_call * blocks). LDAC varies with bitrate (its octet moves),
    // aptX classic is fixed -- for it this lands on 187.5 pkt/s at N=1 and 62.5 at N=3 (spec 003 D-B).
    double avgFramesPerPkt = packets > 0 ? (double)blocksTotal * codec->frames_per_call / packets
                                         : (double)codec->frames_per_call;
    printf("real time at this geometry is ~%.1f pkt/s (avg %.0f frames/packet, %s)\n",
           rate / avgFramesPerPkt, avgFramesPerPkt, codec->name);
    if (split) printf("TONE_SPLIT: 440 Hz in the left channel, 880 Hz in the right\n");
    return !link.interrupted;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <aa:bb:cc:dd:ee:ff> [seconds] [rate] [quality 0-2] [codec ldac|aptx]\n", argv[0]);
            return 2;
        }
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
            fprintf(stderr, "usage: %s <aa:bb:cc:dd:ee:ff> [seconds] [rate] [quality 0-2] [codec ldac|aptx]\n", argv[0]);
            return 2;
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
