// SPDX-License-Identifier: GPL-3.0-only
#import "A2DPLink.h"

#include <pthread.h>
#include <stdatomic.h>
// The readback diagnostic prints to stderr, the way avdtp.c's trace does.
#include <stdio.h>

#include "a2dp_codec.h"
#include "avdtp.h"

static const uint8_t kLocalSEID = 1;

// AVDTP error codes used when rejecting the sink's commands.
static const uint8_t kErrBadACPSEID = 0x12;
static const uint8_t kErrSEPInUse = 0x13;

static NSError *linkError(NSString *msg) {
    return [NSError errorWithDomain:@"A2DPLink" code:1 userInfo:@{NSLocalizedDescriptionKey : msg}];
}

// The vtable's display name as an NSString: the one place codec->name is boxed. Measured on this
// machine with a throwaway program, @(NULL) is [NSString stringWithUTF8String:NULL] and that does
// not return nil - it raises NSInvalidArgumentException ("*** +[NSString stringWithUTF8String:]:
// NULL cString"), which uncaught aborts the process. So an adapter registered from outside this
// tree (spec 002 REQ-8, spec 005) that leaves name unset would take the app down on the way to its
// first refusal message, and a2dp_codec.h requires no name: it documents name as a display name
// only ("Display name (LDAC). Diagnostic use only"). The placeholder is a name and not a message,
// so it appears in no pin of tests/test_codec_golden.c and changes nothing the drift gate counts.
static NSString *codecDisplayName(const a2dp_codec_vtable *codec) {
    return codec->name ? @(codec->name) : @"(unnamed codec)";
}

// The sentence for a sink that cannot take this codec, built in exactly one place. Two branches
// have to say it: the endpoint scan below and A2DP_REFUSE_CAPS_TOO_SHORT in startWithCodec:,
// which plan D-9b fixes as "not a message of its own". They used to each carry a copy of the
// literal, and scripts/check-golden-strings.sh satisfied its pin for this text with either copy,
// so deleting one went unnoticed; the gate now requires the template to appear once, which two
// copies would fail as ambiguity instead. Both callers pass the name from codecDisplayName, so
// what the user reads is unchanged (D-9b is about the rendered string, not the source literal).
static NSString *codecAbsentMessage(NSString *codecName) {
    return [NSString stringWithFormat:@"these headphones don't support %@", codecName];
}

// "the element would not fit the buffer we hand the wire", said by two branches: the adapter's
// A2DP_REFUSE_BUFFER_SMALL and a 0 from avdtp_build_set_configuration. Built once for the reason
// codecAbsentMessage above documents - the gate reads a literal that exists twice as ambiguity.
static NSString *codecBufferFullMessage(NSString *codecName) {
    return [NSString stringWithFormat:@"%@'s configuration element doesn't fit the negotiation buffer", codecName];
}

// The contract violation: a refusal that named no reason. Also one construction site, because the
// min_media_mtu guard in startWithCodec: has to say the same sentence and a second copy of the
// literal would read to the gate as the ambiguity check 1 exists to catch.
static NSString *codecUnreasonedMessage(NSString *codecName) {
    return [NSString stringWithFormat:@"%@ couldn't be configured for these headphones", codecName];
}

// Our source endpoint's own capabilities: the media transport category and a media codec category
// built from the negotiated vtable's identity, so a peer that asks what this endpoint can do is
// told the truth about the codec it is about to be handed (spec 003 T5, plan D-G). Nothing here is
// LDAC's by construction any more: not the vendor id octets and not the length octet, which used to
// be the literal 10 and is now 2 + 6 + info_len for a vendor codec. The element carries no SEIDs -
// the only difference to what startWithCodec: sends - and both come from one builder
// (avdtp_build_local_capability, avdtp.h:141-157), so advertising one codec while configuring
// another would take a change to that builder rather than to two places in this file.
//
// `info` / `info_len` are the information bytes this endpoint can produce for that codec; the codec
// layer owns them and this file only carries them, which is what the _advInfo ivar is for. Returns 0
// with nothing written when the element does not fit `cap` or its length is past what one octet
// expresses (the builder's rules, avdtp.h:134-136).
static size_t localCapabilities(const a2dp_codec_vtable *codec, const uint8_t *info, size_t info_len, uint8_t *out,
                                size_t cap) {
    return avdtp_build_local_capability(codec->codec_type, codec->vendor_id, codec->vendor_codec_id, info, info_len,
                                        out, cap);
}

