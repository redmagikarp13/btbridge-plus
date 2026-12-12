// SPDX-License-Identifier: GPL-3.0-only
// Golden baseline of the LDAC path, captured BEFORE the 002 refactor (spec REQ-5, REQ-7).
//
// Nothing here may be "fixed". These bytes and strings are what the code does today,
// including the parts that look odd; the refactor (T2..T4) must keep every one of them
// identical. If this test fails after a production change, that change is a regression.
//
// Two kinds of pin live here, and every check label carries its tag so a reader of T3 can
// tell at a glance what an assertion actually exercises:
//   * [E] executable - the value comes from calling production code, or from a production
//     header macro, so it cannot be a self-comparison: ldac_rtp_config and ldac_rtp_create
//     (src/codec/ldac_rtp.c), avdtp_parse_codec, a2dp_codec_name and - since T3 -
//     avdtp_build_set_configuration (src/bluetooth/avdtp.c:364-374), which since spec 003 T5
//     delegates its capability tail to avdtp_build_local_capability (avdtp.c:303-351), the LDAC
//     adapter's select_config (src/codec/a2dp_codec_ldac.c), and the codec identity / geometry
//     macros in avdtp.h and ldac_rtp.h. ldac_rtp_create is called only on its refusal paths here
//     (an unsupported rate, an MTU under the minimum); a successful create is deliberately not
//     exercised, so it never returns bytes to pin.
//   * [T] transcription - startLDACAtRate:error: is an Objective-C instance method and still
//     cannot be called from a C harness. What it ASSEMBLES became production C in T3, so the
//     payload is pinned both ways now: build_ldac_set_configuration below is the [T] copy T1
//     transcribed (it survives as the independent reference the builder must agree with), and
//     check_build_set_configuration calls avdtp.c for the [E] half. What stays [T] is the
//     message text, kLocalSEID and localCapabilities - Obj-C or file-static, unreachable here.
// A single [meta] check at the end of main() counts the assertions that ran; it is not a
// third kind of pin, just a guard so a silently skipped check trips the run.
//
// Where a claim about the ADAPTER stops belonging here. tests/test_codec_vtable.c is the binary
// that tests the vtable contract against production: what select_config returns, which
// a2dp_refusal it names and how many bytes it reports are pinned there (:325-328 for the 48 kHz
// success, :414-417 for a rate with no mode), and its :181-189 ties every geometry field both to
// the ldac_rtp.h macro and to REQ-2's literal, which entails the macro's own value. This file pins
// the WIRE - the octets that reach the sink - and the text a user reads. On that rule the T3 fix
// round cut eight assertions: four adapter verdicts, three header-macro values the vtable pairs
// entail, and one property of a literal in this file. The seam keeps its pins, because the
// adapter's bytes equaling the golden's octets is an equality no other file states. One macro pin
// stays (LDAC_RTP_MIN_MTU in check_geometry) on purpose: it is the place this file still names the
// header T2 declared untouchable, so header drift trips the golden by name and not only the other
// binary.
//
// Line numbers, after T3 rewrote src/bluetooth/A2DPLink.m: a bare A2DPLink.m citation is the
// CURRENT file; the transcription builder cites the file as T1 found it, marked "pre-T3", whose
// bytes it still reproduces byte for byte. The T3 review round renumbered the current-file
// citations below, because the fixes it asked for (one construction site for the "don't support"
// sentence, a default: in the refusal switch) inserted lines in A2DPLink.m; the fix round after it
// renumbered them again for the same reason - three more single-construction-site helpers and an
// entry guard. Every one was re-read with grep -n after the edits, not carried over.
//
// Residual values - things that exist NOWHERE except this transcription (no production call
// and no macro reproduces them). Status after T3 and its fix round, item by item:
//   * the SEID << 2 shift used to place an endpoint id in an ACP byte (pre-T3 :182-183): now
//     production (avdtp.c:371-372), pinned [E] by both goldens below;
//   * the literal 10 for the MEDIA_CODEC element length (pre-T3 :187): now computed
//     (avdtp.c:322), pinned [E] as 2 + 6 + info_len;
//   * the 0x00 audio octet (pre-T3 :188): now production (avdtp.c:333), pinned [E];
//   * the ORDER of the six vendor identity bytes (pre-T3 :190-191): now production
//     (avdtp.c:339-344), pinned [E] against kLdacIds, the transcription of that inline array;
//   * kLocalSEID = 1 (A2DPLink.m:10, passed to the builder at :318) - a file static in an Obj-C
//     file, so still transcribed. It is the whole difference between kGoldenReq5 (local SEID 2)
//     and kGoldenProduction (local SEID 1, the bytes on the wire);
//   * "the headphones didn't answer endpoint discovery" (A2DPLink.m:178) - a fixed, nameless
//     string, declared below as kErrNoDiscover so the drift gate covers it. It is still
//     transcription only and deliberately still NOT asserted: comparing it to itself cannot fail
//     (the T3 review cut a check that did exactly that, and the fix round cut the one that stayed),
//     the discovery-fail branch is unreachable from C, and the branch predicate runs inside Obj-C.
//     What naming it buys is gate coverage: while the text was an anonymous literal in the method,
//     scripts/check-golden-strings.sh had no reason to look at it and rewording it failed nothing
//     (T3 review, item 4).
//   * the error / prefix / lastOutcome strings declared in the "Transcribed messages" block
//     below, each the text A2DPLink.m renders. Since T3 the source holds %@ templates filled
//     from codec->name (plan D-6), so these constants are the RENDERED form; the six that name
//     the codec are ALSO pinned for name position in check_error_strings() via their %s
//     templates, and scripts/check-golden-strings.sh is what proves the source still contains
//     each one.
//
// Full list of messages on the LDAC start path, verbatim, with the line that returns each
// (all A2DPLink.m, current numbering) and the condition that selects it. This covers every
// linkError: the path produces; ClassicSession also sets *error on its own failures
// (A2DPLink.m:345 alloc/init, :347 openChannelTo) with strings from another file, and those
// are NOT pinned here.
//   :178  "the headphones didn't answer endpoint discovery"   DISCOVER not accepted (:177)
//   :205  "the headphones' %@ endpoint is in use by another device"  a matching SEP had
//                                                             in_use set (:190-193)
//   :40   "these headphones don't support %@"               no usable SEP found (:207 is the
//                                                             scan's return, and a short
//                                                             capability element lands here too,
//                                                             because the scan only continues
//                                                             (:200, the SOFT refusal of D-9b)).
//                                                             One construction site since the T3
//                                                             review: both callers render it
//                                                             through codecAbsentMessage.
//   :220  "no codec was given to negotiate"                 startWithCodec: handed a NULL vtable
//   :257  "%@ has no %d Hz mode"                    select_config said A2DP_REFUSE_NO_MODE
//                                                             (a2dp_codec_ldac.c:54, whose rate
//                                                             mask is ldac_rtp.c:22-33)
//   :260  "these headphones don't support %@ at %.1f kHz"   A2DP_REFUSE_SINK_RATE
//                                                             (a2dp_codec_ldac.c:56)
//   :265  "these headphones don't support stereo %@"        A2DP_REFUSE_SINK_CHANNELS
//                                                             (a2dp_codec_ldac.c:58)
//   :47   "%@'s configuration element doesn't fit the negotiation buffer"  said twice, built once:
//                                                             A2DP_REFUSE_BUFFER_SMALL (:277) and a
//                                                             0 from the builder (:322), through
//                                                             codecBufferFullMessage
//   :54   "%@ couldn't be configured for these headphones"  a refusal that named no reason
//                                                             (:295, the default: / NONE branch)
//                                                             and the min_media_mtu entry guard
//                                                             (:238-241), through
//                                                             codecUnreasonedMessage
//   :308  "%@ returned a configuration element longer than it declared"  an adapter wrote past its
//                                                             own max_config_len (:305). Said once,
//                                                             so it stays an inline literal
//   :330  "%@ SET_CONFIGURATION: " stringByAppendingString:self.lastOutcome
//   :339  "AVDTP OPEN: " stringByAppendingString:self.lastOutcome
//   :352  "the headphones' packet size (%u bytes) is too small for %@"
//                                                             outMTU < codec->min_media_mtu (:349)
//   :358  "AVDTP START: " stringByAppendingString:self.lastOutcome
// lastOutcome (:162-165) renders "no response", "rejected, error 0x%02x", "general reject"
// or "accepted". Every %@ above is "LDAC" for the LDAC vtable, which is what the render pins
// below assert.
//
// That is the whole file now, and the fact is checkable rather than claimed: A2DPLink.m holds 17
// occurrences of linkError( (grep -o counts them: one definition plus 16 sites), those 16 build the
// 14 sentences listed above, and every one of the 14 is declared as a constant below - 8 kErr*,
// 3 kPrefix*, 4 kOutcome* and 9 %s templates, which is the 24 the drift gate's want counts. Before
// the fix round four of them (:220, :47, :54, :308) had no constant, so the gate proved "a pinned
// name is in the source" and never "every message in the source has a pin"; the source comment on
// the default: branch asserted otherwise and said so about a text nothing read. The reverse
// direction is now pinned too, by the script's count of linkError( sites, so a fifteenth sentence
// cannot be added anonymously.
//
// Three of the fourteen sentences are said by two branches each - :40 at :207/:274, :47 at :277/:322
// and :54 at :239/:295. That is why they are built in helpers: the gate counts the literal it pins, and
// a text that exists twice satisfies its own pin with either copy, which is the failure the T3 review
// measured for "don't support".
//
// Observed while pinning, deliberately NOT changed (spec 002 lists them as out of scope):
//   * avdtp.h:47-48 name the pair A2DP_VENDOR_SONY = 0x0000012d and A2DP_CODEC_LDAC = 0x00aa,
//     which reads swapped next to BlueZ's naming. The wire result is nevertheless correct
//     and self-consistent here: the builder writes vendor_id then vendor_codec_id little-endian
//     (avdtp.c:339-344) and avdtp.c:254-255 parses a sink's element in that same order, so
//     a2dp_codec_name (avdtp.c:276) matches LDAC both ways. Pinned as is.
//   * pre-T3 A2DPLink.m:180 reserved cfg[32] and wrote 16 bytes into it with no length check,
//     the overflow plan D-5 sizes away. It is gone: the buffer is now 8 + 6 +
//     A2DP_CODEC_MAX_CONFIG (A2DPLink.m:318), the builder returns 0 rather than clipping
//     (avdtp.c:326) and refuses an information element no length octet can hold (avdtp.c:321).
//   * The comment at A2DPLink.m:160 gives "rejected (error 0x31)" as its example, but the
//     code that emits it is at :163 ("rejected, error 0x%02x"). The golden pins the code,
//     not the stale comment.

