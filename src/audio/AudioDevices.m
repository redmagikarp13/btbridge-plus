// SPDX-License-Identifier: GPL-3.0-only
#import "AudioDevices.h"

#include <math.h>
#include <unistd.h>

static const AudioObjectPropertySelector kVirtualMainVolumeSelector = 'vmvc';

static AudioObjectPropertyAddress globalAddress(AudioObjectPropertySelector sel) {
    return (AudioObjectPropertyAddress){sel, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
}

static AudioObjectPropertyAddress outputAddress(AudioObjectPropertySelector sel) {
    return (AudioObjectPropertyAddress){sel, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain};
}

static BOOL isSettableOutputAddress(AudioDeviceID device, AudioObjectPropertyAddress addr) {
    if (!AudioObjectHasProperty(device, &addr)) return NO;
    Boolean settable = false;
    return AudioObjectIsPropertySettable(device, &addr, &settable) == noErr && settable;
}

@interface AudioVolumeListenerToken : NSObject {
@public
    AudioDeviceID _device;
    dispatch_queue_t _queue;
    AudioObjectPropertyListenerBlock _block;
    AudioObjectPropertyAddress _addresses[2];
    NSUInteger _count;
}
@property(atomic, readwrite) BOOL removed;
- (void)remove;
@end

@implementation AudioVolumeListenerToken

- (void)remove {
    @synchronized(self) {
        if (self.removed) return;
        self.removed = YES;
        if (_device != kAudioObjectUnknown && _block) {
            for (NSUInteger i = 0; i < _count; i++) {
                AudioObjectRemovePropertyListenerBlock(_device, &_addresses[i], _queue, _block);
            }
        }
        _count = 0;
        _device = kAudioObjectUnknown;
        _queue = nil;
        _block = nil;
    }
}

- (void)dealloc {
    [self remove];
}

@end

static NSArray<NSNumber *> *allDevices(void) {
    AudioObjectPropertyAddress addr = globalAddress(kAudioHardwarePropertyDevices);
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &addr, 0, NULL, &size)) return @[];
    UInt32 n = size / sizeof(AudioDeviceID);
    AudioDeviceID ids[n ? n : 1];
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, ids)) return @[];
    NSMutableArray *out = [NSMutableArray arrayWithCapacity:n];
    for (UInt32 i = 0; i < n; i++) [out addObject:@(ids[i])];
    return out;
}

static BOOL hasOutput(AudioDeviceID dev) {
    AudioObjectPropertyAddress addr = {kAudioDevicePropertyStreams, kAudioObjectPropertyScopeOutput,
                                       kAudioObjectPropertyElementMain};
    UInt32 size = 0;
    return AudioObjectGetPropertyDataSize(dev, &addr, 0, NULL, &size) == 0 && size > 0;
}

static UInt32 transportOf(AudioDeviceID dev) {
    AudioObjectPropertyAddress addr = globalAddress(kAudioDevicePropertyTransportType);
    UInt32 t = 0, size = sizeof t;
    AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, &t);
    return t;
}

static NSString *stringProperty(AudioDeviceID dev, AudioObjectPropertySelector sel) {
    AudioObjectPropertyAddress addr = globalAddress(sel);
    CFStringRef s = NULL;
    UInt32 size = sizeof s;
    if (AudioObjectGetPropertyData(dev, &addr, 0, NULL, &size, &s) || !s) return nil;
    return CFBridgingRelease(s);
}

@implementation AudioDevices

+ (AudioDeviceID)defaultOutput {
    AudioObjectPropertyAddress addr = globalAddress(kAudioHardwarePropertyDefaultOutputDevice);
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof dev;
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, &size, &dev);
    return dev;
}

+ (BOOL)setDefaultOutput:(AudioDeviceID)device {
    if ([self defaultOutput] == device) return YES;
    AudioObjectPropertyAddress addr = globalAddress(kAudioHardwarePropertyDefaultOutputDevice);
    if (AudioObjectSetPropertyData(kAudioObjectSystemObject, &addr, 0, NULL, sizeof device, &device) != 0) return NO;
    // CoreAudio propagates default-route switches asynchronously.
    for (int i = 0; i < 40 && [self defaultOutput] != device; i++) usleep(25 * 1000);
    return [self defaultOutput] == device;
}

+ (nullable NSString *)UIDOf:(AudioDeviceID)device {
    return device == kAudioObjectUnknown ? nil : stringProperty(device, kAudioDevicePropertyDeviceUID);
}

+ (AudioDeviceID)builtInOutput {
    for (NSNumber *n in allDevices()) {
        AudioDeviceID dev = n.unsignedIntValue;
        if (hasOutput(dev) && transportOf(dev) == kAudioDeviceTransportTypeBuiltIn) return dev;
    }
    return kAudioObjectUnknown;
}

+ (AudioDeviceID)outputForBluetoothAddress:(NSString *)address {
    NSString *uid = [[address.uppercaseString stringByReplacingOccurrencesOfString:@":" withString:@"-"]
        stringByAppendingString:@":output"];
    for (NSNumber *n in allDevices()) {
        AudioDeviceID dev = n.unsignedIntValue;
        if ([stringProperty(dev, kAudioDevicePropertyDeviceUID) isEqualToString:uid]) return dev;
    }
    return kAudioObjectUnknown;
}

+ (double)nominalRateOf:(AudioDeviceID)device {
    AudioObjectPropertyAddress addr = globalAddress(kAudioDevicePropertyNominalSampleRate);
    Float64 rate = 0;
    UInt32 size = sizeof rate;
    AudioObjectGetPropertyData(device, &addr, 0, NULL, &size, &rate);
    return rate;
}

