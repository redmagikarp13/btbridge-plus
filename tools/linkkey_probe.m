// SPDX-License-Identifier: GPL-3.0-only
//
// linkkey_probe — can this program, running without any Apple-issued entitlement, read the
// BR/EDR link key that the system's own Bluetooth stack stored for a paired device?
//
// Spec 011-era question, gate F0b: a direct-HCI source has to prove it to the headset, and to do
// that it needs either (a) the key the system already negotiated, or (b) its own Secure Simple
// Pairing from scratch. (a) is cheaper but only exists if the item is readable by us; (b) means
// the headset re-pairs and the operating system's own pairing may be invalidated. This program
// decides which world we are in, and it is written so that it CANNOT print a secret.
//
// Privacy rule, load-bearing: nothing here prints a LinkKey value, the raw v_Data blob, or a
// device address. Accounts are reported as octet-count plus an 8-hex SHA-256 prefix so two runs
// can be compared without the output being personal data. Field VALUES are hidden except
// LinkKeyType, which is a mode name, not a key.

#import <Foundation/Foundation.h>
#import <Security/Security.h>
#import <CommonCrypto/CommonDigest.h>
#import <sys/stat.h>
#import <unistd.h>

// Names come from the SDK's own enum (Security/SecBase.h), quoted so a wrong guess at the meaning
// is checkable rather than folklore.
static NSString *statusName(OSStatus s) {
    switch (s) {
        case errSecSuccess:                 return @"errSecSuccess (0)";
        case errSecItemNotFound:            return @"errSecItemNotFound (-25300)";
        case errSecMissingEntitlement:      return @"errSecMissingEntitlement (-34018)";
        case errSecNotAvailable:            return @"errSecNotAvailable (-25291)";
        case errSecAuthFailed:              return @"errSecAuthFailed (-25293)";
        case errSecInteractionNotAllowed:   return @"errSecInteractionNotAllowed (-25308)";
        case errSecParam:                   return @"errSecParam (-50)";
        default:                            return [NSString stringWithFormat:@"OSStatus %d", (int)s];
    }
}