#include <stdio.h>
#include <string.h>

#include "a2dp_codec.h"
#include "avdtp.h"
#include "ldac_rtp.h"
// The same header constants ldac_rtp.c:23-37 writes into the codec information element,
// so the rate and channel bytes asserted below are named, not remembered. The Makefile
// lists this header as a prerequisite because the test pins values taken from it.
#include "ldacBT.h"
// Shared wire capture: the LDAC GET_ALL_CAPABILITIES accept frame and its information-byte
// offsets, identical to what tests/test_avdtp.c splits.
#include "avdtp_fixtures.h"

// Total assertions main() must execute, counting the self-check itself. Bumped/trimmed
// whenever a check is added or removed; see the [meta] guard at the end of main().
// 107 = the eight check_* functions plus this self-count. Breakdown, so a future edit knows
// what it is changing: check_config_element 16, check_set_configuration 14,
// check_build_set_configuration 24 (20, plus the four information-length boundary pins the T3 fix
// round added), check_negotiation_predicates 21, check_vtable_path_matches_golden 7 (11 minus four
// adapter verdicts that belong to tests/test_codec_vtable.c), check_geometry 5 (8 minus three
// header-macro values that binary's pairs entail), check_local_capabilities 4,
// check_error_strings 15 (the 15 renders; the T3 review's kErrNoDiscover property pin came out in
// the fix round, see M-7 in that function), [meta] 1.
#define kExpectedAssertions 107

static int checks;
static int failures;

// --- Messages of the negotiation path, one template per branch -------------------------
// Single source for both the predicate checks below (each prints the message its branch
// owns when it flips) and the render checks in check_error_strings(). These still carry the
// literal "LDAC": T3 moved the name into codec->name, and the kErr*Fmt block right after
// this one is the machine-readable statement of that. scripts/check-golden-strings.sh is
// what proves the two agree with the source - each constant below must appear, as its
// normalized %@ form, exactly once in A2DPLink.m - so a here-doc line number is a pointer for
// the reader and nothing more, never the thing that makes the gate pass.
static const char *const kErrNoMode = "LDAC has no %d Hz mode"; // A2DPLink.m:257
static const char *const kErrNoRate = "these headphones don't support LDAC at %.1f kHz"; // A2DPLink.m:260
static const char *const kErrNoStereo = "these headphones don't support stereo LDAC"; // A2DPLink.m:265
static const char *const kErrMtu = "the headphones' packet size (%u bytes) is too small for LDAC"; // :352
static const char *const kErrBusy = "the headphones' LDAC endpoint is in use by another device"; // :205
static const char *const kErrAbsent = "these headphones don't support LDAC"; // :40, returned at :207/:274
// A2DPLink.m:178, the one message of the path that names no codec and takes no argument. Since
// the T3 review it is declared here as well as in the message list above: being a kErr* constant
// is what puts it under scripts/check-golden-strings.sh, which an anonymous literal escaped. It is
// [T] only, and is NOT rendered by a check below - the branch that returns it needs the AVDTP
// signaling channel, which no C harness has, and strcmp-ing the literal with itself cannot fail.
static const char *const kErrNoDiscover = "the headphones didn't answer endpoint discovery"; // A2DPLink.m:178
// A2DPLink.m:220, added by the T3 fix round for the same reason as kErrNoDiscover: the sentence
// arrived with the vtable entry point and was an anonymous literal, so the drift gate never looked
// at it. Nothing renders it below, and nothing can - the branch needs a NULL vtable handed to an
// Obj-C method. Its only guard is this constant plus the gate's count of linkError( sites.
static const char *const kErrNoCodec = "no codec was given to negotiate"; // A2DPLink.m:220
static const char *const kPrefixSetConfig = "LDAC SET_CONFIGURATION: "; // A2DPLink.m:330
static const char *const kPrefixOpen = "AVDTP OPEN: "; // A2DPLink.m:339
static const char *const kPrefixStart = "AVDTP START: "; // A2DPLink.m:358
// lastOutcome templates, A2DPLink.m:162-165.
static const char *const kOutcomeNoResponse = "no response";
static const char *const kOutcomeReject = "rejected, error 0x%02x";
static const char *const kOutcomeGeneralReject = "general reject";
static const char *const kOutcomeAccept = "accepted";

