// SPDX-License-Identifier: GPL-3.0-only
#import "BridgeEngine.h"

#include <mach/mach_time.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <unistd.h>

#import <IOBluetooth/IOBluetooth.h>

#import "A2DPLink.h"
#import "AudioDevices.h"
#import "ClassicSession.h"
#import "SystemAudioTap.h"
#include "avrcp.h"
#include "engine_pacing.h" // codec-agnostic inter-write spacing (spec 010 REQ-3 / plan D-D)
#include "ldac_abr.h"
#include "media_tx.h"
#include "pcm_ring.h"

static NSString *const kQualityNames[] = {
    @"HQ 990 kbps", @"SQ 660 kbps", @"MQ 330 kbps", @"Auto", @"Exp 798 kbps",
};

// Written before the engine changes anything and cleared after a clean teardown. If
// it's still there at launch, the last run crashed or was killed mid-stream.
static NSString *const kRecoveryKey = @"pendingRecovery";

// Audio queued beyond this is skipped so latency can't grow without bound.
static const double kMaxQueuedSeconds = 0.25;
// Captured audio plays this far behind capture, absorbing callback jitter.
static const double kJitterSeconds = 0.030;
// If sending stalls for longer than this, resume from "now" instead of bursting.
static const double kMaxCatchUpSeconds = 0.050;
// Peak TPDF dither amplitude (~-90.5 dBFS peak, ~-98 dBFS RMS) injected only on
// digital silence so sinks do not stall on hundreds of byte-identical zero frames (any codec).
static const float kSilenceDitherAmplitude = 3.0e-5f;
// Ignore CoreAudio listener bounce for this window around a headset-initiated write.
static const uint64_t kAVRCPEchoSuppressMs = 150;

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

static NSError *engineError(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);
static NSError *engineError(NSString *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
    va_end(ap);
    return [NSError errorWithDomain:@"BridgeEngine" code:1 userInfo:@{NSLocalizedDescriptionKey : msg}];
}

static BOOL isBluetoothAddress(NSString *address) {
    static NSRegularExpression *re;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        re = [NSRegularExpression regularExpressionWithPattern:@"^[0-9A-Fa-f]{2}([:-][0-9A-Fa-f]{2}){5}$" options:0 error:NULL];
    });
    return address && [re numberOfMatchesInString:address options:0 range:NSMakeRange(0, address.length)] == 1;
}

static NSString *codecKeyString(const a2dp_codec_vtable *vt) {
    if (!vt) return nil;
    char buf[A2DP_CODEC_IDENTITY_KEY_CAP];
    if (!a2dp_codec_identity_key(vt->codec_type, vt->vendor_id, vt->vendor_codec_id, buf, sizeof buf)) {
        return nil;
    }
    return @(buf);
}

static void resolveQualityForCodec(const a2dp_codec_vtable *codec, int requested,
                                   int *outQuality, BOOL *outAuto, BOOL *outCapBelowHQ) {
    if (outCapBelowHQ) *outCapBelowHQ = NO;
    if (codec != &a2dp_codec_ldac && codec->step_quality != NULL) {
        // External auto-ABR codecs do not use LDAC's tier index (0/1/2/4).
        *outAuto = YES;
        *outQuality = BRIDGE_QUALITY_AUTO;
    } else if (requested == BRIDGE_QUALITY_AUTO && codec->step_quality != NULL) {
        *outAuto = YES;
        *outQuality = 1; // SQ initial tier
    } else if (requested == BRIDGE_QUALITY_AUTO_CAP_660 && codec == &a2dp_codec_ldac &&
               codec->step_quality != NULL) {
        *outAuto = YES;
        *outQuality = 1; // SQ initial tier
        if (outCapBelowHQ) *outCapBelowHQ = YES;
    } else if (requested == BRIDGE_QUALITY_EXP_798 && codec->step_quality != NULL) {
        *outAuto = NO;
        *outQuality = BRIDGE_QUALITY_EXP_798;
    } else {
        *outAuto = NO;
        *outQuality = (requested >= 0 && requested <= 2) ? requested : 0;
    }
}

@interface BridgeEngine ()
@property(atomic, readwrite) BridgeState state;
@end

@implementation BridgeEngine {
    dispatch_queue_t _work;
    dispatch_queue_t _volumeQueue;
    ClassicSession *_session;
    NSUUID *_device;
    L2CAPChannel *_signaling;
    L2CAPChannel *_avctp;
    A2DPLink *_link;
    SystemAudioTap *_muteTap; // silences the speakers while the headphones change hands
    SystemAudioTap *_tap;     // the capture tap, created once the speakers are the output
    // Codec-agnostic engine (spec 010 REQ-2). _codec is the caller's static vtable; the geometry
    // it describes is read once at start into _framesPerCall/_maxPacket and cached, and the
    // buffers are allocated from those numbers so the pacing loop reads no vtable field and
    // allocates nothing.
    const a2dp_codec_vtable *_codec;
    NSArray<NSValue *> *_fallbackCodecs;
    NSString *_usedFallbackFrom;
    a2dp_codec *_encoder;
    int _framesPerCall; // PCM samples per channel one encode() call consumes (LDAC: 128)
    int _maxPacket;     // bytes encode() can produce; sizes _pkt
    float *_pcm;        // 2 * _framesPerCall interleaved stereo floats, allocated at start
    uint8_t *_pkt;      // _maxPacket bytes, allocated at start
    pcm_ring _ring;
    pthread_t _encoderThread;
    BOOL _encoderRunning;
    atomic_bool _stopEncoder;
    id<NSObject> _activity;
    int _rate;
    int _quality;
    BOOL _autoQuality;
    BOOL _abrCapBelowHQ;
    dispatch_source_t _abrTimer;
    int _lastReportedAbrKbps;
    atomic_bool _abrActive;
    _Atomic int _abrBitrateKbps;
    _Atomic uint64_t _abrUpgrades;
    _Atomic uint64_t _abrDowngrades;
    _Atomic uint32_t _abrBackoff;
    _Atomic uint32_t _abrStepFailures;
    AudioDeviceID _builtInDevice;
    double _originalBuiltInRate; // restored on teardown
    float _originalBuiltInVolume;
    BOOL _hasOriginalBuiltInVolume;
    BOOL _originalBuiltInMute;
    BOOL _hasOriginalBuiltInMute;
    NSString *_address;

    // AVRCP absolute volume control (runs on _avrcpThread + _volumeQueue, guarded by _avrcpLock).
    avrcp_channel _avrcpCh;
    avrcp_vol_guard _volGuard;
    pthread_mutex_t _avrcpLock;
    pthread_t _avrcpThread;
    BOOL _avrcpRunning;
    atomic_bool _stopAvrcp;
    int _avrcpWakePipe[2];
    id _volumeListenerToken;
    BOOL _pendingMacSync;
    uint8_t _pendingMacVol;
    uint8_t _suppressPreVol;
    uint8_t _suppressPostVol;
    uint64_t _suppressUntilMs;
    atomic_bool _avrcpActive;
    _Atomic int _avrcpVol;
    _Atomic int _avrcpOffCode;
    _Atomic int64_t _avrcpOffDetail;

    // Statistics (written by the encoder thread, read for display).
    _Atomic uint64_t _packets;
    _Atomic uint64_t _bytes;
    _Atomic uint64_t _skipped;
    _Atomic uint64_t _underruns;
    _Atomic uint32_t _peakBits; // float bit pattern of the peak sample since last read
    NSDate *_started;
    // Per-interval counters, reset by -statistics.
    _Atomic uint64_t _callbacks;
    _Atomic uint64_t _capturedFrames;
    _Atomic uint64_t _maxCallbackGapUs;
    _Atomic uint64_t _maxWriteUs;
    _Atomic uint64_t _lastCallbackTicks;
    uint64_t _lastPackets;
    NSDate *_lastStats;
    // Queue and pacing telemetry published from media_tx_counts.
    _Atomic uint64_t _txCapRequested;
    _Atomic uint64_t _txCapEffective;
    _Atomic uint64_t _txPacketBytes;
    _Atomic uint64_t _droppedLate;
    _Atomic uint64_t _worstLatenessUs;
    _Atomic uint64_t _eagain;
    _Atomic uint64_t _worstStallUs;
    _Atomic uint64_t _splits;
    _Atomic uint64_t _recaps;
}

- (instancetype)init {
    if ((self = [super init])) {
        _work = dispatch_queue_create("btbridge.engine", NULL);
        _volumeQueue = dispatch_queue_create("btbridge.volume", NULL);
        pthread_mutex_init(&_avrcpLock, NULL);
        _avrcpWakePipe[0] = -1;
        _avrcpWakePipe[1] = -1;
        _builtInDevice = kAudioObjectUnknown;
        atomic_store(&_avrcpActive, false);
        atomic_store(&_avrcpVol, 0);
        atomic_store(&_avrcpOffCode, AVRCP_OFF_IDLE);
        atomic_store(&_avrcpOffDetail, 0);
        atomic_store(&_abrActive, false);
        atomic_store(&_abrBitrateKbps, 0);
        atomic_store(&_abrUpgrades, 0);
        atomic_store(&_abrDowngrades, 0);
        atomic_store(&_abrBackoff, 0);
        atomic_store(&_abrStepFailures, 0);
    }
    return self;
}

// Runs on _work.
- (void)report:(BridgeState)state message:(NSString *)message {
    self.state = state;
    NSLog(@"btbridge: %@", message);
    void (^cb)(BridgeState, NSString *) = self.onStateChange;
    if (cb) dispatch_async(dispatch_get_main_queue(), ^{
        cb(state, message);
    });
}

- (void)publishDiscoveredCodecs:(NSArray<NSString *> *)keys forAddress:(NSString *)address {
    if (!address.length || keys.count == 0) return;
    NSArray<NSString *> *keysCopy = [keys copy];
    NSString *addrCopy = [address copy];
    void (^cb)(NSString *, NSArray<NSString *> *) = self.onDiscoveredCodecs;
    if (cb) dispatch_async(dispatch_get_main_queue(), ^{
        cb(addrCopy, keysCopy);
    });
}

#pragma mark - Start

