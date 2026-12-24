// SPDX-License-Identifier: GPL-3.0-only
// The codec contract: one vtable describes any A2DP codec, so the engine and the link stop
// knowing which codec they carry. Plain C, not an Obj-C protocol, because avdtp.c and
// ldac_rtp.c are C and an encoder written in Rust exposes a C ABI - C is the common
// denominator and needs no ARC on the data path.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// a2dp_codec_caps: what one sink endpoint advertises - codec_type, the two vendor ids and
// the codec information bytes after them (src/bluetooth/avdtp.h:71-79).
#include "avdtp.h"

// Largest codec information element any vtable can return, so a caller sizes one fixed
// buffer for SET_CONFIGURATION instead of hard-coding a length: the media codec category is
// 2 + 6 + A2DP_CODEC_MAX_CONFIG for a vendor codec. Sized to hold wide vendor capability
// elements without per-codec dynamic allocation; each adapter still declares its own
// max_config_len <= A2DP_CODEC_MAX_CONFIG.
#define A2DP_CODEC_MAX_CONFIG 40

// A live per-stream codec instance. The layout belongs to the contract instead of to an
// adapter: with two adapters in one program, each defining struct a2dp_codec its own way, the
// same tag would have two incompatible definitions - undefined behaviour (C11 6.2.7p2), silent
// on ld64 and actively merged by this repo's release -flto. So the struct is defined once,
// here, with a single void* every adapter casts back to its own type. Callers other than the
// adapter that created the instance must treat `impl` as private: it is exposed because a
// forward declaration would leave the adapter unable to reach it, not as API.
struct a2dp_codec {
    void *impl;
};
typedef struct a2dp_codec a2dp_codec;

// Why select_config refused. What it replaces is not one code but several distinct outcomes,
// so each member names the A2DPLink.m predicate line it mirrors and the line whose text it
// builds (plan D-9b). A bool would collapse them, and the link could not re-derive which mask
// failed without understanding each codec's bit layout - the coupling D-3 removes. Two classes
// matter at the call site: HARD refusals become the NSError built from the quoted text line;
// SOFT refusals only discard the endpoint being examined, exactly like a false from matches.
// A2DP_REFUSE_NONE is only ever the success value; no refusal maps to it.
typedef enum {
    A2DP_REFUSE_NONE = 0,
    A2DP_REFUSE_NO_MODE,       // hard: no mode for that rate (predicate :166, text :167)
    A2DP_REFUSE_SINK_RATE,     // hard: sink lacks that rate bit (predicate :170, text :172)
    A2DP_REFUSE_SINK_CHANNELS, // hard: sink lacks the channel mode (predicate :175, text :176)
    A2DP_REFUSE_CAPS_TOO_SHORT,// SOFT. Predicate A2DPLink.m:152 is `if (caps->info_len < 2)
                               // continue;` inside the endpoint scan: it sets no *error, and the
                               // user ends up with the :157 text after every SEID was skipped.
                               // It has no text of its own, and must not get one: inventing a
                               // message production never had breaks the REQ-7 golden the T1
                               // pinned. Treat it as "skip this endpoint", not as an error.
    A2DP_REFUSE_BUFFER_SMALL   // hard, contract-only: `cap` cannot hold the element (no such
                               // caller in production today - A2DPLink.m:180 writes unchecked)
} a2dp_refusal;