@interface A2DPLink ()
@property(atomic, readwrite) BOOL interrupted;
- (uint8_t)answer:(const avdtp_msg *)cmd resp:(uint8_t *)resp len:(size_t *)len;
- (void)readBackConfiguration:(uint8_t)seid;
@end

static uint8_t handleCommand(void *ctx, const avdtp_msg *cmd, uint8_t *resp, size_t *resp_len) {
    return [(__bridge A2DPLink *)ctx answer:cmd resp:resp len:resp_len];
}

@implementation A2DPLink {
    ClassicSession *_mediaSession;
    NSUUID *_device;
    L2CAPChannel *_signaling;
    L2CAPChannel *_media;
    avdtp_signaling _av;
    uint8_t _remoteSEID;
    BOOL _streaming;
    int _lastType;
    uint8_t _lastError;
    pthread_t _serviceThread;
    BOOL _serviceRunning;
    atomic_bool _stopService;
    NSMutableArray<NSString *> *_probeLines;
    BOOL _mediaBorrowedSession;
    // What this endpoint advertises: the codec, and the information bytes we can produce for it
    // (localCapabilities above reads the pair). Both move together, in startWithCodec:, so an answer
    // never mixes one codec's identity with another codec's element.
    // TODO(spec 005): these are the link's copy of knowledge that belongs to the vtable.
    // a2dp_codec_vtable has select_config - what this codec can do against one sink's advertisement at
    // one rate - and no field for what it can do at all, so the codec that works today keeps its
    // numbers here rather than behind the contract. Moving the advertisement there is a contract
    // change, outside this task.
    const a2dp_codec_vtable *_codec;
    uint8_t _advInfo[A2DP_CODEC_MAX_CONFIG];
    size_t _advInfoLen;
    NSArray<NSString *> *_discoveredCodecKeys;
}

- (instancetype)initWithDevice:(NSUUID *)device signaling:(L2CAPChannel *)signaling {
    if ((self = [super init])) {
        _device = device;
        _signaling = signaling;
        _av.fd = signaling.fd;
        _av.on_command = handleCommand;
        _av.ctx = (__bridge void *)self;
        _av.trace = getenv("AVDTP_TRACE") != NULL;
        _probeLines = [NSMutableArray array];
        // The LDAC endpoint macOS already sees, so that nothing about the stream that works today
        // changes before one is negotiated (plan D-G's byte-identity rule). The two octets are the
        // ones the hardcoded array removed by this task carried: the union of
        // LDACBT_SAMPLING_FREQ_044100 | _048000 | _088200 | _096000 (0x3c) and
        // LDACBT_CHANNEL_MODE_STEREO (0x01), per third_party/libldac/inc/ldacBT.h:506-512 and :535 -
        // the same OR tests/test_codec_golden.c:816 builds, so the value is derived in a test and not
        // remembered. They stay two numbers rather than the header macros because including ldacBT.h
        // here would put libldac's vocabulary inside the signaling layer.
        _codec = &a2dp_codec_ldac;
        _advInfo[0] = 0x3c;
        _advInfo[1] = 0x01;
        _advInfoLen = 2;
    }
    return self;
}

- (int)mediaFd {
    return _media ? _media.fd : -1;
}

- (uint16_t)mediaMTU {
    return _media.outMTU;
}

#pragma mark - Sink-initiated commands