// Default-codec convenience wrapper: LDAC, the codec this fork shipped with. Delegates to the
// codec-aware entry with the LDAC adapter, so the pre-vtable public API keeps working (REQ-2).
- (void)startWithAddress:(NSString *)address quality:(int)quality sampleRate:(int)sampleRate {
    [self startWithAddress:address codec:&a2dp_codec_ldac fallbackCodecs:nil quality:quality sampleRate:sampleRate];
}

- (void)startWithAddress:(NSString *)address codec:(const a2dp_codec_vtable *)codec
                 quality:(int)quality sampleRate:(int)sampleRate {
    [self startWithAddress:address codec:codec fallbackCodecs:nil quality:quality sampleRate:sampleRate];
}

- (void)startWithAddress:(NSString *)address
                   codec:(const a2dp_codec_vtable *)codec
          fallbackCodecs:(nullable NSArray<NSValue *> *)fallbackCodecs
                 quality:(int)quality
              sampleRate:(int)sampleRate {
    if (!codec) {
        NSLog(@"btbridge: start ignored, no codec vtable given");
        return;
    }
    NSArray<NSValue *> *fallbacks = fallbackCodecs.count ? [fallbackCodecs copy] : nil;
    dispatch_async(_work, ^{
        if (self.state != BridgeStateIdle) {
            NSLog(@"btbridge: start ignored, engine is busy (state %ld)", (long)self.state);
            return;
        }
        if (!isBluetoothAddress(address)) {
            [self report:BridgeStateIdle message:[NSString stringWithFormat:@"Failed: \"%@\" isn't a Bluetooth address", address]];
            return;
        }
        self->_codec = codec;
        self->_fallbackCodecs = fallbacks;
        self->_usedFallbackFrom = nil;
        int resolvedQuality = 0;
        BOOL resolvedAuto = NO;
        BOOL resolvedCapBelowHQ = NO;
        resolveQualityForCodec(codec, quality, &resolvedQuality, &resolvedAuto, &resolvedCapBelowHQ);
        self->_quality = resolvedQuality;
        self->_autoQuality = resolvedAuto;
        self->_abrCapBelowHQ = resolvedCapBelowHQ;
        self->_rate = sampleRate;
        [self report:BridgeStateConnecting message:@"Connecting…"];
        NSError *err;
        if (![self bringUp:address error:&err]) {
            NSString *why = err.localizedDescription ?: @"unknown error";
            [self tearDown];
            [self report:BridgeStateIdle message:[@"Failed: " stringByAppendingString:why]];
            return;
        }
        NSString *suffix = self->_usedFallbackFrom.length
                               ? [NSString stringWithFormat:@" [fallback from %@]", self->_usedFallbackFrom]
                               : @"";
        if (self->_autoQuality) {
            int kbps = atomic_load_explicit(&self->_abrBitrateKbps, memory_order_relaxed);
            [self report:BridgeStateStreaming
                 message:[NSString stringWithFormat:@"Streaming %s %.1f kHz · %@ (%d kbps)%@",
                                                    self->_codec->name, self->_rate / 1000.0,
                                                    [self abrModeLabel], kbps, suffix]];
        } else if (self->_codec == &a2dp_codec_ldac && self->_codec->step_quality != NULL) {
            [self report:BridgeStateStreaming
                 message:[NSString stringWithFormat:@"Streaming %s %.1f kHz · %@%@", self->_codec->name,
                                                    self->_rate / 1000.0,
                                                    kQualityNames[self->_quality], suffix]];
        } else {
            [self report:BridgeStateStreaming
                 message:[NSString stringWithFormat:@"Streaming %s %.1f kHz%@", self->_codec->name,
                                                    self->_rate / 1000.0, suffix]];
        }
    });
}

- (void)probeCodecsForAddress:(NSString *)address
                   completion:(void (^)(NSArray<NSString *> * _Nullable keys, BOOL handedBack,
                                        NSError * _Nullable error))completion {
    NSString *addrCopy = [address copy];
    void (^done)(NSArray<NSString *> * _Nullable, BOOL, NSError * _Nullable) =
        ^(NSArray<NSString *> * _Nullable keys, BOOL handedBack, NSError * _Nullable err) {
            if (completion) dispatch_async(dispatch_get_main_queue(), ^{
                completion(keys, handedBack, err);
            });
        };
    dispatch_async(_work, ^{
        if (self.state != BridgeStateIdle) {
            done(nil, YES, engineError(@"engine is busy"));
            return;
        }
        if (!isBluetoothAddress(addrCopy)) {
            done(nil, YES, engineError(@"\"%@\" isn't a Bluetooth address", addrCopy));
            return;
        }
        [self report:BridgeStateConnecting message:@"Detecting codecs…"];
        NSError *err = nil;
        ClassicSession *session = [[ClassicSession alloc] initWithName:@"btbridge.probe" error:&err];
        if (!session) {
            [self report:BridgeStateIdle message:@"Idle"];
            done(nil, YES, err);
            return;
        }
        NSUUID *device = [session lookupAddress:addrCopy connected:NULL error:&err];
        if (!device) {
            [self report:BridgeStateIdle message:@"Idle"];
            done(nil, YES, err);
            return;
        }
        L2CAPChannel *signaling = [session takeOverAVDTP:device error:&err];
        if (!signaling) {
            BOOL handedBack = !session.invalidated && [session handBack:device];
            [self report:BridgeStateIdle message:@"Idle"];
            done(nil, handedBack, err);
            return;
        }
        A2DPLink *link = [[A2DPLink alloc] initWithDevice:device signaling:signaling];
        NSArray<NSString *> *keys = [link discoverAllCodecKeysWithError:&err];
        link = nil;
        [session closeChannelTo:device psm:kPSMAVDTP];
        signaling = nil;
        BOOL handedBack = !session.invalidated && [session handBack:device];
        if (keys.count > 0) {
            [self publishDiscoveredCodecs:keys forAddress:addrCopy];
        }
        [self report:BridgeStateIdle message:@"Idle"];
        done(keys, handedBack, err);
    });
}

