// SPDX-License-Identifier: GPL-3.0-only
// Test hooks, compiled in only with `make TEST_HOOKS=1` (all optional):
//   --autostart <aa:bb:cc:dd:ee:ff>   start streaming to this device at launch
//   --quality <0|1|2|3|auto|4|798|exp> HQ / SQ / MQ / Adaptive(Auto) / Experimental(798 kbps);
//                                      "3"/"auto" = Adaptive, "4"/"798"/"exp" = Exp 798 kbps
//   --rate <48000|96000>              sample rate for --autostart
//   --codec <ldac|aptx>               codec for --autostart; overrides the saved choice,
//                                     exactly as --quality/--rate override theirs
//   --duration <seconds>              stop and quit after this long
//   --stats <path>                    append a statistics line every second

#import "AppDelegate.h"

#include <mach/mach_time.h>
#include <stdatomic.h>

#import <CoreAudio/CoreAudio.h>
#import <IOBluetooth/IOBluetooth.h>

#import "BridgeEngine.h"
#import "SystemAudioTap.h"
#include "a2dp_codec.h" // the vtable contract; also reaches us through BridgeEngine.h
#include "tx_meter.h"

// The aptX adapter header pulls in <libavcodec/*>, so it is included only in the flavor that
// linked FFmpeg: `make aptx-app` adds -DBTBRIDGE_HAVE_APTX=1, the default $(APP) rule does not.
// Same pattern as tools/tone.m:29-31 (spec 003 plan D-C'), so a machine without libavcodec still
// builds the app, LDAC-only.
#ifdef BTBRIDGE_HAVE_APTX
#include <dlfcn.h>
#include <stdlib.h>
#include "a2dp_codec_aptx.h"
#endif

#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
extern void btbridge_register_extra_codecs(void);
#endif

static NSString *const kDeviceKey = @"deviceAddress";
static NSString *const kCodecKey = @"codec";
static NSString *const kSupportedCodecsKey = @"supportedCodecsByDevice";
static NSString *const kCodecByDeviceKey = @"codecByDevice";
static NSString *const kQualityKey = @"quality";
static NSString *const kRateKey = @"sampleRate";
static NSString *const kShowBitrateKey = @"showBitrateInMenuBar";
static NSString *const kTxMeterIdleTitle = @"TX Mac→BT: — (não mede RF)";
static NSString *const kSwitchingCodecMessage = @"Switching codec…";
// Mirrors the retry settle window in BridgeEngine.m:328 (usleep(800 * 1000)).
static const uint64_t kCodecSwitchSettleMs = 800;
static const uint64_t kMacCodecProbeCooldownUs = 15000000ULL;
static const uint64_t kMacCodecPostStopDelaySec = 3;
static const uint64_t kMacCodecProbeTimeoutSec = 8;
static const NSUInteger kMacCodecProbeMaxBytes = 1024U * 1024U;
static const NSUInteger kMacCodecProbeChunkBytes = 16U * 1024U;

static NSString *normalizeBluetoothAddress(NSString *addr) {
    return [[addr stringByReplacingOccurrencesOfString:@":" withString:@"-"] lowercaseString];
}

static uint64_t monotonicNowUs(void) {
    static mach_timebase_info_data_t tb;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        mach_timebase_info(&tb);
    });
    if (tb.denom == 0) return 0;
    return (uint64_t)(((__uint128_t)mach_absolute_time() * tb.numer) / tb.denom / 1000U);
}

@interface AppDelegate () <NSMenuDelegate>
@end

@implementation AppDelegate {
    NSStatusItem *_item;
    NSMenu *_menu;
    NSMenuItem *_statusLine;
    NSMenuItem *_txMeterLine;
    NSMenuItem *_showBitrateItem;
    NSMenuItem *_toggle;
    NSMenu *_devicesMenu;
    NSMenuItem *_detectCodecsItem;
    NSMenu *_codecMenu;
    NSMenuItem *_qualityItem;
    NSMenu *_qualityMenu;
    NSMenuItem *_aptxNote;
    NSMenu *_rateMenu;
    BridgeEngine *_engine;
    BridgeState _state;
    NSString *_message;
    NSString *_codecOverride;
    NSFileHandle *_stats;
    NSTimer *_statsTimer;
    NSTimer *_txTimer;
    tx_meter_counters _lastTxCounters;
    BOOL _hasLastTxCounters;
    uint64_t _lastTxTickUs;
    int _lastBarAbrKbps;
    NSString *_lastBarTitle;
    NSString *_macCodecLabel;
    BOOL _macCodecProbeRunning;
    BOOL _macCodecProbePendingForce;
    uint64_t _macCodecProbeGen;
    uint64_t _lastMacCodecProbeUs;
    NSTask *_macCodecTask;
    dispatch_source_t _macCodecTimeoutTimer;
    atomic_bool _terminating;
    BOOL _pendingRestart;
    uint64_t _restartToken;
}

- (NSString *)argument:(NSString *)flag {
#if BTBRIDGE_TEST_HOOKS
    NSArray *args = NSProcessInfo.processInfo.arguments;
    NSUInteger i = [args indexOfObject:flag];
    return i != NSNotFound && i + 1 < args.count ? args[i + 1] : nil;
#else
    return nil;
#endif
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    _engine = [BridgeEngine new];
    _message = @"Idle";
    __weak AppDelegate *weakSelf = self;
    _engine.onStateChange = ^(BridgeState state, NSString *message) {
        [weakSelf engineState:state message:message];
    };
    _engine.onDiscoveredCodecs = ^(NSString *address, NSArray<NSString *> *codecKeys) {
        AppDelegate *strongSelf = weakSelf;
        if (!strongSelf) return;
        [strongSelf saveSupportedCodecKeys:codecKeys forDevice:address];
        [strongSelf refresh];
    };
#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
    btbridge_register_extra_codecs();
#endif
    [self buildMenu];
    [_engine recoverFromPreviousRun];
    [self scheduleMacCodecProbeForce:YES];

    // The Bluetooth link doesn't survive sleep; hand the headphones back cleanly first.
    // Blocking here is intended: macOS waits (up to ~30 s) for this handler to return.
    [NSWorkspace.sharedWorkspace.notificationCenter addObserverForName:NSWorkspaceWillSleepNotification
                                                                object:nil
                                                                 queue:NSOperationQueue.mainQueue
                                                            usingBlock:^(NSNotification *n) {
                                                                AppDelegate *strongSelf = weakSelf;
                                                                if (!strongSelf) return;
                                                                [strongSelf cancelPendingRestart];
                                                                if (strongSelf->_engine.state != BridgeStateIdle) {
                                                                    [strongSelf->_engine stopAndWait];
                                                                } else if ([strongSelf->_message isEqualToString:kSwitchingCodecMessage]) {
                                                                    strongSelf->_message = @"Idle";
                                                                    [strongSelf refresh];
                                                                }
                                                            }];

    NSString *statsPath = [self argument:@"--stats"];
    if (statsPath) {
        [[NSFileManager defaultManager] createFileAtPath:statsPath contents:nil attributes:nil];
        _stats = [NSFileHandle fileHandleForWritingAtPath:statsPath];
        _statsTimer = [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *t) {
            [weakSelf writeStats];
        }];
    }
    // Get the audio-capture prompt out of the way before anything touches the headphones.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [SystemAudioTap requestPermission];
        dispatch_async(dispatch_get_main_queue(), ^{
            [weakSelf autostartIfRequested];
        });
    });
}