- (uint8_t)answer:(const avdtp_msg *)cmd resp:(uint8_t *)resp len:(size_t *)len {
    uint8_t seid = cmd->len ? cmd->payload[0] >> 2 : 0;
    *len = 0;
    switch (cmd->signal) {
    case AVDTP_DISCOVER:
        resp[0] = (uint8_t)(kLocalSEID << 2 | (_remoteSEID ? 0x02 : 0)); // in use once configured
        resp[1] = 0x00;                                                   // audio, source
        *len = 2;
        return AVDTP_MSG_ACCEPT;
    case AVDTP_GET_CAPABILITIES:
    case AVDTP_GET_ALL_CAPABILITIES:
        if (seid != kLocalSEID) {
            resp[0] = kErrBadACPSEID;
            *len = 1;
            return AVDTP_MSG_REJECT;
        }
        // The buffer is the caller's avdtp_signaling response array, AVDTP_MAX_SIGNAL bytes
        // (src/bluetooth/avdtp.c:52). A 0 from the builder means the element could not be written at
        // all; answering ACCEPT with an empty payload would be a malformed message, so this rejects
        // generically instead - and deliberately adds no error site, which is what the string guard
        // counts (spec 003 D-K: 17 today).
        *len = localCapabilities(_codec, _advInfo, _advInfoLen, resp, AVDTP_MAX_SIGNAL);
        return *len ? AVDTP_MSG_ACCEPT : AVDTP_MSG_GENERAL_REJECT;
    case AVDTP_SET_CONFIGURATION:
        resp[0] = 0;
        resp[1] = kErrSEPInUse;
        *len = 2;
        return AVDTP_MSG_REJECT;
    case AVDTP_DELAY_REPORT:
    case AVDTP_START:
        return AVDTP_MSG_ACCEPT;
    case AVDTP_SUSPEND:
    case AVDTP_CLOSE:
    case AVDTP_ABORT:
        self.interrupted = YES;
        return AVDTP_MSG_ACCEPT;
    default:
        return AVDTP_MSG_GENERAL_REJECT;
    }
}

#pragma mark - Stream setup

- (int)request:(uint8_t)signal payload:(const uint8_t *)payload len:(size_t)len {
    uint8_t resp[AVDTP_MAX_SIGNAL];
    size_t rlen = 0;
    int t = avdtp_request(&_av, signal, payload, len, resp, &rlen, 3000);
    _lastError = t == AVDTP_MSG_REJECT && rlen ? resp[rlen - 1] : 0;
    _lastType = t;
    return t;
}

// e.g. "rejected (error 0x31)" or "timed out", for error messages.
- (NSString *)lastOutcome {
    if (_lastType < 0) return @"no response";
    if (_lastType == AVDTP_MSG_REJECT) return [NSString stringWithFormat:@"rejected, error 0x%02x", _lastError];
    if (_lastType == AVDTP_MSG_GENERAL_REJECT) return @"general reject";
    return @"accepted";
}

static void recordDiscoveredKey(NSMutableArray<NSString *> *keys, const a2dp_codec_caps *caps) {
    char buf[A2DP_CODEC_IDENTITY_KEY_CAP];
    if (!a2dp_codec_identity_key(caps->codec_type, caps->vendor_id, caps->vendor_codec_id, buf, sizeof buf)) {
        return;
    }
    NSString *key = @(buf);
    if (![keys containsObject:key]) [keys addObject:key];
}

- (NSArray<NSString *> *)discoveredCodecKeys {
    return _discoveredCodecKeys ?: @[];
}

- (nullable NSArray<NSString *> *)discoverAllCodecKeysWithError:(NSError **)error {
    uint8_t resp[AVDTP_MAX_SIGNAL];
    size_t rlen = 0;
    if (avdtp_request(&_av, AVDTP_DISCOVER, NULL, 0, resp, &rlen, 3000) != AVDTP_MSG_ACCEPT) {
        _discoveredCodecKeys = @[];
        if (error) {
            *error = [NSError errorWithDomain:@"A2DPLink"
                                         code:1
                                     userInfo:@{NSLocalizedDescriptionKey : @"AVDTP endpoint discovery failed"}];
        }
        return nil;
    }
    avdtp_sep seps[16];
    size_t n = avdtp_parse_discover(resp, rlen, seps, 16);
    NSMutableArray<NSString *> *keys = [NSMutableArray array];
    for (size_t i = 0; i < n; i++) {
        if (seps[i].media_type != 0 || !seps[i].is_sink) continue;
        uint8_t arg = (uint8_t)(seps[i].seid << 2);
        int t = avdtp_request(&_av, AVDTP_GET_ALL_CAPABILITIES, &arg, 1, resp, &rlen, 3000);
        if (t != AVDTP_MSG_ACCEPT) t = avdtp_request(&_av, AVDTP_GET_CAPABILITIES, &arg, 1, resp, &rlen, 3000);
        a2dp_codec_caps tmpCaps;
        if (t != AVDTP_MSG_ACCEPT || !avdtp_parse_codec(resp, rlen, &tmpCaps)) continue;
        recordDiscoveredKey(keys, &tmpCaps);
    }
    NSArray<NSString *> *result = [keys copy];
    _discoveredCodecKeys = result;
    return result;
}