- (BOOL)bringUp:(NSString *)address error:(NSError **)error {
    // Geometry is a property of the codec, not of the engine (spec 010 REQ-2). Read it once here
    // and validate it before allocating anything: a2dp_codec.h says every geometry field is
    // strictly positive, and a zero would size a zero-length buffer or an unwrappable pacing
    // period. Validating first (002 D-10) means a malformed vtable can never reach a malloc/VLA.
    _framesPerCall = _codec->frames_per_call;
    _maxPacket = _codec->max_packet;
    if (_framesPerCall <= 0 || _maxPacket <= 0) {
        if (error) *error = engineError(@"the %s codec reported a bad buffer geometry (%d frames per call, %d bytes per packet)",
                                        _codec->name, _framesPerCall, _maxPacket);
        return NO;
    }
    // Allocate the pacing buffers once for the whole session: the encode loop must not malloc
    // (Art. VI clause 3), and _pcm holds 2 * _framesPerCall interleaved stereo floats.
    _pcm = (float *)calloc(2 * (size_t)_framesPerCall, sizeof(float));
    _pkt = (uint8_t *)malloc((size_t)_maxPacket);
    if (!_pcm || !_pkt) {
        if (error) *error = engineError(@"out of memory for the %s audio buffers", _codec->name);
        return NO; // whichever allocation succeeded is freed by the caller's tearDown
    }

    // Mute first: once the headphones lose A2DP, macOS falls back to the speakers.
    _muteTap = [[SystemAudioTap alloc] initWithError:error];
    if (!_muteTap) return NO;

    // Capture is clocked by the built-in output (see below), so run it at the rate the codec
    // will use; the codec can then be negotiated the moment the headphones are ours.
    AudioDeviceID builtIn = [AudioDevices builtInOutput];
    if (builtIn == kAudioObjectUnknown) {
        if (error) *error = engineError(@"this Mac has no built-in audio output to clock the capture from");
        return NO;
    }
    _builtInDevice = builtIn;
    _originalBuiltInRate = [AudioDevices nominalRateOf:builtIn];
    _hasOriginalBuiltInVolume = [AudioDevices readOutputVolume:&_originalBuiltInVolume of:builtIn];
    _hasOriginalBuiltInMute = [AudioDevices readOutputMute:&_originalBuiltInMute of:builtIn];
    _address = address;
    _activity = [NSProcessInfo.processInfo
        beginActivityWithOptions:NSActivityUserInitiated | NSActivityLatencyCritical
                          reason:[NSString stringWithFormat:@"BTBridge %s audio streaming", _codec->name]];
    NSMutableDictionary *rec = [@{@"address" : address, @"builtInRate" : @(_originalBuiltInRate)} mutableCopy];
    if (_hasOriginalBuiltInVolume) rec[@"builtInVolume"] = @(_originalBuiltInVolume);
    if (_hasOriginalBuiltInMute) rec[@"builtInMute"] = @(_originalBuiltInMute ? 1 : 0);
    [NSUserDefaults.standardUserDefaults setObject:rec forKey:kRecoveryKey];
    if ((_rate != 44100 && _rate != 48000 && _rate != 88200 && _rate != 96000) ||
        ![AudioDevices setNominalRate:_rate of:builtIn]) {
        if (error) *error = engineError(@"the Mac's built-in output can't run at %d Hz", _rate);
        return NO;
    }

    _session = [[ClassicSession alloc] initWithName:@"btbridge" error:error];
    if (!_session) return NO;
    _device = [_session lookupAddress:address connected:NULL error:error];
    if (!_device) return NO;

    __weak BridgeEngine *weakSelf = self;
    // Retry the full take-over + negotiation when the peer refuses the media channel (454/1804):
    // bluetoothd frequently races PSM 25 in the background on connect, so a fresh ACL/signaling
    // takeover recovers automatically without forcing the user to click Start repeatedly.
    int64_t avctpRes = 0;
    int allocFrames = _framesPerCall;
    int allocPacket = _maxPacket;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) usleep(800 * 1000);
        L2CAPChannel *avctp = nil;
        avctpRes = 0;
        _signaling = [_session takeOverAVDTP:_device avctp:&avctp avctpResult:&avctpRes error:error];
        _avctp = avctp;
        if (!_signaling) {
            NSLog(@"btbridge: take-over failed (%@)%s",
                  (error && *error) ? (*error).localizedDescription : @"?",
                  attempt < 2 ? ", retrying" : "");
            continue;
        }
        L2CAPChannel *attemptAvctp = avctp;
        _session.channelClosed = ^(uint16_t psm) {
            BridgeEngine *strongSelf = weakSelf;
            if (!strongSelf) return;
            if (psm == kPSMAVDTP) [strongSelf lostLink:@"Bluetooth link lost"];
            else if (psm == kPSMAVCTP) [strongSelf avctpChannelClosed:attemptAvctp];
        };
        _session.onInvalidated = ^{
            [weakSelf lostLink:@"bluetoothd restarted"];
        };

        // Negotiate before anything else can stall: the headphones expect a prompt answer
        // on a freshly opened signaling channel. The link drives the whole handshake through the
        // vtable (A2DPLink.m startWithCodec:atRate:error:), so the engine names no codec here.
        _link = [[A2DPLink alloc] initWithDevice:_device signaling:_signaling];
        NSError *linkErr = nil;
        BOOL started = [_link startWithCodec:_codec atRate:_rate error:&linkErr];
        NSArray<NSString *> *discovered = _link.discoveredCodecKeys;
        if (discovered.count > 0) {
            [self publishDiscoveredCodecs:discovered forAddress:address];
        }
        if (!started && discovered.count > 0 && _fallbackCodecs.count > 0) {
            NSString *wantedKey = codecKeyString(_codec);
            if (wantedKey && ![discovered containsObject:wantedKey]) {
                for (NSValue *val in _fallbackCodecs) {
                    const a2dp_codec_vtable *cand = (const a2dp_codec_vtable *)val.pointerValue;
                    if (!cand || cand == _codec) continue;
                    NSString *candKey = codecKeyString(cand);
                    if (!candKey || ![discovered containsObject:candKey]) continue;
                    if (cand->frames_per_call <= 0 || cand->max_packet <= 0) continue;

                    if (cand->frames_per_call > allocFrames) {
                        float *newPcm = (float *)calloc(2 * (size_t)cand->frames_per_call, sizeof(float));
                        if (!newPcm) continue;
                        free(_pcm);
                        _pcm = newPcm;
                        allocFrames = cand->frames_per_call;
                    }
                    if (cand->max_packet > allocPacket) {
                        uint8_t *newPkt = (uint8_t *)malloc((size_t)cand->max_packet);
                        if (!newPkt) continue;
                        free(_pkt);
                        _pkt = newPkt;
                        allocPacket = cand->max_packet;
                    }

                    int fbRate = (cand == &a2dp_codec_ldac) ? _rate : 48000;
                    int fbQuality = 0;
                    BOOL fbAuto = NO;
                    BOOL fbCapBelowHQ = NO;
                    resolveQualityForCodec(cand, _quality, &fbQuality, &fbAuto, &fbCapBelowHQ);
                    if (fbRate != _rate && ![AudioDevices setNominalRate:fbRate of:builtIn]) {
                        NSLog(@"btbridge: failed to set built-in rate to %d Hz for fallback %s, skipping",
                              fbRate, cand->name ?: "");
                        continue;
                    }
                    NSError *fbErr = nil;
                    if ([_link startWithCodec:cand atRate:fbRate error:&fbErr]) {
                        _usedFallbackFrom = @(_codec->name ?: "");
                        _codec = cand;
                        _rate = fbRate;
                        _quality = fbQuality;
                        _autoQuality = fbAuto;
                        _abrCapBelowHQ = fbCapBelowHQ;
                        _framesPerCall = cand->frames_per_call;
                        _maxPacket = cand->max_packet;
                        started = YES;
                        linkErr = nil;
                        NSLog(@"btbridge: fallback from %@ to %s (%d Hz)",
                              _usedFallbackFrom, cand->name ?: "", fbRate);
                        break;
                    }
                    if (fbRate != _rate && ![AudioDevices setNominalRate:_rate of:builtIn]) {
                        NSLog(@"btbridge: failed to restore built-in rate to %d Hz after fallback %s failed",
                              _rate, cand->name ?: "");
                    }
                    linkErr = fbErr ?: linkErr;
                }
            }
        }
        if (started) break;

        NSString *desc = linkErr.localizedDescription ?: @"";
        BOOL transient = [desc rangeOfString:@"result 454"].location != NSNotFound
                      || [desc rangeOfString:@"result 1804"].location != NSNotFound;
        if (!transient || attempt == 2) {
            if (error) *error = linkErr;
            return NO;
        }
        NSLog(@"btbridge: media channel failed (%@), retrying take-over (%d/2)", desc, attempt + 1);
        _session.channelClosed = nil;
        _session.onInvalidated = nil;
        _link = nil;
        if (_avctp) {
            [_session closeChannelTo:_device psm:kPSMAVCTP];
            _avctp = nil;
        }
        [_session closeChannelTo:_device psm:kPSMAVDTP];
        _signaling = nil;
    }
    if (!_signaling) return NO;
    _encoder = _codec->create(_rate, _quality, _link.mediaMTU);
    if (!_encoder) {
        if (error) *error = engineError(@"the %s encoder couldn't be set up (%d Hz, MTU %u)", _codec->name, _rate, _link.mediaMTU);
        return NO;
    }
    if (_autoQuality && _codec->step_quality) {
        int initKbps = _codec->step_quality(_encoder, 0);
        if (initKbps <= 0) {
            if (error) *error = engineError(@"couldn't initialize adaptive %s quality (%d Hz)", _codec->name, _rate);
            return NO;
        }
        atomic_store_explicit(&_abrBitrateKbps, initKbps, memory_order_relaxed);
        atomic_store_explicit(&_abrUpgrades, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrDowngrades, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrBackoff, 1, memory_order_relaxed);
        atomic_store_explicit(&_abrStepFailures, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrActive, true, memory_order_relaxed);
        _lastReportedAbrKbps = initKbps;
    } else {
        atomic_store_explicit(&_abrActive, false, memory_order_relaxed);
        atomic_store_explicit(&_abrBitrateKbps, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrUpgrades, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrDowngrades, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrBackoff, 0, memory_order_relaxed);
        atomic_store_explicit(&_abrStepFailures, 0, memory_order_relaxed);
        _lastReportedAbrKbps = 0;
    }

    // Start AVRCP absolute volume sync while _muteTap still silences the built-in output.
    [self startAVRCPControlWithDevice:builtIn avctpResult:avctpRes];

    // Clock the capture from the built-in output so a hands-free (HFP) device the
    // headphones might still expose can never become the default route.
    if (builtIn != kAudioObjectUnknown && [AudioDevices defaultOutput] != builtIn) [AudioDevices setDefaultOutput:builtIn];

    // Bind the capture tap to the built-in output stream so it matches _rate (e.g. 96 kHz);
    // global process taps always open at 48 kHz even when the speakers are clocked higher.
    _tap = [[SystemAudioTap alloc] initWithDeviceUID:[AudioDevices UIDOf:builtIn] error:error];
    if (!_tap) return NO;
    [_muteTap stop];
    _muteTap = nil;

    pcm_ring_free(&_ring);
    if (!pcm_ring_init(&_ring, 1 << 16)) {
        if (error) *error = engineError(@"out of memory for the audio buffer");
        return NO;
    }
    pcm_ring *ring = &_ring;
    _Atomic uint64_t *callbacks = &_callbacks, *captured = &_capturedFrames, *maxGap = &_maxCallbackGapUs,
                     *lastTicks = &_lastCallbackTicks;
    if (![_tap startWithHandler:^(const float *frames, uint32_t count) {
            uint64_t now = mach_absolute_time(), prev = atomic_exchange(lastTicks, now);
            if (prev) atomicMax(maxGap, ticksToUs(now - prev));
            atomic_fetch_add(callbacks, 1);
            atomic_fetch_add(captured, count);
            pcm_ring_write(ring, frames, count);
        }
                          error:error])
        return NO;

    if (lround(_tap.sampleRate) != _rate) {
        if (error) *error = engineError(@"capture runs at %.0f Hz, expected %d", _tap.sampleRate, _rate);
        return NO;
    }
    if (![self startEncoder]) {
        if (error) *error = engineError(@"couldn't start the encoder thread");
        return NO;
    }
    return YES;
}

#pragma mark - Encoder thread

static const mach_timebase_info_data_t *engineTimebase(void) {
    static mach_timebase_info_data_t tb;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        mach_timebase_info(&tb);
    });
    return &tb;
}

static uint64_t ticksToUs(uint64_t ticks) {
    const mach_timebase_info_data_t *tb = engineTimebase();
    if (tb->numer == 0 || tb->denom == 0) return 0;
    uint64_t numer = tb->numer;
    uint64_t denom = tb->denom;
    if (ticks <= UINT64_MAX / numer) {
        return ticks * numer / denom / 1000ULL;
    }
    uint64_t q = ticks / denom;
    uint64_t r = ticks % denom;
    uint64_t rem_ns = (r * numer) / denom;
    if (q <= (UINT64_MAX - rem_ns) / numer) {
        return (q * numer + rem_ns) / 1000ULL;
    }
    uint64_t q2 = q / 1000ULL;
    uint64_t r2 = q % 1000ULL;
    uint64_t tail = (r2 * numer + rem_ns) / 1000ULL;
    if (q2 > (UINT64_MAX - tail) / numer) return UINT64_MAX;
    return q2 * numer + tail;
}

static uint64_t nowUs(void) {
    return ticksToUs(mach_absolute_time());
}

static uint64_t avrcpNowMs(void) {
    return nowUs() / 1000ULL;
}

static uint64_t usToTicks(uint64_t us) {
    const mach_timebase_info_data_t *tb = engineTimebase();
    if (tb->numer == 0 || tb->denom == 0) return 0;
    uint64_t numer = tb->numer;
    uint64_t denom = tb->denom;
    if (us <= (UINT64_MAX / 1000ULL) / denom) {
        return us * 1000ULL * denom / numer;
    }
    uint64_t q = us / numer;
    uint64_t r = us % numer;
    if (q > (UINT64_MAX / 1000ULL) / denom) return UINT64_MAX;
    uint64_t hi = q * 1000ULL * denom;
    uint64_t rd = r * denom;
    uint64_t lo = (rd / numer) * 1000ULL + ((rd % numer) * 1000ULL) / numer;
    if (hi > UINT64_MAX - lo) return UINT64_MAX;
    return hi + lo;
}