- (void)autostartIfRequested {
    NSString *autostart = [self argument:@"--autostart"];
    if (!autostart) return;
    NSString *duration = [self argument:@"--duration"];
    if (duration)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(duration.doubleValue * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
                           [NSApp terminate:nil];
                       });
    NSString *r = [self argument:@"--rate"], *c = [self argument:@"--codec"];
    // --codec wins over the saved choice exactly as --quality and --rate win over theirs; an
    // unavailable name is refused before the engine is called, never substituted (spec 010 REQ-4).
    const a2dp_codec_vtable *codec = [AppDelegate vtableForName:c ?: self.codecName];
    if (!codec) return;
    int quality = [self quality];
#if BTBRIDGE_TEST_HOOKS
    // --quality is parsed, not coerced: an invalid step is refused here — before the engine, before
    // Bluetooth — and never silently mapped to a default (spec 015 REQ-4, Art. VI). "auto"/"3" reach
    // the engine as BRIDGE_QUALITY_AUTO rather than intValue's 0 = High.
    NSString *q = [self argument:@"--quality"];
    if (codec != &a2dp_codec_ldac && codec->step_quality != NULL) {
        if (q) NSLog(@"BTBridge: ignoring --quality \"%@\" for auto codec \"%s\"", q, codec->name);
        quality = BRIDGE_QUALITY_AUTO;
    } else if (q && ![AppDelegate parseQualityArgument:q value:&quality]) {
        return;
    }
#else
    if (codec != &a2dp_codec_ldac && codec->step_quality != NULL) quality = BRIDGE_QUALITY_AUTO;
#endif
    if (c.length) {
        _codecOverride = c.lowercaseString;
        [self refresh];
    }
    [_engine startWithAddress:autostart codec:codec quality:quality
                   sampleRate:r ? r.intValue : [self sampleRate]];
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    [self cancelPendingRestart];
    if (_engine.state == BridgeStateIdle) {
        [self writeStats];
        return NSTerminateNow;
    }
    // Give the headphones back to macOS first (off the main thread), then quit again.
    // NSTerminateLater isn't used: its reply block never got serviced on the main queue.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        [self->_engine stopAndWait];
        dispatch_async(dispatch_get_main_queue(), ^{
            [NSApp terminate:nil];
        });
    });
    return NSTerminateCancel;
}

- (void)applicationWillTerminate:(NSNotification *)note {
    atomic_store(&_terminating, true);
    [self cancelPendingRestart];
    [self stopTxTimer];
    [self terminateMacCodecTask];
}

- (void)dealloc {
    [self cancelPendingRestart];
    [self stopTxTimer];
    if (_macCodecTimeoutTimer) {
        dispatch_source_cancel(_macCodecTimeoutTimer);
        _macCodecTimeoutTimer = nil;
    }
    if (_macCodecTask && _macCodecTask.isRunning) {
        [_macCodecTask terminate];
    }
    _macCodecTask = nil;
}

- (void)terminateMacCodecTask {
    if (_macCodecTimeoutTimer) {
        dispatch_source_cancel(_macCodecTimeoutTimer);
        _macCodecTimeoutTimer = nil;
    }
    NSTask *task = nil;
    @synchronized(self) {
        task = _macCodecTask;
        _macCodecTask = nil;
    }
    if (task && task.isRunning) {
        [task terminate];
    }
}

- (void)cancelPendingRestart {
    _pendingRestart = NO;
    _restartToken++;
}

- (void)writeStats {
    if (!_stats) return;
    NSString *line = [NSString stringWithFormat:@"%@ state=%ld %@ | %@\n", [NSDate date], (long)_state, _message,
                                                [_engine statistics]];
    [_stats writeData:[line dataUsingEncoding:NSUTF8StringEncoding]];
}

#pragma mark - Settings

- (NSString *)deviceAddress {
    return [NSUserDefaults.standardUserDefaults stringForKey:kDeviceKey];
}

- (int)quality {
    // Valid range is 0..BRIDGE_QUALITY_AUTO_CAP_660 (3 = Auto, 4 = Experimental 798 kbps,
    // 5 = Auto <= 660 kbps). Missing key defaults to Auto; an explicitly saved 0 (HQ 990) is preserved.
    NSNumber *raw = [NSUserDefaults.standardUserDefaults objectForKey:kQualityKey];
    if (!raw || ![raw isKindOfClass:NSNumber.class]) return BRIDGE_QUALITY_AUTO;
    NSInteger q = raw.integerValue;
    return (q >= 0 && q <= BRIDGE_QUALITY_AUTO_CAP_660) ? (int)q : BRIDGE_QUALITY_AUTO;
}

- (int)sampleRate {
    NSInteger rate = [NSUserDefaults.standardUserDefaults integerForKey:kRateKey];
    return rate == 96000 ? 96000 : 48000;
}

- (BOOL)showBitrateInMenuBar {
    NSNumber *raw = [NSUserDefaults.standardUserDefaults objectForKey:kShowBitrateKey];
    if (!raw || ![raw isKindOfClass:NSNumber.class]) return YES;
    return raw.boolValue;
}

- (void)toggleShowBitrate:(NSMenuItem *)sender {
    BOOL next = !self.showBitrateInMenuBar;
    [NSUserDefaults.standardUserDefaults setBool:next forKey:kShowBitrateKey];
    [self refresh];
}

- (BOOL)hasConnectedAudioDevice {
    AudioObjectPropertyAddress devsAddr = {
        kAudioHardwarePropertyDevices,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    UInt32 size = 0;
    if (AudioObjectGetPropertyDataSize(kAudioObjectSystemObject, &devsAddr, 0, NULL, &size) != noErr ||
        size < sizeof(AudioDeviceID)) {
        return NO;
    }
    AudioDeviceID *devs = (AudioDeviceID *)malloc(size);
    if (!devs) return NO;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &devsAddr, 0, NULL, &size, devs) != noErr) {
        free(devs);
        return NO;
    }

    NSString *selected = self.deviceAddress;
    NSString *selectedNorm = selected.length ? normalizeBluetoothAddress(selected) : nil;
    UInt32 count = size / (UInt32)sizeof(AudioDeviceID);
    AudioObjectPropertyAddress transportAddr = {
        kAudioDevicePropertyTransportType,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };
    AudioObjectPropertyAddress outStreamsAddr = {
        kAudioDevicePropertyStreams,
        kAudioObjectPropertyScopeOutput,
        kAudioObjectPropertyElementMain,
    };
    AudioObjectPropertyAddress uidAddr = {
        kAudioDevicePropertyDeviceUID,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain,
    };

    for (UInt32 i = 0; i < count; i++) {
        AudioDeviceID dev = devs[i];
        UInt32 transport = 0;
        UInt32 tSize = sizeof(transport);
        if (AudioObjectGetPropertyData(dev, &transportAddr, 0, NULL, &tSize, &transport) != noErr ||
            transport != kAudioDeviceTransportTypeBluetooth) {
            continue;
        }
        UInt32 outSize = 0;
        if (AudioObjectGetPropertyDataSize(dev, &outStreamsAddr, 0, NULL, &outSize) != noErr ||
            outSize / sizeof(AudioStreamID) == 0) {
            continue;
        }
        if (!selectedNorm.length) {
            free(devs);
            return YES;
        }
        CFStringRef uid = NULL;
        UInt32 uidSize = sizeof(uid);
        if (AudioObjectGetPropertyData(dev, &uidAddr, 0, NULL, &uidSize, &uid) == noErr && uid) {
            NSString *uidStr = (__bridge NSString *)uid;
            BOOL matched = NO;
            if (uidStr.length >= selectedNorm.length) {
                NSString *prefix = [uidStr substringToIndex:selectedNorm.length];
                BOOL atBoundary = (uidStr.length == selectedNorm.length) ||
                                  ([uidStr characterAtIndex:selectedNorm.length] == ':');
                matched = atBoundary && [normalizeBluetoothAddress(prefix) isEqualToString:selectedNorm];
            }
            CFRelease(uid);
            if (matched) {
                free(devs);
                return YES;
            }
        }
    }
    free(devs);
    return NO;
}