// Finds the sink's endpoint for one codec and its capabilities. Returns its SEID, or 0 with
// *error set. Which endpoint it is gets decided by identity - codec_type plus, for a vendor
// codec, the two ids (src/codec/a2dp_codec.c) - never by a display name, so renaming what
// avdtp.c's a2dp_codec_name() reports cannot change the choice (plan D-6).
- (uint8_t)findEndpointForCodec:(const a2dp_codec_vtable *)codec
                           caps:(a2dp_codec_caps *)caps
                          error:(NSError **)error {
    uint8_t resp[AVDTP_MAX_SIGNAL];
    size_t rlen = 0;
    if (avdtp_request(&_av, AVDTP_DISCOVER, NULL, 0, resp, &rlen, 3000) != AVDTP_MSG_ACCEPT) {
        _discoveredCodecKeys = @[];
        if (error) *error = linkError(@"the headphones didn't answer endpoint discovery");
        return 0;
    }
    avdtp_sep seps[16];
    size_t n = avdtp_parse_discover(resp, rlen, seps, 16);
    NSMutableArray<NSString *> *keys = [NSMutableArray array];
    uint8_t matchedSeid = 0;
    a2dp_codec_caps matchedCaps;
    memset(&matchedCaps, 0, sizeof matchedCaps);
    BOOL busy = NO;
    for (size_t i = 0; i < n; i++) {
        if (seps[i].media_type != 0 || !seps[i].is_sink) continue;
        uint8_t arg = (uint8_t)(seps[i].seid << 2);
        int t = avdtp_request(&_av, AVDTP_GET_ALL_CAPABILITIES, &arg, 1, resp, &rlen, 3000);
        if (t != AVDTP_MSG_ACCEPT) t = avdtp_request(&_av, AVDTP_GET_CAPABILITIES, &arg, 1, resp, &rlen, 3000);
        a2dp_codec_caps tmpCaps;
        if (t != AVDTP_MSG_ACCEPT || !avdtp_parse_codec(resp, rlen, &tmpCaps)) continue;
        recordDiscoveredKey(keys, &tmpCaps);
        if (!codec->matches(codec, &tmpCaps)) continue;
        if (seps[i].in_use) {
            busy = YES;
            continue;
        }
        // The endpoint has to advertise at least min_caps_info_len bytes (falling back to
        // max_config_len when zero; a2dp_codec_min_caps_len in a2dp_codec.h), which for LDAC
        // is the `< 2` this line carried before the vtable existed.
        // SOFT refusal (plan D-9b): skip the SEID and set no *error, so the text the user gets
        // stays the one below. The adapter repeats the same gate as A2DP_REFUSE_CAPS_TOO_SHORT.
        if (tmpCaps.info_len < a2dp_codec_min_caps_len(codec)) continue;
        if (matchedSeid == 0) {
            matchedSeid = seps[i].seid;
            matchedCaps = tmpCaps;
        }
    }
    _discoveredCodecKeys = [keys copy];
    if (matchedSeid != 0) {
        if (caps) *caps = matchedCaps;
        return matchedSeid;
    }
    if (error) {
        NSString *codecName = codecDisplayName(codec);
        *error = linkError(busy ? [NSString stringWithFormat:@"the headphones' %@ endpoint is in use by another device",
                                                            codecName]
                                : codecAbsentMessage(codecName));
    }
    return 0;
}

- (BOOL)startLDACAtRate:(int)sampleRate error:(NSError **)error {
    return [self startWithCodec:&a2dp_codec_ldac atRate:sampleRate error:error];
}