static void atomicMax(_Atomic uint64_t *slot, uint64_t v) {
    uint64_t old = atomic_load(slot);
    while (v > old && !atomic_compare_exchange_weak(slot, &old, v)) {
    }
}

// Give bluetoothd's PipeMgr up to 2 s before treating a wedged socket as stalled;
// matches tools/tone.m's stallLimit so a dead stream surfaces instead of hanging silently.
static const uint64_t kMediaWriteStallUs = 2000000;
// Bound each mach_wait_until slice so stop/link-loss checks stay responsive.
static const uint64_t kMaxWaitSliceUs = 50000;

typedef struct {
    _Atomic uint64_t *capRequested;
    _Atomic uint64_t *capEffective;
    _Atomic uint64_t *packetBytes;
    _Atomic uint64_t *droppedLate;
    _Atomic uint64_t *worstLatenessUs;
    _Atomic uint64_t *eagain;
    _Atomic uint64_t *worstStallUs;
    _Atomic uint64_t *splits;
    _Atomic uint64_t *recaps;
} MediaTxStatSlots;

static inline void syncMediaTxStats(const MediaTxStatSlots *slots, const media_tx_counts *tx,
                                    size_t pktBytes) {
    atomic_store_explicit(slots->capRequested, (uint64_t)tx->cap_requested, memory_order_relaxed);
    atomic_store_explicit(slots->capEffective, (uint64_t)tx->cap_effective, memory_order_relaxed);
    atomic_store_explicit(slots->packetBytes, (uint64_t)pktBytes, memory_order_relaxed);
    atomic_store_explicit(slots->droppedLate, tx->dropped_late, memory_order_relaxed);
    atomic_store_explicit(slots->worstLatenessUs, tx->worst_lateness_us, memory_order_relaxed);
    atomic_store_explicit(slots->eagain, tx->eagain, memory_order_relaxed);
    atomic_store_explicit(slots->worstStallUs, tx->worst_stall_us, memory_order_relaxed);
    atomic_store_explicit(slots->splits, tx->splits, memory_order_relaxed);
    atomic_store_explicit(slots->recaps, tx->recaps, memory_order_relaxed);
}

static void *encoderMain(void *arg) {
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    [(__bridge BridgeEngine *)arg encodeLoop];
    return NULL;
}

- (NSString *)abrModeLabel {
    return _abrCapBelowHQ ? @"Auto ≤660" : @"Auto";
}

- (void)startABRTimer {
    [self stopABRTimer];
    __weak BridgeEngine *weakSelf = self;
    _abrTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _work);
    if (!_abrTimer) return;
    dispatch_source_set_timer(_abrTimer,
                              dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC),
                              250 * NSEC_PER_MSEC,
                              25 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(_abrTimer, ^{
        BridgeEngine *strongSelf = weakSelf;
        if (!strongSelf) return;
        if (strongSelf.state != BridgeStateStreaming || !strongSelf->_codec) return;
        int kbps = atomic_load_explicit(&strongSelf->_abrBitrateKbps, memory_order_relaxed);
        if (kbps > 0 && kbps != strongSelf->_lastReportedAbrKbps) {
            strongSelf->_lastReportedAbrKbps = kbps;
            [strongSelf report:BridgeStateStreaming
                       message:[NSString stringWithFormat:@"Streaming %s %.1f kHz · %@ (%d kbps)",
                                                          strongSelf->_codec->name,
                                                          strongSelf->_rate / 1000.0,
                                                          [strongSelf abrModeLabel], kbps]];
        }
    });
    dispatch_resume(_abrTimer);
}

- (void)stopABRTimer {
    if (_abrTimer) {
        dispatch_source_cancel(_abrTimer);
        _abrTimer = nil;
    }
}

- (BOOL)startEncoder {
    (void)nowUs();
    atomic_store(&_packets, 0);
    atomic_store(&_bytes, 0);
    atomic_store(&_skipped, 0);
    atomic_store(&_underruns, 0);
    atomic_store(&_maxWriteUs, 0);
    atomic_store(&_txCapRequested, 0);
    atomic_store(&_txCapEffective, 0);
    atomic_store(&_txPacketBytes, 0);
    atomic_store(&_droppedLate, 0);
    atomic_store(&_worstLatenessUs, 0);
    atomic_store(&_eagain, 0);
    atomic_store(&_worstStallUs, 0);
    atomic_store(&_splits, 0);
    atomic_store(&_recaps, 0);
    _started = [NSDate date];
    // Start from live audio, not whatever queued up during negotiation.
    pcm_ring_skip(&_ring, pcm_ring_available(&_ring));
    atomic_store(&_stopEncoder, false);
    _encoderRunning = pthread_create(&_encoderThread, NULL, encoderMain, (__bridge void *)self) == 0;
    if (_encoderRunning && _autoQuality) {
        [self startABRTimer];
    }
    return _encoderRunning;
}

- (void)stopEncoder {
    [self stopABRTimer];
    if (!_encoderRunning) return;
    atomic_store(&_stopEncoder, true);
    pthread_join(_encoderThread, NULL);
    _encoderRunning = NO;
}

// The encoder runs on its own real-time clock rather than on capture callbacks:
//  - packets go out evenly on an absolute cumulative schedule, with the socket send buffer
//    capped to one packet via media_tx.h so back-to-back writes never coalesce in SOCK_STREAM;
//  - the tap only delivers audio while something is playing, and the headphones
//    need a continuous stream, so gaps are filled with silence.
// Captured audio is played kJitterSeconds behind capture to absorb callback jitter.
static inline int queryCallFrames(int (*framesForNext)(a2dp_codec *), a2dp_codec *encoder,
                                  int maxFrames) {
    if (!framesForNext) return maxFrames;
    int n = framesForNext(encoder);
    return (n >= 1 && n <= maxFrames) ? n : -1;
}