- (BOOL)clearMacCodecState {
    BOOL changed = NO;
    if (_macCodecLabel != nil) {
        _macCodecLabel = nil;
        changed = YES;
    }
    if ([_message hasPrefix:@"Idle · macOS:"]) {
        _message = @"Idle";
        changed = YES;
    }
    return changed;
}

+ (const a2dp_codec_vtable *)defaultExtraCodec {
#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
    const a2dp_codec_vtable *ext = a2dp_codec_registered_at(0);
    return (ext && ext->name && ext->name[0]) ? ext : NULL;
#else
    return NULL;
#endif
}

- (NSArray<NSString *> *)supportedCodecKeysForDevice:(NSString *)addr {
    if (!addr.length) return @[];
    NSDictionary *map = [NSUserDefaults.standardUserDefaults dictionaryForKey:kSupportedCodecsKey];
    if (![map isKindOfClass:NSDictionary.class]) return @[];
    NSArray *raw = map[normalizeBluetoothAddress(addr)];
    if (![raw isKindOfClass:NSArray.class]) return @[];
    NSMutableArray<NSString *> *keys = [NSMutableArray arrayWithCapacity:raw.count];
    for (id entry in raw) {
        if ([entry isKindOfClass:NSString.class] && [(NSString *)entry length] > 0) {
            [keys addObject:entry];
        }
    }
    return keys;
}

- (void)saveSupportedCodecKeys:(NSArray<NSString *> *)keys forDevice:(NSString *)addr {
    if (!addr.length || keys.count == 0) return;
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSDictionary *existing = [defaults dictionaryForKey:kSupportedCodecsKey];
    NSMutableDictionary *map = [existing isKindOfClass:NSDictionary.class]
                                   ? [existing mutableCopy]
                                   : [NSMutableDictionary dictionary];
    map[normalizeBluetoothAddress(addr)] = [keys copy];
    [defaults setObject:map forKey:kSupportedCodecsKey];
}

- (nullable NSString *)codecKeyForVtable:(const a2dp_codec_vtable *)vt {
    if (!vt) return nil;
    char buf[A2DP_CODEC_IDENTITY_KEY_CAP];
    if (!a2dp_codec_identity_key(vt->codec_type, vt->vendor_id, vt->vendor_codec_id, buf, sizeof buf)) {
        return nil;
    }
    return @(buf);
}

- (NSString *)codecName {
    if (_codecOverride.length) return _codecOverride.lowercaseString;
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSString *selected = self.deviceAddress;
    if (selected.length) {
        NSDictionary *byDevice = [defaults dictionaryForKey:kCodecByDeviceKey];
        if ([byDevice isKindOfClass:NSDictionary.class]) {
            id devCodec = byDevice[normalizeBluetoothAddress(selected)];
            if ([devCodec isKindOfClass:NSString.class] && [(NSString *)devCodec length]) {
                return [(NSString *)devCodec lowercaseString];
            }
        }
    }
    NSString *name = [defaults stringForKey:kCodecKey];
    // No key written means the user never chose: use the first externally registered codec when
    // present, otherwise LDAC stays the default (spec 010 REQ-4). The stored value is normalised to
    // lower case so a legacy or externally-written mixed-case name ("LDAC", "aptX") still drives the
    // menu checkmark and the aptX UI on the same comparison vtableForName uses (spec 010 T3 review, M-2).
    if (name.length) return name.lowercaseString;
    const a2dp_codec_vtable *ext = [AppDelegate defaultExtraCodec];
    return ext ? @(ext->name).lowercaseString : @"ldac";
}

#pragma mark - Codec

// Runtime presence check for libavcodec. Outside BTBRIDGE_HAVE_APTX no dynamic lookup runs at all.
// Avoids weak-symbol address comparisons (which can crash under some linking modes).
+ (BOOL)ffmpegPresent {
#ifdef BTBRIDGE_HAVE_APTX
#if BTBRIDGE_TEST_HOOKS
    if (getenv("BTBRIDGE_FORCE_NO_FFMPEG") != NULL) return NO;
#endif
    return dlsym(RTLD_DEFAULT, "avcodec_find_encoder_by_name") != NULL;
#else
    return NO;
#endif
}

// name -> vtable: the same table tools/tone.m runs on its codec argument. "ldac" is always
// available; "aptx" only when compiled with BTBRIDGE_HAVE_APTX and libavcodec is present at
// runtime; extra codecs only when registered via BTBRIDGE_HAVE_EXTRA_CODECS. Checked here,
// before any Bluetooth side effect, so an unavailable or unknown name fails without taking over
// the headphones — and never falls back to LDAC in silence.
+ (const a2dp_codec_vtable *)vtableForName:(NSString *)name logFailure:(BOOL)logFailure {
    // Accept the name case-insensitively, matching the codecName getter, so an available codec is
    // never refused for spelling alone ("aptX" vs "aptx"); the refusal logs the caller's original
    // text below so a genuine typo stays visible (spec 010 T3 review, M-2).
    NSString *key = name.lowercaseString;
    if ([key isEqualToString:@"ldac"]) return &a2dp_codec_ldac;
    if ([key isEqualToString:@"aptx"]) {
#ifdef BTBRIDGE_HAVE_APTX
        if ([self ffmpegPresent]) return &a2dp_codec_aptx;
#endif
        if (logFailure)
            NSLog(@"BTBridge: codec \"aptx\" unavailable: build with ffmpeg (pkg-config libavcodec)");
        return NULL;
    }
#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
    const a2dp_codec_vtable *ext = a2dp_codec_find_by_name(key.UTF8String);
    if (ext) return ext;
    if (logFailure)
        NSLog(@"BTBridge: unknown codec \"%@\" (valid: ldac, aptx, or a registered codec)", name);
#else
    if (logFailure)
        NSLog(@"BTBridge: unknown codec \"%@\" (valid: ldac, aptx)", name);
#endif
    return NULL;
}

+ (const a2dp_codec_vtable *)vtableForName:(NSString *)name {
    return [self vtableForName:name logFailure:YES];
}