- (BOOL)startWithCodec:(const a2dp_codec_vtable *)codec atRate:(int)sampleRate error:(NSError **)error {
    // The old entry point took no codec at all, so this argument is new surface: a NULL vtable
    // would fault on the first field read rather than refuse. The text is pinned as kErrNoCodec.
    if (!codec) {
        if (error) *error = linkError(@"no codec was given to negotiate");
        return NO;
    }
    // Every message below names the codec through this, which is why they became format strings
    // instead of constants. For LDAC each renders exactly the text pinned by
    // tests/test_codec_golden.c (REQ-7); scripts/check-golden-strings.sh fails the test run if
    // one of them is edited without the golden knowing. codecDisplayName rather than
    // @(codec->name): a vtable that left name unset would raise on the way to its first message.
    NSString *codecName = codecDisplayName(codec);

    // The floor below compares `_media.outMTU < (unsigned)codec->min_media_mtu` on a uint16_t, and a
    // non-positive value breaks it two ways (measured with a throwaway program): -5 becomes 4294967291,
    // so the link refuses every MTU with the packet-size message after SET_CONFIGURATION, after OPEN and
    // with the channel up, while 0 becomes 0 and the floor stops applying, accepting a 48-byte channel
    // for a codec that needs 679. a2dp_codec.h:75 states "Every number here is strictly positive" and
    // nothing checks it; for LDAC the guard cannot fire, which is why it is here and not in the
    // comparison - an adapter from outside this tree (REQ-8) is refused before any signaling, with the
    // sentence codecUnreasonedMessage already builds, so the literal stays one site.
    if (codec->min_media_mtu <= 0) {
        if (error) *error = linkError(codecUnreasonedMessage(codecName));
        return NO;
    }

    a2dp_codec_caps caps;
    uint8_t seid = [self findEndpointForCodec:codec caps:&caps error:error];
    if (!seid) return NO;

    // The codec's own information element, intersection with the sink included: the adapter
    // decides it and names the reason it refused, so the link never has to know what a rate bit
    // of any codec means (plan D-3, D-9b).
    uint8_t info[A2DP_CODEC_MAX_CONFIG];
    size_t info_len = 0;
    a2dp_refusal why = A2DP_REFUSE_NONE;
    if (!codec->select_config(codec, &caps, sampleRate, info, sizeof info, &info_len, &why)) {
        if (error) {
            switch (why) {
            case A2DP_REFUSE_NO_MODE: // the rate has no mode in this codec
                *error = linkError([NSString stringWithFormat:@"%@ has no %d Hz mode", codecName, sampleRate]);
                break;
            case A2DP_REFUSE_SINK_RATE: // the sink does not advertise that rate
                *error = linkError([NSString stringWithFormat:@"these headphones don't support %@ at %.1f kHz",
                                                              codecName, sampleRate / 1000.0]);
                break;
            case A2DP_REFUSE_SINK_CHANNELS: // nor the channel mode
                *error =
                    linkError([NSString stringWithFormat:@"these headphones don't support stereo %@", codecName]);
                break;
            case A2DP_REFUSE_CAPS_TOO_SHORT:
                // Not a message of its own, and it must not become one (D-9b): the endpoint scan
                // screens this and lands on the "don't support" text, which is what the user
                // saw before the vtable existed. Reaching it here means the scan let a short
                // element through, so that same text is the honest answer - codecAbsentMessage
                // above is the single place that sentence is built, shared with the scan on
                // purpose.
                *error = linkError(codecAbsentMessage(codecName));
                break;
            case A2DP_REFUSE_BUFFER_SMALL:
                *error = linkError(codecBufferFullMessage(codecName));
                break;
            // Defense, not a reachable branch today. Constitution Art. VI clause 2: a refusal
            // must say why out loud, so `*error` may not be left untouched. Every case above is
            // a listed a2dp_refusal value; a `why` outside that set (an adapter registered from
            // outside this tree - REQ-8, spec 005 - or a value mangled across the -flto boundary)
            // would otherwise fall out of the switch and `return NO` with the caller's error
            // intact, i.e. exactly the silence that article forbids. It shares its sentence with
            // the min_media_mtu guard at the top of this method rather than inventing one, and the
            // single construction site is codecUnreasonedMessage above: the drift gate pins that
            // literal as kErrUnreasonedFmt (once) and pins the number of times it is called, so
            // rewording it or stopping calling it from here fails make test.
            // Cost of writing it this way: a `default:` silences -Wswitch's "unhandled enum value"
            // reminder, so a NEW a2dp_refusal member lands here with generic text. Add its case.
            default:
            case A2DP_REFUSE_NONE:
                // Contract violation: an adapter that refuses must name a reason (a2dp_codec.h).
                // No adapter in this tree can reach it.
                *error = linkError(codecUnreasonedMessage(codecName));
                break;
            }
        }
        return NO;
    }
    // An adapter that wrote more than it declared would overrun info[] on the way out, so the
    // length is checked before it is handed to the builder (plan D-5's guard, before any copy).
    // Pinned as kErrTooLongFmt; one branch says it, so the literal stays here rather than in a
    // helper, which is what the gate's exactly-once rule wants for a single site.
    // The second term is the same contract read from this side: the advertisement array below is
    // A2DP_CODEC_MAX_CONFIG bytes, and a2dp_codec.h:87-88 states an adapter's declaration "must stay
    // <= A2DP_CODEC_MAX_CONFIG", so anything that passes the first term and fails this one declared
    // more than the contract allows. That is what the sentence says, and it is why no new message is
    // needed here (spec 003 D-K).
    if (info_len > codec->max_config_len || info_len > sizeof _advInfo) {
        if (error)
            *error = linkError(
                [NSString stringWithFormat:@"%@ returned a configuration element longer than it declared", codecName]);
        return NO;
    }

    // This endpoint now advertises the codec it is about to stream, with this element. A capability is
    // not a configuration - AVDTP asks what an endpoint can do at all, and separately what it is set
    // to now (AVDTP_GET_CAPABILITIES / AVDTP_GET_CONFIGURATION, avdtp.h:13-15) - so an element for the
    // codec already advertised WIDENS the advertisement rather than replacing it. For LDAC that is the
    // no-op this task needs: the OR of the all-rate default and the one rate just selected is the
    // default itself, so the bytes this endpoint answers with on the path that works today do not
    // change (plan D-G). A different codec replaces them outright, because those octets are bytes of a
    // different codec's meaning and there is nothing to union.
    if (_codec == codec && _advInfoLen == info_len) {
        for (size_t i = 0; i < info_len; i++) _advInfo[i] |= info[i];
    } else {
        memcpy(_advInfo, info, info_len);
        _advInfoLen = info_len;
    }
    _codec = codec;

    // AVDTP wrapping of that element, in production C: 2 SEID octets, an empty MEDIA_TRANSPORT,
    // then MEDIA_CODEC with its length computed as 2 + 6 + info_len for a vendor codec. The
    // buffer is sized by the same number, not by the 32 the hand-written code reserved for the
    // 16 it always wrote (plan D-5). A codec whose element is longer than that buffer is refused
    // twice over: the declared-length check above, and the builder returning 0 without writing,
    // which is what the pin of this call's arguments in the drift gate is for.
    uint8_t cfg[8 + 6 + A2DP_CODEC_MAX_CONFIG];
    size_t n = avdtp_build_set_configuration(seid, kLocalSEID, codec->codec_type, codec->vendor_id,
                                             codec->vendor_codec_id, info, info_len, cfg, sizeof cfg);
    if (!n) {
        if (error) *error = linkError(codecBufferFullMessage(codecName));
        return NO;
    }
    // The media transport is a second L2CAP channel on the same PSM. A separate
    // session keeps its open/close bookkeeping apart from the signaling channel.
    // ClassicSession init takes ~30-40 ms (XPC check-in + pairing-agent registration), so
    // pre-opening it before SET_CONFIGURATION/OPEN avoids handing bluetoothd's A2DPService
    // a window to claim PSM 25 right after AVDTP_OPEN accepts and before openMediaChannelTo: runs.
    // BTBRIDGE_MEDIA_SAME_SESSION=1 borrows the signaling session instead (measured on macOS 26 /
    // BCM_4378: bluetoothd rejects the second open locally with 0x70b).
    _mediaBorrowedSession = _signalingOwner && getenv("BTBRIDGE_MEDIA_SAME_SESSION") != NULL;
    _mediaSession = _mediaBorrowedSession ? _signalingOwner
                                          : [[ClassicSession alloc] initWithName:@"btbridge.media" error:error];
    if (!_mediaSession) return NO;

    if ([self request:AVDTP_SET_CONFIGURATION payload:cfg len:n] != AVDTP_MSG_ACCEPT) {
        if (error) {
            // Composed the way the two AVDTP prefixes below still are: the golden pins this
            // message as a prefix constant, so the literal keeps its exact text and only the
            // name in front of it comes from the vtable.
            NSString *prefix = [NSString stringWithFormat:@"%@ SET_CONFIGURATION: ", codecName];
            *error = linkError([prefix stringByAppendingString:self.lastOutcome]);
        }
        [self abortPartialStream:NO];
        return NO;
    }
    _remoteSEID = seid;

    // The one place the sink is asked what it took, off by default (spec 003 D-F): the octet it
    // reports is the only direct evidence there is of what the configuration it just accepted means,
    // and it is measured in the window where asking is harmless - after its ACCEPT, before OPEN.
    // Never during the stream: the signaling fd has exactly one reader at a time by construction
    // (serviceUntilStopped: keeps the probe on the service thread for that reason), and a media
    // channel answers nothing at all (see the sinkProbe property comment in A2DPLink.h).
    if (getenv("BTBRIDGE_APTX_READBACK") != NULL) [self readBackConfiguration:seid];

    uint8_t acp = (uint8_t)(seid << 2);
    if ([self request:AVDTP_OPEN payload:&acp len:1] != AVDTP_MSG_ACCEPT) {
        if (error) *error = linkError([@"AVDTP OPEN: " stringByAppendingString:self.lastOutcome]);
        [self abortPartialStream:NO];
        return NO;
    }

    _media = [_mediaSession openMediaChannelTo:_device psm:kPSMAVDTP error:error];
    if (!_media) {
        [self abortPartialStream:YES];
        return NO;
    }
    if (_media.outMTU < (unsigned)codec->min_media_mtu) {
        if (error)
            *error = linkError(
                [NSString stringWithFormat:@"the headphones' packet size (%u bytes) is too small for %@",
                                           _media.outMTU, codecName]);
        [self abortPartialStream:YES];
        return NO;
    }

    if ([self request:AVDTP_START payload:&acp len:1] != AVDTP_MSG_ACCEPT) {
        if (error) *error = linkError([@"AVDTP START: " stringByAppendingString:self.lastOutcome]);
        [self abortPartialStream:YES];
        return NO;
    }
    _streaming = YES;
    [self startServiceThread];
    return YES;
}