// The struct carries a tag because two of its fields now name it (plan D-9a/b): inside its own
// body the typedef name is not in scope yet, only `struct a2dp_codec_vtable` is.
typedef struct a2dp_codec_vtable {
    // --- identity -------------------------------------------------------
    // Display name ("LDAC"). Endpoint selection (matches) ignores it, so a renaming in
    // avdtp.c's a2dp_codec_name() cannot change which endpoint is picked; however,
    // a2dp_codec_register() compares the normalized name (when both adapters are named)
    // to decide acceptance/coexistence of vendor adapters sharing the same
    // (codec_type, vendor_id, vendor_codec_id) tuple.
    const char *name;
    // AVDTP media codec type: A2DP_CODEC_SBC / _AAC / _VENDOR (src/bluetooth/avdtp.h:41-45).
    uint8_t codec_type;
    // SIG vendor id, 4 bytes, written little-endian on the wire; 0 for a non-vendor codec
    // (LDAC: A2DP_VENDOR_SONY = 0x0000012d, src/bluetooth/avdtp.h:47).
    uint32_t vendor_id;
    // The vendor's own codec number, 2 bytes little-endian
    // (LDAC: A2DP_CODEC_LDAC = 0x00aa, src/bluetooth/avdtp.h:48).
    uint16_t vendor_codec_id;

    // --- geometry --------------------------------------------------------
    // Every number here is strictly positive: a zero or negative one would size a zero-length
    // buffer or an unwrappable pacing period, and the adapter's own constants forbid it.
    // PCM samples PER CHANNEL that one encode() call consumes; interleaved stereo means the
    // input array holds 2 * frames_per_call floats (LDAC: LDAC_RTP_FRAMES = 128,
    // src/codec/ldac_rtp.h:20-21).
    int frames_per_call;
    // Bytes. Smallest media channel MTU the codec tolerates; below it the link is refused
    // (LDAC: LDAC_RTP_MIN_MTU = 679, libldac's 2-DH5 packet, src/codec/ldac_rtp.h:23-24).
    int min_media_mtu;
    // Bytes. Largest packet encode() can produce; an output buffer must hold at least this
    // much (LDAC: LDAC_RTP_MAX_PACKET = 12 + 1 + 679, src/codec/ldac_rtp.h:26-28).
    int max_packet;
    // Bytes of codec information select_config may write; must stay <= A2DP_CODEC_MAX_CONFIG
    // (LDAC: 2, the rate and channel octets of src/codec/ldac_rtp.h:35-37).
    size_t max_config_len;
    // Minimum codec information bytes required from the sink's capability element during
    // endpoint scanning and select_config. Zero falls back to max_config_len (see
    // a2dp_codec_min_caps_len) for compatibility with vtables that omit this field.
    // Must stay <= sizeof ((a2dp_codec_caps *)0)->info (40); a larger value causes every
    // endpoint to be skipped silently in the scan because avdtp_parse_codec clamps info_len.
    size_t min_caps_info_len;

    // --- operations ------------------------------------------------------
    // Does this vtable own the endpoint's capability element? Compares identity only:
    // codec_type, and for a vendor codec also vendor_id and vendor_codec_id. `self` is the
    // vtable being asked, which lets an adapter write .matches = a2dp_codec_match_ids and bind
    // no address of its own (plan D-9a). A per-adapter shim that hard-codes &a2dp_codec_ldac
    // would be the risk instead: copy it into the next adapter, forget to edit the pointer, and
    // the codec matches the wrong endpoint in silence. A NULL `self` or `caps` answers false
    // rather than faulting: the endpoint scan may hand over a half-parsed element, and a matcher
    // that cannot say "not mine" would crash instead of skipping (src/codec/a2dp_codec.c).
    bool (*matches)(const struct a2dp_codec_vtable *self, const a2dp_codec_caps *caps);
    // Fills `out` (capacity cap) with the codec information element for SET_CONFIGURATION and
    // sets *out_len: only the codec's own bytes, no vendor header, no SEIDs - the link wraps
    // them in the AVDTP categories. Returns false when the codec has no such mode or the sink
    // does not support what was asked; a false return writes nothing at all, so an empty
    // intersection can never reach the wire and **`out`, `*out_len` and the bytes around them
    // keep whatever the caller left** - do not "clear" the length on refusal, the T1 golden
    // pins the untouched sentinel. `self` is the vtable being asked, and `why` names the reason:
    // the link turns it into the error text with codec->name (REQ-7, D-6), so the reason has to
    // cross the boundary. `why` may be NULL for a caller that does not care; it is then simply
    // not written to. On success *why is A2DP_REFUSE_NONE.
    // Null policy, so an adapter is not free to invent one: `self` is never NULL (the caller
    // read this function pointer out of it, and a NULL here is a bug in the caller, not a
    // refusal); a NULL `caps` refuses as A2DP_REFUSE_CAPS_TOO_SHORT (there are no information
    // bytes to read), a NULL `out` or `out_len` refuses as A2DP_REFUSE_BUFFER_SMALL (there is
    // nowhere to put the element). When both a short buffer and a short element apply, the
    // buffer wins: the caller's mistake is reported before the sink's. When caps and out are
    // both missing, CAPS_TOO_SHORT wins: there is no element to read, which is the more
    // fundamental of the two, and neither path writes anything or touches *out_len either way.
    bool (*select_config)(const struct a2dp_codec_vtable *self, const a2dp_codec_caps *caps,
                          int sample_rate, uint8_t *out, size_t cap, size_t *out_len, a2dp_refusal *why);
    // sample_rate in Hz, quality is the codec's own knob (opaque here), media_mtu in bytes.
    // Returns NULL when the codec cannot carry that combination. Called once at start, never
    // from the pacing loop.
    a2dp_codec *(*create)(int sample_rate, int quality, int media_mtu);
    // Consumes 2 * frames_per_call interleaved float32 samples from pcm and writes at most
    // out_cap bytes to out: bytes of packet when one is complete, 0 when the codec is still
    // buffering, -1 on failure or when out_cap is below max_packet.
    // REAL-TIME CONTEXT: the engine calls this from the pacing loop. An implementation must
    // not allocate, must not block, must not log and must not take a lock (constitution Art. VI)
    // - every buffer it needs is sized in create(), and a call that cannot produce a packet
    // returns 0 rather than waiting for one.
    // Bad arguments return -1, they do not crash and do not return 0: a NULL instance, an
    // instance whose adapter state is missing, a NULL `out`, or an out_cap below max_packet all
    // mean "this call cannot produce a packet and must not be retried unchanged", which the
    // engine treats as a hard stop (Art. VI forbids silence that hides a stall). A NULL `pcm`
    // is the caller's bug; adapters may refuse it with -1 rather than read it.
    int (*encode)(a2dp_codec *e, const float *pcm, uint8_t *out, size_t out_cap);
    // Releases everything create() allocated. Must tolerate NULL. Called from the teardown
    // path, which the engine serializes: create/encode/destroy of one instance are never
    // called concurrently with each other.
    void (*destroy)(a2dp_codec *e);
    // Optional adaptive bitrate stepping; NULL for fixed-rate codecs.
    // REAL-TIME CONTEXT: called from the pacing loop (constitution Art. VI) — must not
    // allocate, block, log or take a lock.
    // `steps > 0` raises quality, `steps < 0` lowers quality, `steps == 0` queries the current
    // target's nominal bitrate without changing the target. The query is not guaranteed
    // side-effect-free: a step request that was already authorized but deferred mid-packet may
    // be materialized by the query call itself when it lands on a packet boundary. Returns the
    // nominal TARGET bitrate in kbps (> 0), or -1 on error (NULL instance or invalid state).
    int (*step_quality)(a2dp_codec *e, int steps);
    // Optional dynamic PCM frame count for the next encode() call; NULL for fixed-frame codecs.
    // REAL-TIME CONTEXT: called from the pacing loop (constitution Art. VI) — must not
    // allocate, block, log or take a lock. Must be pure/idempotent between encode() calls:
    // the engine may query it more than once without an intervening encode() (for example
    // after a buffering return or between outer-loop iterations).
    // When non-NULL, `frames_per_call` is the maximum buffer capacity allocated by the engine,
    // this callback returns the samples per channel to pass into the next encode() call
    // (must be in [1, frames_per_call]; anything outside that range is treated as a hard stop),
    // and encode() must read only 2 * frames_for_next(e) floats from `pcm` (never 2 * frames_per_call).
    int (*frames_for_next)(a2dp_codec *e);
} a2dp_codec_vtable;