// The loop is codec-agnostic: the buffers and catch-up window come from the vtable geometry
// cached at start, frames_for_next is cached once before entering the loop, and the body does
// no allocation, logging or locking.
- (void)encodeLoop {
    const int frames = _framesPerCall; // cached geometry (max capacity), read once; not from the vtable
    int (*const framesForNext)(a2dp_codec *) = _codec->frames_for_next;
    float *pcm = _pcm;                 // session buffers from -bringUp:error: (released in tearDown)
    uint8_t *pkt = _pkt;
    int fd = _link.mediaFd;
    if (fd < 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        [self encoderFailed:@"the audio channel isn't usable"];
        return;
    }
    const uint32_t maxQueued = (uint32_t)(kMaxQueuedSeconds * _rate);
    const uint32_t jitter = engine_pacing_jitter_frames((uint32_t)(kJitterSeconds * _rate),
                                                        frames, _rate, 20000u, maxQueued);
    const uint64_t baseBehind = (uint64_t)(kMaxCatchUpSeconds * _rate);
    const uint64_t twoFrames = (uint64_t)frames * 2ULL;
    const uint64_t maxBehind = baseBehind > twoFrames ? baseBehind : twoFrames;
    const uint64_t t0Us = nowUs();
    media_tx_counts tx = {0};
    uint64_t consumed = 0;
    uint64_t scheduledFrames = 0;
    uint64_t lastAcceptUs = t0Us;
    BOOL priming = YES; // waiting for the jitter buffer to fill before playing capture
    uint32_t ditherState = 0x9e3779b9u;
    int callsSinceEmit = 0;       // encode() calls since the last emitted packet; drives pacing
    uint64_t framesSinceEmit = 0; // PCM frames since the last emitted packet for dynamic frame sizes
    const MediaTxStatSlots txStats = {
        &_txCapRequested, &_txCapEffective, &_txPacketBytes,
        &_droppedLate,    &_worstLatenessUs, &_eagain,
        &_worstStallUs,   &_splits,          &_recaps,
    };
    ldac_abr_state abr;
    if (_autoQuality) {
        ldac_abr_init(&abr);
        if (_abrCapBelowHQ) abr.blocked_tier = LDAC_ABR_TIER_HQ;
    }
    // Latched on an unrecoverable step_quality failure (encoder tier unmappable): blocks new
    // upgrade attempts for the rest of the session while downgrades stay allowed (spec 015 F-2).
    BOOL abrUpgradeBlocked = NO;
    uint64_t winStartUs = t0Us;
    uint64_t winPacketsBase = 0;
    uint64_t winEagainBase = 0;
    uint64_t winDropsBase = 0;
    uint64_t winMaxStallUs = 0;

    while (!atomic_load(&_stopEncoder) && !_link.interrupted) {
        int callFrames = queryCallFrames(framesForNext, _encoder, frames);
        if (callFrames < 0) {
            [self encoderFailed:[NSString stringWithFormat:@"%s encoder reported invalid frame count",
                                                           _codec->name]];
            return;
        }
        uint64_t loopNowUs = nowUs();
        uint64_t elapsedUs = loopNowUs > t0Us ? loopNowUs - t0Us : 0;
        uint64_t due = engine_us_to_frames(elapsedUs, _rate);
        engine_pacing_catchup(due, &consumed, &scheduledFrames, maxBehind, callFrames, _rate,
                              tx.slot_closed, tx.last_deadline_us, t0Us);
        while (!atomic_load(&_stopEncoder) && !_link.interrupted && consumed <= due &&
               (due - consumed) >= (uint64_t)callFrames) {
            uint32_t queued = pcm_ring_available(&_ring);
            if (queued > maxQueued) {
                pcm_ring_skip(&_ring, queued - jitter);
                atomic_fetch_add(&_skipped, queued - jitter);
                queued = jitter;
            }
            if (priming && queued >= jitter) priming = NO;
            float peak = 0;
            if (!priming && pcm_ring_read(&_ring, pcm, callFrames)) {
                for (int i = 0; i < callFrames * 2; i++) peak = fmaxf(peak, fabsf(pcm[i]));
                uint32_t bits;
                memcpy(&bits, &peak, sizeof bits);
                uint32_t old = atomic_load(&_peakBits);
                while (bits > old && !atomic_compare_exchange_weak(&_peakBits, &old, bits)) {
                }
            } else {
                memset(pcm, 0, sizeof(float) * 2 * (size_t)callFrames);
                if (!priming) {
                    priming = YES;
                    atomic_fetch_add(&_underruns, 1);
                }
            }
            if (peak < 1e-6f) applySilenceKeepaliveDither(pcm, callFrames * 2, &ditherState);
            consumed += (uint64_t)callFrames;

            callsSinceEmit++;
            framesSinceEmit += (uint64_t)callFrames;
            int n = _codec->encode(_encoder, pcm, pkt, _maxPacket);
            if (n < 0) {
                [self encoderFailed:[NSString stringWithFormat:@"%s encoder error", _codec->name]];
                return;
            }
            if (n == 0) {
                callFrames = queryCallFrames(framesForNext, _encoder, frames);
                if (callFrames < 0) {
                    [self encoderFailed:[NSString stringWithFormat:@"%s encoder reported invalid frame count",
                                                                   _codec->name]];
                    return;
                }
                continue; // still buffering; counters keep accumulating
            }

            if (tx.cap_requested == 0) {
                int capRc = media_tx_cap_apply(fd, (size_t)n, &tx.cap_requested, &tx.cap_effective);
                syncMediaTxStats(&txStats, &tx, (size_t)n);
                if (capRc != 0 || tx.cap_effective != (size_t)n) {
                    [self encoderFailed:@"couldn't cap the audio channel to one packet"];
                    return;
                }
            }

            uint64_t periodUs = 0;
            uint64_t deadlineUs;
            if (framesForNext) {
                if (framesSinceEmit == 0 || framesSinceEmit > (uint64_t)INT_MAX) {
                    [self encoderFailed:[NSString stringWithFormat:@"%s encoder reported invalid frame count",
                                                                   _codec->name]];
                    return;
                }
                deadlineUs = engine_pacing_deadline_us(
                    t0Us, &scheduledFrames, (int)framesSinceEmit, 1, _rate, tx.slot_closed,
                    tx.last_deadline_us, &periodUs);
            } else {
                deadlineUs = engine_pacing_deadline_us(
                    t0Us, &scheduledFrames, callsSinceEmit, frames, _rate, tx.slot_closed,
                    tx.last_deadline_us, &periodUs);
            }
            callsSinceEmit = 0;
            framesSinceEmit = 0;

            while (!atomic_load(&_stopEncoder) && !_link.interrupted) {
                uint64_t now = nowUs();
                if (now >= deadlineUs) break;
                uint64_t rem = deadlineUs - now;
                uint64_t sliceUs = rem > kMaxWaitSliceUs ? (now + kMaxWaitSliceUs) : deadlineUs;
                mach_wait_until(usToTicks(sliceUs));
            }
            if (atomic_load(&_stopEncoder) || _link.interrupted) break;

            uint64_t writeStartUs = nowUs();
            if (tx.cap_effective != 0 && tx.pending == 0 && (size_t)n != tx.cap_effective) {
                uint64_t budget = (uint64_t)MEDIA_TX_LATENESS_BUDGET_PACKETS * periodUs;
                uint64_t budgetLimit =
                    deadlineUs > UINT64_MAX - budget ? UINT64_MAX : deadlineUs + budget;
                while (!atomic_load(&_stopEncoder) && !_link.interrupted) {
                    uint64_t nu = nowUs();
                    if (nu > budgetLimit) break;
                    int ready = media_tx_recap_ready(fd);
                    if (ready < 0) {
                        [self encoderFailed:@"headphones stopped accepting audio"];
                        return;
                    }
                    if (ready > 0) break;
                    if (nu >= lastAcceptUs && (nu - lastAcceptUs) >= kMediaWriteStallUs) {
                        [self encoderFailed:@"headphones stopped accepting audio"];
                        return;
                    }
                    uint64_t stallUs = nu > deadlineUs ? (nu - deadlineUs) : 0;
                    if (stallUs > winMaxStallUs) winMaxStallUs = stallUs;
                    int ms = engine_pacing_poll_timeout_ms(
                        nu, deadlineUs, periodUs, MEDIA_TX_LATENESS_BUDGET_PACKETS, 100);
                    if (ms > 0) {
                        struct pollfd p = {fd, POLLOUT, 0};
                        poll(&p, 1, ms);
                        uint64_t afterUs = nowUs();
                        uint64_t afterStallUs = afterUs > deadlineUs ? (afterUs - deadlineUs) : 0;
                        if (afterStallUs > winMaxStallUs) winMaxStallUs = afterStallUs;
                    }
                }
                if (atomic_load(&_stopEncoder) || _link.interrupted) break;
            }
            size_t off = 0;
            BOOL dropped = NO;
            for (;;) {
                if (atomic_load(&_stopEncoder) || _link.interrupted) break;
                uint64_t attemptUs = nowUs();
                media_tx_result r = media_tx_write_packet(
                    fd, pkt + off, tx.pending ? tx.pending : (size_t)n - off, deadlineUs, periodUs,
                    attemptUs, &tx);
                syncMediaTxStats(&txStats, &tx, (size_t)n);
                if (r == MEDIA_TX_ACCEPTED) {
                    uint64_t stallUs = attemptUs > deadlineUs ? (attemptUs - deadlineUs) : 0;
                    if (stallUs > winMaxStallUs) winMaxStallUs = stallUs;
                    break;
                } else if (r == MEDIA_TX_SHORT) {
                    off = (size_t)n - tx.pending;
                    continue;
                } else if (r == MEDIA_TX_DROPPED_LATE) {
                    dropped = YES;
                    break;
                } else if (r == MEDIA_TX_EAGAIN) {
                    uint64_t nu = nowUs();
                    uint64_t stallUs = nu > deadlineUs ? (nu - deadlineUs) : 0;
                    if (stallUs > winMaxStallUs) winMaxStallUs = stallUs;
                    if (nu >= lastAcceptUs && (nu - lastAcceptUs) >= kMediaWriteStallUs) {
                        [self encoderFailed:@"headphones stopped accepting audio"];
                        return;
                    }
                    int ms = engine_pacing_poll_timeout_ms(
                        nu, deadlineUs, periodUs, MEDIA_TX_LATENESS_BUDGET_PACKETS, 100);
                    if (ms > 0) {
                        struct pollfd p = {fd, POLLOUT, 0};
                        poll(&p, 1, ms);
                        uint64_t afterUs = nowUs();
                        uint64_t afterStallUs = afterUs > deadlineUs ? (afterUs - deadlineUs) : 0;
                        if (afterStallUs > winMaxStallUs) winMaxStallUs = afterStallUs;
                    }
                    continue;
                } else if (r == MEDIA_TX_CAP_MISMATCH) {
                    [self encoderFailed:@"headphones audio channel cap mismatch"];
                    return;
                } else {
                    [self encoderFailed:@"headphones stopped accepting audio"];
                    return;
                }
            }
            if (atomic_load(&_stopEncoder) || _link.interrupted) break;
            if (!dropped) {
                uint64_t doneUs = nowUs();
                lastAcceptUs = doneUs;
                atomicMax(&_maxWriteUs, doneUs >= writeStartUs ? (doneUs - writeStartUs) : 0);
                atomic_fetch_add(&_packets, 1);
                atomic_fetch_add(&_bytes, (uint64_t)n);
            }
            if (_autoQuality) {
                uint64_t winNowUs = nowUs();
                if (winNowUs >= winStartUs && (winNowUs - winStartUs) >= LDAC_ABR_WINDOW_US) {
                    uint64_t dp = tx.packets - winPacketsBase;
                    uint64_t de = tx.eagain - winEagainBase;
                    uint64_t dd = tx.dropped_late - winDropsBase;
                    ldac_abr_window win = {
                        .delta_packets = dp > UINT32_MAX ? UINT32_MAX : (uint32_t)dp,
                        .delta_eagain = de > UINT32_MAX ? UINT32_MAX : (uint32_t)de,
                        .delta_dropped_late = dd > UINT32_MAX ? UINT32_MAX : (uint32_t)dd,
                        .window_max_stall_us = winMaxStallUs,
                    };
                    winStartUs = winNowUs;
                    winPacketsBase = tx.packets;
                    winEagainBase = tx.eagain;
                    winDropsBase = tx.dropped_late;
                    winMaxStallUs = 0;
                    ldac_abr_state abrBefore = abr;
                    int delta = ldac_abr_update(&abr, &win);
                    // The controller moves abr.tier speculatively at update time; a failed
                    // step below must roll that model back or the controller keeps deciding on
                    // a tier the encoder does not have. (Upgrades are strictly +1 per spec 015
                    // REQ-1, so delta == 1 means exactly one tier of index movement.)
                    if (abrUpgradeBlocked && delta > 0) {
                        abr.tier += 1;
                        if (abr.upgrades > 0U) abr.upgrades--;
                        abr.last_was_upgrade = 0;
                        delta = 0;
                    }
                    if (delta != 0) {
                        int kbps = _codec->step_quality(_encoder, delta);
                        if (kbps > 0) {
                            atomic_store_explicit(&_abrBitrateKbps, kbps, memory_order_relaxed);
                            atomic_store_explicit(&_abrUpgrades, (uint64_t)abr.upgrades,
                                                  memory_order_relaxed);
                            atomic_store_explicit(&_abrDowngrades, (uint64_t)abr.downgrades,
                                                  memory_order_relaxed);
                            atomic_store_explicit(&_abrBackoff, (uint32_t)abr.penalty,
                                                  memory_order_relaxed);
                        } else {
                            // Never silent, never desynced. RT-safe path: atomics + one vtable
                            // query only, no NSLog/malloc/dispatch (Art. VI).
                            atomic_fetch_add_explicit(&_abrStepFailures, 1, memory_order_relaxed);
                            if (_codec == &a2dp_codec_ldac) {
                                // step_quality failing here is structurally improbable: ldac_rtp's
                                // apply_target_tier only returns -1 if libldac's EQMID ladder table
                                // diverged from ours (src/codec/ldac_rtp.c:100-114).
                                // Query the encoder's authoritative target tier. The failed step was
                                // rolled back inside ldac_rtp (target_tier = current_tier, so a
                                // pending in-flight demotion stays demoted), and step_quality(e, 0)
                                // returns that target's nominal kbps. Uncovered by make test: no
                                // test hook may exist unless BTBRIDGE_TEST_HOOKS=1 (app/AppDelegate.m
                                // only); proof is this inspection plus the structural unreachability
                                // above (spec 015 T3 review F-2).
                                int now = _codec->step_quality(_encoder, 0);
                                int synced = -1;
                                if (now > 0) {
                                    for (int i = 0; i < LDAC_ABR_NUM_TIERS; i++) {
                                        if (ldac_abr_tier_kbps(i, _rate) == now) {
                                            synced = i;
                                            break;
                                        }
                                    }
                                }
                                if (synced >= 0) {
                                    // Undo the one transition ldac_abr_update counted for the step
                                    // that never reached the encoder, then adopt the real tier.
                                    if (delta > 0) {
                                        if (abr.upgrades > 0U) abr.upgrades--;
                                    } else {
                                        if (abr.downgrades > 0U) abr.downgrades--;
                                    }
                                    abr.tier = synced;
                                    abr.clean_streak = 0U;
                                    abr.steady_windows = 0U;
                                    abr.light_pressure_streak = 0U;
                                    abr.last_was_upgrade = 0;
                                    if (now > 0) {
                                        atomic_store_explicit(&_abrBitrateKbps, now,
                                                              memory_order_relaxed);
                                    }
                                    atomic_store_explicit(&_abrUpgrades, (uint64_t)abr.upgrades,
                                                          memory_order_relaxed);
                                    atomic_store_explicit(&_abrDowngrades, (uint64_t)abr.downgrades,
                                                          memory_order_relaxed);
                                    atomic_store_explicit(&_abrBackoff, (uint32_t)abr.penalty,
                                                          memory_order_relaxed);
                                } else {
                                    // Unmappable answer: assume the worst tier so the model never
                                    // plans a step the encoder may already be past. Downgrades from
                                    // the MQ floor are no-ops (audio stays protected); upgrades are
                                    // latched off for the session via abrUpgradeBlocked above.
                                    abr.tier = LDAC_ABR_TIER_MQ;
                                    abr.clean_streak = 0U;
                                    abr.steady_windows = 0U;
                                    abr.light_pressure_streak = 0U;
                                    abr.last_was_upgrade = 0;
                                    abrUpgradeBlocked = YES;
                                    atomic_store_explicit(&_abrBackoff, (uint32_t)abr.penalty,
                                                          memory_order_relaxed);
                                }
                            } else {
                                // Non-LDAC codecs use their own bitrate scale; restore abrBefore,
                                // clear streaks to avoid immediate re-trigger, query current target
                                // bitrate and latch upgrades off (RT-safe).
                                abr = abrBefore;
                                abr.clean_streak = 0U;
                                abr.steady_windows = 0U;
                                abr.light_pressure_streak = 0U;
                                abr.last_was_upgrade = 0;
                                int now = _codec->step_quality(_encoder, 0);
                                if (now > 0) {
                                    atomic_store_explicit(&_abrBitrateKbps, now,
                                                          memory_order_relaxed);
                                }
                                abrUpgradeBlocked = YES;
                                atomic_store_explicit(&_abrBackoff, (uint32_t)abr.penalty,
                                                      memory_order_relaxed);
                            }
                        }
                    } else {
                        atomic_store_explicit(&_abrBackoff, (uint32_t)abr.penalty,
                                              memory_order_relaxed);
                    }
                }
            }
            callFrames = queryCallFrames(framesForNext, _encoder, frames);
            if (callFrames < 0) {
                [self encoderFailed:[NSString stringWithFormat:@"%s encoder reported invalid frame count",
                                                               _codec->name]];
                return;
            }
        }
        usleep(500);
    }
    if (_link.interrupted && !atomic_load(&_stopEncoder)) [self encoderFailed:@"headphones ended the stream"];
}

