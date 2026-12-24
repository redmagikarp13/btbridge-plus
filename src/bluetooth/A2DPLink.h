// SPDX-License-Identifier: GPL-3.0-only
// A2DPLink: an A2DP source stream to one sink, built on a ClassicSession-provided
// AVDTP signaling channel. Configures the sink's endpoint for a codec vtable, opens the
// media transport channel and keeps answering the sink's signaling while streaming.

#import <Foundation/Foundation.h>

#import "a2dp_codec.h"
#import "ClassicSession.h"

NS_ASSUME_NONNULL_BEGIN

@interface A2DPLink : NSObject

- (instancetype)initWithDevice:(NSUUID *)device signaling:(L2CAPChannel *)signaling;

// The session that handed out `signaling`. Ignored unless BTBRIDGE_MEDIA_SAME_SESSION=1, which makes
// the media transport channel open on this session instead of on a separate "btbridge.media" one.
// Worth measuring: bluetoothd books an L2CAP channel by (session, PSM), so today the second PSM 25
// channel is requested by a different session than the one whose signaling channel carried
// SET_CONFIGURATION and OPEN. What we see on air -- every command accepted, then the sink reporting
// its endpoints not in use and refusing SUSPEND -- is what a transport channel the sink does not
// tie to the stream would look like.
@property(nonatomic, strong, nullable) ClassicSession *signalingOwner;

// Brings a stream at sampleRate to STREAMING on an endpoint of the codec `codec` describes:
// the link finds the sink's endpoint by identity (codec_type and, for a vendor codec, the two
// ids - not by name), asks the vtable for the codec information element and wraps it in
// AVDTP categories. Every refusal names the codec by codec->name.
- (BOOL)startWithCodec:(const a2dp_codec_vtable *)codec atRate:(int)sampleRate error:(NSError **)error;

// Finds the sink's LDAC endpoint and brings a stream at sampleRate to STREAMING. Wrapper
// around startWithCodec:atRate:error: with the LDAC adapter (src/codec/a2dp_codec_ldac.c).
- (BOOL)startLDACAtRate:(int)sampleRate error:(NSError **)error;

// Valid once started.
@property(nonatomic, readonly) int mediaFd;
@property(nonatomic, readonly) uint16_t mediaMTU;

// Identity keys (a2dp_codec_identity_key) of audio sink endpoints observed during the most recent
// discoverAllCodecKeysWithError: or findEndpointForCodec: scan. Empty until a scan runs.
@property(nonatomic, readonly, copy) NSArray<NSString *> *discoveredCodecKeys;

// Runs AVDTP DISCOVER and GET_ALL_CAPABILITIES/GET_CAPABILITIES on every audio sink endpoint,
// records unique identity keys in discoveredCodecKeys, and returns them without sending
// SET_CONFIGURATION or opening a media channel.
- (nullable NSArray<NSString *> *)discoverAllCodecKeysWithError:(NSError **)error;

// Becomes YES if the sink closes or suspends the stream on its own.
@property(atomic, readonly) BOOL interrupted;

// Diagnostic, filled only when BTBRIDGE_SINK_PROBE=1: what the sink says about itself while we are
// streaming. The signaling thread asks it for DISCOVER (each endpoint carries an in-use bit) and
// GET_CONFIGURATION of the endpoint we configured, and the tool prints the lines. This is the only
// observable of the sink's own stream state, because a media channel answers nothing.
@property(nonatomic, readonly, copy) NSArray<NSString *> *sinkProbe;

// Suspends and closes the stream and releases both channels.
- (void)stop;

@end

NS_ASSUME_NONNULL_END
