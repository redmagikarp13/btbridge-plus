// SPDX-License-Identifier: GPL-3.0-only
// Executable pin of the media-channel open retry policy (spec 008 REQ-2).
//
// Every check is [E]: the verdict comes from calling avdtp_channel_open_retryable
// (src/bluetooth/avdtp.c), the same function ClassicSession.m's media open loop calls,
// so a policy edit the Obj-C loop would silently inherit fails here instead. Nothing
// is compared to itself.
//
// The two transient codes and their sources:
//   454  = refused, and transient (docs/protocol.md:50-82, "What 454 is"). VERIFICADO there:
//          bluetoothd's own AVDTP connect to the same device, while one of our sessions was
//          active, came back 454 and then OI_OK about 8 s later - so it is not macOS holding
//          PSM 25 and not a dead end. INFERIDO: the peer refuses PSM 25 now and may accept it
//          later. Treating it as terminal is what killed 4 of 6 on-air runs on 2026-12-06.
//   1804 = no ACL to the device yet (kResultNoLink, src/bluetooth/ClassicSession.m:29;
//          the same value is documented in docs/protocol.md:47).
// Everything else - success (0) included - is terminal: an unknown code must not turn
// into a retry storm against bluetoothd.

#include <stdio.h>

#include "avdtp.h"

// Total assertions main() must execute, counting the self-check itself: 11 policy
// rows + [meta] 1. The [meta] check below proves the number, not this comment; adding
// a row without editing this define fails the run on purpose.
#define kExpectedAssertions 12

static int checks;
static int failures;

static void expect_retry(const char *what, int64_t result, bool want) {
    checks++;
    bool got = avdtp_channel_open_retryable(result);
    if (got != want) {
        printf("FAIL: [E] %s: retryable(%lld) = %s, want %s\n", what, (long long)result,
               got ? "true" : "false", want ? "true" : "false");
        failures++;
    }
}

int main(void) {
    // The transient pair.
    expect_retry("454 (peer refused PSM 25, transient) retries", 454, true);
    expect_retry("1804 (no ACL yet, kResultNoLink) retries", 1804, true);
    // Success is not a failure to retry.
    expect_retry("0 (success) does not retry", 0, false);
    // Unknown codes are terminal, including the immediate neighbours of the two
    // transient ones, so a range check (e.g. result >= 454) cannot pass here.
    expect_retry("1 does not retry", 1, false);
    expect_retry("453 (below the transient code) does not retry", 453, false);
    expect_retry("455 (above the transient code) does not retry", 455, false);
    expect_retry("1803 (below kResultNoLink) does not retry", 1803, false);
    expect_retry("1805 (above kResultNoLink) does not retry", 1805, false);
    expect_retry("-1 does not retry", -1, false);
    expect_retry("INT64_MAX does not retry", INT64_MAX, false);
    expect_retry("INT64_MIN does not retry", INT64_MIN, false);

    // Self-counting guard, same pattern as test_codec_vtable.c: a regression that
    // skips rows trips this even when every executed check passed. Counts itself.
    int executed = checks + 1;
    checks++;
    if (executed != kExpectedAssertions) {
        printf("FAIL: [meta] assertions executed %d != kExpectedAssertions %d\n", executed, kExpectedAssertions);
        failures++;
    }
    printf("%s: %d retry-policy assertions, %d failures\n", failures ? "FAIL" : "OK", checks, failures);
    return failures != 0;
}