// Both may be called from any thread; the state check makes repeats harmless.
- (void)encoderFailed:(NSString *)why {
    dispatch_async(_work, ^{
        if (self.state != BridgeStateStreaming) return;
        [self shutDownWithMessage:[@"Stopped: " stringByAppendingString:why]];
    });
}

- (void)lostLink:(NSString *)why {
    [self encoderFailed:why];
}

#pragma mark - AVRCP volume sync

static void *avrcpMain(void *arg) {
    [(__bridge BridgeEngine *)arg avrcpLoop];
    return NULL;
}

static void onAvrcpFrame(void *ctx, const avrcp_msg *msg, const uint8_t *raw, size_t len) {
    (void)raw;
    (void)len;
    [(__bridge BridgeEngine *)ctx handleAvrcpMsg:msg];
}

- (void)applyRestorePlan:(avrcp_restore_plan)plan toDevice:(AudioDeviceID)device {
    if (device == kAudioObjectUnknown) return;
    if (plan.mute_first) {
        if (plan.write_mute) [AudioDevices writeOutputMute:plan.mute of:device];
        if (plan.write_vol) [AudioDevices writeOutputVolume:plan.vol of:device];
    } else {
        if (plan.write_vol) [AudioDevices writeOutputVolume:plan.vol of:device];
        if (plan.write_mute) [AudioDevices writeOutputMute:plan.mute of:device];
    }
}

- (void)applyHostVolumeFromHeadset:(uint8_t)vol preVol:(uint8_t)preVol {
    AudioDeviceID dev = _builtInDevice;
    if (dev == kAudioObjectUnknown) return;
    pthread_mutex_lock(&_avrcpLock);
    _suppressPreVol = preVol;
    _suppressPostVol = vol;
    _suppressUntilMs = avrcpNowMs() + kAVRCPEchoSuppressMs;
    pthread_mutex_unlock(&_avrcpLock);
    if (vol == 0) {
        [AudioDevices writeOutputMute:YES of:dev];
        [AudioDevices writeOutputVolume:0.0f of:dev];
    } else {
        [AudioDevices writeOutputVolume:avrcp_volume_to_scalar(vol) of:dev];
        BOOL m = NO;
        if ([AudioDevices readOutputMute:&m of:dev] && m) {
            [AudioDevices writeOutputMute:NO of:dev];
        }
    }
}

- (void)failAVRCPStartWithReason:(avrcp_off_reason)reason {
    atomic_store(&_avrcpActive, false);
    atomic_store(&_avrcpOffCode, (int)reason);
    if (_avctp) {
        [_session closeChannelTo:_device psm:kPSMAVCTP];
        _avctp = nil;
    }
}