#if BTBRIDGE_TEST_HOOKS
// --quality hook (spec 015 REQ-4). Same refuse-before-the-engine discipline as vtableForName
// above: an unrecognised step is logged with the caller's original text and reported as a failure
// so autostartIfRequested returns without ever reaching _engine / Bluetooth (Art. VI). "auto"
// (any case) and "3" both map to BRIDGE_QUALITY_AUTO; [NSString intValue] is deliberately NOT used
// because [@"auto" intValue] == 0 would silently pick High (990 kbps) instead of Adaptive.
+ (BOOL)parseQualityArgument:(NSString *)arg value:(int *)outQuality {
    if (outQuality) *outQuality = 0;
    if (!arg) return NO;
    NSString *key = arg.lowercaseString;
    if ([key isEqualToString:@"auto"]) {
        if (outQuality) *outQuality = BRIDGE_QUALITY_AUTO;
        return YES;
    }
    if ([key isEqualToString:@"0"] || [key isEqualToString:@"1"] || [key isEqualToString:@"2"]) {
        if (outQuality) *outQuality = (int)key.integerValue;
        return YES;
    }
    if ([key isEqualToString:@"3"]) {
        if (outQuality) *outQuality = BRIDGE_QUALITY_AUTO;
        return YES;
    }
    if ([key isEqualToString:@"4"] || [key isEqualToString:@"798"] || [key isEqualToString:@"exp"]) {
        if (outQuality) *outQuality = BRIDGE_QUALITY_EXP_798;
        return YES;
    }
    if ([key isEqualToString:@"5"] || [key isEqualToString:@"auto660"]) {
        if (outQuality) *outQuality = BRIDGE_QUALITY_AUTO_CAP_660;
        return YES;
    }
    NSLog(@"BTBridge: unknown quality \"%@\" (valid: 0, 1, 2, 3, auto, 4, 798, exp, 5, auto660)", arg);
    return NO;
}
#endif

#pragma mark - Menu

- (void)buildMenu {
    _item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    _menu = [NSMenu new];
    // AppKit re-enables items with non-nil action unless autoenablesItems is NO (no validateMenuItem:).
    _menu.autoenablesItems = NO;
    _menu.delegate = self;

    _statusLine = [[NSMenuItem alloc] initWithTitle:@"" action:nil keyEquivalent:@""];
    _statusLine.enabled = NO;
    [_menu addItem:_statusLine];
    _txMeterLine = [[NSMenuItem alloc] initWithTitle:kTxMeterIdleTitle action:nil keyEquivalent:@""];
    _txMeterLine.enabled = NO;
    [_menu addItem:_txMeterLine];
    _showBitrateItem = [[NSMenuItem alloc] initWithTitle:@"Show bitrate in menu bar"
                                                  action:@selector(toggleShowBitrate:)
                                           keyEquivalent:@""];
    _showBitrateItem.target = self;
    [_menu addItem:_showBitrateItem];
    [_menu addItem:NSMenuItem.separatorItem];

    _toggle = [[NSMenuItem alloc] initWithTitle:@"" action:@selector(toggle:) keyEquivalent:@""];
    _toggle.target = self;
    [_menu addItem:_toggle];

    NSMenuItem *devices = [[NSMenuItem alloc] initWithTitle:@"Headphones" action:nil keyEquivalent:@""];
    _devicesMenu = [NSMenu new];
    _devicesMenu.autoenablesItems = NO;
    devices.submenu = _devicesMenu;
    [_menu addItem:devices];

    _detectCodecsItem = [[NSMenuItem alloc] initWithTitle:@"Detect codecs (interrupts audio)…"
                                                   action:@selector(detectCodecs:)
                                            keyEquivalent:@""];
    _detectCodecsItem.target = self;
    [_menu addItem:_detectCodecsItem];

    // Codec picker (spec 010 REQ-4). After Headphones, before the quality ladder: what you pick
    // here renames the rest of the menu.
    NSMenuItem *codec = [[NSMenuItem alloc] initWithTitle:@"Codec" action:nil keyEquivalent:@""];
    _codecMenu = [NSMenu new];
    // AppKit re-enables items with non-nil action unless autoenablesItems is NO (no validateMenuItem:).
    _codecMenu.autoenablesItems = NO;
    NSArray *codecTitles = @[ @"LDAC", @"aptX (classic, 384 kbps)" ];
    NSArray *codecNames = @[ @"ldac", @"aptx" ];
    for (NSUInteger i = 0; i < codecTitles.count; i++) {
        NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:codecTitles[i] action:@selector(pickCodec:) keyEquivalent:@""];
        m.target = self;
        m.representedObject = codecNames[i];
        if ([codecNames[i] isEqualToString:@"aptx"] && ![AppDelegate ffmpegPresent]) {
            // Without libavcodec (build-time or runtime) the aptX item is added disabled with the
            // reason line under it, never dropped: the user sees the option exists and why this
            // binary cannot offer it (spec 010 REQ-4/REQ-6, mirroring the tone's refusal that
            // names pkg-config). NSMenuItem.subtitle would fit better but needs macOS 14.4
            // (MIN_MACOS is 14.2), so the reason is a second disabled item.
            m.enabled = NO;
            m.action = nil;
            m.target = nil;
            [_codecMenu addItem:m];
            NSMenuItem *why = [[NSMenuItem alloc] initWithTitle:@"aptX unavailable: build with ffmpeg (pkg-config libavcodec)"
                                                         action:nil
                                                  keyEquivalent:@""];
            why.enabled = NO;
            [_codecMenu addItem:why];
            continue;
        }
        [_codecMenu addItem:m];
    }
#ifdef BTBRIDGE_HAVE_EXTRA_CODECS
    size_t extraCount = a2dp_codec_registered_count();
    for (size_t i = 0; i < extraCount; i++) {
        const a2dp_codec_vtable *vt = a2dp_codec_registered_at(i);
        if (!vt || !vt->name || !vt->name[0]) continue;
        NSString *title = @(vt->name);
        NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:title action:@selector(pickCodec:) keyEquivalent:@""];
        m.target = self;
        m.representedObject = title.lowercaseString;
        [_codecMenu addItem:m];
    }