// --- Codec-name templates (plan D-6) ---------------------------------------------------
// Every A2DPLink.m message above that names the codec, rewritten with the codec name
// replaced by %s and everything else identical. This is the shape T3 introduced: the name
// comes from codec->name, so what matters is WHERE the name sits, not the literal.
// check_error_strings() renders each with "LDAC" and asserts it reproduces the message
// exactly - which is the machine-readable form of "T3 must not move the word".
// kErrNoDiscover and kErrNoCodec have no twin below: they take no name, so the constants above are
// already the whole text.
static const char *const kErrNoModeFmt = "%s has no %d Hz mode"; // A2DPLink.m:257
static const char *const kErrNoRateFmt = "these headphones don't support %s at %.1f kHz"; // A2DPLink.m:260
static const char *const kErrNoStereoFmt = "these headphones don't support stereo %s"; // A2DPLink.m:265
static const char *const kErrMtuFmt = "the headphones' packet size (%u bytes) is too small for %s"; // :352
static const char *const kErrBusyFmt = "the headphones' %s endpoint is in use by another device"; // :205
static const char *const kErrAbsentFmt = "these headphones don't support %s"; // :40, returned at :207/:274
// The three the T3 fix round added, so that every sentence the file renders is declared here. They
// are deliberately NOT rendered in check_error_strings(), unlike the six above: those pair a
// pre-T3 literal (what the user read then) with the template that must reproduce it (what T3 must
// not move), and the pair is the machine-readable form of "the word did not move". These three
// describe sentences that did not exist before T3 - measured, `git show 31a8702:src/bluetooth/
// A2DPLink.m | grep -c` gives 0 for each - so a render here would compare a template with a literal
// this file typed, which is the tautology the M-7 cut removed. What pins them instead is this
// constant against the source (check 1 of the gate, which reads the %@ form and so pins WHERE the
// name sits) plus the gate's pairing of each sentence to its branch by construction site.
static const char *const kErrNoFitFmt = "%s's configuration element doesn't fit the negotiation buffer"; // :47, called at :277/:322
static const char *const kErrUnreasonedFmt = "%s couldn't be configured for these headphones"; // :54, called at :239/:295
static const char *const kErrTooLongFmt = "%s returned a configuration element longer than it declared"; // :308

// Four of the sentences above are never read by C code in this binary: the branches that render them
// need an Obj-C method (the endpoint discovery request, a NULL vtable handed to startWithCodec:) or a
// refusal no adapter in this tree produces (an unreasoned refusal, an element longer than declared).
// They are gathered here so -Wunused-const-variable does not push this file into inventing an
// assertion for each - and an assertion about a literal this file types is exactly the tautology the
// M-7 cut removed: it can only fail when someone edits this file, never when production changes.
// `used` keeps the table from being reported as dead on its own; the drift gate counts these four from
// their declarations above (its awk reads `static const char *const k(Err|Prefix|Outcome)* = ` lines)
// and never looks at this list, so adding or removing an entry here changes no gate behaviour.
static const char *const kGateOnlyMessages[] __attribute__((used)) = {
    kErrNoDiscover, kErrNoCodec, kErrUnreasonedFmt, kErrTooLongFmt,
};

static void expect_long(const char *what, long got, long want) {
    checks++;
    if (got != want) {
        printf("FAIL: %s: got %ld, want %ld\n", what, got, want);
        failures++;
    }
}

static void expect_true(const char *what, int got) { expect_long(what, got != 0, 1); }

// A predicate that routes to a specific user-visible message. want is the value the real
// code produces today: 1 for "the sink supports it, no error", 0 for the synthetic sinks
// that must fall into the error branch.
static void expect_branch(const char *what, int predicate, int want, const char *message_of_the_branch) {
    checks++;
    if (predicate != want) {
        printf("FAIL: %s: predicate is %d, pinned %d\n  the branch this predicate selects says: \"%s\"\n", what,
               predicate, want, message_of_the_branch);
        failures++;
    }
}

// Printing is clamped, as the sibling binary does (tests/test_codec_vtable.c:82-88, whose reasoning
// this mirrors; that one clamps the print only and this one clamps the comparison too, for the reason
// below). Clamping matters because this runs on the failure path only, so an unbounded length turns a
// readable FAIL line into a sanitizer report about the stack. kHexDumpMax is above every real
// comparison in this file - the longest buffer pinned below is 32 bytes (uint8_t out[32], and
// avdtp.h:76's info[32]) - so the clamp binds only on a length that is itself the bug.
#define kHexDumpMax 64

static void print_hex(const uint8_t *b, size_t n) {
    if (n > kHexDumpMax) n = kHexDumpMax;
    for (size_t i = 0; i < n; i++) printf("%s%02x", i ? " " : "", b[i]);
}

// The clamp lives here rather than in each caller, which is what the T3 fix round asked for. Three
// sites below compute `n - 2` (:460, :665, :721), and a builder that regressed to returning 0 turns
// that into (size_t)-1: memcmp of that length reads past both buffers and the print walks off the
// stack, so the suite crashes instead of printing which pin broke. `n != m` short-circuits ahead of
// the compare, so memcmp only ever runs with n == m; clamping that length to kHexDumpMax keeps every
// real comparison intact (no pin here is longer than 32) and makes the broken one print instead of
// fault. Each site guards its own subtraction too - :460 and :665 short-circuit, :721 passes
// `n >= 2 ? n - 2 : 0` - because an out-of-bounds argument is a bug this function cannot see.
static void expect_bytes(const char *what, const uint8_t *got, size_t n, const uint8_t *want, size_t m) {
    checks++;
    size_t cmp = n > kHexDumpMax ? kHexDumpMax : n;
    if (n != m || memcmp(got, want, cmp) != 0) {
        printf("FAIL: %s\n  got : ", what);
        print_hex(got, n);
        printf("\n  want: ");
        print_hex(want, m);
        printf("  (%zu bytes, want %zu)\n", n, m);
        failures++;
    }
}

static void expect_str(const char *what, const char *got, const char *want) {
    checks++;
    if (strcmp(got, want) != 0) {
        printf("FAIL: %s\n  got : \"%s\"\n  want: \"%s\"\n", what, got, want);
        failures++;
    }
}

// ---------------------------------------------------------------------------
// Codec information element (2 bytes), derived by calling the real function.
// ---------------------------------------------------------------------------

static void check_config_element(void) {
    static const int kRates[] = {44100, 48000, 88200, 96000};
    uint8_t acc = 0;
    for (size_t i = 0; i < sizeof kRates / sizeof kRates[0]; i++) {
        uint8_t w[2] = {0xab, 0xab};
        checks++;
        if (!ldac_rtp_config(kRates[i], w)) {
            printf("FAIL: [E] ldac_rtp_config(%d) returned false; A2DPLink.m:257 would now fire: \"%s\"\n", kRates[i],
                   kErrNoMode);
            failures++;
            continue;
        }
        acc |= w[0];
        expect_long("[E] rate byte has exactly one bit set", (long)((w[0] & (w[0] - 1)) == 0), 1);
        expect_long("[E] channel byte is stereo", w[1], LDACBT_CHANNEL_MODE_STEREO);
    }
    // A sink advertising all four rates says 0x3c - the value in the captured capability
    // element below and in A2DPLink.m:72's localCapabilities. Built here by OR-ing the
    // four supported rate bits, so neither literal comes from memory.
    expect_long("[E] union of the four LDAC rate bits", acc, 0x3c);

    // Rates with no LDAC mode: the false return is what selects A2DPLink.m:257. Both
    // 32000 and 192000 fall through to the default branch at ldac_rtp.c:34.
    uint8_t junk[2] = {0x5a, 0xa5};
    expect_branch("[E] 32000 Hz has no LDAC mode", ldac_rtp_config(32000, junk), 0, kErrNoMode);
    expect_branch("[E] 192000 Hz has no LDAC mode", ldac_rtp_config(192000, junk), 0, kErrNoMode);
    expect_branch("[E] 0 Hz has no LDAC mode", ldac_rtp_config(0, junk), 0, kErrNoMode);
}

