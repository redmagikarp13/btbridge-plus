// SPDX-License-Identifier: GPL-3.0-only
// BridgeEngine: system audio -> a codec chosen by the caller -> headphones, start to finish.

#import <Foundation/Foundation.h>

// The codec contract. The engine is codec-agnostic (spec 010 REQ-2): it carries a vtable pointer
// and reads geometry from it once at start, never inside the pacing loop.
#import "a2dp_codec.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, BridgeState) {
    BridgeStateIdle,
    BridgeStateConnecting,
    BridgeStateStreaming,
    BridgeStateStopping,
};

typedef struct {
    uint64_t packets;
    uint64_t bytes;
    uint64_t droppedLate;
    uint64_t eagain;
    uint64_t splits;
    int abrBitrateKbps;
} BridgeTxCounters;

@interface BridgeEngine : NSObject

// Delivered on the main queue. message is a short human-readable status or error.
// Every failure leaves the engine Idle with the headphones handed back to macOS.
@property(nonatomic, copy, nullable) void (^onStateChange)(BridgeState state, NSString *message);
// Delivered on the main queue whenever a codec scan (start negotiation or explicit probe)
// discovers one or more audio sink codec identity keys for an address.
@property(nonatomic, copy, nullable) void (^onDiscoveredCodecs)(NSString *address, NSArray<NSString *> *codecKeys);
@property(atomic, readonly) BridgeState state;

#define BRIDGE_QUALITY_AUTO 3
#define BRIDGE_QUALITY_EXP_798 4
#define BRIDGE_QUALITY_AUTO_CAP_660 5

// Streams through the codec `codec` describes (spec 010 REQ-2/REQ-4). quality is that codec's own
// opaque knob (LDAC: 0 = HQ 990 kbps, 1 = SQ 660, 2 = MQ 330, 3 = Adaptive (Auto), 4 = Experimental
// 798 kbps, 5 = Auto (<= 660 kbps); aptX classic: fixed rate, ignored by its adapter). sampleRate: 44100, 48000, 88200 or
// 96000 subject to what the codec and sink support; the Mac's built-in output is switched to it
// while streaming and restored afterwards.
// `codec` must outlive the session (a static vtable such as &a2dp_codec_ldac).
// Same as startWithAddress:codec:quality:sampleRate:, with an ordered list of fallback vtable
// pointers (boxed via NSValue valueWithPointer:) tried on the same signaling session only when
// the sink's discovered endpoint list omits `codec`.
- (void)startWithAddress:(NSString *)address
                   codec:(const a2dp_codec_vtable *)codec
          fallbackCodecs:(nullable NSArray<NSValue *> *)fallbackCodecs
                 quality:(int)quality
              sampleRate:(int)sampleRate;

- (void)startWithAddress:(NSString *)address codec:(const a2dp_codec_vtable *)codec
                 quality:(int)quality sampleRate:(int)sampleRate;

// Temporarily claims AVDTP signaling (without AVCTP) to enumerate the sink's audio codec
// identity keys, then hands the device back to macOS. Delivers completion on the main queue.
- (void)probeCodecsForAddress:(NSString *)address
                   completion:(void (^)(NSArray<NSString *> * _Nullable keys, BOOL handedBack,
                                        NSError * _Nullable error))completion;

// Convenience wrapper: start with the LDAC adapter (&a2dp_codec_ldac). The public API the fork
// shipped before the codec vtable existed, kept working unchanged as the default codec.
// quality: 0 = HQ (990 kbps), 1 = SQ (660), 2 = MQ (330), 3 = Adaptive (Auto), 4 = Experimental 798 kbps.
// 5 = Auto (<= 660 kbps).
// sampleRate: 44100, 48000, 88200 or 96000. The Mac's built-in output is switched
// to this rate while streaming (capture is clocked by it) and restored afterwards.
- (void)startWithAddress:(NSString *)address quality:(int)quality sampleRate:(int)sampleRate;
- (void)stop;

// If the previous run crashed or was killed while streaming, hands the headphones
// back to macOS and restores the speakers' sample rate. Call once at launch.
- (void)recoverFromPreviousRun;

// Blocks until the engine is idle again (for clean shutdown on quit).
- (void)stopAndWait;

// One-line throughput / level summary for diagnostics. Call from the main thread.
- (NSString *)statistics;

// Side-effect-free snapshot of local Mac->BT TX counters (pure atomic_load; does not touch -statistics state).
- (BridgeTxCounters)txCounters;

@end

NS_ASSUME_NONNULL_END