#endif
    codec.submenu = _codecMenu;
    [_menu addItem:codec];

    NSMenuItem *quality = [[NSMenuItem alloc] initWithTitle:@"LDAC Quality" action:nil keyEquivalent:@""];
    _qualityItem = quality;
    _qualityMenu = [NSMenu new];
    _qualityMenu.autoenablesItems = NO;
    // aptX has no quality ladder: this disabled line replaces it while aptX is selected,
    // mirroring the notice tone prints (tools/tone.m:315-316; spec 003 E3: CBR 384 kbps fixed).
    _aptxNote = [[NSMenuItem alloc] initWithTitle:@"aptX is fixed 384 kbps" action:nil keyEquivalent:@""];
    _aptxNote.enabled = NO;
    _aptxNote.hidden = YES;
    [_qualityMenu addItem:_aptxNote];
    NSArray *names = @[ @"High (990 kbps)", @"Standard (660 kbps)", @"Connection-first (330 kbps)",
                        @"Adaptive (Auto)", @"Experimental (798 kbps)" ];
    NSArray<NSDictionary<NSString *, id> *> *qualities = @[
        @{@"title" : names[0], @"tag" : @0},
        @{@"title" : names[1], @"tag" : @1},
        @{@"title" : names[2], @"tag" : @2},
        @{@"title" : names[3], @"tag" : @(BRIDGE_QUALITY_AUTO)},
        @{@"title" : @"Auto (≤660 kbps)", @"tag" : @(BRIDGE_QUALITY_AUTO_CAP_660)},
        @{@"title" : names[4], @"tag" : @(BRIDGE_QUALITY_EXP_798)},
    ];
    for (NSDictionary<NSString *, id> *entry in qualities) {
        NSMenuItem *q = [[NSMenuItem alloc] initWithTitle:entry[@"title"]
                                                   action:@selector(pickQuality:)
                                            keyEquivalent:@""];
        q.target = self;
        q.tag = [entry[@"tag"] integerValue];
        [_qualityMenu addItem:q];
    }
    quality.submenu = _qualityMenu;
    [_menu addItem:quality];

    NSMenuItem *rate = [[NSMenuItem alloc] initWithTitle:@"Sample Rate" action:nil keyEquivalent:@""];
    _rateMenu = [NSMenu new];
    _rateMenu.autoenablesItems = NO;
    for (NSNumber *hz in @[ @48000, @96000 ]) {
        NSMenuItem *r = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"%d kHz", hz.intValue / 1000]
                                                   action:@selector(pickRate:)
                                            keyEquivalent:@""];
        r.target = self;
        r.tag = hz.integerValue;
        [_rateMenu addItem:r];
    }
    rate.submenu = _rateMenu;
    [_menu addItem:rate];

    [_menu addItem:NSMenuItem.separatorItem];
    [_menu addItemWithTitle:@"Quit BTBridge+" action:@selector(terminate:) keyEquivalent:@"q"];
    _item.menu = _menu;
    [self refresh];
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    [self scheduleMacCodecProbeForce:NO];
    [self refresh];
}

- (void)refresh {
    BOOL streaming = _state == BridgeStateStreaming;
    BOOL busy = _state == BridgeStateConnecting || _state == BridgeStateStopping;
    BOOL showBitrate = self.showBitrateInMenuBar;
    BOOL audioConnected = [self hasConnectedAudioDevice];
    if (_state == BridgeStateIdle && !audioConnected) {
        if ([self clearMacCodecState]) {
            _macCodecProbeGen++;
        }
    }
    NSString *codecName = self.codecName;
    BOOL aptx = [codecName isEqualToString:@"aptx"];
    const a2dp_codec_vtable *active = [AppDelegate vtableForName:codecName logFailure:NO];
    BOOL fixedExtra = !aptx && active != NULL && active->step_quality == NULL;
    BOOL allows96k = !aptx && (active == NULL || active == &a2dp_codec_ldac);
    NSString *symbol = streaming ? @"headphones.circle.fill" : @"headphones";
    _item.button.image = [NSImage imageWithSystemSymbolName:symbol accessibilityDescription:@"BTBridge+"];
    if (!showBitrate) {
        _item.button.title = @"";
    } else if (streaming) {
        _item.button.title = _lastBarTitle.length ? _lastBarTitle : @"";
    } else if (_state == BridgeStateIdle && audioConnected && _macCodecLabel.length) {
        _item.button.title = [@" " stringByAppendingString:_macCodecLabel];
    } else {
        _item.button.title = @"";
    }
    _showBitrateItem.state = showBitrate ? NSControlStateValueOn : NSControlStateValueOff;
    _statusLine.title = _message;
    if (streaming) {
        _toggle.title = @"Stop";
    } else if (aptx) {
        _toggle.title = @"Start aptX";
    } else if (active && active != &a2dp_codec_ldac && active->name && active->name[0]) {
        _toggle.title = [NSString stringWithFormat:@"Start %s", active->name];
    } else {
        _toggle.title = @"Start LDAC";
    }
    _toggle.enabled = !busy && (streaming || self.deviceAddress != nil);
    _detectCodecsItem.enabled = !streaming && !busy && self.deviceAddress != nil && audioConnected;

    [_devicesMenu removeAllItems];
    NSString *selected = self.deviceAddress;
    for (IOBluetoothDevice *d in IOBluetoothDevice.pairedDevices) {
        if (d.deviceClassMajor != kBluetoothDeviceClassMajorAudio) continue;
        NSMenuItem *mi = [[NSMenuItem alloc] initWithTitle:d.name ?: d.addressString
                                                    action:@selector(pickDevice:)
                                             keyEquivalent:@""];
        mi.target = self;
        mi.representedObject = d.addressString;
        mi.state = [d.addressString caseInsensitiveCompare:selected ?: @""] == NSOrderedSame ? NSControlStateValueOn
                                                                                             : NSControlStateValueOff;
        mi.enabled = !streaming && !busy;
        [_devicesMenu addItem:mi];
    }
    if (!_devicesMenu.numberOfItems) {
        NSMenuItem *none = [_devicesMenu addItemWithTitle:@"No paired headphones" action:nil keyEquivalent:@""];
        none.enabled = NO;
    }

    NSArray<NSString *> *supported = [self supportedCodecKeysForDevice:selected];
    for (NSMenuItem *m in _codecMenu.itemArray) {
        const a2dp_codec_vtable *itemCodec = m.representedObject
                                                 ? [AppDelegate vtableForName:m.representedObject logFailure:NO]
                                                 : NULL;
        BOOL match = (active != NULL && itemCodec == active) || [m.representedObject isEqual:codecName];
        m.state = match ? NSControlStateValueOn : NSControlStateValueOff;
        // Items with action == nil (the unavailable aptX row and its reason line) stay disabled
        // always; valid items are locked during Connecting/Stopping to avoid a stop/start race,
        // and disabled when the selected device's cached endpoint list excludes them.
        BOOL supportedByDevice = YES;
        if (supported.count > 0 && itemCodec != NULL) {
            NSString *itemKey = [self codecKeyForVtable:itemCodec];
            if (itemKey && ![supported containsObject:itemKey]) supportedByDevice = NO;
        }
        m.enabled = (m.action != nil) && !busy && supportedByDevice;
    }

    // The quality item names the active codec; aptX, fixed-rate extra codecs, and non-LDAC
    // auto-ABR codecs hide LDAC's ladder and show a disabled note instead (spec 010 REQ-4).
    BOOL nonLdacAuto = active != NULL && active != &a2dp_codec_ldac && active->step_quality != NULL;
    BOOL hideLadder = aptx || fixedExtra || nonLdacAuto;
    if (aptx) {
        _qualityItem.title = @"aptX Quality";
        _aptxNote.title = @"aptX is fixed 384 kbps";
    } else if (fixedExtra) {
        _qualityItem.title = [NSString stringWithFormat:@"%s Quality", active->name];
        _aptxNote.title = @"Fixed mode (no quality ladder)";
    } else if (nonLdacAuto) {
        _qualityItem.title = [NSString stringWithFormat:@"%s Quality", active->name];
        _aptxNote.title = @"Auto (ABR)";
    } else {
        _qualityItem.title = @"LDAC Quality";
    }
    _aptxNote.hidden = !hideLadder;
    for (NSMenuItem *q in _qualityMenu.itemArray) {
        if (q == _aptxNote) continue;
        q.hidden = hideLadder;
        q.state = q.tag == self.quality ? NSControlStateValueOn : NSControlStateValueOff;
        q.enabled = !streaming && !busy;
    }
    for (NSMenuItem *r in _rateMenu.itemArray) {
        r.state = r.tag == self.sampleRate ? NSControlStateValueOn : NSControlStateValueOff;
        // aptX classic and non-LDAC extra codecs do not offer 96 kHz; keeping !aptx ensures the
        // guard holds even when vtableForName:@"aptx" returns NULL without FFmpeg (spec 010 REQ-4).
        r.enabled = !streaming && !busy && (r.tag != 96000 || allows96k);
    }
}