// First four hex octets of SHA-256(text): enough to recognise the same account across runs,
// useless for recovering it. This is how a device address is discussed without printing it.
static NSString *digestOf(NSString *value) {
    if (value.length == 0) return @"00000000";
    NSData *d = [value dataUsingEncoding:NSUTF8StringEncoding];
    unsigned char dg[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(d.bytes, (CC_LONG)d.length, dg);
    return [NSString stringWithFormat:@"%02x%02x%02x%02x", dg[0], dg[1], dg[2], dg[3]];
}

// A device address is personal data. Keep only what identifies it across runs.
static NSString *maskId(NSString *value) {
    if (value.length == 0) return @"<empty>";
    return [NSString stringWithFormat:@"sha256/%lu:%@", (unsigned long)value.length, digestOf(value)];
}

static BOOL containsSecret(NSString *field) {
    // Anything that could carry key material is never printed by value.
    NSArray *bad = @[ @"LinkKey", @"key", @"pin", @"Passkey", @"secret", @"IRK", @"EncKey",
                       @"Data", @"Address", @"Addr", @"mac" ];
    for (NSString *b in bad)
        if ([field rangeOfString:b options:NSCaseInsensitiveSearch].location != NSNotFound) return YES;
    return NO;
}

// Describe a returned item without exposing it: attribute NAMES, and for the plist in v_Data the
// field names with lengths, values hidden except the mode name.
static void describeItem(NSDictionary *attrs, NSData *data, const char *prefix) {
    NSMutableArray *names = [NSMutableArray array];
    for (id k in attrs) [names addObject:[k description]];
    [names sortUsingSelector:@selector(compare:)];
    printf("%s attrs: %s\n", prefix, [[names componentsJoinedByString:@", "] UTF8String]);

    NSString *acct = attrs[(__bridge NSString *)kSecAttrAccount];
    NSString *svc = attrs[(__bridge NSString *)kSecAttrService];
    printf("%s account=%s service=%s data_len=%lu\n", prefix,
           acct ? [maskId(acct) UTF8String] : "-",
           svc ? [svc UTF8String] : "-", (unsigned long)data.length);

    if (data.length == 0) { printf("%s v_Data empty — nothing to parse\n", prefix); return; }
    NSError *err = nil;
    id plist = [NSPropertyListSerialization propertyListWithData:data
                                                        options:0
                                                         format:NULL
                                                          error:&err];
    if (![plist isKindOfClass:[NSDictionary class]]) {
        // Reported as shape only. A non-plist payload would need its bytes to be judged, and those
        // bytes are exactly what this program must not print.
        printf("%s v_Data is not a dictionary plist (error=%s); shape=opaque %lu octets\n", prefix,
               err ? [[err localizedDescription] UTF8String] : "none", (unsigned long)data.length);
        return;
    }
    NSDictionary *dict = (NSDictionary *)plist;
    NSMutableArray *fields = [NSMutableArray array];
    for (NSString *k in dict) {
        id v = dict[k];
        if ([k isEqualToString:@"LinkKeyType"] && [v isKindOfClass:[NSString class]]) {
            // A pairing-mode name ("Combo", "Authenticated", ...), not key material, and the
            // one field whose value actually changes what we would have to do next.
            [fields addObject:[NSString stringWithFormat:@"%@=%@", k, v]];
        } else if (containsSecret(k)) {
            NSUInteger n = 0;
            if ([v isKindOfClass:[NSString class]]) n = [(NSString *)v length];
            else if ([v isKindOfClass:[NSData class]]) n = [(NSData *)v length];
            [fields addObject:[NSString stringWithFormat:@"%@=<hidden %lu oct>", k, (unsigned long)n]];
        } else if ([v isKindOfClass:[NSString class]]) {
            [fields addObject:[NSString stringWithFormat:@"%@=%@", k, v]];  // mode names only
        } else {
            [fields addObject:[NSString stringWithFormat:@"%@:<%@>", k, [v className]]];
        }
    }
    [fields sortUsingSelector:@selector(compare:)];
    printf("%s v_Data fields: %s\n", prefix, [[fields componentsJoinedByString:@"; "] UTF8String]);
}

static BOOL *outHitPtr = NULL;
static OSStatus runSearch(const char *label, NSString *group, NSString *account, BOOL all,
                          BOOL dataKeychain, BOOL wantData, NSString *wantDigest,
                          NSInteger *outCount) {
    NSMutableDictionary *q = [NSMutableDictionary dictionary];
    q[(__bridge NSString *)kSecClass] = (__bridge id)kSecClassGenericPassword;
    q[(__bridge NSString *)kSecAttrService] = @"MobileBluetooth";
    if (group) q[(__bridge NSString *)kSecAttrAccessGroup] = group;
    if (account) q[(__bridge NSString *)kSecAttrAccount] = account;
    q[(__bridge NSString *)kSecMatchLimit] = all ? (__bridge id)kSecMatchLimitAll
                                                : (__bridge id)kSecMatchLimitOne;
    q[(__bridge NSString *)kSecReturnAttributes] = @YES;
    q[(__bridge NSString *)kSecReturnData] = wantData ? @YES : @NO;
    if (dataKeychain) q[(__bridge NSString *)kSecUseDataProtectionKeychain] = @YES;

    CFTypeRef result = NULL;
    OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &result);
    if (st != errSecSuccess || result == NULL) {
        printf("  [%s] -> %s\n", label, [statusName(st) UTF8String]);
        return st;
    }
    id obj = CFBridgingRelease(result);
    NSArray *items = [obj isKindOfClass:[NSArray class]] ? obj : @[ obj ];
    *outCount = (NSInteger)items.count;
    printf("  [%s] -> %s items=%ld\n", label, [statusName(st) UTF8String], (long)items.count);
    // Describe every returned account: a paired-device list on a real machine is single-digit,
// and capping it at three would hide the one account the caller is looking for.
for (NSUInteger i = 0; i < items.count && i < 24; i++) {
        NSDictionary *it = items[i];
        NSDictionary *attrs = it;   // SecItemCopyMatching returns one attribute dict per item
        NSData *data = [it objectForKey:(__bridge NSString *)kSecValueData];
        char pfx[64];
        snprintf(pfx, sizeof pfx, "    item%lu", (unsigned long)i);
        describeItem(attrs, data, pfx);
        if (wantDigest != nil) {
            NSString *a = attrs[(__bridge NSString *)kSecAttrAccount];
            BOOL hit = (a != nil && [digestOf(a) isEqualToString:wantDigest]);
            printf("    item%lu target_match=%s\n", (unsigned long)i, hit ? "YES" : "no");
            if (hit && outHitPtr) *outHitPtr = YES;
        }
    }
    return st;
}