- (void)startAVRCPControlWithDevice:(AudioDeviceID)builtIn avctpResult:(int64_t)avctpRes {
    if (!_avctp) {
        atomic_store(&_avrcpOffDetail, avctpRes);
        atomic_store(&_avrcpOffCode, AVRCP_OFF_PSM17_OPEN);
        atomic_store(&_avrcpActive, false);
        return;
    }

    int fd = _avctp.fd;
    if (fd >= 0) {
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    avrcp_channel_init(&_avrcpCh, fd);
    _avrcpCh.trace = getenv("AVRCP_TRACE") != NULL;

    uint8_t initialVol = 0;
    avrcp_off_reason offReason = AVRCP_OFF_TIMEOUT;
    if (!avrcp_handshake(&_avrcpCh, 800, &initialVol, &offReason)) {
        NSLog(@"btbridge: AVRCP disabled (reason=%d)", (int)offReason);
        [self failAVRCPStartWithReason:offReason];
        return;
    }

    [self applyHostVolumeFromHeadset:initialVol preVol:initialVol];

    float actualScalar = avrcp_volume_to_scalar(initialVol);
    BOOL actualMuted = (initialVol == 0);
    (void)[AudioDevices readOutputVolume:&actualScalar of:builtIn];
    (void)[AudioDevices readOutputMute:&actualMuted of:builtIn];
    uint8_t actualMacVol = avrcp_volume_from_scalar(actualScalar, actualMuted);

    pthread_mutex_lock(&_avrcpLock);
    avrcp_guard_init(&_volGuard, initialVol, actualMacVol);
    _pendingMacSync = NO;
    _suppressUntilMs = 0;
    pthread_mutex_unlock(&_avrcpLock);

    atomic_store(&_avrcpVol, (int)initialVol);
    atomic_store(&_avrcpOffCode, AVRCP_OFF_NONE);
    atomic_store(&_avrcpActive, true);

    if (pipe(_avrcpWakePipe) != 0) {
        _avrcpWakePipe[0] = -1;
        _avrcpWakePipe[1] = -1;
        [self failAVRCPStartWithReason:AVRCP_OFF_CLOSED];
        return;
    }
    for (int i = 0; i < 2; i++) {
        int fl = fcntl(_avrcpWakePipe[i], F_GETFL);
        if (fl >= 0) (void)fcntl(_avrcpWakePipe[i], F_SETFL, fl | O_NONBLOCK);
        int fdFl = fcntl(_avrcpWakePipe[i], F_GETFD);
        if (fdFl >= 0) (void)fcntl(_avrcpWakePipe[i], F_SETFD, fdFl | FD_CLOEXEC);
    }

    __weak BridgeEngine *weakSelf = self;
    _volumeListenerToken = [AudioDevices addOutputVolumeListenerOn:builtIn
                                                             queue:_volumeQueue
                                                           handler:^{
                                                               [weakSelf handleBuiltInVolumeChanged];
                                                           }];

    atomic_store(&_stopAvrcp, false);
    if (pthread_create(&_avrcpThread, NULL, avrcpMain, (__bridge void *)self) != 0) {
        [self stopAVRCPControl];
        [self failAVRCPStartWithReason:AVRCP_OFF_CLOSED];
        return;
    }
    _avrcpRunning = YES;
}

- (void)stopAVRCPControl {
    atomic_store(&_avrcpActive, false);
    atomic_store(&_stopAvrcp, true);
    if (_avrcpWakePipe[1] >= 0) {
        uint8_t b = 1;
        ssize_t w;
        do {
            w = write(_avrcpWakePipe[1], &b, 1);
        } while (w < 0 && errno == EINTR);
    }
    if (_avrcpRunning) {
        pthread_join(_avrcpThread, NULL);
        _avrcpRunning = NO;
    }
    if (_volumeListenerToken) {
        [AudioDevices removeOutputVolumeListener:_volumeListenerToken];
        _volumeListenerToken = nil;
    }
    dispatch_sync(_volumeQueue, ^{
    });
    for (int i = 0; i < 2; i++) {
        if (_avrcpWakePipe[i] >= 0) {
            close(_avrcpWakePipe[i]);
            _avrcpWakePipe[i] = -1;
        }
    }
}

- (void)handleBuiltInVolumeChanged {
    if (!atomic_load(&_avrcpActive)) return;
    AudioDeviceID dev = _builtInDevice;
    if (dev == kAudioObjectUnknown) return;

    float scalar = 1.0f;
    BOOL muted = NO;
    (void)[AudioDevices readOutputVolume:&scalar of:dev];
    (void)[AudioDevices readOutputMute:&muted of:dev];
    uint8_t macVol = avrcp_volume_from_scalar(scalar, muted);
    uint64_t nowMs = avrcpNowMs();

    pthread_mutex_lock(&_avrcpLock);
    if (!atomic_load(&_avrcpActive)) {
        pthread_mutex_unlock(&_avrcpLock);
        return;
    }
    if (nowMs <= _suppressUntilMs && (macVol == _suppressPreVol || macVol == _suppressPostVol)) {
        pthread_mutex_unlock(&_avrcpLock);
        return;
    }
    _pendingMacVol = macVol;
    _pendingMacSync = YES;
    int wakeFd = _avrcpWakePipe[1];
    pthread_mutex_unlock(&_avrcpLock);

    if (wakeFd >= 0) {
        uint8_t b = 1;
        ssize_t w;
        do {
            w = write(wakeFd, &b, 1);
        } while (w < 0 && errno == EINTR);
    }
}

- (void)avrcpLoop {
    int sockFd = _avrcpCh.fd;
    int wakeFd = _avrcpWakePipe[0];
    if (sockFd < 0) {
        atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
        atomic_store(&_avrcpActive, false);
        return;
    }
    while (!atomic_load(&_stopAvrcp)) {
        struct pollfd pfds[2] = {
            {.fd = sockFd, .events = POLLIN, .revents = 0},
            {.fd = wakeFd, .events = POLLIN, .revents = 0},
        };
        nfds_t nfds = (wakeFd >= 0) ? 2 : 1;
        int pr = poll(pfds, nfds, 250);
        if (pr < 0) {
            if (errno == EINTR) continue;
            atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
            atomic_store(&_avrcpActive, false);
            break;
        }
        if (atomic_load(&_stopAvrcp)) break;

        if (nfds == 2 && (pfds[1].revents & POLLIN)) {
            uint8_t drain[64];
            while (read(wakeFd, drain, sizeof(drain)) > 0) {
            }
            pthread_mutex_lock(&_avrcpLock);
            BOOL hasSync = _pendingMacSync;
            uint8_t macVol = _pendingMacVol;
            _pendingMacSync = NO;
            uint8_t sendVol = 0;
            bool shouldSend = hasSync && avrcp_guard_on_mac_volume(&_volGuard, macVol, avrcpNowMs(), &sendVol);
            if (shouldSend) atomic_store(&_avrcpVol, (int)sendVol);
            pthread_mutex_unlock(&_avrcpLock);

            if (shouldSend) {
                uint8_t frame[32];
                size_t n = avrcp_build_set_absolute_volume(avrcp_alloc_tx_label(&_avrcpCh), sendVol, frame, sizeof(frame));
                if (n > 0 && !avrcp_send_frame(&_avrcpCh, frame, n)) {
                    atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
                    atomic_store(&_avrcpActive, false);
                    break;
                }
            }
        }

        if (pfds[0].revents & POLLNVAL) {
            atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
            atomic_store(&_avrcpActive, false);
            break;
        }
        if (pfds[0].revents & (POLLIN | POLLERR | POLLHUP)) {
            int rr = avrcp_read_frames(&_avrcpCh, onAvrcpFrame, (__bridge void *)self);
            if (rr < 0 || !atomic_load(&_avrcpActive)) {
                if (rr < 0) {
                    atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
                    atomic_store(&_avrcpActive, false);
                }
                break;
            }
        }
    }
}

- (void)handleAvrcpMsg:(const avrcp_msg *)msg {
    if (!msg) return;
    if (!msg->is_response) {
        if (msg->opcode == AVRCP_OP_PASS_THROUGH) {
            NSLog(@"btbridge: avrcp PASS THROUGH op=%s (0x%02x) %s",
                  avrcp_passthrough_op_name(msg->op_id), msg->op_id & 0x7f,
                  (msg->op_id & 0x80) ? "released" : "pressed");
        }
        uint8_t reply[AVRCP_MAX_FRAME];
        size_t rlen = avrcp_build_command_reply(msg, reply, sizeof(reply));
        if (rlen > 0 && !avrcp_send_frame(&_avrcpCh, reply, rlen)) {
            atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
            atomic_store(&_avrcpActive, false);
            return;
        }
        return;
    }

    bool accepted = false;
    uint8_t rspVol = 0;
    if (avrcp_parse_set_volume_rsp(msg, &accepted, &rspVol)) {
        pthread_mutex_lock(&_avrcpLock);
        avrcp_guard_on_set_response(&_volGuard, accepted, rspVol);
        atomic_store(&_avrcpVol, (int)_volGuard.current_vol);
        pthread_mutex_unlock(&_avrcpLock);
        if (!accepted) {
            NSLog(@"btbridge: avrcp SetAbsoluteVolume rejected (err=0x%02x)", rspVol);
        }
        return;
    }

    uint8_t rsp = 0;
    uint8_t hsVol = 0;
    if (avrcp_parse_volume_notification(msg, &rsp, &hsVol)) {
        if (rsp == AVRCP_RSP_CHANGED) {
            AudioDeviceID dev = _builtInDevice;
            float curScalar = 1.0f;
            BOOL curMuted = NO;
            if (dev != kAudioObjectUnknown) {
                (void)[AudioDevices readOutputVolume:&curScalar of:dev];
                (void)[AudioDevices readOutputMute:&curMuted of:dev];
            }
            uint8_t preVol = avrcp_volume_from_scalar(curScalar, curMuted);

            uint8_t applyVol = 0;
            pthread_mutex_lock(&_avrcpLock);
            bool apply = avrcp_guard_on_changed(&_volGuard, hsVol, avrcpNowMs(), &applyVol);
            atomic_store(&_avrcpVol, (int)hsVol);
            pthread_mutex_unlock(&_avrcpLock);

            if (apply) {
                [self applyHostVolumeFromHeadset:applyVol preVol:preVol];
                if (dev != kAudioObjectUnknown) {
                    float actualScalar = avrcp_volume_to_scalar(applyVol);
                    BOOL actualMuted = (applyVol == 0);
                    (void)[AudioDevices readOutputVolume:&actualScalar of:dev];
                    (void)[AudioDevices readOutputMute:&actualMuted of:dev];
                    uint8_t actualMacVol = avrcp_volume_from_scalar(actualScalar, actualMuted);
                    pthread_mutex_lock(&_avrcpLock);
                    avrcp_guard_set_mac_baseline(&_volGuard, actualMacVol);
                    pthread_mutex_unlock(&_avrcpLock);
                }
            }

            uint8_t frame[32];
            size_t n = avrcp_build_register_notification(avrcp_alloc_tx_label(&_avrcpCh),
                                                         AVRCP_EVENT_VOLUME_CHANGED, 0, frame, sizeof(frame));
            if (n > 0 && !avrcp_send_frame(&_avrcpCh, frame, n)) {
                atomic_store(&_avrcpOffCode, AVRCP_OFF_CLOSED);
                atomic_store(&_avrcpActive, false);
                return;
            }
        }
        return;
    }
}

- (void)avctpChannelClosed:(L2CAPChannel *)channel {
    dispatch_async(_work, ^{
        if (self.state != BridgeStateStreaming && self.state != BridgeStateConnecting) return;
        if (!self->_avctp || self->_avctp != channel) return;
        [self stopAVRCPControl];
        self->_avctp = nil;
        atomic_store(&self->_avrcpOffCode, AVRCP_OFF_CLOSED);
    });
}

- (NSString *)avrcpStatValue {
    if (atomic_load(&_avrcpActive)) {
        return [NSString stringWithFormat:@"%d/127", atomic_load(&_avrcpVol)];
    }
    switch ((avrcp_off_reason)atomic_load(&_avrcpOffCode)) {
    case AVRCP_OFF_IDLE:
        return @"off(idle)";
    case AVRCP_OFF_PSM17_OPEN: {
        int64_t detail = atomic_load(&_avrcpOffDetail);
        if (detail < 0) return @"off(psm17_timeout)";
        return [NSString stringWithFormat:@"off(psm17_%lld)", (long long)detail];
    }
    case AVRCP_OFF_NO_VOL_EVENT:
        return @"off(no_vol_event)";
    case AVRCP_OFF_TIMEOUT:
        return @"off(timeout)";
    case AVRCP_OFF_REJECTED:
        return @"off(rejected)";
    case AVRCP_OFF_CLOSED:
    case AVRCP_OFF_NONE:
    default:
        return @"off(closed)";
    }
}

- (NSString *)abrStatValue {
    if (!atomic_load_explicit(&_abrActive, memory_order_relaxed)) {
        return @"abr=off";
    }
    return [NSString stringWithFormat:@"abr=auto(%dk,up=%llu,down=%llu,backoff=%u,fail=%u)",
                                      atomic_load_explicit(&_abrBitrateKbps, memory_order_relaxed),
                                      atomic_load_explicit(&_abrUpgrades, memory_order_relaxed),
                                      atomic_load_explicit(&_abrDowngrades, memory_order_relaxed),
                                      atomic_load_explicit(&_abrBackoff, memory_order_relaxed),
                                      atomic_load_explicit(&_abrStepFailures, memory_order_relaxed)];
}

#pragma mark - Stop

- (void)stop {
    dispatch_async(_work, ^{
        if (self.state != BridgeStateStreaming) return;
        [self shutDownWithMessage:@"Idle"];
    });
}

- (void)stopAndWait {
    [self stop];
    dispatch_sync(_work, ^{
    });
}

// Runs on _work.
- (void)shutDownWithMessage:(NSString *)message {
    [self report:BridgeStateStopping message:@"Returning headphones to macOS…"];
    [self tearDown];
    [self report:BridgeStateIdle message:message];
}

- (void)tearDown {
    [self stopEncoder];
    [self stopABRTimer];
    NSString *avrcpStat = [self avrcpStatValue];
    NSString *abrStat = [self abrStatValue];
    [self stopAVRCPControl];
    if (_started) {
        NSLog(@"btbridge: session ended (packets=%llu skipped=%llu underruns=%llu dropped=%llu maxWrite=%llums "
              @"tx_cap=%llu/%llu tx_pkt=%llu dropped_late=%llu worst_lateness_us=%llu eagain=%llu "
              @"worst_stall_us=%llu splits=%llu recaps=%llu avrcp=%@ %@)",
              atomic_load(&_packets), atomic_load(&_skipped), atomic_load(&_underruns),
              atomic_load(&_ring.dropped), atomic_load(&_maxWriteUs) / 1000,
              atomic_load(&_txCapRequested), atomic_load(&_txCapEffective),
              atomic_load(&_txPacketBytes), atomic_load(&_droppedLate),
              atomic_load(&_worstLatenessUs), atomic_load(&_eagain),
              atomic_load(&_worstStallUs), atomic_load(&_splits), atomic_load(&_recaps),
              avrcpStat, abrStat);
        _started = nil;
    }
    if (_activity) {
        [NSProcessInfo.processInfo endActivity:_activity];
        _activity = nil;
    }
    [_link stop];
    _link = nil;
    if (_codec) {
        _codec->destroy(_encoder); // vtable teardown; destroy tolerates a NULL encoder
        _encoder = NULL;
    }
    free(_pcm);
    _pcm = NULL;
    free(_pkt);
    _pkt = NULL;
    _framesPerCall = 0;
    _maxPacket = 0;
    _codec = NULL;
    _fallbackCodecs = nil;
    _usedFallbackFrom = nil;
    if (_device) {
        _session.channelClosed = nil;
        _session.onInvalidated = nil;
        if (_avctp) {
            [_session closeChannelTo:_device psm:kPSMAVCTP];
            _avctp = nil;
        }
        [_session closeChannelTo:_device psm:kPSMAVDTP];
        _signaling = nil;
        [self returnHeadphones];
    }
    _avctp = nil;
    // Restore built-in volume/mute before lifting the taps so audio cannot play at the AVRCP level.
    if (_builtInDevice != kAudioObjectUnknown) {
        avrcp_restore_plan plan = avrcp_plan_restore(_hasOriginalBuiltInVolume, _originalBuiltInVolume,
                                                     _hasOriginalBuiltInMute, _originalBuiltInMute);
        [self applyRestorePlan:plan toDevice:_builtInDevice];
        _hasOriginalBuiltInVolume = NO;
        _hasOriginalBuiltInMute = NO;
        _builtInDevice = kAudioObjectUnknown;
    }
    // Unmute only now, so audio doesn't play from the speakers in the gap.
    [_tap stop];
    _tap = nil;
    [_muteTap stop];
    _muteTap = nil;
    if (_originalBuiltInRate > 0) [AudioDevices setNominalRate:_originalBuiltInRate of:[AudioDevices builtInOutput]];
    _originalBuiltInRate = 0;
    _session = nil;
    _device = nil;
    _address = nil;
    atomic_store(&_avrcpOffDetail, 0);
    atomic_store(&_avrcpOffCode, AVRCP_OFF_IDLE);
    atomic_store(&_avrcpVol, 0);
    _autoQuality = NO;
    _abrCapBelowHQ = NO;
    _lastReportedAbrKbps = 0;
    atomic_store_explicit(&_abrActive, false, memory_order_relaxed);
    atomic_store_explicit(&_abrBitrateKbps, 0, memory_order_relaxed);
    atomic_store_explicit(&_abrUpgrades, 0, memory_order_relaxed);
    atomic_store_explicit(&_abrDowngrades, 0, memory_order_relaxed);
    atomic_store_explicit(&_abrBackoff, 0, memory_order_relaxed);
    atomic_store_explicit(&_abrStepFailures, 0, memory_order_relaxed);
    [NSUserDefaults.standardUserDefaults removeObjectForKey:kRecoveryKey];
}

// Hands the headphones back to macOS. If bluetoothd's reconnect doesn't bring them
// back as an audio output, falls back to the public IOBluetooth reconnect.
- (void)returnHeadphones {
    // A dead session (bluetoothd restarted) can't hand back; go straight to IOBluetooth.
    BOOL reconnected = !_session.invalidated && [_session handBack:_device];
    if (reconnected && [self waitForHeadphonesAsOutput:5]) return;
    NSLog(@"btbridge: headphones didn't come back on their own; reconnecting via IOBluetooth");
    [BridgeEngine reconnectWithIOBluetooth:_address];
    [self waitForHeadphonesAsOutput:5];
}

+ (void)reconnectWithIOBluetooth:(NSString *)address {
    // IOBluetooth wants "aa-bb-cc-dd-ee-ff".
    NSString *dashed = [address stringByReplacingOccurrencesOfString:@":" withString:@"-"];
    IOBluetoothDevice *d = [IOBluetoothDevice deviceWithAddressString:dashed];
    if (!d) return;
    if (d.isConnected) {
        [d closeConnection];
        usleep(1000 * 1000);
    }
    [d openConnection];
}

- (void)recoverFromPreviousRun {
    dispatch_async(_work, ^{
        NSDictionary *pending = [NSUserDefaults.standardUserDefaults dictionaryForKey:kRecoveryKey];
        NSString *address = pending[@"address"];
        if (!pending) return;
        if (![address isKindOfClass:NSString.class] || !isBluetoothAddress(address)) {
            [NSUserDefaults.standardUserDefaults removeObjectForKey:kRecoveryKey];
            return;
        }
        [self report:BridgeStateStopping message:@"Restoring headphones after an unclean exit…"];
        AudioDeviceID builtIn = [AudioDevices builtInOutput];
        double rate = [pending[@"builtInRate"] doubleValue];
        if (rate > 0 && builtIn != kAudioObjectUnknown) [AudioDevices setNominalRate:rate of:builtIn];
        id volObj = pending[@"builtInVolume"];
        id muteObj = pending[@"builtInMute"];
        bool hasVol = [volObj isKindOfClass:NSNumber.class];
        float vol = hasVol ? [(NSNumber *)volObj floatValue] : 0.0f;
        bool hasMute = [muteObj isKindOfClass:NSNumber.class];
        bool mute = hasMute ? ([(NSNumber *)muteObj intValue] != 0) : false;
        if (builtIn != kAudioObjectUnknown && (hasVol || hasMute)) {
            avrcp_restore_plan plan = avrcp_plan_restore(hasVol, vol, hasMute, mute);
            [self applyRestorePlan:plan toDevice:builtIn];
        }
        self->_session = [[ClassicSession alloc] initWithName:@"btbridge" error:NULL];
        self->_device = [self->_session lookupAddress:address connected:NULL error:NULL];
        self->_address = address;
        if (self->_device) [self returnHeadphones];
        else [BridgeEngine reconnectWithIOBluetooth:address];
        self->_session = nil;
        self->_device = nil;
        self->_address = nil;
        [NSUserDefaults.standardUserDefaults removeObjectForKey:kRecoveryKey];
        [self report:BridgeStateIdle message:@"Idle"];
    });
}

// Waits for macOS to recreate the headphones' own audio output device.
- (BOOL)waitForHeadphonesAsOutput:(double)seconds {
    if (!_address) return NO;
    for (double t = 0; t < seconds; t += 0.1) {
        if ([AudioDevices outputForBluetoothAddress:_address] != kAudioObjectUnknown) return YES;
        usleep(100 * 1000);
    }
    return NO;
}

#pragma mark - Diagnostics

- (NSString *)statistics {
    double secs = _started ? -_started.timeIntervalSinceNow : 0;
    double interval = _lastStats ? -_lastStats.timeIntervalSinceNow : secs;
    _lastStats = [NSDate date];
    uint32_t bits = atomic_exchange(&_peakBits, 0);
    float peak;
    memcpy(&peak, &bits, sizeof peak);
    double db = peak > 0 ? 20 * log10(peak) : -INFINITY;
    uint64_t packets = atomic_load(&_packets);
    uint64_t intervalPackets = packets - _lastPackets;
    _lastPackets = packets;
    double rate = interval > 0 ? 1 / interval : 0;
    return [NSString stringWithFormat:@"pkt/s=%.0f cap=%.0f fr/s cb/s=%.0f maxGap=%llums maxWrite=%llums "
                                      @"peak=%.1fdBFS total=%llu skipped=%llu underruns=%llu dropped=%llu "
                                      @"tx_cap=%llu/%llu tx_pkt=%llu dropped_late=%llu worst_lateness_us=%llu "
                                      @"eagain=%llu worst_stall_us=%llu splits=%llu recaps=%llu avrcp=%@ %@",
                                      intervalPackets * rate, atomic_exchange(&_capturedFrames, 0) * rate,
                                      atomic_exchange(&_callbacks, 0) * rate, atomic_exchange(&_maxCallbackGapUs, 0) / 1000,
                                      atomic_exchange(&_maxWriteUs, 0) / 1000, db, packets, atomic_load(&_skipped),
                                      atomic_load(&_underruns), atomic_load(&_ring.dropped),
                                      atomic_load(&_txCapRequested), atomic_load(&_txCapEffective),
                                      atomic_load(&_txPacketBytes), atomic_load(&_droppedLate),
                                      atomic_load(&_worstLatenessUs), atomic_load(&_eagain),
                                      atomic_load(&_worstStallUs), atomic_load(&_splits),
                                      atomic_load(&_recaps), [self avrcpStatValue], [self abrStatValue]];
}

- (BridgeTxCounters)txCounters {
    return (BridgeTxCounters){
        .packets = atomic_load_explicit(&_packets, memory_order_relaxed),
        .bytes = atomic_load_explicit(&_bytes, memory_order_relaxed),
        .droppedLate = atomic_load_explicit(&_droppedLate, memory_order_relaxed),
        .eagain = atomic_load_explicit(&_eagain, memory_order_relaxed),
        .splits = atomic_load_explicit(&_splits, memory_order_relaxed),
        .abrBitrateKbps = atomic_load_explicit(&_abrBitrateKbps, memory_order_relaxed),
    };
}

- (void)dealloc {
    if (_abrTimer) {
        dispatch_source_cancel(_abrTimer);
        _abrTimer = nil;
    }
    pthread_mutex_destroy(&_avrcpLock);
    pcm_ring_free(&_ring);
}

@end