- (tx_meter_counters)readTxMeterCounters {
    BridgeTxCounters c = [_engine txCounters];
    return (tx_meter_counters){
        .packets = c.packets,
        .dropped_late = c.droppedLate,
        .eagain = c.eagain,
        .splits = c.splits,
        .bytes = c.bytes,
    };
}

- (void)startTxTimer {
    if (_txTimer) return;
    _lastTxCounters = [self readTxMeterCounters];
    _hasLastTxCounters = YES;
    _lastTxTickUs = monotonicNowUs();
    _lastBarAbrKbps = 0;
    _lastBarTitle = @"";
    __weak AppDelegate *weakSelf = self;
    _txTimer = [NSTimer timerWithTimeInterval:1.0 repeats:YES block:^(NSTimer *t) {
        [weakSelf updateTxMeter];
    }];
    [NSRunLoop.mainRunLoop addTimer:_txTimer forMode:NSRunLoopCommonModes];
}

- (void)stopTxTimer {
    [_txTimer invalidate];
    _txTimer = nil;
    _hasLastTxCounters = NO;
    _lastTxTickUs = 0;
    _lastBarAbrKbps = 0;
    _lastBarTitle = nil;
}

- (void)updateTxMeter {
    uint64_t nowUs = monotonicNowUs();
    uint64_t elapsedMs = (_hasLastTxCounters && _lastTxTickUs > 0 && nowUs > _lastTxTickUs)
                             ? (nowUs - _lastTxTickUs) / 1000ULL
                             : 0;
    _lastTxTickUs = nowUs;

    BridgeTxCounters c = [_engine txCounters];
    tx_meter_counters cur = {
        .packets = c.packets,
        .dropped_late = c.droppedLate,
        .eagain = c.eagain,
        .splits = c.splits,
        .bytes = c.bytes,
    };
    tx_meter_counters win = _hasLastTxCounters ? tx_meter_delta(cur, _lastTxCounters) : cur;
    _lastTxCounters = cur;
    _hasLastTxCounters = YES;

    char buf[256];
    tx_meter_format_ex(buf, sizeof(buf), win, cur, elapsedMs, c.abrBitrateKbps);
    _txMeterLine.title = @(buf);

    uint64_t wireKbps = tx_meter_wire_kbps(win.bytes, elapsedMs);
    char barBuf[32];
    tx_meter_format_bar_title(barBuf, sizeof(barBuf), c.abrBitrateKbps, wireKbps);
    _lastBarTitle = barBuf[0] ? @(barBuf) : @"";
    if (!self.showBitrateInMenuBar) {
        _item.button.title = @"";
    } else if (_state == BridgeStateStreaming) {
        _item.button.title = _lastBarTitle;
    }

    if (c.abrBitrateKbps > 0 && c.abrBitrateKbps != _lastBarAbrKbps) {
        _lastBarAbrKbps = c.abrBitrateKbps;
        if (_message != nil) {
            NSRange r = [_message rangeOfString:@"Auto ≤660 ("];
            NSString *prefix = @"Auto ≤660";
            if (r.location == NSNotFound) {
                r = [_message rangeOfString:@"Auto ("];
                prefix = @"Auto";
            }
            if (r.location != NSNotFound) {
                NSRange tail = NSMakeRange(r.location, _message.length - r.location);
                NSRange end = [_message rangeOfString:@"kbps)" options:0 range:tail];
                if (end.location != NSNotFound) {
                    NSUInteger innerStart = NSMaxRange(r);
                    NSRange inner = NSMakeRange(innerStart, end.location - innerStart);
                    NSString *innerText = [_message substringWithRange:inner];
                    NSCharacterSet *allowed =
                        [NSCharacterSet characterSetWithCharactersInString:@"0123456789 "];
                    BOOL hasDigit =
                        [innerText rangeOfCharacterFromSet:NSCharacterSet.decimalDigitCharacterSet]
                            .location != NSNotFound;
                    BOOL onlyDigitsOrSpaces =
                        hasDigit &&
                        [innerText stringByTrimmingCharactersInSet:allowed].length == 0;
                    if (onlyDigitsOrSpaces) {
                        NSRange span = NSMakeRange(r.location, NSMaxRange(end) - r.location);
                        NSString *replacement =
                            [NSString stringWithFormat:@"%@ (%d kbps)", prefix, c.abrBitrateKbps];
                        _message =
                            [_message stringByReplacingCharactersInRange:span
                                                              withString:replacement];
                        _statusLine.title = _message;
                    }
                }
            }
        }
    }
}