// ---------------------------------------------------------------------------
// SET_CONFIGURATION payload, transcribed from what A2DPLink.m did before T3.
// ---------------------------------------------------------------------------

// Mirrors the byte assembly the method performed at pre-T3 A2DPLink.m:180-194. It is NOT a
// call into production - the method is Obj-C and unreachable from this C harness - so every
// result it feeds is tagged [T]. Returns the length, or 0 for either of two causes: the rate
// has no LDAC mode (production bails at A2DPLink.m:256-257), or cap is too small (test-only).
//
// The per-line citations below read "pre-T3 :NNN" and point at the file as T1 found it
// (git show 31a8702:src/bluetooth/A2DPLink.m), because T3 replaced that block with a single
// call to avdtp_build_set_configuration. This function is now the INDEPENDENT reference the
// production builder is checked against; check_build_set_configuration() is what compares
// the two, byte for byte, so a reordering in C fails here and not only in the literal.
//
// The `if (cap < ...) return 0;` guard below was, when T1 was written, a divergence: the
// hand-written code reserved cfg[32] and wrote its 16 bytes with no length check at all,
// which is the overflow plan D-5 sizes away. T3 closed that - avdtp.c:326 refuses a short
// out_cap - so this builder's guard is now the mirror of production behaviour rather than an
// addition to it, and the out_cap case is asserted against the real function too.
//
// local_seid is a parameter because kLocalSEID (A2DPLink.m:10) is a static inside an
// Objective-C file and is not reachable from C; the value the product sends is 1, which
// the second golden below pins.
static size_t build_ldac_set_configuration(uint8_t remote_seid, uint8_t local_seid, int sample_rate, uint8_t *cfg,
                                           size_t cap) {
    uint8_t wanted[2];
    if (!ldac_rtp_config(sample_rate, wanted)) return 0;
    if (cap < 2 + 2 + 2 + 2 + 6 + sizeof wanted) return 0;  // mirrors avdtp.c:326

    size_t n = 0;
    cfg[n++] = (uint8_t)(remote_seid << 2); // pre-T3 :182
    cfg[n++] = (uint8_t)(local_seid << 2);  // pre-T3 :183
    cfg[n++] = AVDTP_CAT_MEDIA_TRANSPORT;   // pre-T3 :184, avdtp.h:36
    cfg[n++] = 0;                           // pre-T3 :185: media transport has no body
    cfg[n++] = AVDTP_CAT_MEDIA_CODEC;       // pre-T3 :186, avdtp.h:37
    cfg[n++] = 10;                          // pre-T3 :187: literal then; == 2 + 6 + 2,
                                            // which avdtp.c:322 now computes from info_len
    cfg[n++] = 0x00;                        // pre-T3 :188: media codec 0 = audio
    cfg[n++] = A2DP_CODEC_VENDOR;           // pre-T3 :189, avdtp.h:44
    // pre-T3 :190 kept the next six bytes in an inline array (ldacIds, transcribed at
    // kLdacIds below). Written here from the macros instead, in the little-endian order
    // avdtp.c:254-255 reads them back: vendor_id (4 bytes) then vendor_codec_id (2 bytes).
    uint32_t vendor = A2DP_VENDOR_SONY; // avdtp.h:47
    uint16_t codec = A2DP_CODEC_LDAC;   // avdtp.h:48
    cfg[n++] = (uint8_t)vendor;
    cfg[n++] = (uint8_t)(vendor >> 8);
    cfg[n++] = (uint8_t)(vendor >> 16);
    cfg[n++] = (uint8_t)(vendor >> 24);
    cfg[n++] = (uint8_t)codec;
    cfg[n++] = (uint8_t)(codec >> 8);
    memcpy(cfg + n, wanted, sizeof wanted); // pre-T3 :193
    n += sizeof wanted;
    return n;
}

// REQ-5's 16 bytes: remote SEID 1, local SEID 2, 48 kHz, stereo. Only the first two bytes
// depend on the SEIDs; bytes 2..15 are the payload proper.
static const uint8_t kGoldenReq5[16] = {
    0x04, 0x08, 0x01, 0x00, 0x07, 0x0a, 0x00, 0xff, 0x2d, 0x01, 0x00, 0x00, 0xaa, 0x00, 0x10, 0x01,
};

// The same assembly with the local SEID the product actually uses: kLocalSEID = 1
// (A2DPLink.m:10), so byte 1 is 0x04. This is the sequence on the wire today, and the one
// T3 must reproduce unchanged.
static const uint8_t kGoldenProduction[16] = {
    0x04, 0x04, 0x01, 0x00, 0x07, 0x0a, 0x00, 0xff, 0x2d, 0x01, 0x00, 0x00, 0xaa, 0x00, 0x10, 0x01,
};

// pre-T3 A2DPLink.m:190, verbatim (shared literal from avdtp_fixtures.h); compared against
// the macro-derived bytes built above, which is the check that actually ties the two.
static const uint8_t kLdacIds[6] = {AVDTP_LDAC_ID_BYTES};

static void check_set_configuration(void) {
    uint8_t cfg[32]; // pre-T3 A2DPLink.m:180; production now sizes by A2DP_CODEC_MAX_CONFIG

    size_t n = build_ldac_set_configuration(1, 2, 48000, cfg, sizeof cfg);
    expect_long("[T] SET_CONFIGURATION length (REQ-5: 16 bytes)", (long)n, 16);
    expect_bytes("[T] SET_CONFIGURATION LDAC 48 kHz stereo, remote SEID 1 / local SEID 2", cfg, n, kGoldenReq5,
                 sizeof kGoldenReq5);

    n = build_ldac_set_configuration(1, 1, 48000, cfg, sizeof cfg);
    expect_long("[T] SET_CONFIGURATION length with kLocalSEID", (long)n, 16);
    expect_bytes("[T] SET_CONFIGURATION with kLocalSEID = 1 - the real wire bytes", cfg, n, kGoldenProduction,
                 sizeof kGoldenProduction);

    // The MEDIA_CODEC category length must stay derivable rather than magic: 2 (audio +
    // codec type) + 6 (vendor header) + 2 (codec information). T3 computes it (plan D-5).
    expect_long("[T] media codec category length == 2 + 6 + info_len", cfg[5], 2 + 6 + 2);
    expect_long("[T] payload == 2 SEID + 2 MEDIA_TRANSPORT + 2 MEDIA_CODEC(cat+len) + cfg[5] body", (long)n,
                2 + 2 + 2 + (long)cfg[5]);

    // An unsupported rate produces no payload at all: the method bails at A2DPLink.m:256-257.
    expect_branch("[T] 32000 Hz sends no SET_CONFIGURATION",
                  build_ldac_set_configuration(1, 1, 32000, cfg, sizeof cfg) == 0, 1, kErrNoMode);

    // The golden's six identity bytes must equal the transcribed ldacIds literal. The macros
    // (A2DP_VENDOR_SONY / A2DP_CODEC_LDAC, written little-endian above and pinned to the
    // golden at the expect_bytes for the whole payload) are what tie those bytes to avdtp.h;
    // this specific assertion compares the golden slice to the pre-T3 :190 literal.
    expect_bytes("[T] golden identity bytes == transcribed ldacIds (pre-T3 A2DPLink.m:190)", kGoldenReq5 + 8, 6,
                 kLdacIds, 6);

    // Round trip through the real parser: a sink reading our payload sees LDAC, which is
    // the predicate a2dp_codec_match_ids supplies to codec->matches now that T3 wired it in
    // (A2DPLink.m:189; avdtp.c:276 makes the same comparison behind the name).
    a2dp_codec_caps back;
    n = build_ldac_set_configuration(1, 1, 48000, cfg, sizeof cfg);
    checks++;
    // n < 2 first, so the -2 below is never taken on a zero length: a transcription builder that
    // stopped returning bytes must FAIL this check, not hand avdtp_parse_codec (size_t)-1 to read.
    if (n < 2 || !avdtp_parse_codec(cfg + 2, n - 2, &back)) {
        printf("FAIL: [E] avdtp_parse_codec rejected our own SET_CONFIGURATION payload\n  the user would now see:"
               " \"%s\"\n",
               kPrefixSetConfig);
        failures++;
    }
    expect_long("[E] parsed codec_type", back.codec_type, A2DP_CODEC_VENDOR);
    expect_long("[E] parsed vendor_id", back.vendor_id, A2DP_VENDOR_SONY);
    expect_long("[E] parsed vendor_codec_id", back.vendor_codec_id, A2DP_CODEC_LDAC);
    expect_bytes("[E] parsed codec information", back.info, back.info_len, kGoldenProduction + 14, 2);
    expect_str("[E] a2dp_codec_name of our own payload (avdtp.c:276)", a2dp_codec_name(&back), "LDAC");
}