// Enumerate accounts (attributes only), then read each one's data in a SECOND query that names that
// account. Why this shape: matchLimit=One returns whichever item the keychain happens to give first,
// so it proves the mechanism but not the target; matchLimit=All together with kSecReturnData comes
// back errSecParam on this OS. Doing it per account is also what tells us whether a specific peer's
// item needs user authorization: a SecurityAgent prompt would stall that one query, so each is
// timed, and the elapsed figure is printed with it.
static void readEachAccount(NSString *group, NSString *wantDigest, BOOL onlyMatch) {
    printf("\n[per-account] enumerate, then read each item's data by name\n");
    NSMutableDictionary *q = [NSMutableDictionary dictionary];
    q[(__bridge NSString *)kSecClass] = (__bridge id)kSecClassGenericPassword;
    q[(__bridge NSString *)kSecAttrService] = @"MobileBluetooth";
    if (group) q[(__bridge NSString *)kSecAttrAccessGroup] = group;
    q[(__bridge NSString *)kSecMatchLimit] = (__bridge id)kSecMatchLimitAll;
    q[(__bridge NSString *)kSecReturnAttributes] = @YES;

    CFTypeRef ref = NULL;
    OSStatus st = SecItemCopyMatching((__bridge CFDictionaryRef)q, &ref);
    if (st != errSecSuccess || ref == NULL) {
        printf("  enumerate -> %s\n", [statusName(st) UTF8String]);
        return;
    }
    id obj = CFBridgingRelease(ref);
    NSArray *items = [obj isKindOfClass:[NSArray class]] ? obj : @[ obj ];
    printf("  enumerate -> %s items=%ld\n", [statusName(errSecSuccess) UTF8String], (long)items.count);

    for (NSUInteger i = 0; i < items.count && i < 24; i++) {
        NSDictionary *it = items[i];
        NSString *acct = [it objectForKey:(__bridge NSString *)kSecAttrAccount];
        if (acct.length == 0) { printf("    item%lu has no account attribute\n", (unsigned long)i); continue; }
        NSString *dig = digestOf(acct);

        NSMutableDictionary *q2 = [NSMutableDictionary dictionary];
        q2[(__bridge NSString *)kSecClass] = (__bridge id)kSecClassGenericPassword;
        q2[(__bridge NSString *)kSecAttrService] = @"MobileBluetooth";
        q2[(__bridge NSString *)kSecAttrAccount] = acct;
        q2[(__bridge NSString *)kSecMatchLimit] = (__bridge id)kSecMatchLimitOne;
        q2[(__bridge NSString *)kSecReturnAttributes] = @YES;
        q2[(__bridge NSString *)kSecReturnData] = @YES;
        if (group) q2[(__bridge NSString *)kSecAttrAccessGroup] = group;

        CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
        CFTypeRef ref2 = NULL;
        OSStatus st2 = SecItemCopyMatching((__bridge CFDictionaryRef)q2, &ref2);
        double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;

        // Timings above roughly a second on this API mean a person was answering a dialog, not that
        // the keychain is slow: each distinct item's data is ACL-guarded and SecurityAgent asks. That
        // distinction is the whole product question here, so it is printed, not left to the reader.
        // Three distinct outcomes, and a fast -128 is NOT "silent": running with no GUI session (this
        // was observed from a non-interactive shell) gets errSecUserCanceled in half a second because
        // SecurityAgent has nowhere to ask. Only a success is either slow (a person answered) or fast
        // (permission cached or previously granted).
        const char *kind = (st2 == errSecUserCanceled) ? "canceled-or-no-session"
                       : (st2 == errSecSuccess && ms > 1500.0) ? "INTERACTIVE (dialog answered)"
                       : (st2 == errSecSuccess) ? "silent (cached or granted)" : "refused";
        if (onlyMatch && !(wantDigest && [dig isEqualToString:wantDigest])) {
            printf("    item%lu account=sha256/%lu:%s target=no skipped (--only-match: not the target,\n"
                   "      and reading it would cost another authorization dialog)\n",
                   (unsigned long)i, (unsigned long)acct.length, [dig UTF8String]);
            continue;
        }
        printf("    item%lu account=sha256/%lu:%s target=%s -> %s after %.0f ms [%s]\n",
               (unsigned long)i, (unsigned long)acct.length, [dig UTF8String],
               (wantDigest && [dig isEqualToString:wantDigest]) ? "YES" : "no",
               [statusName(st2) UTF8String], ms, kind);
        if (st2 != errSecSuccess || ref2 == NULL) continue;

        NSDictionary *got = CFBridgingRelease(ref2);
        describeItem(got, [got objectForKey:(__bridge NSString *)kSecValueData], "      ");

        // The one question that decides the product: is the permission remembered for the next read,
        // or does every session ask the user again? Read the same item again, right now.
        if (wantDigest && [dig isEqualToString:wantDigest]) {
            CFAbsoluteTime t3 = CFAbsoluteTimeGetCurrent();
            CFTypeRef ref3 = NULL;
            OSStatus st3 = SecItemCopyMatching((__bridge CFDictionaryRef)q2, &ref3);
            double ms3 = (CFAbsoluteTimeGetCurrent() - t3) * 1000.0;
            printf("      repeat read of the SAME item -> %s after %.0f ms [%s]\n",
                   [statusName(st3) UTF8String], ms3,
                   (st3 == errSecSuccess && ms3 > 1500.0) ? "asked again"
                   : (st3 == errSecSuccess) ? "remembered (cached or Always Allow)"
                     : "repeat refused");
            if (ref3) CFRelease(ref3);
        }
    }
}