- (void)scheduleMacCodecProbeForce:(BOOL)force {
    if (_state != BridgeStateIdle || atomic_load(&_terminating)) return;
    if (![self hasConnectedAudioDevice]) {
        _macCodecProbePendingForce = NO;
        if ([self clearMacCodecState]) {
            _macCodecProbeGen++;
        }
        _statusLine.title = _message;
        _item.button.title = @"";
        return;
    }
    if (_macCodecProbeRunning) {
        if (force) _macCodecProbePendingForce = YES;
        return;
    }
    uint64_t nowUs = monotonicNowUs();
    if (!force && _lastMacCodecProbeUs != 0 && nowUs >= _lastMacCodecProbeUs &&
        (nowUs - _lastMacCodecProbeUs) < kMacCodecProbeCooldownUs) {
        return;
    }
    _macCodecProbeRunning = YES;
    _macCodecProbePendingForce = NO;
    _lastMacCodecProbeUs = nowUs;
    uint64_t gen = _macCodecProbeGen;

    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/log"];
    task.arguments = @[
        @"show", @"--last", @"2h", @"--predicate",
        @"process == \"bluetoothd\" AND category == \"Server.A2DP\" AND eventMessage CONTAINS \"A2DP configured\"",
        @"--style", @"compact",
    ];
    NSPipe *pipe = [NSPipe pipe];
    task.standardOutput = pipe;
    task.standardError = [NSFileHandle fileHandleWithNullDevice];
    @synchronized(self) {
        _macCodecTask = task;
    }

    __weak AppDelegate *weakSelf = self;
    BOOL __block completed = NO;
    BOOL __block timedOut = NO;

    void (^finishProbe)(NSString *, BOOL) = ^(NSString *label, BOOL didTimeout) {
        AppDelegate *strongSelf = weakSelf;
        if (!strongSelf) return;
        if (completed) return;
        completed = YES;

        if (strongSelf->_macCodecTimeoutTimer) {
            dispatch_source_cancel(strongSelf->_macCodecTimeoutTimer);
            strongSelf->_macCodecTimeoutTimer = nil;
        }
        @synchronized(strongSelf) {
            if (strongSelf->_macCodecTask == task) {
                strongSelf->_macCodecTask = nil;
            }
        }
        strongSelf->_macCodecProbeRunning = NO;

        if (!didTimeout && gen == strongSelf->_macCodecProbeGen &&
            strongSelf->_state == BridgeStateIdle) {
            if (![strongSelf hasConnectedAudioDevice]) {
                [strongSelf clearMacCodecState];
            } else {
                strongSelf->_macCodecLabel = label;
                if (strongSelf->_macCodecLabel.length) {
                    if ([strongSelf->_message isEqualToString:@"Idle"] ||
                        [strongSelf->_message hasPrefix:@"Idle · macOS:"]) {
                        strongSelf->_message =
                            [NSString stringWithFormat:@"Idle · macOS: %@", strongSelf->_macCodecLabel];
                    }
                } else if ([strongSelf->_message hasPrefix:@"Idle · macOS:"]) {
                    strongSelf->_message = @"Idle";
                }
            }
            [strongSelf refresh];
        }

        if (strongSelf->_macCodecProbePendingForce) {
            strongSelf->_macCodecProbePendingForce = NO;
            if (!atomic_load(&strongSelf->_terminating) && strongSelf->_state == BridgeStateIdle &&
                [strongSelf hasConnectedAudioDevice]) {
                [strongSelf scheduleMacCodecProbeForce:YES];
            }
        }
    };

    dispatch_source_t timeoutTimer =
        dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    _macCodecTimeoutTimer = timeoutTimer;
    dispatch_source_set_timer(
        timeoutTimer,
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kMacCodecProbeTimeoutSec * NSEC_PER_SEC)),
        DISPATCH_TIME_FOREVER,
        250 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(timeoutTimer, ^{
        if (completed) return;
        @synchronized(task) {
            timedOut = YES;
        }
        if (task.isRunning) {
            [task terminate];
        }
        NSLog(@"BTBridge: macOS A2DP codec log probe timed out after %llus",
              (unsigned long long)kMacCodecProbeTimeoutSec);
        finishProbe(nil, YES);
    });
    dispatch_resume(timeoutTimer);

    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        char parsed[32] = {0};
        int ok = 0;
        NSFileHandle *reader = [pipe fileHandleForReading];
        @try {
            BOOL skipLaunch = NO;
            @synchronized(task) {
                skipLaunch = timedOut;
            }
            AppDelegate *preLaunchSelf = weakSelf;
            if (!preLaunchSelf || atomic_load(&preLaunchSelf->_terminating)) {
                skipLaunch = YES;
            }
            preLaunchSelf = nil;

            NSError *err = nil;
            if (skipLaunch) {
                // Terminating or already timed out before spawn; do not launch /usr/bin/log.
            } else if (![task launchAndReturnError:&err]) {
                NSLog(@"BTBridge: macOS A2DP codec log probe launch failed: %@",
                      err.localizedDescription ?: @"unknown error");
            } else {
                NSMutableData *buf = [NSMutableData data];
                BOOL hitCap = NO;
                while (buf.length < kMacCodecProbeMaxBytes) {
                    NSUInteger remaining = kMacCodecProbeMaxBytes - buf.length;
                    NSUInteger chunkLen =
                        remaining < kMacCodecProbeChunkBytes ? remaining : kMacCodecProbeChunkBytes;
                    NSData *chunk = [reader readDataOfLength:chunkLen];
                    if (chunk.length == 0) break;
                    [buf appendData:chunk];
                    if (buf.length >= kMacCodecProbeMaxBytes) {
                        hitCap = YES;
                        break;
                    }
                }
                if (hitCap) {
                    NSLog(@"BTBridge: macOS A2DP codec log probe output capped at %lu bytes",
                          (unsigned long)kMacCodecProbeMaxBytes);
                    [reader closeFile];
                    if (task.isRunning) [task terminate];
                    const uint8_t *rawBytes = (const uint8_t *)buf.bytes;
                    NSUInteger trimLen = 0;
                    for (NSUInteger i = buf.length; i > 0; i--) {
                        if (rawBytes[i - 1] == '\n') {
                            trimLen = i;
                            break;
                        }
                    }
                    buf.length = trimLen;
                }
                [task waitUntilExit];
                BOOL wasTimedOut = NO;
                @synchronized(task) {
                    wasTimedOut = timedOut;
                }
                if (!wasTimedOut && !hitCap && task.terminationStatus != 0) {
                    AppDelegate *strongSelf = weakSelf;
                    if (strongSelf && !atomic_load(&strongSelf->_terminating)) {
                        NSLog(@"BTBridge: macOS A2DP codec log probe exited with status %d",
                              task.terminationStatus);
                    }
                }
                if (!wasTimedOut && (task.terminationStatus == 0 || hitCap) && buf.length > 0) {
                    NSString *text = [[NSString alloc] initWithData:buf encoding:NSUTF8StringEncoding];
                    if (text.length > 0) {
                        ok = tx_meter_parse_macos_a2dp_codec(text.UTF8String, parsed, sizeof(parsed));
                    }
                }
            }
        } @catch (NSException *ex) {
            NSLog(@"BTBridge: macOS A2DP codec log probe exception: %@", ex);
            ok = 0;
        } @finally {
            @try {
                [reader closeFile];
            } @catch (NSException *ex) {
                (void)ex;
            }
        }
        NSString *label = ok ? @(parsed) : nil;
        dispatch_async(dispatch_get_main_queue(), ^{
            finishProbe(label, NO);
        });
    });
}

- (void)engineState:(BridgeState)state message:(NSString *)message {
    BridgeState prevState = _state;
    if (state != prevState) {
        _macCodecProbeGen++;
    }
    if (state != BridgeStateIdle) {
        _macCodecProbePendingForce = NO;
    }
    if (state == BridgeStateIdle && _pendingRestart) {
        _pendingRestart = NO;
        uint64_t token = _restartToken;
        _state = state;
        _message = kSwitchingCodecMessage;
        _macCodecLabel = nil;
        [self stopTxTimer];
        _txMeterLine.title = kTxMeterIdleTitle;
        [self refresh];
        __weak AppDelegate *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(kCodecSwitchSettleMs * NSEC_PER_MSEC)),
                       dispatch_get_main_queue(), ^{
                           AppDelegate *strongSelf = weakSelf;
                           if (!strongSelf || token != strongSelf->_restartToken ||
                               strongSelf->_state != BridgeStateIdle)
                               return;
                           if (strongSelf.deviceAddress != nil) {
                               [strongSelf start];
                           } else {
                               strongSelf->_message = @"Idle";
                               [strongSelf refresh];
                           }
                       });
        return;
    }
    _state = state;
    _message = message;
    if (state == BridgeStateStreaming) {
        _macCodecLabel = nil;
        [self startTxTimer];
    } else {
        [self stopTxTimer];
        _txMeterLine.title = kTxMeterIdleTitle;
        if (state != BridgeStateIdle) {
            _macCodecLabel = nil;
        }
    }
    [self refresh];
    if (state == BridgeStateIdle &&
        (prevState == BridgeStateStreaming || prevState == BridgeStateStopping) &&
        !_pendingRestart) {
        __weak AppDelegate *weakSelf = self;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,
                                     (int64_t)(kMacCodecPostStopDelaySec * NSEC_PER_SEC)),
                       dispatch_get_main_queue(), ^{
                           AppDelegate *strongSelf = weakSelf;
                           if (!strongSelf || strongSelf->_state != BridgeStateIdle) return;
                           [strongSelf scheduleMacCodecProbeForce:YES];
                       });
    }
}