// ---------------------------------------------------------------------------
// The sink side of the negotiation, from a real captured capability element.
// ---------------------------------------------------------------------------

// GET_ALL_CAPABILITIES accept (LDAC) captured from a WH-1000XM6 - now sourced from the
// shared tests/avdtp_fixtures.h, byte-identical to what tests/test_avdtp.c splits. Layout
// (see the fixture for the full breakdown): [0..1] header, [2..3] MEDIA_TRANSPORT (len 0),
// [4..5] MEDIA_CODEC (len 10), [6] audio, [7] codec type, [8..13] vendor ids, [14..15]
// codec information = 0x3c rates, 0x07 channel modes, [16..19] vendor, [20..21] delay.
static const uint8_t kSinkCapsLdac[] = {AVDTP_SINK_CAPS_LDAC_BYTES};
#define SINK_INFO_RATES AVDTP_SINK_INFO_RATES // message index of codec information byte 0
#define SINK_INFO_MODES AVDTP_SINK_INFO_MODES // message index of codec information byte 1

static void check_negotiation_predicates(void) {
    a2dp_codec_caps caps;
    checks++;
    if (!avdtp_parse_codec(kSinkCapsLdac + 2, sizeof kSinkCapsLdac - 2, &caps)) {
        printf("FAIL: [E] could not parse the captured LDAC capability element; the user would now"
               " see: \"%s\"\n",
               kErrAbsent);
        failures++;
        return;
    }
    expect_str("[E] captured sink is LDAC", a2dp_codec_name(&caps), "LDAC");
    expect_long("[E] captured sink info_len", (long)caps.info_len, 2);
    expect_long("[E] captured sink vendor_id", caps.vendor_id, A2DP_VENDOR_SONY);
    expect_long("[E] captured sink vendor_codec_id", caps.vendor_codec_id, A2DP_CODEC_LDAC);
    // The SINK_INFO_* indices must be where avdtp_parse_codec actually puts the codec
    // information; without these the byte pokes below would edit the wrong offset and the
    // branch checks would silently test nothing.
    expect_long("[E] SINK_INFO_RATES is the parsed information byte 0", caps.info[0], kSinkCapsLdac[SINK_INFO_RATES]);
    expect_long("[E] SINK_INFO_MODES is the parsed information byte 1", caps.info[1], kSinkCapsLdac[SINK_INFO_MODES]);

    uint8_t wanted[2] = {0, 0};
    checks++;
    if (!ldac_rtp_config(48000, wanted)) {
        printf("FAIL: [E] ldac_rtp_config(48000) returned false; the sink-mask checks below would run"
               " on {0,0} and A2DPLink.m:257 would now fire: \"%s\"\n",
               kErrNoMode);
        failures++;
    }
    // The predicates now live in the LDAC adapter (a2dp_codec_ldac.c:56 and :58, the
    // SINK_RATE / SINK_CHANNELS branches); these transcribe them against the sink mask.
    // On the real sink both masks pass for 48 kHz stereo.
    expect_branch("[T] 48 kHz is in the sink's rate mask", (caps.info[0] & wanted[0]) != 0, 1, kErrNoRate);
    expect_branch("[T] stereo is in the sink's channel mask", (caps.info[1] & wanted[1]) != 0, 1, kErrNoStereo);
    expect_branch("[T] 96 kHz is in the real sink's rate mask too",
                  (caps.info[0] & LDACBT_SAMPLING_FREQ_096000) != 0, 1, kErrNoRate);

    // Sinks that would take the other branches: one byte changed in the captured element,
    // then re-parsed, so the predicate runs on real parser output. These two variants are
    // synthetic - the XM6 itself cannot reach those paths.
    uint8_t noRate[sizeof kSinkCapsLdac];
    memcpy(noRate, kSinkCapsLdac, sizeof noRate);
    noRate[SINK_INFO_RATES] = 0x30; /* 0x10|0x20 = 48 kHz + 44.1 kHz only
                                       (ldacBT.h:506-514: 044100=0x20, 048000=0x10,
                                       088200=0x08, 096000=0x04, 176400=0x02), so this poke
                                       drops 96 kHz (0x04) AND 88.2 kHz (0x08). The branch
                                       below exercises 96 kHz and 48 kHz; nothing here
                                       depends on 88.2 kHz. */
    uint8_t noStereo[sizeof kSinkCapsLdac];
    memcpy(noStereo, kSinkCapsLdac, sizeof noStereo);
    noStereo[SINK_INFO_MODES] = 0x06; // drops the stereo bit (0x01)

    a2dp_codec_caps sinkNoRate, sinkNoStereo;
    checks++;
    if (!avdtp_parse_codec(noRate + 2, sizeof noRate - 2, &sinkNoRate) ||
        !avdtp_parse_codec(noStereo + 2, sizeof noStereo - 2, &sinkNoStereo)) {
        printf("FAIL: [E] a synthetic sink capability variant stopped parsing as LDAC\n");
        failures++;
    }
    expect_str("[E] dropping a rate bit does not stop it being LDAC", a2dp_codec_name(&sinkNoRate), "LDAC");
    // Each variant changed exactly the one information byte it claimed to.
    expect_long("[E] noRate variant: rate byte is the poked one", sinkNoRate.info[0], noRate[SINK_INFO_RATES]);
    expect_long("[E] noRate variant: channel modes untouched", sinkNoRate.info[1], caps.info[1]);
    expect_long("[E] noStereo variant: channel byte is the poked one", sinkNoStereo.info[1],
                noStereo[SINK_INFO_MODES]);
    expect_long("[E] noStereo variant: rate mask untouched", sinkNoStereo.info[0], caps.info[0]);
    expect_branch("[T] 96 kHz against a sink without that rate -> A2DPLink.m:260 fires",
                  (sinkNoRate.info[0] & LDACBT_SAMPLING_FREQ_096000) != 0, 0, kErrNoRate);
    expect_branch("[T] 48 kHz is still fine there, so :260 is not what the XM6 hits",
                  (sinkNoRate.info[0] & wanted[0]) != 0, 1, kErrNoRate);
    expect_branch("[T] stereo against a sink without the stereo bit -> A2DPLink.m:265 fires",
                  (sinkNoStereo.info[1] & wanted[1]) != 0, 0, kErrNoStereo);
    expect_branch("[T] its rate mask is untouched, so :260 does not fire first",
                  (sinkNoStereo.info[0] & wanted[0]) != 0, 1, kErrNoRate);
}

