// SPDX-License-Identifier: GPL-3.0-only
// tone: take over the headphones, play a 440 Hz sine over LDAC, then hand them back.
// A minimal end-to-end check of the Bluetooth side without system audio capture.
//
//   tone <aa:bb:cc:dd:ee:ff> [seconds=5] [rate=48000] [quality 0=HQ 1=SQ 2=MQ]

#import <Foundation/Foundation.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#import "A2DPLink.h"
#import "ClassicSession.h"
#include "ldac_rtp.h"

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

// Streams the tone until `seconds` pass or the headphones end the stream.
//
// Two properties matter and neither was true before: the socket is non-blocking with a stall
// deadline, so a wedged sink becomes a named error instead of a hang; and audio is produced at
// real time but never dropped when a write is late -- we keep catching up (bounded by `maxLead`,
// so a long stall cannot turn into an unbounded backlog). The sink appears to need real-time
// pacing to decode, so bursting faster than real time is not an option.
static BOOL playTone(A2DPLink *link, ldac_rtp *enc, int rate, double seconds) {
    float pcm[LDAC_RTP_FRAMES * 2];
    // Bigger than LDAC_RTP_MAX_PACKET on purpose: BTBRIDGE_PAD_TO_MTU can pad a packet up to the
    // channel's outMTU (895 measured), which libldac's own 679 cap never reaches on its own.
    uint8_t pkt[1024];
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
    long framesSent = 0, packets = 0, bytes = 0, eagains = 0, drainedLate = 0;
    double worstStall = 0, drainWait = 0, t0 = now();
    while (now() - t0 < seconds && !link.interrupted) {
        double due = (now() - t0 + lead) * rate;
        if (framesSent > (now() - t0 + maxLead) * rate) { // too far behind to catch up: drop the gap
            framesSent = (long)((now() - t0 + maxLead) * rate);
        }
        while (framesSent < due) {
            if (pcmf) {
                // One block of real audio, looping at end of file so a run longer than the clip still
                // shows whether the sink keeps playing rather than starting and going quiet.
                size_t want = (size_t)LDAC_RTP_FRAMES * 2, got = fread(pcm, sizeof *pcm, want, pcmf);
                if (got < want) {
                    rewind(pcmf);
                    got += fread(pcm + got, sizeof *pcm, want - got, pcmf);
                }
                while (got < want) pcm[got++] = 0.f; // a clip shorter than one block: pad silence
            } else {
                for (int i = 0; i < LDAC_RTP_FRAMES; i++) {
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
            framesSent += LDAC_RTP_FRAMES;
            int n = ldac_rtp_encode(enc, pcm, pkt);
            if (n < 0) { fprintf(stderr, "FAIL: LDAC encoder error\n"); return NO; }
            if (n == 0) continue;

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

            // One media packet per L2CAP SDU: wait for bluetoothd to drain the send queue before
            // the next write. Two RTP packets in the queue at once get re-cut into a single SDU,
            // and a sink that expects one packet per SDU loses frame sync (plays, then gives up).
            // SO_NWRITE (Apple) reports the bytes still sitting in this socket's send buffer.
            double drainStart = now();
            for (;;) {
                int queued = -1;
                socklen_t qlen = sizeof queued;
                if (getsockopt(fd, SOL_SOCKET, SO_NWRITE, &queued, &qlen) != 0) break;
                if (queued <= 0) break;
                if (now() - drainStart > 0.200) { drainedLate++; break; }
                usleep(500);
            }
            drainWait += now() - drainStart;
            if (noBurst) {
                int nf = pkt[12] & 0x0f;
                if (nf < 1) nf = 1;
                minNextWrite = now() + 0.85 * ((double)nf * LDAC_RTP_FRAMES / rate);
            }
        }
        usleep(noBurst ? 500 : 1000);
    }
    if (pcmf) fclose(pcmf);
    double elapsed = now() - t0;
    printf("sent %ld packets in %.2f s, %.1f pkt/s, %.0f kbps (EAGAIN %ld, worst stall %.0f ms)%s\n",
           packets, elapsed, packets / elapsed, bytes * 8 / 1000.0 / elapsed, eagains, worstStall * 1000,
           link.interrupted ? " (headphones ended the stream)" : "");
    printf("drained between packets: %.2f s total, %ld times we gave up waiting (200 ms)\n", drainWait, drainedLate);
    printf("real time at this geometry is ~62.5 pkt/s at MQ (187.5 applies to HQ)\n");
    if (split) printf("TONE_SPLIT: 440 Hz in the left channel, 880 Hz in the right\n");
    return !link.interrupted;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <aa:bb:cc:dd:ee:ff> [seconds] [rate] [quality 0-2]\n", argv[0]);
            return 2;
        }
        double seconds = argc > 2 ? atof(argv[2]) : 5;
        int rate = argc > 3 ? atoi(argv[3]) : 48000;
        int quality = argc > 4 ? atoi(argv[4]) : 0;

        NSError *err;
        ClassicSession *s = [[ClassicSession alloc] initWithName:@"btbridge.tone" error:&err];
        NSUUID *dev = s ? [s lookupAddress:@(argv[1]) connected:NULL error:&err] : nil;
        if (!dev) {
            fprintf(stderr, "FAIL: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }

        // From here on the headphones may be ours, so every path ends with a handback.
        BOOL ok = NO;
        ldac_rtp *enc = NULL;
        L2CAPChannel *sig = [s takeOverAVDTP:dev error:&err];
        A2DPLink *link = sig ? [[A2DPLink alloc] initWithDevice:dev signaling:sig] : nil;
        link.signalingOwner = s; // only used with BTBRIDGE_MEDIA_SAME_SESSION=1
        if (link && [link startLDACAtRate:rate error:&err]) {
            printf("streaming LDAC %d Hz, quality %d, media MTU %u\n", rate, quality, link.mediaMTU);
            enc = ldac_rtp_create(rate, quality, link.mediaMTU);
            if (enc) ok = playTone(link, enc, rate, seconds);
            else fprintf(stderr, "FAIL: couldn't set up the LDAC encoder\n");
        } else {
            fprintf(stderr, "FAIL: %s\n", err.localizedDescription.UTF8String);
        }

        ldac_rtp_free(enc);
        [link stop]; // joins the signaling thread: after this the probe lines are final
        for (NSString *p in link.sinkProbe) printf("sink probe: %s\n", p.UTF8String);
        [s closeChannelTo:dev psm:kPSMAVDTP];
        link = nil;
        sig = nil;
        printf("%s\n", [s handBack:dev] ? "handed back to macOS" : "WARNING: macOS didn't report the headphones reconnected");
        return ok ? 0 : 1;
    }
}