// Releases partial stream state after a failed startWithCodec: without touching _signaling, so a
// fallback attempt can reuse the same signaling channel cleanly.
- (void)abortPartialStream:(BOOL)opened {
    if (_remoteSEID) {
        uint8_t acp = (uint8_t)(_remoteSEID << 2);
        [self request:(opened ? AVDTP_CLOSE : AVDTP_ABORT) payload:&acp len:1];
        _remoteSEID = 0;
    }
    if (_media && !_mediaBorrowedSession) [_mediaSession closeChannelTo:_device psm:kPSMAVDTP];
    _media = nil;
    _mediaSession = nil;
    _mediaBorrowedSession = NO;
}

#pragma mark - Reading the configuration back

// GET_CONFIGURATION of the endpoint we just configured, printed and forgotten. Every outcome is a
// line - a reject, a timeout, an answer that does not parse - because this is the measurement spec
// 003 D-F asks for and not a step of the stream: nothing here may change what the sink and we go on
// to do. Written to stderr like avdtp.c's trace does (avdtp.c:13-15), and not through the linkError
// helper: a diagnostic is not an NSError, and the string guard pins the number of those sites (D-K).
//
// The payload is the ACP octet - the SEID shifted left by 2, the same octet OPEN, START and
// probeSink: use (AVDTP_DISCOVER's SEID field, avdtp.h:64-69). The answer is that octet again
// followed by the categories, so avdtp_parse_codec runs on out + 1: `info` below is the codec
// information the sink believes it was configured with, which for aptX classic is the one octet the
// E8 question is about.
- (void)readBackConfiguration:(uint8_t)seid {
    uint8_t out[AVDTP_MAX_SIGNAL];
    size_t n = 0;
    uint8_t acp = (uint8_t)(seid << 2);
    int t = avdtp_request(&_av, AVDTP_GET_CONFIGURATION, &acp, 1, out, &n, 2000);
    fprintf(stderr, "readback: GET_CONFIGURATION(SEID %u) -> type %d,", (unsigned)seid, t);
    for (size_t i = 0; i < n; i++) fprintf(stderr, " %02x", out[i]);
    a2dp_codec_caps back;
    // The parser zeroes the struct, so a false return leaves it empty and unread; only a true one
    // prints the decoded fields. n > 1 because out + 1 must be inside the response.
    if (n > 1 && avdtp_parse_codec(out + 1, n - 1, &back)) {
        fprintf(stderr, " | codec 0x%02x ids %08x:%04x info", (unsigned)back.codec_type, (unsigned)back.vendor_id,
                (unsigned)back.vendor_codec_id);
        for (size_t i = 0; i < back.info_len; i++) fprintf(stderr, " %02x", back.info[i]);
    }
    fprintf(stderr, "\n");
}