// ---------------------------------------------------------------------------
// T3 (plan D-8): the SAME assembly as production code. avdtp_build_set_configuration is what
// startWithCodec:atRate:error: now calls, so these checks execute the bytes that go on the wire
// instead of transcribing them. This is the "depois" REQ-5 asks for; the [T] checks above stay
// as the independent reference they must agree with.
// ---------------------------------------------------------------------------

static void check_build_set_configuration(void) {
    uint8_t wanted[2] = {0, 0};
    checks++;
    if (!ldac_rtp_config(48000, wanted)) {
        printf("FAIL: [E] ldac_rtp_config(48000) returned false; the builder checks below would run on {0,0}"
               " and the link would now fire: \"%s\"\n",
               kErrNoMode);
        failures++;
        return;
    }
    uint8_t out[32];

    // REQ-5's own case: remote SEID 1, local SEID 2.
    size_t n = avdtp_build_set_configuration(1, 2, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, wanted,
                                             sizeof wanted, out, sizeof out);
    expect_long("[E] avdtp_build_set_configuration length (REQ-5: 16 bytes)", (long)n, 16);
    expect_bytes("[E] production builder == kGoldenReq5 (remote SEID 1 / local SEID 2)", out, n, kGoldenReq5,
                 sizeof kGoldenReq5);

    // The wire case. Local SEID 1 is still a transcribed value (kLocalSEID, A2DPLink.m:10, is a
    // static inside an Obj-C file), but every byte it produces now comes from production.
    n = avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, wanted,
                                      sizeof wanted, out, sizeof out);
    expect_long("[E] production builder length with kLocalSEID = 1", (long)n, 16);
    expect_bytes("[E] production builder == kGoldenProduction (the bytes on the wire today)", out, n,
                 kGoldenProduction, sizeof kGoldenProduction);

    // The MEDIA_CODEC length is computed, never the literal 10 (plan D-5); the golden's 0x0a is
    // what that arithmetic has to give for a 2-byte element.
    expect_long("[E] production MEDIA_CODEC length == 2 + 6 + info_len", (long)out[5], (long)(2 + 6 + sizeof wanted));
    expect_long("[E] production payload == 2 SEID + 2 transport + 2 codec + MEDIA_CODEC length", (long)n,
                2 + 2 + 2 + (long)out[5]);

    // Capacity guard. The pre-T3 A2DPLink.m:180 cfg[32] had no check at all (the divergence
    // build_ldac_set_configuration documents); the builder's own out_cap is what stops an
    // information element longer than the buffer from being copied over the end.
    memset(out, 0xee, sizeof out);
    expect_long("[E] builder refuses an out_cap one byte short",
                (long)avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC,
                                                    wanted, sizeof wanted, out, 15),
                0);
    expect_long("[E] a refused build writes nothing into out", out[0], 0xee);
    uint8_t exact[16];
    expect_long("[E] builder accepts an out_cap of exactly 16",
                (long)avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC,
                                                    wanted, sizeof wanted, exact, sizeof exact),
                16);
    expect_long("[E] builder refuses a NULL out",
                (long)avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC,
                                                    wanted, sizeof wanted, NULL, 32),
                0);

    // The information-length contract the T3 fix round added at avdtp.c:321. Unreachable from this
    // tree - the link caps info_len at codec->max_config_len (A2DPLink.m:305) and avdtp_parse_codec
    // clamps to sizeof out->info (avdtp.c:259) - pinned because avdtp.h states this builder as the
    // API for the adapters spec 002 REQ-8 and spec 005 register, and because the two SIZE_MAX cases
    // are the ones that used to get through everything else. category is size_t arithmetic
    // (avdtp.c:322): with the vendor header (ids = 6) an info_len of (size_t)-1 makes category 7 and
    // one of (size_t)-7 makes it 0, so the length-octet guard passes, total passes out_cap, and the
    // only thing left was a memcpy of that length over a 32-byte buffer.
    // Declared here because both this boundary case and the non-vendor shape case below need an
    // information element that is not LDAC's. The octets are arbitrary filler, not a real SBC or AAC
    // element: spec 002 adds no codec, these only pin the builder's length arithmetic.
    static const uint8_t kShapeInfo[4] = {0x11, 0x22, 0x33, 0x44};
    char shown[96];
    snprintf(shown, sizeof shown, kErrNoFitFmt, "LDAC"); // the sentence, as the link renders it at :322
    memset(out, 0xee, sizeof out);
    expect_branch("[E] builder refuses info_len (size_t)-1, whose wrapped category read as 7",
                  avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, wanted,
                                                 (size_t)-1, out, sizeof out) == 0,
                  1, shown);
    expect_branch("[E] builder refuses info_len (size_t)-7, whose wrapped category read as 0",
                  avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, wanted,
                                                 (size_t)-7, out, sizeof out) == 0,
                  1, shown);
    expect_branch("[E] builder refuses info_len 0x100, one past what a length octet can hold",
                  avdtp_build_set_configuration(3, 1, A2DP_CODEC_SBC, 0, 0, kShapeInfo, 0x100, out,
                                                 sizeof out) == 0,
                  1, shown);
    expect_long("[E] an information element no octet can hold writes nothing", out[0], 0xee);

    // A non-vendor codec gets no 6-byte vendor header, so the category is 2 + info_len (plan
    // D-5's rule). Same kShapeInfo filler declared above - four bytes that belong to no real SBC or
    // AAC element; only the builder's length arithmetic is pinned here.
    n = avdtp_build_set_configuration(3, 1, A2DP_CODEC_SBC, 0, 0, kShapeInfo, sizeof kShapeInfo, out, sizeof out);
    expect_long("[E] non-vendor MEDIA_CODEC length == 2 + info_len", (long)out[5], (long)(2 + sizeof kShapeInfo));
    expect_long("[E] non-vendor payload == 6 + that length", (long)n, (long)(6 + out[5]));
    expect_true("[E] a non-vendor build writes no vendor ids between the type and the information",
                out[6] == 0x00 && out[7] == A2DP_CODEC_SBC && memcmp(out + 8, kShapeInfo, sizeof kShapeInfo) == 0);

    // Inverse pair: the sink-side parser reads back exactly what the builder wrote, which is the
    // claim in avdtp.h. Zeroed first so a parse failure leaves defined bytes below.
    a2dp_codec_caps back;
    memset(&back, 0, sizeof back);
    n = avdtp_build_set_configuration(1, 1, A2DP_CODEC_VENDOR, A2DP_VENDOR_SONY, A2DP_CODEC_LDAC, wanted,
                                      sizeof wanted, out, sizeof out);
    checks++;
    if (n != sizeof kGoldenProduction || !avdtp_parse_codec(out + 2, n - 2, &back)) {
        printf("FAIL: [E] what the production builder writes no longer parses as a codec element; a sink would"
               " reject it and the user would see: \"%s\"\n",
               kPrefixSetConfig);
        failures++;
    }
    expect_long("[E] builder round trip codec_type", back.codec_type, A2DP_CODEC_VENDOR);
    expect_long("[E] builder round trip vendor_id", (long)back.vendor_id, (long)A2DP_VENDOR_SONY);
    expect_long("[E] builder round trip vendor_codec_id", back.vendor_codec_id, A2DP_CODEC_LDAC);
    expect_long("[E] builder round trip info_len", (long)back.info_len, (long)sizeof wanted);
    expect_bytes("[E] builder round trip information bytes", back.info, back.info_len, kGoldenProduction + 14, 2);
}