+ (BOOL)setNominalRate:(double)rate of:(AudioDeviceID)device {
    if (lround([self nominalRateOf:device]) == lround(rate)) return YES;
    AudioObjectPropertyAddress addr = globalAddress(kAudioDevicePropertyNominalSampleRate);
    Float64 r = rate;
    if (AudioObjectSetPropertyData(device, &addr, 0, NULL, sizeof r, &r)) return NO;
    // The change is applied asynchronously.
    for (int i = 0; i < 40 && lround([self nominalRateOf:device]) != lround(rate); i++) usleep(25 * 1000);
    return lround([self nominalRateOf:device]) == lround(rate);
}

+ (BOOL)readOutputVolume:(float *)outScalar of:(AudioDeviceID)device {
    if (!outScalar || device == kAudioObjectUnknown) return NO;
    const AudioObjectPropertySelector selectors[2] = {
        kVirtualMainVolumeSelector,
        kAudioDevicePropertyVolumeScalar,
    };
    for (int i = 0; i < 2; i++) {
        AudioObjectPropertyAddress addr = outputAddress(selectors[i]);
        if (!AudioObjectHasProperty(device, &addr)) continue;
        Float32 val = 0.0f;
        UInt32 size = sizeof(val);
        if (AudioObjectGetPropertyData(device, &addr, 0, NULL, &size, &val) == noErr &&
            size == sizeof(val) && isfinite(val)) {
            *outScalar = (float)val;
            return YES;
        }
    }
    return NO;
}

+ (BOOL)writeOutputVolume:(float)scalar of:(AudioDeviceID)device {
    if (device == kAudioObjectUnknown || !isfinite(scalar)) return NO;
    if (scalar < 0.0f) scalar = 0.0f;
    if (scalar > 1.0f) scalar = 1.0f;
    Float32 val = (Float32)scalar;
    const AudioObjectPropertySelector selectors[2] = {
        kVirtualMainVolumeSelector,
        kAudioDevicePropertyVolumeScalar,
    };
    for (int i = 0; i < 2; i++) {
        AudioObjectPropertyAddress addr = outputAddress(selectors[i]);
        if (!isSettableOutputAddress(device, addr)) continue;
        if (AudioObjectSetPropertyData(device, &addr, 0, NULL, sizeof(val), &val) == noErr) return YES;
    }
    return NO;
}

+ (BOOL)readOutputMute:(BOOL *)outMuted of:(AudioDeviceID)device {
    if (!outMuted || device == kAudioObjectUnknown) return NO;
    AudioObjectPropertyAddress addr = outputAddress(kAudioDevicePropertyMute);
    if (!AudioObjectHasProperty(device, &addr)) return NO;
    UInt32 val = 0;
    UInt32 size = sizeof(val);
    if (AudioObjectGetPropertyData(device, &addr, 0, NULL, &size, &val) != noErr || size != sizeof(val)) return NO;
    *outMuted = (val != 0);
    return YES;
}

+ (BOOL)writeOutputMute:(BOOL)muted of:(AudioDeviceID)device {
    if (device == kAudioObjectUnknown) return NO;
    AudioObjectPropertyAddress addr = outputAddress(kAudioDevicePropertyMute);
    if (!isSettableOutputAddress(device, addr)) return NO;
    UInt32 val = muted ? 1 : 0;
    return AudioObjectSetPropertyData(device, &addr, 0, NULL, sizeof(val), &val) == noErr;
}

+ (nullable id)addOutputVolumeListenerOn:(AudioDeviceID)device
                                   queue:(dispatch_queue_t)queue
                                 handler:(void (^)(void))handler {
    if (device == kAudioObjectUnknown || !queue || !handler) return nil;

    AudioObjectPropertyAddress candidates[2];
    NSUInteger candidateCount = 0;

    AudioObjectPropertyAddress vmvc = outputAddress(kVirtualMainVolumeSelector);
    AudioObjectPropertyAddress volm = outputAddress(kAudioDevicePropertyVolumeScalar);
    if (AudioObjectHasProperty(device, &vmvc)) {
        candidates[candidateCount++] = vmvc;
    } else if (AudioObjectHasProperty(device, &volm)) {
        candidates[candidateCount++] = volm;
    }

    AudioObjectPropertyAddress mute = outputAddress(kAudioDevicePropertyMute);
    if (AudioObjectHasProperty(device, &mute)) {
        candidates[candidateCount++] = mute;
    }

    if (candidateCount == 0) return nil;

    AudioVolumeListenerToken *token = [[AudioVolumeListenerToken alloc] init];
    token->_device = device;
    token->_queue = queue;

    void (^copiedHandler)(void) = [handler copy];
    __weak AudioVolumeListenerToken *weakToken = token;
    AudioObjectPropertyListenerBlock block = [^(UInt32 inNumberAddresses, const AudioObjectPropertyAddress *inAddresses) {
        AudioVolumeListenerToken *strongToken = weakToken;
        if (!strongToken || strongToken.removed) return;
        copiedHandler();
    } copy];
    token->_block = block;

    for (NSUInteger i = 0; i < candidateCount; i++) {
        OSStatus st = AudioObjectAddPropertyListenerBlock(device, &candidates[i], queue, block);
        if (st != noErr) {
            [token remove];
            return nil;
        }
        token->_addresses[token->_count++] = candidates[i];
    }
    return token;
}

+ (void)removeOutputVolumeListener:(nullable id)token {
    if (![token isKindOfClass:[AudioVolumeListenerToken class]]) return;
    [(AudioVolumeListenerToken *)token remove];
}

@end