#pragma mark - Signaling while streaming

static void *serviceLoop(void *arg) {
    A2DPLink *link = (__bridge A2DPLink *)arg;
    [link serviceUntilStopped];
    return NULL;
}

- (void)serviceUntilStopped {
    // Diagnostic gate, off by default. The probe belongs on this thread: avdtp_service and
    // avdtp_request both read the signaling fd, so a second reader from another thread would steal
    // either the sink's command or our own response.
    const BOOL probe = getenv("BTBRIDGE_SINK_PROBE") != NULL;
    for (int iter = 0; !atomic_load(&_stopService); iter++) {
        if (!avdtp_service(&_av, 200)) {
            self.interrupted = YES;
            break;
        }
        // ~1 s and ~6 s into the stream, so a sink that drops the stream mid-run is separable from
        // one that never took it at all.
        if (probe && (iter == 5 || iter == 30)) [self probeSink];
    }
}

// What the sink believes about its own endpoints while we are streaming. The per-SEP octet of a
// DISCOVER response carries the in-use bit (bit 1), and GET_CONFIGURATION returns the configuration
// the sink accepted for the endpoint we opened. Together they are the only report of stream state
// available without asking the media channel to answer something, which it never does.
- (void)probeSink {
    uint8_t out[AVDTP_MAX_SIGNAL];
    size_t n = 0;
    int t = avdtp_request(&_av, AVDTP_DISCOVER, NULL, 0, out, &n, 2000);
    NSMutableString *dis = [NSMutableString stringWithFormat:@"DISCOVER -> type %d,", t];
    for (size_t i = 0; i + 1 < n; i += 2)
        [dis appendFormat:@" %u%@", (unsigned)(out[i] >> 2), (out[i] & 0x02) ? @"(in-use)" : @""];
    [_probeLines addObject:dis];

    n = 0;
    uint8_t acp = (uint8_t)(_remoteSEID << 2);
    t = avdtp_request(&_av, AVDTP_GET_CONFIGURATION, &acp, 1, out, &n, 2000);
    NSMutableString *cfg = [NSMutableString stringWithFormat:@"GET_CONFIGURATION(SEID %u) -> type %d,",
                            (unsigned)_remoteSEID, t];
    for (size_t i = 0; i < n; i++)
        [cfg appendFormat:@" %02x", out[i]];
    [_probeLines addObject:cfg];
}