// ---------------------------------------------------------------------------
// T3: the full production path with only the Obj-C wrapper missing - select_config (the LDAC
// adapter) feeds avdtp_build_set_configuration (the link's builder). Both 16-byte goldens above
// could still be met by a hand-rolled caller; this is the chain REQ-5 actually cares about,
// because A2DPLink.m now runs exactly these two calls with exactly these vtable fields.
// ---------------------------------------------------------------------------

static void check_vtable_path_matches_golden(void) {
    a2dp_codec_caps caps;
    checks++;
    if (!avdtp_parse_codec(kSinkCapsLdac + 2, sizeof kSinkCapsLdac - 2, &caps)) {
        printf("FAIL: [E] the captured LDAC capability element stopped parsing; the chain below cannot run\n");
        failures++;
        return;
    }

    uint8_t info[A2DP_CODEC_MAX_CONFIG];
    memset(info, 0x5a, sizeof info);
    size_t len = 0x77; // sentinel: a2dp_codec.h promises a refusal leaves *out_len alone
    a2dp_refusal why = A2DP_REFUSE_NONE;
    uint8_t out[32];
    checks++;
    if (!a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 48000, info, sizeof info, &len, &why)) {
        printf("FAIL: [E] the LDAC adapter refused 48 kHz stereo on the captured XM6 sink (refusal %d); the link"
               " would stop before SET_CONFIGURATION\n",
               (int)why);
        failures++;
        return; // len is still the sentinel: feeding it to the builder would read past info[]
    }
    // len == max_config_len and why == A2DP_REFUSE_NONE for this same call are pinned by
    // tests/test_codec_vtable.c:327-329, against the same production function; re-stating them here
    // was the double affirmation the T3 fix round removed. What this file keeps is the equality no
    // other file states: the two bytes the adapter produced are the two bytes of the golden.
    expect_bytes("[E] adapter information bytes == the golden's last two", info, len, kGoldenProduction + 14, 2);

    size_t n = avdtp_build_set_configuration(1, 1, a2dp_codec_ldac.codec_type, a2dp_codec_ldac.vendor_id,
                                             a2dp_codec_ldac.vendor_codec_id, info, len, out, sizeof out);
    expect_long("[E] adapter + builder length is 16 bytes", (long)n, 16);
    expect_bytes("[E] adapter + builder == kGoldenProduction (REQ-5 through production)", out, n, kGoldenProduction,
                 sizeof kGoldenProduction);
    // The seam: adapter bytes through the builder against the pre-T3 golden. `n >= 2` guards the
    // subtraction so a builder that returned 0 fails this with a printed pair instead of asking
    // expect_bytes to compare (size_t)-1 bytes of `out`.
    expect_bytes("[E] adapter + builder == kGoldenReq5 from byte 2 on", out + 2, n >= 2 ? n - 2 : 0,
                 kGoldenReq5 + 2, sizeof kGoldenReq5 - 2);

    // A rate with no mode is refused before anything is built, so no intersection-as-zeroes and no
    // stale length can reach the wire (A2DPLink.m's :257 branch, the reason D-9b gave select_config a
    // `why`. That the call returns 0 and names A2DP_REFUSE_NO_MODE is pinned by
    // tests/test_codec_vtable.c:414-416 against the same production call, so this file stopped
    // re-asserting it here. What stays is the half that binary does not state for NO_MODE: a refusal
    // leaves the caller's *out_len alone (its :385 says that only for A2DP_REFUSE_SINK_RATE, and :417
    // compares bytes). The sentinel is still written and the call still made, because that is what
    // makes the pin below able to fail; its verdict is deliberately not checked here, only its
    // silence.
    memset(info, 0x5a, sizeof info);
    len = 0x77;
    why = A2DP_REFUSE_NONE;
    (void)a2dp_codec_ldac.select_config(&a2dp_codec_ldac, &caps, 32000, info, sizeof info, &len, &why);
    expect_true("[E] the 32000 refusal left *out_len and the buffer untouched",
                len == 0x77 && info[0] == 0x5a && info[1] == 0x5a);
}

// ---------------------------------------------------------------------------
// Geometry the link sizes itself by. Before T3 that came from ldac_rtp.h directly; now the
// link reads the vtable, so both numbers are pinned and tied to each other.
// ---------------------------------------------------------------------------

static void check_geometry(void) {
    // ldac_rtp.h:24, REQ-2's 679. This is the one header-macro value left in this file, and it stays
    // on purpose: check_geometry is where the golden still names the header T2 declared untouchable,
    // so header drift trips this binary by name. tests/test_codec_vtable.c:181-189 ties all three
    // macros to the vtable fields and to REQ-2's literals - which transitively entails this
    // number, and LDAC_RTP_FRAMES and LDAC_RTP_MAX_PACKET - so those three pins came out in the T3
    // fix round as the double affirmations they are. Only the equality no other file states belongs
    // here, which is a byte on the wire, not a macro.
    expect_long("[E] LDAC_RTP_MIN_MTU (ldac_rtp.h:24)", LDAC_RTP_MIN_MTU, 679);

    // A2DPLink.m:349 refuses the link when _media.outMTU < (unsigned)codec->min_media_mtu; :352
    // renders the MTU with %u. No link runs here - this transcribes that comparison and shows where
    // it lands against the vtable field, which is the number the fix round's entry guard at :238
    // refuses a non-positive value of. Both sides are compile-time constants given the pin above and
    // tests/test_codec_vtable.c:184-185, so a failure here means someone moved a number, not a link.
    expect_branch("[T] A2DPLink.m:349 expression: 678 < min_media_mtu is true (link would refuse)",
                  678 < (unsigned)a2dp_codec_ldac.min_media_mtu, 1, kErrMtu);
    expect_branch("[T] A2DPLink.m:349 expression: 679 < min_media_mtu is false (link would accept)",
                  679 < (unsigned)a2dp_codec_ldac.min_media_mtu, 0, kErrMtu);
    // ldac_rtp.c:43 refuses the same way, before creating any libldac handle, so these
    // stay hermetic. A successful create is deliberately not exercised here.
    expect_true("[E] MTU 678 is refused by the encoder too (ldac_rtp_create, ldac_rtp.c:43)",
                ldac_rtp_create(48000, 0, 678) == NULL);
    expect_true("[E] an unsupported rate is refused by the encoder (ldac_rtp_create, ldac_rtp.c:43)",
                ldac_rtp_create(32000, 0, 1001) == NULL);
}

// ---------------------------------------------------------------------------
// Our own capability element: the other place the six identity bytes are typed. The array
// localCapabilities hardcoded until spec 003 T5 is what kLocalCaps below transcribes; T5 deleted it
// and derives the element from the vtable, so this check still pins the bytes while
// tests/test_avdtp_advertise.c pins what production writes. The vendor header is shared with
// ldacIds, so drift there would surface here too.
// ---------------------------------------------------------------------------

