// SPDX-License-Identifier: GPL-3.0-only
// Small helpers over the Core Audio device list.

#import <CoreAudio/CoreAudio.h>
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface AudioDevices : NSObject

+ (AudioDeviceID)defaultOutput;
+ (BOOL)setDefaultOutput:(AudioDeviceID)device;

// The Mac's own speakers / headphone jack, or kAudioObjectUnknown if there is none.
+ (AudioDeviceID)builtInOutput;
+ (nullable NSString *)UIDOf:(AudioDeviceID)device;

// The output device macOS creates for Bluetooth headphones while it owns their audio
// (UID "AA-BB-CC-DD-EE-FF:output"), or kAudioObjectUnknown if it doesn't exist now.
+ (AudioDeviceID)outputForBluetoothAddress:(NSString *)address;

+ (double)nominalRateOf:(AudioDeviceID)device;
+ (BOOL)setNominalRate:(double)rate of:(AudioDeviceID)device;

// Output scalar volume (0.0..1.0) and mute helpers via CoreAudio (<CoreAudio/AudioHardware.h>).
+ (BOOL)readOutputVolume:(float *)outScalar of:(AudioDeviceID)device;
+ (BOOL)writeOutputVolume:(float)scalar of:(AudioDeviceID)device;
+ (BOOL)readOutputMute:(BOOL *)outMuted of:(AudioDeviceID)device;
+ (BOOL)writeOutputMute:(BOOL)muted of:(AudioDeviceID)device;

// Observes output volume and mute changes on device, invoking handler on queue.
// Returns an opaque token for removeOutputVolumeListener:, or nil if unavailable.
+ (nullable id)addOutputVolumeListenerOn:(AudioDeviceID)device
                                   queue:(dispatch_queue_t)queue
                                 handler:(void (^)(void))handler;
+ (void)removeOutputVolumeListener:(nullable id)token;

@end

NS_ASSUME_NONNULL_END