- (NSArray<NSString *> *)sinkProbe { return [_probeLines copy]; }

- (void)startServiceThread {
    atomic_store(&_stopService, false);
    _serviceRunning = pthread_create(&_serviceThread, NULL, serviceLoop, (__bridge void *)self) == 0;
}

- (void)stopServiceThread {
    if (!_serviceRunning) return;
    atomic_store(&_stopService, true);
    pthread_join(_serviceThread, NULL);
    _serviceRunning = NO;
}

- (void)stop {
    [self stopServiceThread];
    if (_remoteSEID && !self.interrupted) {
        uint8_t acp = (uint8_t)(_remoteSEID << 2);
        if (_streaming) [self request:AVDTP_SUSPEND payload:&acp len:1];
        [self request:AVDTP_CLOSE payload:&acp len:1];
    }
    _streaming = NO;
    _remoteSEID = 0;
    // A borrowed session must not be asked to close by PSM here: that PSM also carries the signaling
    // channel, so the request says nothing about which of the two to drop. The caller owns that
    // session and closes what it created.
    if (_media && !_mediaBorrowedSession) [_mediaSession closeChannelTo:_device psm:kPSMAVDTP];
    _media = nil;
    _mediaSession = nil;
    _mediaBorrowedSession = NO;
}

- (void)dealloc {
    [self stopServiceThread];
}

@end