static void check_local_capabilities(void) {
    // Transcribed from pre-T5 A2DPLink.m:61-62, the array this task removed.
    static const uint8_t kLocalCaps[14] = {AVDTP_CAT_MEDIA_TRANSPORT, 0, AVDTP_CAT_MEDIA_CODEC, 10, 0x00,
                                           A2DP_CODEC_VENDOR, kLdacIds[0], kLdacIds[1], kLdacIds[2],
                                           kLdacIds[3], kLdacIds[4], kLdacIds[5], 0x3c, 0x01};
    uint8_t wanted[2] = {0, 0};
    checks++;
    if (!ldac_rtp_config(48000, wanted)) {
        printf("FAIL: [E] ldac_rtp_config(48000) returned false; the local-mask check below would run"
               " on {0,0} and A2DPLink.m:257 would now fire: \"%s\"\n",
               kErrNoMode);
        failures++;
    }

    // Derived from the production macros, exactly the way build_ldac_set_configuration does,
    // so the comparison against the transcribed kLocalCaps is not the test agreeing with
    // itself about a typed literal.
    uint8_t built[14];
    size_t n = 0;
    built[n++] = AVDTP_CAT_MEDIA_TRANSPORT;
    built[n++] = 0;
    built[n++] = AVDTP_CAT_MEDIA_CODEC;
    built[n++] = 10;
    built[n++] = 0x00;
    built[n++] = A2DP_CODEC_VENDOR;
    uint32_t vendor = A2DP_VENDOR_SONY;
    uint16_t codec = A2DP_CODEC_LDAC;
    built[n++] = (uint8_t)vendor;
    built[n++] = (uint8_t)(vendor >> 8);
    built[n++] = (uint8_t)(vendor >> 16);
    built[n++] = (uint8_t)(vendor >> 24);
    built[n++] = (uint8_t)codec;
    built[n++] = (uint8_t)(codec >> 8);
    // All four LDAC modes, OR-ed from the header constants; stereo only.
    built[n++] = (uint8_t)(LDACBT_SAMPLING_FREQ_044100 | LDACBT_SAMPLING_FREQ_048000 | LDACBT_SAMPLING_FREQ_088200 |
                           LDACBT_SAMPLING_FREQ_096000);
    built[n++] = LDACBT_CHANNEL_MODE_STEREO;

    expect_long("[T] localCapabilities length (pre-T5 A2DPLink.m:64)", (long)n, 14);
    expect_bytes("[T] localCapabilities == macro-derived identity + all-rate mask", built, n, kLocalCaps,
                 sizeof kLocalCaps);
    expect_true("[E] the macro-derived all-rate mask includes the 48 kHz bit ldac_rtp_config returns",
                (built[12] & wanted[0]) != 0);
}

// ---------------------------------------------------------------------------
// Rendering of the transcribed messages: pins the template AND the text a user sees, so
// T3's codec->name substitution has an exact target. The source of truth for the templates
// is A2DPLink.m itself (transcribed above), not a call into it - which is precisely why
// scripts/check-golden-strings.sh runs before this binary in `make test`: it is what stops
// the transcription from drifting away from the source it claims to copy.
// ---------------------------------------------------------------------------

static void check_error_strings(void) {
    char buf[160];
    char outcome[64];

    // Codec-name position pins (plan D-6). Render each k…Fmt template with "LDAC" in the
    // name slot and assert it reproduces the string A2DPLink.m produces today, byte for byte.
    // The no-argument messages pin WHERE the name sits; the messages that also carry a number
    // pin the name position and the numeric format together. snprintf into a buffer is not a
    // compile-time constant, so - unlike comparing two literals - these can actually fail.
    snprintf(buf, sizeof buf, kErrAbsentFmt, "LDAC");
    expect_str("[T] :40 (returned at :207/:274) name sits at the end", buf, kErrAbsent);
    snprintf(buf, sizeof buf, kErrBusyFmt, "LDAC");
    expect_str("[T] :205 name sits before ' endpoint'", buf, kErrBusy);
    snprintf(buf, sizeof buf, kErrNoStereoFmt, "LDAC");
    expect_str("[T] :265 name sits at the end", buf, kErrNoStereo);

    // kErrNoDiscover (:178) and kErrNoCodec (:220) get no check here at all, and the T3 fix round cut
    // the one that existed. What was there asserted that kErrNoDiscover contains no % - a property of
    // a literal this file types, so no change to production could ever have failed it: the same
    // self-comparison the header rejects, moved one line away from the strcmp it replaced. The
    // constants stay (scripts/check-golden-strings.sh pins both texts against A2DPLink.m and counts
    // them in its want), and the reason they are not rendered stays written here rather than asserted.

    // :257 - %d of the requested rate, name before " has no".
    snprintf(buf, sizeof buf, kErrNoModeFmt, "LDAC", 32000);
    expect_str("[T] :257 rendered", buf, "LDAC has no 32000 Hz mode");
    snprintf(buf, sizeof buf, kErrNoModeFmt, "LDAC", 192000);
    expect_str("[T] :257 rendered, 192 kHz", buf, "LDAC has no 192000 Hz mode");

    // :260 - %.1f kHz, so 44100 reads "44.1" and 48000 reads "48.0".
    snprintf(buf, sizeof buf, kErrNoRateFmt, "LDAC", 192000 / 1000.0);
    expect_str("[T] :260 rendered", buf, "these headphones don't support LDAC at 192.0 kHz");
    snprintf(buf, sizeof buf, kErrNoRateFmt, "LDAC", 44100 / 1000.0);
    expect_str("[T] :260 rendered, 44.1 kHz", buf, "these headphones don't support LDAC at 44.1 kHz");
    snprintf(buf, sizeof buf, kErrNoRateFmt, "LDAC", 48000 / 1000.0);
    expect_str("[T] :260 rendered, 48 kHz", buf, "these headphones don't support LDAC at 48.0 kHz");

    // :352 takes the channel's outMTU as %u before the codec name.
    snprintf(buf, sizeof buf, kErrMtuFmt, (unsigned)678, "LDAC");
    expect_str("[T] :352 rendered", buf, "the headphones' packet size (678 bytes) is too small for LDAC");
    snprintf(buf, sizeof buf, kErrMtuFmt, 0u, "LDAC");
    expect_str("[T] :352 rendered, MTU 0", buf, "the headphones' packet size (0 bytes) is too small for LDAC");

    // lastOutcome (:162-165) then the prefixes (:330/:339/:358).
    snprintf(outcome, sizeof outcome, kOutcomeReject, 0x31);
    expect_str("[T] :163 rendered", outcome, "rejected, error 0x31");
    snprintf(buf, sizeof buf, "%s%s", kPrefixSetConfig, outcome);
    expect_str("[T] :330 composed", buf, "LDAC SET_CONFIGURATION: rejected, error 0x31");
    snprintf(buf, sizeof buf, "%s%s", kPrefixOpen, kOutcomeNoResponse);
    expect_str("[T] :339 composed", buf, "AVDTP OPEN: no response");
    snprintf(buf, sizeof buf, "%s%s", kPrefixStart, kOutcomeGeneralReject);
    expect_str("[T] :358 composed", buf, "AVDTP START: general reject");
    // The accepted outcome (:165) only reaches the user through a prefix, so compose it that
    // way. This replaces the old self-comparison (strcmp of "accepted" against "accepted")
    // with a check that can fail on the composition path.
    snprintf(buf, sizeof buf, "%s%s", kPrefixOpen, kOutcomeAccept);
    expect_str("[T] :339 composed, accepted", buf, "AVDTP OPEN: accepted");
}

int main(void) {
    check_config_element();
    check_set_configuration();
    check_build_set_configuration();
    check_negotiation_predicates();
    check_vtable_path_matches_golden();
    check_geometry();
    check_local_capabilities();
    check_error_strings();

    // Self-counting guard. `checks` is bumped once by every expect_* above, so it reflects
    // the assertions that actually ran, INCLUDING on the early-exit paths (the `return` when
    // the captured element stops parsing and the `continue` when ldac_rtp_config fails).
    // kExpectedAssertions is the total this run must reach; adding, removing or skipping a
    // check means changing that number too. Without it, a regression that returned early (or
    // a new unconditional skip) would run fewer assertions and the binary would still exit 0.
    // The number counts this assertion as well, so it equals the total printed below.
    int executed = checks + 1;  // +1: the expect_long just below counts itself
    expect_long("[meta] assertions executed == kExpectedAssertions (edit it when a check changes)", executed,
                kExpectedAssertions);

    printf("%s: %d golden assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}
