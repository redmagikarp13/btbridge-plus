// SPDX-License-Identifier: GPL-3.0-only
//
// burst: how fast will the media socket accept bytes, with no pacing at all?
//
// tone paces itself to real time, so its throughput says nothing about the pipe: it reports
// whatever the pacing loop managed. This probe writes as fast as the socket accepts and counts
// what it got, which separates "the pipe is narrow" from "the sink or the air is the limit".
//
// It also carries the deadline tone lacks: the fd is non-blocking, and if the socket stops
// accepting for more than --stall milliseconds the run aborts with a named error and hands the
// headphones back. Nothing here may wedge.
//
//   burst <aa:bb:cc:dd:ee:ff> [seconds=8] [rate=48000] [quality 0-2] [batch=1]
//
// batch > 1 writes several RTP packets per write() call. That is only a throughput probe: the
// transport re-cuts the byte stream into L2CAP SDUs, so merged RTP packets may be corrupted and
// this must not become a shipping option without checking what the sink tolerates.

#import <Foundation/Foundation.h>

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>

#import "A2DPLink.h"
#import "ClassicSession.h"
#include "ldac_rtp.h"

#define BURST_MAX_BATCH 8

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static BOOL burst(A2DPLink *link, ldac_rtp *enc, int rate, double seconds, int batch, double stallLimit) {
    float pcm[LDAC_RTP_FRAMES * 2];
    uint8_t pkt[LDAC_RTP_MAX_PACKET];
    static uint8_t buf[BURST_MAX_BATCH * LDAC_RTP_MAX_PACKET];

    int fd = link.mediaFd;
    if (fd < 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        fprintf(stderr, "FAIL: could not make the media socket non-blocking\n");
        return NO;
    }

    double phase = 0, step = 2 * M_PI * 440 / rate;
    long packets = 0, bytes = 0, eagains = 0, writes = 0;
    double blocked = 0, worstStall = 0;
    size_t fill = 0;
    int pending = 0;
    double t0 = now();

    while (now() - t0 < seconds && !link.interrupted) {
        for (int i = 0; i < LDAC_RTP_FRAMES; i++) {
            float v = 0.2f * (float)sin(phase);
            phase += step;
            pcm[2 * i] = pcm[2 * i + 1] = v;
        }
        int n = ldac_rtp_encode(enc, pcm, pkt);
        if (n < 0) { fprintf(stderr, "FAIL: LDAC encoder error\n"); return NO; }
        if (n == 0) continue;
        if (fill + (size_t)n > sizeof buf) { fprintf(stderr, "FAIL: batch buffer overflow\n"); return NO; }
        memcpy(buf + fill, pkt, (size_t)n);
        fill += (size_t)n;
        pending++;
        packets++;
        if (pending < batch) continue;

        // One write for the whole batch, with a deadline: poll until writable or give up.
        size_t off = 0;
        double stallStart = now();
        while (off < fill) {
            ssize_t w = write(fd, buf + off, fill - off);
            if (w > 0) { off += (size_t)w; continue; }
            if (w < 0 && errno == EAGAIN) {
                eagains++;
                struct pollfd p = {fd, POLLOUT, 0};
                int pr = poll(&p, 1, 100);
                double waited = now() - stallStart;
                if (waited > worstStall) worstStall = waited;
                if (waited > stallLimit) {
                    blocked += waited;
                    fprintf(stderr,
                            "FAIL: the media socket stopped accepting audio for %.0f ms "
                            "(wrote %ld packets, %.0f kbps before that)\n",
                            waited * 1000, packets, bytes * 8 / 1000.0 / (now() - t0));
                    return NO;
                }
                if (pr < 0 && errno != EINTR) { fprintf(stderr, "FAIL: poll on the media socket: %s\n", strerror(errno)); return NO; }
                continue;
            }
            if (w < 0 && errno == EINTR) continue;
            fprintf(stderr, "FAIL: write on the media socket: %s\n", strerror(errno));
            return NO;
        }
        blocked += now() - stallStart;
        writes++;
        bytes += (long)fill;
        fill = 0;
        pending = 0;
    }

    double elapsed = now() - t0;
    printf("burst: %ld packets in %ld writes over %.2f s\n", packets, writes, elapsed);
    printf("       %.1f pkt/s, %.0f kbps, %ld bytes\n", packets / elapsed, bytes * 8 / 1000.0 / elapsed, bytes);
    printf("       EAGAIN %ld times, blocked %.2f s total, worst stall %.0f ms\n", eagains, blocked, worstStall * 1000);
    printf("       real time at this geometry needs ~187.5 pkt/s (48 kHz, 2 frames per packet)\n");
    return !link.interrupted;
}

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (argc < 2) {
            fprintf(stderr, "usage: %s <aa:bb:cc:dd:ee:ff> [seconds=8] [rate=48000] [quality 0-2] [batch=1]\n", argv[0]);
            return 2;
        }
        double seconds = argc > 2 ? atof(argv[2]) : 8;
        int rate = argc > 3 ? atoi(argv[3]) : 48000;
        int quality = argc > 4 ? atoi(argv[4]) : 2;
        int batch = argc > 5 ? atoi(argv[5]) : 1;
        if (batch < 1) batch = 1;
        if (batch > BURST_MAX_BATCH) batch = BURST_MAX_BATCH;
        double stallLimit = 1.0; // seconds without progress before we call it a stall and bail out

        NSError *err;
        ClassicSession *s = [[ClassicSession alloc] initWithName:@"btbridge.burst" error:&err];
        NSUUID *dev = s ? [s lookupAddress:@(argv[1]) connected:NULL error:&err] : nil;
        if (!dev) { fprintf(stderr, "FAIL: %s\n", err.localizedDescription.UTF8String); return 1; }

        BOOL ok = NO;
        ldac_rtp *enc = NULL;
        L2CAPChannel *sig = [s takeOverAVDTP:dev error:&err];
        A2DPLink *link = sig ? [[A2DPLink alloc] initWithDevice:dev signaling:sig] : nil;
        if (link && [link startLDACAtRate:rate error:&err]) {
            printf("streaming LDAC %d Hz, quality %d, media MTU %u, batch %d, %.0f s, stall limit %.0f ms\n",
                   rate, quality, link.mediaMTU, batch, seconds, stallLimit * 1000);
            enc = ldac_rtp_create(rate, quality, link.mediaMTU);
            if (enc) ok = burst(link, enc, rate, seconds, batch, stallLimit);
            else fprintf(stderr, "FAIL: couldn't set up the LDAC encoder\n");
        } else {
            fprintf(stderr, "FAIL: %s\n", err.localizedDescription.UTF8String);
        }

        ldac_rtp_free(enc);
        [link stop];
        [s closeChannelTo:dev psm:kPSMAVDTP];
        link = nil;
        sig = nil;
        printf("%s\n", [s handBack:dev] ? "handed back to macOS" : "WARNING: macOS didn't report the headphones reconnected");
        return ok ? 0 : 1;
    }
}