// The LDAC adapter, wrapping src/codec/ldac_rtp.c (src/codec/a2dp_codec_ldac.c). Not linked
// into the product binary until the engine and the link call it (plan D-9d); T3 promotes it.
extern const a2dp_codec_vtable a2dp_codec_ldac;

// Identity comparison shared by every vtable: true when `c` is an endpoint the codec `vt`
// describes. Its signature is exactly the matches field's, so an adapter assigns it directly.
// Defined in src/codec/a2dp_codec.c, which depends on no adapter (plan D-9c); the function
// reads no codec-specific value, only the two structs' identity fields.
bool a2dp_codec_match_ids(const a2dp_codec_vtable *vt, const a2dp_codec_caps *c);

// Minimum sink capability info length for a vtable: returns min_caps_info_len when set,
// otherwise falls back to max_config_len. Returns 0 for a NULL vtable.
static inline size_t a2dp_codec_min_caps_len(const a2dp_codec_vtable *vt) {
    if (!vt) return 0;
    return vt->min_caps_info_len ? vt->min_caps_info_len : vt->max_config_len;
}

// Formats a stable identity key for one A2DP codec tuple ("v:%08x:%04x" for vendor codecs,
// "t:%02x" otherwise). Returns 1 on success, or 0 (clearing out[0] when possible) if out is
// NULL or cap cannot hold the formatted key plus its NUL terminator.
#define A2DP_CODEC_IDENTITY_KEY_CAP 24
int a2dp_codec_identity_key(uint8_t codec_type, uint32_t vendor_id, uint16_t vendor_codec_id,
                            char *out, size_t cap);

// Fixed-capacity registry for externally supplied codec vtables. Zero dynamic allocation:
// callers register static vtables at startup, and lookups fall back cleanly when empty.
#define A2DP_CODEC_REGISTRY_MAX 8

bool a2dp_codec_register(const a2dp_codec_vtable *codec);
void a2dp_codec_registry_reset(void);
size_t a2dp_codec_registered_count(void);
const a2dp_codec_vtable *a2dp_codec_registered_at(size_t index);
const a2dp_codec_vtable *a2dp_codec_find_caps(const a2dp_codec_caps *caps);
const a2dp_codec_vtable *a2dp_codec_find_by_name(const char *name);
const char *a2dp_codec_display_name(const a2dp_codec_caps *caps);