- (void)toggle:(id)sender {
    [self cancelPendingRestart];
    if (_state == BridgeStateStreaming) [_engine stop];
    else if (self.deviceAddress) [self start];
}

- (void)start {
    [self cancelPendingRestart];
    NSString *codecName = self.codecName;
    const a2dp_codec_vtable *codec = [AppDelegate vtableForName:codecName];
    if (!codec) {
        if ([codecName isEqualToString:@"aptx"]) {
            // Echo the same reason the disabled menu item shows (buildMenu) into the status line
            // instead of leaving the click a silent, NSLog-only no-op; the chosen codec is still
            // never substituted (spec 010 T3 review, M-1).
            _message = @"Idle — aptX unavailable: build with ffmpeg (pkg-config libavcodec)";
        } else {
            _message = [NSString stringWithFormat:@"Idle — codec \"%@\" unavailable", codecName];
        }
        [self refresh];
        return;
    }
    NSMutableArray<NSValue *> *fallbacks = [NSMutableArray array];
    [fallbacks addObject:[NSValue valueWithPointer:&a2dp_codec_ldac]];
    size_t regCount = a2dp_codec_registered_count();
    for (size_t i = 0; i < regCount; i++) {
        const a2dp_codec_vtable *vt = a2dp_codec_registered_at(i);
        if (vt && vt->step_quality != NULL) [fallbacks addObject:[NSValue valueWithPointer:vt]];
    }
    for (size_t i = 0; i < regCount; i++) {
        const a2dp_codec_vtable *vt = a2dp_codec_registered_at(i);
        if (vt && vt->step_quality == NULL) [fallbacks addObject:[NSValue valueWithPointer:vt]];
    }
#ifdef BTBRIDGE_HAVE_APTX
    if ([AppDelegate ffmpegPresent]) {
        [fallbacks addObject:[NSValue valueWithPointer:&a2dp_codec_aptx]];
    }
#endif
    int quality = (codec != &a2dp_codec_ldac && codec->step_quality != NULL) ? BRIDGE_QUALITY_AUTO : self.quality;
    [_engine startWithAddress:self.deviceAddress
                        codec:codec
               fallbackCodecs:fallbacks
                      quality:quality
                   sampleRate:self.sampleRate];
}

- (void)detectCodecs:(id)sender {
    if (_state != BridgeStateIdle) return;
    NSString *addr = self.deviceAddress;
    if (!addr.length || ![self hasConnectedAudioDevice]) return;
    __weak AppDelegate *weakSelf = self;
    [_engine probeCodecsForAddress:addr
                        completion:^(NSArray<NSString *> * _Nullable keys, BOOL handedBack,
                                     NSError * _Nullable error) {
                            AppDelegate *strongSelf = weakSelf;
                            if (!strongSelf || strongSelf->_state != BridgeStateIdle) return;
                            if (keys.count > 0) {
                                strongSelf->_message = handedBack
                                                           ? @"Idle — codecs updated"
                                                           : @"Idle — codecs updated (reconnect headphones manually)";
                            } else if (error) {
                                NSString *why = error.localizedDescription ?: @"unknown error";
                                strongSelf->_message = handedBack
                                                           ? [NSString stringWithFormat:@"Failed: %@", why]
                                                           : [NSString stringWithFormat:@"Failed: %@ (reconnect headphones manually)", why];
                            } else {
                                strongSelf->_message = handedBack
                                                           ? @"Idle — no audio codecs reported"
                                                           : @"Idle — no audio codecs reported (reconnect headphones manually)";
                            }
                            [strongSelf refresh];
                        }];
}

- (void)pickDevice:(NSMenuItem *)sender {
    [NSUserDefaults.standardUserDefaults setObject:sender.representedObject forKey:kDeviceKey];
    _codecOverride = nil;
    _macCodecProbeGen++;
    [self clearMacCodecState];
    if (_state == BridgeStateIdle) {
        [self scheduleMacCodecProbeForce:YES];
    }
    [self refresh];
}

- (void)pickCodec:(NSMenuItem *)sender {
    NSString *picked = sender.representedObject;
    if (!picked) return;
    if ([picked.lowercaseString isEqualToString:@"aptx"] && ![AppDelegate ffmpegPresent]) {
        [self refresh];
        return;
    }
    if (_state == BridgeStateConnecting || _state == BridgeStateStopping) return;
    const a2dp_codec_vtable *pickedVt = [AppDelegate vtableForName:picked logFailure:NO];
    NSArray<NSString *> *supported = [self supportedCodecKeysForDevice:self.deviceAddress];
    if (supported.count > 0 && pickedVt != NULL) {
        NSString *pickedKey = [self codecKeyForVtable:pickedVt];
        if (pickedKey && ![supported containsObject:pickedKey]) {
            [self refresh];
            return;
        }
    }
    NSString *prevName = self.codecName;
    const a2dp_codec_vtable *prevVt = [AppDelegate vtableForName:prevName logFailure:NO];
    BOOL isSame = (prevVt != NULL && pickedVt == prevVt) || [picked.lowercaseString isEqualToString:prevName];
    _codecOverride = nil;
    NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
    NSString *selected = self.deviceAddress;
    if (selected.length) {
        NSDictionary *existing = [defaults dictionaryForKey:kCodecByDeviceKey];
        NSMutableDictionary *byDevice = [existing isKindOfClass:NSDictionary.class]
                                            ? [existing mutableCopy]
                                            : [NSMutableDictionary dictionary];
        byDevice[normalizeBluetoothAddress(selected)] = picked.lowercaseString;
        [defaults setObject:byDevice forKey:kCodecByDeviceKey];
    }
    [defaults setObject:picked forKey:kCodecKey];
    BOOL allows96k = ![picked.lowercaseString isEqualToString:@"aptx"] && (pickedVt == NULL || pickedVt == &a2dp_codec_ldac);
    if (!allows96k && self.sampleRate == 96000) {
        // Active codecs without 96 kHz support clamp the saved rate to 48 kHz: the UI owns the
        // (codec, rate) pair, not the engine (spec 010 REQ-4).
        [defaults setInteger:48000 forKey:kRateKey];
    }
    if (_state == BridgeStateStreaming && !isSame && self.deviceAddress != nil) {
        _pendingRestart = YES;
        _restartToken++;
        _message = kSwitchingCodecMessage;
        [self refresh];
        [_engine stop];
    } else {
        [self refresh];
    }
}

- (void)pickQuality:(NSMenuItem *)sender {
    [NSUserDefaults.standardUserDefaults setInteger:sender.tag forKey:kQualityKey];
    [self refresh];
}

- (void)pickRate:(NSMenuItem *)sender {
    [NSUserDefaults.standardUserDefaults setInteger:sender.tag forKey:kRateKey];
    [self refresh];
}

@end