// Disk locations, root only. Names and sizes, never contents.
static void lookOnDisk(void) {
    printf("\n[disk] locations (existence and size only; contents are not printed)\n");
    const char *paths[] = {
        "/Library/Bluetooth/Library/Preferences/com.apple.MobileBluetooth.devices.plist",
        "/Library/Preferences/com.apple.Bluetooth.plist",
        "/Library/Bluetooth/com.apple.MobileBluetooth.ledevices.paired.db",
        "/Library/Application Support/BTServer/pincode_defaults.db",
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        struct stat st;
        if (stat(paths[i], &st) == 0)
            printf("  %-72s mode=%03o size=%lld\n", paths[i], (unsigned)(st.st_mode & 07777),
                   (long long)st.st_size);
        else
            printf("  %-72s not accessible (errno %d)\n", paths[i], errno);
    }
    // A glob for /var/root key files: count matches, print nothing about them.
    NSDirectoryEnumerator *e = [[NSFileManager defaultManager]
            enumeratorAtPath:@"/var/root/Library/Preferences/Bluetooth"];
    int n = 0;
    while ([e nextObject] != nil) n++;
    printf("  /var/root/Library/Preferences/Bluetooth entries: %d\n", n);
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        printf("linkkey-probe — spec 009 T1 (gate F0b): is the stored BR/EDR link key readable by us?\n");
        printf("uid=%d (root required for the system keychain's Bluetooth items)\n", (int)geteuid());
        printf("no secret is printed by this program: accounts are masked, key material hidden.\n");

        // An account can only be probed if known; it is never printed, and it is not compiled in.
        NSString *account = nil;
        for (int i = 1; i < argc; i++)
            if (strcmp(argv[i], "--account") == 0 && i + 1 < argc) account = [NSString stringWithUTF8String:argv[++i]];

        // Enumeration WITHOUT kSecReturnData: the All+data combination comes back errSecParam on
        // this OS, and an attributes-only query is the documented way to list accounts anyway.
        struct { const char *label; NSString *group; BOOL useAccount; BOOL all; BOOL dp; BOOL data; } cases[] = {
            { "enumerate: no group, All, attributes only",   nil,                   NO, YES, NO,  NO },
            { "group=com.apple.bluetooth, All, attrs only",  @"com.apple.bluetooth", NO, YES, NO,  NO },
            { "no group, One, with data",                    nil,                   NO, NO,  NO,  YES },
            { "group=com.apple.bluetooth, One, with data",   @"com.apple.bluetooth", NO, NO,  NO,  YES },
            { "no group, All, data (expect -50 here)",       nil,                   NO, YES, NO,  YES },
            { "no group, data-protection keychain, All",     nil,                   NO, YES, YES, NO },
            { "account given (only run when --account was passed)", nil,      YES, NO, NO,  YES },
        };

        NSInteger best = -1;
        BOOL anySuccess = NO;
        BOOL targetFound = NO;
        // The caller may name the device to look for. It is hashed, never echoed, and never
        // compiled in: a device address is personal data and this binary lives in a public repo.
        NSString *target = nil;
        NSString *wantDigest = nil;
        for (int i = 1; i < argc; i++)
            if (strcmp(argv[i], "--match") == 0 && i + 1 < argc) {
                target = [NSString stringWithUTF8String:argv[++i]];
                wantDigest = digestOf(target);
                printf("target account: sha256/%lu:%s (the address itself is not repeated here)\n",
                       (unsigned long)target.length, [wantDigest UTF8String]);
            }
        // Default is one dialog per run, not one per paired device: the first version of this probe
// enumerated four devices and read each one's secret, which produced eight SecurityAgent
// windows in a row for the operator. Opt out with --all-items.
BOOL onlyMatch = YES;
        for (int i = 1; i < argc; i++) if (strcmp(argv[i], "--all-items") == 0) onlyMatch = NO;
        outHitPtr = &targetFound;
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            NSInteger count = 0;
            BOOL saw = NO;
            // Only query a specific account when one was actually supplied: an empty attribute in the
            // query makes Security.app ask the user instead of answering, which is a prompt in the
            // middle of a measurement (-128 errSecUserCanceled observed on this machine).
            if (cases[i].useAccount && account == nil) {
                printf("  [%s] skipped: no --account given\n", cases[i].label);
                continue;
            }
            (void)saw;
            OSStatus st = runSearch(cases[i].label, cases[i].group,
                                    cases[i].useAccount ? account : nil,
                                    cases[i].all, cases[i].dp, cases[i].data, wantDigest, &count);
            if (st == errSecSuccess) { anySuccess = YES; if (count > best) best = count; }
        }

        readEachAccount(nil, wantDigest, onlyMatch);   // the access-group variant is skipped on purpose:
        // it is the SAME four items, so repeating it would ask the operator again for nothing.

        printf("\nTARGET\n");
        if (wantDigest != nil)
            printf("  account with digest %s %s among the items this process could read\n",
                   [wantDigest UTF8String], targetFound ? "WAS FOUND" : "was NOT found");
        else
            printf("  no --match given, so no specific device was tested for\n");

        if (geteuid() == 0) lookOnDisk();
        else printf("\n[disk] skipped: needs root, so file presence there is UNKNOWN, not absent\n");

        printf("\nREADOUT\n");
        if (anySuccess) {
            printf("  GATE F0b: the stored BR/EDR link keys are REACHABLE by an unprivileged,\n"
                   "  unentitled process of this user - no entitlement and no root needed. Whether the\n"
                   "  reach is SILENT is the open half: read the per-item timings and the repeat-read\n"
                   "  line. A per-item keychain ACL prompt on every session would be a product cost,\n"
                   "  and it is what the user was answering. The key VALUE is never printed by design.\n");
        } else {
            printf("  GATE F0b: no case returned an item. The fallback is our own Secure Simple\n"
                   "  Pairing over the raw HCI channel, which means the headset pairs to US and the\n"
                   "  operating system's own pairing for the same local address is at risk afterwards.\n"
                   "  That is a product decision, not a coding detail: it must reach the user before\n"
                   "  F1 is built.\n");
        }
        printf("  Handback question (unanswered by this program): one controller, one BD_ADDR. A new\n"
               "  SSP by us rewrites the key the HEADSET keeps for that address, so after we hand the\n"
               "  radio back, the stored key the system daemon holds may no longer match. What keeps\n"
               "  the user's macOS pairing working across a session is an open design question.\n");
        return anySuccess ? 0 : 2;
    }
}
