// SPDX-License-Identifier: GPL-3.0-only
//
// spec 009 T0' — gate F0 probe: the Skywalk HCI/ACL channels.
//
// The question this program answers, by running on this machine: can a process of our own, as
// root and with no private Apple entitlement,
//   (a) discover the interfaces IOKit labels ACIPCInterfaceProtocol == "hci" / "acl",
//   (b) open one with os_channel_create(), and
//   (c) exchange HCI_Read_Local_Version_Information with the controller on that channel?
//
// Modes, and what each one touches:
//   (no flag) / --live-only  read-only preflight: IORegistry discovery, bluetoothd state, and one
//                            os_channel_create() attempt that is expected to be refused while
//                            bluetoothd holds the channel. No signal is sent to any process.
//                            Runs as a normal user; run as root too, to see what privilege changes.
//   --freeze                 the gate itself. Refuses immediately, before doing anything else, if
//                            euid != 0. TERM the daemon, SIGSTOP its launchd replacement, prove it
//                            is stopped and holds no channel fd, then open/read/write/close.
//
// --freeze takes the system's Bluetooth down for the duration of the run (bounded by alarm(20)).
// That is the experiment, not a side effect; see -h for the manual recovery commands.
//
// Build:  make skywalk-probe
// Run:    ./build/release/skywalk-probe                 (unprivileged preflight)
//         sudo ./build/release/skywalk-probe --freeze   (the gate; by the operator's hand)
//
// Nothing here touches the radio directly, no pairing, no L2CAP/AVDTP/ACL data, no audio: the only
// HCI request sent is HCI_Read_Local_Version_Information, a controller-info command.

#import <Foundation/Foundation.h>   // NSProcessInfo: the OS version, which the numbers below depend on
#include <IOKit/IOKitLib.h>         // IOServiceMatching, IORegistryEntryGetChildIterator
#include <sys/proc.h>               // SSTOP
#include <sys/proc_info.h>          // proc_bsdinfo, proc_fdinfo, PROC_PIDTBSDINFO, PROC_PIDLISTFDS, PROX_FDTYPE_CHANNEL
#include <libproc.h>                // proc_listpids, proc_pidinfo
#include <sys/event.h>              // kqueue, kevent, EVFILT_READ/WRITE
#include <uuid/uuid.h>              // uuid_t, uuid_parse, uuid_unparse_upper
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>

// ---------------------------------------------------------------------------
// Skywalk channel interface, declared locally
// ---------------------------------------------------------------------------
// The command-line SDK (MacOSX.sdk) ships no header for this interface — measured on this machine:
//   grep -rl os_channel_create "$(xcrun --show-sdk-path)/usr/include"   ->  no output
// It does ship the link stub: every symbol below appears in
//   "$(xcrun --show-sdk-path)/usr/lib/system/libsystem_kernel.tbd"
// which is why declaring them here and linking Foundation + IOKit resolves them: they come from
// libSystem, like every other _os_* symbol in that file. There is no <skywalk/*> to include, so
// this block is the interface as this program assumes it to be.
//
// STATUS OF EACH SIGNATURE: UNVERIFIED. Nothing in the SDK documents the argument or return types
// of these functions, and this file's first privileged run is what tests them. Where a signature
// below turns out to be wrong, the symptom is a refusal or a garbage return value that the caller
// prints raw — never a silent "it worked". Return values that the code interprets are marked.
typedef void *channel_t;
typedef void *channel_attr_t;
typedef void *channel_ring_t;
typedef void *channel_slot_t;

extern channel_t os_channel_create(const uuid_t channel_uuid, channel_attr_t attrs);
extern void os_channel_destroy(channel_t ch);
extern int os_channel_get_fd(channel_t ch);
extern channel_attr_t os_channel_attr_create(void);              // UNVERIFIED: assumed no-arg
extern void os_channel_attr_destroy(channel_attr_t attrs);
extern int os_channel_read_attr(channel_t ch, channel_attr_t attrs);   // interpreted as 0 == ok
extern int os_channel_attr_get(channel_attr_t attrs, uint32_t key, uint64_t *val);  // 0 == ok
// ring_id() names a ring index; tx_ring()/rx_ring() take the channel AND that index. The index
// argument is load-bearing: calling tx_ring() with one argument compiles and links fine, hands the
// callee an undefined second register on arm64, and comes back NULL - which reads exactly like a
// permission denial and is not one.
extern uint32_t os_channel_ring_id(channel_t ch, uint32_t dir);
extern channel_ring_t os_channel_tx_ring(channel_t ch, uint32_t ring_id);
extern channel_ring_t os_channel_rx_ring(channel_t ch, uint32_t ring_id);
extern int os_channel_available_slot_count(channel_ring_t ring);
extern channel_slot_t os_channel_get_next_slot(channel_ring_t ring, channel_slot_t prev,
                                               void *slot_prop);
extern void os_channel_set_slot_properties(channel_ring_t ring, channel_slot_t slot, void *slot_prop);
extern void os_channel_advance_slot(channel_ring_t ring, channel_slot_t slot);
extern void os_channel_sync(channel_t ch, uint32_t direction);   // declared void on purpose: no
//                                                                return is read, so none is claimed

// Attribute keys of os_channel_attr_get(). The SDK has no header for these; they are the keys this
// program queries, and each result is printed with its raw return code so a wrong key shows up as
// an error on the console instead of as a plausible-looking number.
#define ATTR_KEY_TXSLOTS   2u   // not in any SDK header — UNDOCUMENTED
#define ATTR_KEY_RXSLOTS   3u   // not in any SDK header — UNDOCUMENTED
#define ATTR_KEY_SLOTLEN   4u   // not in any SDK header — UNDOCUMENTED

// Ring / sync direction arguments — UNDOCUMENTED (no SDK header).
#define RING_ID_DIR_TX     0u   // argument of os_channel_ring_id for the transmit ring
#define RING_ID_DIR_RX     2u   // argument of os_channel_ring_id for the receive ring
#define SYNC_DIR_TX        0u   // argument of os_channel_sync after writing TX slots
#define SYNC_DIR_RX        1u   // argument of os_channel_sync after consuming RX slots

// Per-slot property buffer handed to os_channel_get_next_slot() / os_channel_set_slot_properties().
// Size and field offsets are the shape this program assumes — UNDOCUMENTED, no SDK header. The
// freeze run prints each field raw before it uses it, which is what makes an assumption here
// auditable rather than load-bearing.
#define SLOT_PROP_BYTES    64
#define SLOT_OFF_FLAGS     0x00  // uint16_t: preserved, never written by this program
#define SLOT_OFF_LEN       0x02  // uint16_t: octet count of the payload pointed at by SLOT_OFF_DATA
#define SLOT_OFF_DATA      0x10  // pointer-sized: address of the caller's payload buffer
// A union, so the 8-byte store at SLOT_OFF_DATA is naturally aligned: a bare uint8_t[64] has
// alignment 1, and an unaligned 64-bit store faults on arm64. prop.b is the byte view.
typedef union {
    uint8_t b[SLOT_PROP_BYTES];
    uint64_t align_[SLOT_PROP_BYTES / sizeof(uint64_t)];
} slot_prop_t;

// The request: HCI_Read_Local_Version_Information. Opcode 0x1001 = OGF 0x04 (Informational
// Parameters) << 10 | OCF 0x0001, parameter length 0 — Bluetooth Core Specification, Vol 4, Part
// E, §7.8.1. On the wire the opcode is little-endian, so the command is exactly these three
// octets with no H4 packet-type prefix (this channel carries HCI packets, not H4 frames — that is
// one of the things the freeze run tests, and REQ-10's premise).
static const uint8_t kHciReadLocalVersion[3] = { 0x01, 0x10, 0x00 };
#define HCI_OPCODE_READ_LOCAL_VERSION  0x1001u
// Second command, chosen read-only on purpose. HCI_Read_BD_ADDR: OGF 0x04 (Informational) << 10 |
// OCF 0x0009 = 0x1009, no params — Core Vol 4 Part E §7.8.2. Sent only if the first command drew
// nothing, to tell "stale slot" from "deaf controller". NOTE: the previous revision used HCI_Reset
// here. Once the payload actually lands, Reset is a state-changing command (it resets the controller
// and drops its state), so a probe must not send it; a real transport will, deliberately, at handover.
static const uint8_t kHciReadBdAddr[3] = { 0x09, 0x10, 0x00 };
#define HCI_OPCODE_READ_BD_ADDR       0x1009u

#define HCI_EVENT_COMMAND_COMPLETE     0x0eu
// The value gate F0 states as the expected answer, so this is a TARGET, not a measurement taken
// here: nothing in this run has read this controller's LMP version by any means, and
// `system_profiler SPBluetoothDataType` on this machine prints State and Firmware Version but no
// LMP version at all (checked). If the freeze run reads a different number, the number in the
// criterion is what is wrong, not the run — examine_rx() prints the raw octets either way.
// For reference, Core Specification Vol 2, Part E, §5.5 maps LMP value 9 to Bluetooth 5.0.
#define HCI_LMP_VERSION_EXPECTED       9u

// Budgets, all inside the alarm(20) wall (spec 009 T0' acceptance: the system is back in <= 20 s).
#define FREEZE_ALARM_SECONDS   20
#define TERM_WAIT_MS           3000   // give the TERM'd daemon this long to leave
#define REPLACEMENT_WAIT_MS    2500   // give launchd this long to respawn it
#define STOP_GUARD_WAIT_MS     1000   // poll the SIGSTOP guard (SSTOP + zero channel fds)
#define TX_SLOT_WAIT_MS        2000   // kevent EVFILT_WRITE while the TX ring has no free slot
#define RX_DRAIN_MS            3000   // total time spent looking for the reply
#define KEVENT_SLICE_MS        250    // so the signal flag is noticed even with no event
#define WRITE_READY_MS         800    // EVFILT_WRITE waited for BEFORE the first slot, as the
#define STRAY_DRAIN_MS         400    // look for our event on the other channels too
#define RX_DRAIN2_MS           1500   // window for the second command
#define RUN_BUDGET_MS          13000  // self-imposed ceiling: leave room for restore + verify

#define PROTO_NAME_MAX   32
#define ENTRY_NAME_MAX   256

static const char *kBluetoothLabel = "system/com.apple.bluetoothd";

// ---------------------------------------------------------------------------
// globals the signal handler and the restore path share
// ---------------------------------------------------------------------------
static volatile sig_atomic_t g_stop_requested = 0;   // set by every handler
static volatile sig_atomic_t g_stoppedPid = 0;       // the pid we SIGSTOPped; must be SIGCONT'd
static double g_t_start = 0.0;                       // for the elapsed time the acceptance names
static double g_t_term = 0.0;                        // when the freeze actually began
static int g_live_ebusy = 0;                         // did the live attempt come back EBUSY?
static int g_pgrep_unavailable = 0;                  // did popen() itself fail? no observation

static double now_s(void) {
    return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9;
}
static double elapsed_ms(void) { return (now_s() - g_t_start) * 1000.0; }

static void on_signal(int sig) {
    // Async-signal-safe by construction: a flag store and kill(2). No printf, no malloc.
    (void)sig;
    g_stop_requested = 1;
    pid_t p = (pid_t)g_stoppedPid;
    if (p > 1) {
        kill(p, SIGCONT);        // the daemon comes back even if we die right here
        g_stoppedPid = 0;        // so restore() will not do it a second time
    }
}

// ---------------------------------------------------------------------------
// small utilities
// ---------------------------------------------------------------------------
static int run_capture(const char *cmd, char *out, size_t outsz) {
    // Fixed literal command lines only; nothing in them comes from a property or from argv.
    out[0] = '\0';
    FILE *f = popen(cmd, "r");
    if (!f) return -1;
    size_t used = 0;
    while (used + 1 < outsz && fgets(out + used, (int)(outsz - used), f) != NULL) {
        used = strlen(out);
    }
    out[outsz - 1] = '\0';
    return pclose(f);
}

static int count_occurrences(const char *hay, const char *needle) {
    int n = 0;
    size_t len = strlen(needle);
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += len) n++;
    return n;
}

static void hex_dump(const char *prefix, const uint8_t *buf, size_t len) {
    printf("%s (%zu bytes):", prefix, len);
    for (size_t i = 0; i < len; i++) printf(" %02x", buf[i]);
    printf("\n");
}

static void print_errno(const char *what) {
    printf("    %s: errno %d (%s)\n", what, errno, strerror(errno));
}

// ---------------------------------------------------------------------------
// process inspection: bluetoothd's pid, state, and channel-fd count
// ---------------------------------------------------------------------------
static int bsdinfo(pid_t pid, struct proc_bsdinfo *bi) {
    // 0 on success, otherwise the errno the call left behind. Measured on this machine as uid 501:
    // a root-owned pid answers 0 bytes with EPERM, which is why the callers treat "cannot ask" as
    // different from "no such process".
    memset(bi, 0, sizeof *bi);
    errno = 0;
    int r = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, bi, sizeof *bi);
    if (r > 0) return 0;
    if (errno != 0) return errno;
    return ENODATA;
}

// Count fds whose proc_fdtype is PROX_FDTYPE_CHANNEL. Returns >= 0, or -1 with *err set.
// -1 matters: not being allowed to look is not the same as having nothing to find.
static long count_channel_fds(pid_t pid, int *err) {
    *err = 0;
    errno = 0;
    int n = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (n <= 0) { *err = errno ? errno : ENODATA; return -1; }

    size_t cap = (size_t)n + 8u * (size_t)sizeof(struct proc_fdinfo);
    struct proc_fdinfo *fds = calloc(1, cap);
    if (!fds) { *err = ENOMEM; return -1; }

    errno = 0;
    int got = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, (int)cap);
    if (got < 0) { *err = errno; free(fds); return -1; }
    long channels = 0;
    int count = got / (int)sizeof(struct proc_fdinfo);
    for (int i = 0; i < count; i++) {
        if (fds[i].proc_fdtype == PROX_FDTYPE_CHANNEL) channels++;
    }
    free(fds);
    return channels;
}

// pids whose pbi_comm is exactly "bluetoothd". Returns the count found, or -1 if the proc layer
// refused us (which is what it is as an unprivileged user looking at a root daemon).
static int bluetoothd_pids(pid_t *out, int max, int *perm_denied) {
    int found = 0;
    *perm_denied = 0;
    errno = 0;
    int n = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (n <= 0) return -1;
    size_t room = (size_t)(n / (int)sizeof(pid_t) + 16) * sizeof(pid_t);
    pid_t *pids = calloc(1, room);
    if (!pids) return -1;
    int bytes = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)room);
    if (bytes <= 0) { free(pids); return -1; }
    int count = bytes / (int)sizeof(pid_t);
    for (int i = 0; i < count && found < max; i++) {
        if (pids[i] <= 1) continue;
        struct proc_bsdinfo bi;
        int e = bsdinfo(pids[i], &bi);
        if (e == EPERM || e == EACCES) { *perm_denied = 1; continue; }
        if (e != 0) continue;
        if (strcmp(bi.pbi_comm, "bluetoothd") != 0) continue;
        out[found++] = (pid_t)bi.pbi_pid;
    }
    free(pids);
    return found;
}

// The unprivileged fallback: pgrep sees processes the proc_info layer will not describe to us.
static pid_t bluetoothd_pid_by_pgrep(void) {
    char buf[256];
    if (run_capture("pgrep -x bluetoothd", buf, sizeof buf) == -1) g_pgrep_unavailable = 1;
    char *end = NULL;
    long v = strtol(buf, &end, 10);
    if (end == buf || v <= 1) return 0;
    return (pid_t)v;
}

// "Ss" from ps, the state string the acceptance criterion is written against.
// An empty result stays reported as unreadable: ps can be refused (it was, once, from a sandboxed
// shell on this machine) and a blank state must not read as "the daemon is in state nothing".
static void ps_state(pid_t pid, char *out, size_t outsz) {
    char cmd[96];
    snprintf(cmd, sizeof cmd, "ps -o state= -p %d", (int)pid);
    out[0] = '\0';
    run_capture(cmd, out, outsz);
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == ' ')) out[--len] = '\0';
    if (out[0] == '\0') snprintf(out, outsz, "(unreadable)");
}

static void report_bluetoothd_state(const char *why) {
    printf("\n[2] bluetoothd state — %s\n", why);
    pid_t pids[8];
    int perm_denied = 0;
    int n = bluetoothd_pids(pids, 8, &perm_denied);

    if (n > 0) {
        for (int i = 0; i < n; i++) {
            struct proc_bsdinfo bi;
            int e = bsdinfo(pids[i], &bi);
            if (e != 0) {
                printf("  pid %d: PROC_PIDTBSDINFO failed, errno %d (%s)\n",
                       (int)pids[i], e, strerror(e));
                continue;
            }
            int fderr = 0;
            long ch = count_channel_fds(pids[i], &fderr);
            printf("  pid %d  pbi_status=%u (SSTOP=%d)  pbi_ppid=%u  pbi_uid=%u  channel_fds=",
                   (int)bi.pbi_pid, bi.pbi_status, SSTOP, bi.pbi_ppid, bi.pbi_uid);
            if (ch >= 0) printf("%ld (PROX_FDTYPE_CHANNEL=%d)\n", ch, PROX_FDTYPE_CHANNEL);
            else printf("unreadable, errno %d (%s)\n", fderr, strerror(fderr));
        }
        if (n > 1) {
            printf("  NOTE: %d processes named bluetoothd; the replacement we are looking for is\n"
                   "  one of them, and the freeze path stops the one that appears after the TERM.\n", n);
        }
    } else if (n < 0) {
        printf("  proc_listpids failed (errno %d: %s) — cannot enumerate at all\n",
               errno, strerror(errno));
    }

    if (n != 1) {
        // Either none, several, or EPERM. pgrep still answers "is it there, and in what state?".
        pid_t p = bluetoothd_pid_by_pgrep();
        if (p > 1) {
            char st[32];
            ps_state(p, st, sizeof st);
            printf("  pid %d via pgrep, ps state=\"%s\"\n", (int)p, st);
        } else {
            printf("  pgrep -x bluetoothd: no process\n");
        }
        if (perm_denied) {
            printf("  INCONCLUSIVE ABOUT FDS/STATUS: proc_pidinfo(PROC_PIDTBSDINFO/PROC_PIDLISTFDS)\n"
                   "  on that pid returns EPERM for uid %u. The daemon's channel-fd count and its\n"
                   "  pbi_status are INVISIBLE without privilege — that is absent observation, not\n"
                   "  an absent channel. Only a root run can answer the fd question.\n",
                   (unsigned)geteuid());
        }
    }
}

// ---------------------------------------------------------------------------
// IORegistry discovery: which Skywalk interface speaks which protocol
// ---------------------------------------------------------------------------
typedef struct {
    char protocol[PROTO_NAME_MAX];
    char transport[PROTO_NAME_MAX];
    char entry[ENTRY_NAME_MAX];
    bool skywalk_client_found;
    char uuid_str[40];
    uuid_t uuid;
} iface_t;

#define MAX_IFACES 32
static iface_t g_ifaces[MAX_IFACES];
static int g_nifaces = 0;

static bool copy_string_prop(io_object_t obj, CFStringRef key, char *out, size_t outsz) {
    out[0] = '\0';
    CFTypeRef v = IORegistryEntryCreateCFProperty(obj, key, kCFAllocatorDefault, kNilOptions);
    if (!v) return false;
    bool ok = false;
    if (CFGetTypeID(v) == CFStringGetTypeID()) {
        ok = CFStringGetCString((CFStringRef)v, out, (CFIndex)outsz, kCFStringEncodingUTF8);
    }
    CFRelease(v);
    return ok;
}

// Measured topology on this machine (ioreg -p IOService, read as an ordinary user):
//   AppleConvergedIPCRTIInterface
//     └─ AppleConvergedIPCSkywalkInterface
//          └─ IOSkywalkKernelPipeBSDClient   <- carries IOSkywalkNexusUUID
// So the BSD client is a grandchild, not a direct child, and walking one level would report
// "no UUID" for an interface that plainly has one. Descent is bounded by max_depth so a property
// bag we misread cannot turn into an unbounded walk.
static bool find_kernel_pipe_client(io_object_t parent, int depth, int max_depth,
                                    char *uuid_str, size_t uuid_sz) {
    io_iterator_t it = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(parent, kIOServicePlane, &it) != KERN_SUCCESS) return false;
    io_object_t child;
    while ((child = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        char cls[PROTO_NAME_MAX] = {0};
        copy_string_prop(child, CFSTR("IOClass"), cls, sizeof cls);
        if (strcmp(cls, "IOSkywalkKernelPipeBSDClient") == 0 &&
            copy_string_prop(child, CFSTR("IOSkywalkNexusUUID"), uuid_str, uuid_sz)) {
            IOObjectRelease(child);
            IOObjectRelease(it);
            return true;
        }
        if (depth < max_depth &&
            find_kernel_pipe_client(child, depth + 1, max_depth, uuid_str, uuid_sz)) {
            IOObjectRelease(child);
            IOObjectRelease(it);
            return true;
        }
        IOObjectRelease(child);
    }
    IOObjectRelease(it);
    return false;
}

static void discover(void) {
    printf("\n[1] IORegistry discovery\n");
    CFMutableDictionaryRef matching = IOServiceMatching("AppleConvergedIPCRTIInterface");
    if (!matching) {
        printf("  IOServiceMatching(\"AppleConvergedIPCRTIInterface\") -> NULL.\n"
               "  Nothing was enumerated; this says nothing about whether the channels exist.\n");
        return;
    }
    io_iterator_t it = IO_OBJECT_NULL;
    IOReturn r = IOServiceGetMatchingServices(kIOMainPortDefault, matching, &it);
    if (r != KERN_SUCCESS) {
        printf("  IOServiceGetMatchingServices -> kr=0x%08x.\n"
               "  The registry could not be read by this uid: that is absent OBSERVER, not absent\n"
               "  interface. Re-run as root before concluding anything.\n", r);
        return;
    }

    io_service_t svc;
    while ((svc = IOIteratorNext(it)) != IO_OBJECT_NULL) {
        if (g_nifaces >= MAX_IFACES) { IOObjectRelease(svc); break; }   // no leaked reference
        iface_t *rec = &g_ifaces[g_nifaces];
        memset(rec, 0, sizeof *rec);

        io_name_t name = {0};
        if (IORegistryEntryGetName(svc, name) == KERN_SUCCESS) {
            snprintf(rec->entry, sizeof rec->entry, "%s", (const char *)name);
        }
        bool haveProto = copy_string_prop(svc, CFSTR("ACIPCInterfaceProtocol"),
                                          rec->protocol, sizeof rec->protocol);
        bool haveTrans = copy_string_prop(svc, CFSTR("ACIPCInterfaceTransport"),
                                          rec->transport, sizeof rec->transport);
        printf("  iface %d: %-34s transport=%-11s protocol=%s\n", g_nifaces + 1,
               rec->entry[0] ? rec->entry : "(unnamed)",
               haveTrans ? rec->transport : "(none)",
               haveProto ? rec->protocol : "(none)");

        if (haveTrans && strcmp(rec->transport, "skywalk") == 0) {
            char uuid_str[40] = {0};
            if (find_kernel_pipe_client(svc, 1, 3, uuid_str, sizeof uuid_str)) {
                rec->skywalk_client_found = true;
                snprintf(rec->uuid_str, sizeof rec->uuid_str, "%s", uuid_str);
                // uuid_parse accepts the upper-case form this property is written in (measured).
                if (uuid_parse(uuid_str, rec->uuid) != 0) {
                    printf("      uuid \"%s\" did not parse (errno %d: %s)\n",
                           uuid_str, errno, strerror(errno));
                    rec->skywalk_client_found = false;
                } else {
                    printf("      IOSkywalkNexusUUID = %s\n", uuid_str);
                }
            } else {
                printf("      no IOSkywalkKernelPipeBSDClient descendant found (depth <= 3)\n");
            }
        }
        g_nifaces++;
        IOObjectRelease(svc);
    }
    IOObjectRelease(it);

    printf("  enumerated %d AppleConvergedIPCRTIInterface entr%s\n", g_nifaces,
           g_nifaces == 1 ? "y" : "ies");

    const char *want[2] = { "hci", "acl" };
    for (int i = 0; i < 2; i++) {
        iface_t *f = NULL;
        for (int j = 0; j < g_nifaces; j++) {
            if (strcmp(g_ifaces[j].protocol, want[i]) == 0) { f = &g_ifaces[j]; break; }
        }
        printf("  \"%s\": ", want[i]);
        if (!f) {
            printf("NO interface with ACIPCInterfaceProtocol==\"%s\" was enumerated. If the same\n"
                   "  query as root lists one, this line is a privilege artifact, not an absence.\n",
                   want[i]);
        } else if (!f->skywalk_client_found) {
            printf("interface present (transport=%s) but no IOSkywalkNexusUUID read from a\n"
                   "  IOSkywalkKernelPipeBSDClient descendant.\n", f->transport);
        } else {
            printf("VERIFICADO — uuid=%s (iface %ld, transport=%s)\n",
                   f->uuid_str, (long)(f - g_ifaces) + 1, f->transport);
        }
    }
}

static iface_t *iface_for(const char *protocol) {
    for (int i = 0; i < g_nifaces; i++) {
        if (strcmp(g_ifaces[i].protocol, protocol) == 0 && g_ifaces[i].skywalk_client_found) {
            return &g_ifaces[i];
        }
    }
    return NULL;
}

// ---------------------------------------------------------------------------
// the non-invasive channel attempt (runs while bluetoothd still holds the channel)
// ---------------------------------------------------------------------------
static void try_open_live(const char *protocol) {
    iface_t *f = iface_for(protocol);
    if (!f) {
        printf("  [live] \"%s\": no UUID discovered above, so nothing was attempted. The question\n"
               "  stays open — this run could not have answered it either way.\n", protocol);
        return;
    }
    errno = 0;
    channel_t ch = os_channel_create(f->uuid, NULL);   // uuid_t decays to the byte pointer
    int err = (ch == NULL) ? errno : 0;
    printf("  [live] os_channel_create(\"%s\", NULL) -> %p", protocol, (void *)ch);
    if (ch == NULL) printf("  refused: errno %d (%s)\n", err, strerror(err));
    else printf("  OPENED (errno %d)\n", errno);
    if (ch != NULL) {
        // Opening only. No ring is read, nothing is written, no HCI octet goes anywhere.
        os_channel_destroy(ch);
        printf("  [live] os_channel_destroy called immediately; no slot was touched.\n");
    }
    // Which errno refused us is the part worth reading: EBUSY says the resource exists and is
    // held, EPERM/EACCES would say we are not allowed to ask. Only the freeze run separates
    // "held by bluetoothd" from "no entitlement, no channel", but the two are not the same lead.
    if (err == EBUSY) {
        g_live_ebusy = 1;
        printf("  [live] reading: EBUSY is \"resource busy\", not EPERM — the channel was refused\n"
               "  because something holds it, which is what bluetoothd doing so would look like.\n"
               "  UNVERIFIED still: this run cannot tell a busy channel from a polite refusal.\n");
    } else if (err == EPERM || err == EACCES) {
        printf("  [live] reading: %s — privilege refused us the question itself.\n",
               err == EPERM ? "EPERM" : "EACCES");
    }
}

// ---------------------------------------------------------------------------
// restore: runs at exit and on every early return of the freeze path
// ---------------------------------------------------------------------------
// Idempotent: the SIGCONT happens at most once (g_stoppedPid is cleared as it is used), so the
// explicit call and the atexit call cannot fight over the daemon.
static void restore_bluetoothd(const char *why) {
    printf("\n[restore:%s]\n", why);
    fflush(stdout);

    alarm(0);

    pid_t p = (pid_t)g_stoppedPid;
    if (p > 1) {
        errno = 0;
        if (kill(p, SIGCONT) == 0) printf("  SIGCONT %d sent (the frozen daemon runs again)\n", (int)p);
        else printf("  SIGCONT %d failed: errno %d (%s)\n", (int)p, errno, strerror(errno));
        g_stoppedPid = 0;
    } else {
        printf("  no pid of ours is stopped (nothing to SIGCONT)\n");
    }

    pid_t live = bluetoothd_pid_by_pgrep();
    if (live > 1) {
        printf("  bluetoothd is running (pid %d)\n", (int)live);
    } else if (g_pgrep_unavailable) {
        // Do not kickstart on a guess: `kickstart -k` RESTARTS the daemon, and if it is in fact up
        // that would take the radio down a second time for nothing. Say what could not be observed.
        printf("  UNVERIFIED whether bluetoothd is up (pgrep could not run here). Check by hand:\n"
               "    pgrep -x bluetoothd\n"
               "  and only if it is really gone:\n"
               "    sudo launchctl kickstart -k %s\n", kBluetoothLabel);
    } else {
        printf("  no bluetoothd running; launchctl kickstart -k %s\n", kBluetoothLabel);
        fflush(stdout);
        char cmd[256];
        snprintf(cmd, sizeof cmd, "launchctl kickstart -k %s 2>/dev/null", kBluetoothLabel);
        int rc = system(cmd);
        printf("  kickstart rc=%d\n", rc);
    }
    fflush(stdout);
}

static void at_restore(void) { restore_bluetoothd("atexit"); }

// ---------------------------------------------------------------------------
// freeze path: displace the holder, stop the replacement, prove it is stopped
// ---------------------------------------------------------------------------
static pid_t wait_for_replacement(pid_t origPid) {
    // Poll as tight as the 20 s wall allows: every millisecond the replacement is un-stopped is a
    // millisecond in which it can claim the channel we are trying to take.
    double t0 = now_s();
    while ((now_s() - t0) * 1000.0 < (double)REPLACEMENT_WAIT_MS) {
        pid_t pids[8];
        int perm = 0;
        int n = bluetoothd_pids(pids, 8, &perm);
        for (int i = 0; i < n; i++) {
            if (pids[i] == origPid) continue;
            struct proc_bsdinfo bi;
            if (bsdinfo(pids[i], &bi) != 0) continue;
            if (bi.pbi_ppid != 1 || bi.pbi_uid != 0) continue;
            if (strcmp(bi.pbi_comm, "bluetoothd") != 0) continue;
            errno = 0;
            if (kill((pid_t)bi.pbi_pid, SIGSTOP) == 0) {
                g_stoppedPid = (pid_t)bi.pbi_pid;   // before anything else can go wrong
                printf("  SIGSTOP on replacement pid %d after %.0f ms (ppid=%u uid=%u)\n",
                       (int)bi.pbi_pid, (now_s() - t0) * 1000.0, bi.pbi_ppid, bi.pbi_uid);
                return (pid_t)bi.pbi_pid;
            }
            printf("  replacement pid %d found, SIGSTOP refused: errno %d (%s)\n",
                   (int)bi.pbi_pid, errno, strerror(errno));
            return 0;
        }
        usleep(1000);
    }
    return 0;
}

// The guard the gate is named for: the process we stopped must actually be stopped, and it must
// hold no Skywalk channel of its own. If either is untrue we do not open a channel at all.
static bool guard_replacement_stopped(pid_t replPid) {
    double t0 = now_s();
    while ((now_s() - t0) * 1000.0 < (double)STOP_GUARD_WAIT_MS) {
        struct proc_bsdinfo bi;
        int e = bsdinfo(replPid, &bi);
        if (e != 0) {
            printf("  guard: PROC_PIDTBSDINFO on %d -> errno %d (%s). Cannot confirm the state,\n"
                   "  so we do NOT open a channel.\n", (int)replPid, e, strerror(e));
            return false;
        }
        int fderr = 0;
        long ch = count_channel_fds(replPid, &fderr);
        printf("  guard: pid %d pbi_status=%u (need SSTOP=%d) channel_fds=",
               (int)replPid, bi.pbi_status, SSTOP);
        if (ch >= 0) printf("%ld (need 0)\n", ch);
        else printf("unreadable (need 0)\n");
        if (ch < 0) {
            printf("  guard: PROC_PIDLISTFDS failed, errno %d (%s). Unconfirmable — aborting.\n",
                   fderr, strerror(fderr));
            return false;
        }
        if (bi.pbi_status == (uint32_t)SSTOP && ch == 0) {
            printf("  guard PASSED: the replacement is suspended and holds no channel fd.\n");
            return true;
        }
        if (bi.pbi_status != (uint32_t)SSTOP) {
            // Not stopped yet; give the SIGSTOP a moment to land, then re-check.
            usleep(50 * 1000);
            continue;
        }
        printf("  guard FAILED: the stopped daemon holds %ld channel fd(s). Opening a second\n"
               "  channel on top of it is exactly what this gate refuses to guess about.\n", ch);
        return false;
    }
    printf("  guard: pid %d never reached SSTOP within %d ms.\n", (int)replPid, STOP_GUARD_WAIT_MS);
    return false;
}

// ---------------------------------------------------------------------------
// channel geometry, rings, kqueue
// ---------------------------------------------------------------------------
static void dump_geometry(channel_t ch) {
    channel_attr_t attrs = os_channel_attr_create();
    if (!attrs) {
        printf("  os_channel_attr_create() -> NULL (errno %d: %s); attributes not read\n",
               errno, strerror(errno));
        return;
    }
    errno = 0;
    int rr = os_channel_read_attr(ch, attrs);
    printf("  os_channel_read_attr(ch, attrs) -> %d  (reading 0 as success is ASSUMED", rr);
    if (errno != 0) printf(", errno %d: %s", errno, strerror(errno));
    printf(")\n");

    const uint32_t keys[3] = { ATTR_KEY_SLOTLEN, ATTR_KEY_RXSLOTS, ATTR_KEY_TXSLOTS };
    const char *names[3] = { "slotlen(key 4)", "rxslots(key 3)", "txslots(key 2)" };
    for (int i = 0; i < 3; i++) {
        uint64_t val = 0;
        errno = 0;
        int gr = os_channel_attr_get(attrs, keys[i], &val);
        printf("  attr %-15s -> rc=%d value=%llu", names[i], gr, (unsigned long long)val);
        if (errno != 0) printf("  errno %d (%s)", errno, strerror(errno));
        printf("\n");
    }
    os_channel_attr_destroy(attrs);
}

static int kevent_add(int kq, uintptr_t ident, int16_t filter) {
    struct kevent ch;
    EV_SET(&ch, ident, filter, EV_ADD | EV_ENABLE, 0, 0, NULL);
    errno = 0;
    if (kevent(kq, &ch, 1, NULL, 0, NULL) != 0) return errno;
    return 0;
}

// 1 = an event fired, 0 = timeout, -1 = error or interrupted by our handler.
static int kevent_wait(int kq, int16_t filter, long timeout_ms) {
    struct kevent ev;
    struct timespec ts;
    ts.tv_sec = timeout_ms / 1000;
    ts.tv_nsec = (timeout_ms % 1000) * 1000000L;
    int n;
    do {
        n = kevent(kq, NULL, 0, &ev, 1, &ts);
    } while (n < 0 && errno == EINTR && !g_stop_requested);
    if (n < 0) return -1;
    if (n == 0) return 0;   // timed out
    return 1;
}

// Decodes one RX payload and reports the criteria T0' names. Returns true when the reply to our
// own command is there. Every octet is printed before any interpretation of it.
static bool examine_rx(const uint8_t *buf, uint16_t len, unsigned want_opcode,
                     double sent_ms) {
    if (len == 0 || buf == NULL) return false;
    hex_dump("  rx raw", buf, len);
    if (len < 2) { printf("  rx: shorter than an event header; not the reply\n"); return false; }

    printf("  rx: event_code=0x%02x (Command_Complete=0x%02x) param_total_len=%u\n",
           buf[0], HCI_EVENT_COMMAND_COMPLETE, buf[1]);

    if (buf[0] != HCI_EVENT_COMMAND_COMPLETE) {
        printf("  rx: not a Command_Complete event — advancing past it\n");
        return false;
    }
    // Command_Complete layout (Core Vol 4 Part E 5.4.3): [0] event_code, [1] param_total_len,
    // [2] num_hci_command_packets, [3..4] opcode LE, [5] status, then the command's return params.
    // Six octets are therefore enough to know WHICH command this answers and whether it worked.
    if (len < 6) {
        printf("  rx: Command_Complete with only %u octets - not even num+opcode+status fit\n",
               (unsigned)len);
        return false;
    }
    unsigned opcode = (unsigned)buf[3] | ((unsigned)buf[4] << 8);
    printf("  rx: num_hci_packets=%u opcode=0x%04x (want 0x%04x) status=0x%02x\n",
           buf[2], opcode, want_opcode, buf[5]);
    bool match = (opcode == want_opcode);
    printf("  check opcode == 0x%04x at buf[3],buf[4]: %s\n", want_opcode, match ? "PASS" : "FAIL");
    bool status_ok = (buf[5] == 0x00);
    printf("  check status buf[5]==0x00: %s\n", status_ok ? "PASS" : "FAIL");
    if (buf[5] == 0x01)
        printf("  reading: status 0x01 is Unknown HCI Command. The controller ANSWERED - it just did\n"
               "  not see a command it recognises. That is the signature of a slot whose payload we\n"
               "  never actually filled, not of a deaf controller.\n");

    // Read_Local_Version_Information returns (Core Vol 4 Part E 7.8.1): [6] hci_version,
    // [7..8] hci_revision, [9..10] manufacturer_name, [11] lmp_version, [12..13] lmp_subversion.
    // param_total_len is therefore 12 and the whole event is 14 octets. Recorded because two earlier
    // readings of this were wrong: the criterion this task first stated (buf[9]) is the low octet of
    // manufacturer_name, and the correction written here afterwards (buf[7]) is the low octet of
    // hci_revision. buf[11] is LMP_version.
    printf("  return-param octets:");
    for (int i = 6; i < (int)len && i <= 13; i++) printf(" [%d]=0x%02x", i, buf[i]);
    printf("\n");
    // The named decode below is THIS command's layout; applying it to another opcode would
    // print garbage with confident labels (a BD_ADDR is six octets, not a version + revision).
    if (want_opcode == HCI_OPCODE_READ_BD_ADDR) {
        // Core 7.8.3: return params are status(1) then BD_ADDR(6), so param_total_len is 1+2+1+6=10
        // and the event is 12 octets. This value is independently known on this machine from
        // SPBluetoothDataType, so it is the cross-check that says whether the octets we received are
        // the controller's answer at all - a version field alone could be stale.
        if (len >= 12) {
            printf("  bd_addr octets (as received, little-endian on the wire):");
            for (int i = 6; i <= 11; i++) printf(" %02x", buf[i]);
            printf("\n  printed the way a BD_ADDR is usually written: %02x:%02x:%02x:%02x:%02x:%02x\n",
                   buf[11], buf[10], buf[9], buf[8], buf[7], buf[6]);
            printf("  compare with: system_profiler SPBluetoothDataType | grep Address\n");
        } else {
            printf("  only %u octets: the BD_ADDR is not all here\n", (unsigned)len);
        }
    } else if (want_opcode != HCI_OPCODE_READ_LOCAL_VERSION) {
        printf("  (opcode 0x%04x has its own return layout; raw octets above are printed, not "
               "decoded)\n", want_opcode);
    } else if (len >= 14) {
        unsigned hci_rev = (unsigned)buf[7] | ((unsigned)buf[8] << 8);
        unsigned mfg = (unsigned)buf[9] | ((unsigned)buf[10] << 8);
        unsigned sub = (unsigned)buf[12] | ((unsigned)buf[13] << 8);
        printf("  decoded: hci_version=0x%02x hci_revision=%u manufacturer=0x%04x "
               "LMP_version=%u lmp_subversion=%u\n", buf[6], hci_rev, mfg, buf[11], sub);
        printf("  check LMP_version at buf[11] == %u (Bluetooth 5.0): %s\n",
               (unsigned)HCI_LMP_VERSION_EXPECTED,
               buf[11] == HCI_LMP_VERSION_EXPECTED ? "PASS" : "FAIL");
    } else {
        printf("  only %u octets: the return params are not all here (a command that failed\n"
               "  legitimately carries none), so hci_version/LMP_version are UNREAD in this reply\n",
               (unsigned)len);
    }
    if (match && status_ok) {
        printf("  reply to OUR command received after %.0f ms (send was at t+%.0f ms)\n",
               elapsed_ms() - sent_ms, sent_ms);
    }
    return match && status_ok;
}

// ---------------------------------------------------------------------------
// the exchange itself
// ---------------------------------------------------------------------------
// One channel, prepared the way the client that owns this interface prepares it: its own rings and
// ONE kqueue per filter (a write queue and a read queue), not both filters on one queue. That shape
// was read off this machine: the system log shows the daemon's own per-channel records carrying a
// write kq and a read kq, and it blocks in kevent immediately after opening.
typedef struct {
    const char *label;
    channel_t ch;
    channel_ring_t tx;
    channel_ring_t rx;
    int fd;
    int kq_write;
    int kq_read;
} chan_t;

static void chan_init(chan_t *c, const char *label, channel_t ch) {
    c->label = label; c->ch = ch; c->tx = NULL; c->rx = NULL;
    c->fd = -1; c->kq_write = -1; c->kq_read = -1;
}

static bool chan_prepare(chan_t *c, bool verbose) {
    errno = 0;
    uint32_t tx_id = os_channel_ring_id(c->ch, RING_ID_DIR_TX);
    int e_tx_id = errno;
    errno = 0;
    uint32_t rx_id = os_channel_ring_id(c->ch, RING_ID_DIR_RX);
    int e_rx_id = errno;
    if (verbose) {
        printf("\n[9] rings (%s)\n", c->label);
        printf("  ring_id(dir %u = TX)=%u errno=%d (%s)\n", RING_ID_DIR_TX, tx_id, e_tx_id,
               e_tx_id ? strerror(e_tx_id) : "none");
        printf("  ring_id(dir %u = RX)=%u errno=%d (%s)\n", RING_ID_DIR_RX, rx_id, e_rx_id,
               e_rx_id ? strerror(e_rx_id) : "none");
    }
    // Sweep the plausible indices: a ring living at id 1 would otherwise be indistinguishable from
    // "the kernel handed us a channel with no rings at all".
    for (uint32_t id = 0; id <= 3; id++) {
        errno = 0;
        channel_ring_t t = os_channel_tx_ring(c->ch, id);
        int et = errno;
        errno = 0;
        channel_ring_t r = os_channel_rx_ring(c->ch, id);
        int er = errno;
        if (verbose)
            printf("  id=%u tx_ring=%p errno=%d (%s)  rx_ring=%p errno=%d (%s)\n", id, (void *)t, et,
                   et ? strerror(et) : "none", (void *)r, er, er ? strerror(er) : "none");
        if (id == tx_id && t != NULL) c->tx = t;
        else if (c->tx == NULL && t != NULL) c->tx = t;
        if (id == rx_id && r != NULL) c->rx = r;
        else if (c->rx == NULL && r != NULL) c->rx = r;
    }
    if (verbose)
        printf("  chosen: tx_ring=%p rx_ring=%p  available tx=%d rx=%d\n", (void *)c->tx,
               (void *)c->rx, c->tx ? os_channel_available_slot_count(c->tx) : -1,
               c->rx ? os_channel_available_slot_count(c->rx) : -1);
    if (c->tx == NULL) return false;

    c->fd = os_channel_get_fd(c->ch);
    if (verbose) printf("  os_channel_get_fd(%s)=%d\n", c->label, c->fd);
    if (c->fd >= 0) {
        c->kq_write = kqueue();
        if (c->kq_write < 0) print_errno("kqueue(write)");
        c->kq_read = kqueue();
        if (c->kq_read < 0) print_errno("kqueue(read)");
        int a = c->kq_write >= 0 ? kevent_add(c->kq_write, (uintptr_t)c->fd, EVFILT_WRITE) : -1;
        int b = c->kq_read >= 0 ? kevent_add(c->kq_read, (uintptr_t)c->fd, EVFILT_READ) : -1;
        if (verbose)
            printf("  kq_write=%d (%s)  kq_read=%d (%s)\n", c->kq_write,
                   a ? strerror(a) : "EVFILT_WRITE ok", c->kq_read, b ? strerror(b) : "EVFILT_READ ok");
    }
    // Wait for write readiness BEFORE taking a slot. If the doorbell only arms once the driver has
    // reported the channel writable, taking a slot first is the bug - which is exactly what the
    // previous run could not rule out, because it waited only after failing to get one.
    if (c->kq_write >= 0) {
        int w = kevent_wait(c->kq_write, EVFILT_WRITE, WRITE_READY_MS);
        if (verbose)
            printf("  pre-write EVFILT_WAIT(%d ms) -> %s\n", WRITE_READY_MS,
                   w == 1 ? "ready" : (w == 0 ? "TIMEOUT" : "error/interrupted"));
    }
    return true;
}

static bool chan_send(chan_t *c, const uint8_t *frame, size_t len, double *t_send_out) {
    slot_prop_t prop;
    memset(&prop, 0, sizeof prop);
    channel_slot_t slot = os_channel_get_next_slot(c->tx, NULL, prop.b);
    if (slot == NULL && c->kq_write >= 0) {
        printf("  no free TX slot; waiting EVFILT_WRITE up to %d ms\n", TX_SLOT_WAIT_MS);
        int w = kevent_wait(c->kq_write, EVFILT_WRITE, TX_SLOT_WAIT_MS);
        printf("  kevent EVFILT_WRITE -> %s\n",
               w == 1 ? "ready" : (w == 0 ? "TIMEOUT" : "error/interrupted"));
        if (w == 1) {
            memset(&prop, 0, sizeof prop);
            slot = os_channel_get_next_slot(c->tx, NULL, prop.b);
        }
    }
    if (slot == NULL) {
        printf("  RESULT: no TX slot obtainable on \"%s\" — nothing was sent.\n", c->label);
        return false;
    }
    uint16_t flags = (uint16_t)((prop.b[SLOT_OFF_FLAGS + 1] << 8) | prop.b[SLOT_OFF_FLAGS]);
    uint16_t capacity = (uint16_t)((prop.b[SLOT_OFF_LEN + 1] << 8) | prop.b[SLOT_OFF_LEN]);
    printf("  slot=%p flags=0x%04x capacity=%u (need >= %zu)\n", (void *)slot, flags,
           (unsigned)capacity, len);
    if (capacity < (uint16_t)len) {
        printf("  RESULT: slot claims room for %u octets, less than the %zu-byte command.\n"
               "  Nothing was sent; the field's meaning stays UNDOCUMENTED.\n", (unsigned)capacity, len);
        return false;
    }
    // +0x10 is NOT a field to store our own pointer in: it is the pointer the DRIVER left there,
    // addressing the slot's own buffer, and the payload must be copied INTO it. Assigning our
    // address instead leaves the controller reading whatever the slot held before - which is exactly
    // what this machine showed: two different commands, both answered with opcode 0x0000 and status
    // 0x01, identical octets both times. Stale slot, not a refusing controller.
    if (capacity < (uint16_t)len) {
        printf("  RESULT: slot reports room for %u octets, less than the %zu-byte command. Nothing\n"
               "  was sent; the meaning of that field stays UNDOCUMENTED.\n",
               (unsigned)capacity, len);
        return false;
    }
    void *dst = *(void **)(prop.b + SLOT_OFF_DATA);
    printf("  driver's slot buffer (read from +0x10) = %p\n", dst);
    if (dst == NULL) {
        printf("  RESULT: get_next_slot handed us a NULL data pointer, so the layout at +0x10 is not\n"
               "  what this program assumes. Nothing was sent; that assumption stays UNTESTED.\n");
        return false;
    }
    memcpy(dst, frame, len);
    hex_dump("  driver buffer after copy", (const uint8_t *)dst, len);   // read back, not our copy
    prop.b[SLOT_OFF_LEN] = (uint8_t)(len & 0xff);
    prop.b[SLOT_OFF_LEN + 1] = (uint8_t)((len >> 8) & 0xff);
    printf("  slot_prop: +0x10 left untouched at %p, +0x02 = %zu, +0x00 left as 0x%04x\n",
           dst, len, (unsigned)flags);

    double t = elapsed_ms();
    *t_send_out = t;
    os_channel_set_slot_properties(c->tx, slot, prop.b);
    os_channel_advance_slot(c->tx, slot);
    os_channel_sync(c->ch, SYNC_DIR_TX);
    printf("  set_slot_properties + advance_slot + sync(dir=%u) done at t+%.0f ms\n",
           (unsigned)SYNC_DIR_TX, t);
    return true;
}

// 1 = the reply showed up, 0 = window closed without it, -1 = hard error.
static int chan_drain(chan_t *c, unsigned want_opcode, int ms, double sent_ms) {
    if (c->rx == NULL) { printf("  (%s) no rx ring handle; nothing to drain\n", c->label); return -1; }
    bool got = false;
    double deadline = now_s() + (double)ms / 1000.0;
    int passes = 0;
    while (!got && !g_stop_requested && now_s() < deadline && passes < 64) {
        passes++;
        slot_prop_t prop;
        memset(&prop, 0, sizeof prop);
        channel_slot_t rslot = os_channel_get_next_slot(c->rx, NULL, prop.b);
        if (rslot == NULL) {
            if (c->kq_read < 0) { usleep(10 * 1000); continue; }
            long left_ms = (long)((deadline - now_s()) * 1000.0);
            if (left_ms <= 0) break;
            if (left_ms > KEVENT_SLICE_MS) left_ms = KEVENT_SLICE_MS;
            int w = kevent_wait(c->kq_read, EVFILT_READ, left_ms);
            if (w < 0) { print_errno("  kevent EVFILT_READ"); return -1; }
            continue;
        }
        uint16_t slot_len = (uint16_t)((prop.b[SLOT_OFF_LEN + 1] << 8) | prop.b[SLOT_OFF_LEN]);
        const uint8_t *buf = *(const uint8_t **)(prop.b + SLOT_OFF_DATA);
        printf("  (%s) slot=%p len=%u data=%p\n", c->label, (void *)rslot, (unsigned)slot_len,
               (void *)buf);
        if (buf == NULL || slot_len == 0) {
            os_channel_advance_slot(c->rx, rslot);
            os_channel_sync(c->ch, SYNC_DIR_RX);
            continue;
        }
        uint16_t use_len = slot_len;
        if (slot_len >= 3 && buf[1] != 0 && slot_len == (uint16_t)((unsigned)buf[1] + 2u + 8u)) {
            printf("  slot_len %u == (buf[1] %u + 2) + 8: treating the last 8 octets as a trailer\n",
                   (unsigned)slot_len, (unsigned)buf[1]);
            hex_dump("  trailer", buf + (buf[1] + 2), 8);
            use_len = (uint16_t)((unsigned)buf[1] + 2u);
        }
        got = examine_rx(buf, use_len, want_opcode, sent_ms);
        os_channel_advance_slot(c->rx, rslot);
        os_channel_sync(c->ch, SYNC_DIR_RX);
    }
    if (!got)
        printf("  (%s) no Command_Complete for opcode 0x%04x in %d ms (passes=%d)\n", c->label,
               want_opcode, ms, passes);
    return got ? 1 : 0;
}

static void chan_close(chan_t *c) {
    if (c->kq_write >= 0) close(c->kq_write);
    if (c->kq_read >= 0) close(c->kq_read);
    c->kq_write = -1; c->kq_read = -1;
}

static bool hci_exchange(chan_t *hci, chan_t *others, int nothers) {
    printf("\n[10] TX: HCI_Read_Local_Version_Information on \"%s\"\n", hci->label);
    hex_dump("  frame", kHciReadLocalVersion, sizeof kHciReadLocalVersion);
    printf("  (3 octets, no H4 packet-type byte — REQ-10)\n");
    if (!chan_prepare(hci, true)) {
        printf("  RESULT: no TX ring on \"%s\" even after sweeping ids 0..3 with the two-argument\n"
               "  call, so nothing could be sent. THAT is the reading that would support\n"
               "  'entitled client only' — the open worked and the ring layer did not.\n", hci->label);
        return false;
    }
    double t_send = 0.0;
    if (!chan_send(hci, kHciReadLocalVersion, sizeof kHciReadLocalVersion, &t_send)) return false;

    printf("\n[11] RX: draining \"%s\" up to %d ms\n", hci->label, RX_DRAIN_MS);
    int r = chan_drain(hci, HCI_OPCODE_READ_LOCAL_VERSION, RX_DRAIN_MS, t_send);

    // Returning early on success here was a real bug: it made the cross-check below unreachable
    // precisely in the case it exists for, so a run could print VERIFICADO without ever asking the
    // one command whose answer is verifiable outside this channel. Success still continues.
    if (r != 1) {
    // Nothing on the command channel: before calling the controller deaf, look on the sibling
    // channels we are holding - an event delivered on another port is invisible from here.
    for (int i = 0; i < nothers; i++) {
        if (elapsed_ms() > RUN_BUDGET_MS) {
            printf("  stray drain skipped: run budget (%d ms) reached\n", RUN_BUDGET_MS);
            break;
        }
        if (others[i].rx == NULL) continue;
        printf("  stray check on \"%s\" (%d ms)\n", others[i].label, STRAY_DRAIN_MS);
        if (chan_drain(&others[i], HCI_OPCODE_READ_LOCAL_VERSION, STRAY_DRAIN_MS, t_send) == 1) {
            r = 1;
            break;
        }
    }
    }

    // Always read a second command whose answer we can CHECK against something outside this channel:
    // the controller's own BD_ADDR is printed by the system's own tool, so matching octets prove the
    // payload we wrote and the reply we read are both real, and not a stale slot on either side.
    if (elapsed_ms() > RUN_BUDGET_MS) {
        printf("\n[11b] cross-check SKIPPED: run budget (%d ms) reached, restore needs the rest\n",
               RUN_BUDGET_MS);
        printf("  so the gate verdict rests on the version reply ALONE, with no value verifiable\n"
               "  outside this channel. Say so in the report; do not present it as cross-checked.\n");
        return r == 1;
    }
    printf("\n[11b] TX: HCI_Read_BD_ADDR (opcode 0x%04x)\n", HCI_OPCODE_READ_BD_ADDR);
    hex_dump("  frame", kHciReadBdAddr, sizeof kHciReadBdAddr);
    double t2 = 0.0;
    if (!chan_send(hci, kHciReadBdAddr, sizeof kHciReadBdAddr, &t2)) return r == 1;
    int r2 = chan_drain(hci, HCI_OPCODE_READ_BD_ADDR, RX_DRAIN2_MS, t2);
    if (r == 1 && r2 == 1)
        printf("  both commands answered. The BD_ADDR octets above are the cross-check: they must\n"
               "  equal the controller address that system_profiler prints, octet-swapped (BD_ADDR is\n"
               "  little-endian on the wire). That is the one value here that can be checked outside\n"
               "  this channel, so it is what turns 'an event came back' into 'our payload reached\n"
               "  the controller and its reply reached us'.\n");
    if (r == 1 && r2 != 1)
        printf("  CAUTION: the version command answered but the BD_ADDR read did not. The layout\n"
               "  is then UNCONFIRMED by an external value, and F1 must not assume it.\n");
    return r == 1;   // the gate criterion is the reply to the command T0' names
}

// ---------------------------------------------------------------------------
// post-run verification
// ---------------------------------------------------------------------------
static bool verify_recovery(void) {
    bool ok = true;
    pid_t p = bluetoothd_pid_by_pgrep();
    char st[32] = {0};
    int tries = 0;
    if (p <= 1) {
        for (; tries < 10; tries++) {
            usleep(500 * 1000);
            p = bluetoothd_pid_by_pgrep();
            if (p > 1) break;
        }
    }
    if (p <= 1) {
        if (g_pgrep_unavailable) {
            printf("  UNVERIFIED: this process could not run pgrep at all, so it cannot tell whether\n"
                   "  bluetoothd came back. Check by hand:\n");
        } else {
            printf("  FAILED: bluetoothd is not running. Bring it back by hand:\n");
        }
        printf("    pgrep -x bluetoothd\n");
        printf("    sudo launchctl kickstart -k %s\n", kBluetoothLabel);
        return false;
    }
    // Measured on the first real run: this check ran ~820 ms after SIGCONT, the daemon was still
    // coming up (state "Us", controller not yet reported), and the run printed a recovery FAILURE on
    // a machine that was fine a minute later. A recovery check that races the daemon it is checking
    // measures nothing, so poll with a deadline and print each attempt.
    bool state_ok = false, state_unreadable = false;
    for (int attempt = 1; attempt <= 12; attempt++) {
        ps_state(p, st, sizeof st);
        if (strcmp(st, "(unreadable)") == 0) { state_unreadable = true; break; }
        state_ok = strncmp(st, "Ss", 2) == 0;
        printf("  attempt %2d/12: pid %d state=\"%s\" (want Ss: session leader, sleeping)\n",
               attempt, (int)p, st);
        if (state_ok) break;
        usleep(500 * 1000);
    }
    if (state_unreadable) {
        printf("  check INCONCLUSIVE: ps could not be run here, so the state was never observed.\n"
               "  Verify by hand: ps -o state= -p %d\n", (int)p);
        ok = false;
    } else if (!state_ok) {
        printf("  check NOT CONFIRMED: state was still not Ss after the poll window. This says the\n"
               "  probe could not confirm recovery within ~6 s, not that recovery failed.\n");
        ok = false;
    }

    bool controller_on = false;
    char sp[16384];
    for (int attempt = 1; attempt <= 3; attempt++) {
        sp[0] = '\0';
        run_capture("system_profiler SPBluetoothDataType 2>/dev/null", sp, sizeof sp);
        if (sp[0] == '\0') {
            printf("  attempt %d/3: system_profiler produced nothing\n", attempt);
        } else {
            controller_on = strstr(sp, "State: On") != NULL;
            printf("  attempt %d/3: controller \"State: On\" %s\n", attempt,
                   controller_on ? "found" : "NOT FOUND");
            if (controller_on) break;
        }
        if (attempt < 3) usleep(1500 * 1000);
    }
    if (!controller_on) {
        printf("  controller state NOT CONFIRMED after 3 attempts; verify by hand:\n"
               "    system_profiler SPBluetoothDataType | grep -E \"State:|Xtra Pro\"\n");
        ok = false;
    }
    if (sp[0] == '\0') return false;

    int devices = count_occurrences(sp, "Address: ");
    int connected = count_occurrences(sp, "Connected: Yes");
    printf("  device list: %d address line(s), %d reporting \"Connected: Yes\"\n", devices, connected);
    printf("  (the criterion is the device being LISTED again; \"connected\" is printed as the\n"
           "  stronger observation and is not required to pass)\n");
    if (devices == 0) {
        printf("  check: no device listed — the daemon may still be restoring its pairings\n");
        ok = false;
    }
    return ok;
}

// ---------------------------------------------------------------------------
// usage
// ---------------------------------------------------------------------------
static void usage(const char *argv0) {
    printf("skywalk-probe — spec 009 T0', the gate F0 measurement\n"
           "invoked as: %s\n"
           "\n"
           "  (no flag) / --live-only\n"
           "           read-only preflight: IORegistry discovery, bluetoothd state, and ONE\n"
           "           os_channel_create() attempt. Sends no signal to any process.\n"
           "  --freeze\n"
           "           the gate: TERM bluetoothd, SIGSTOP the replacement launchd spawns, prove it\n"
           "           is stopped and holds no channel fd, then send\n"
           "           HCI_Read_Local_Version_Information (01 10 00) on the \"hci\" channel and read\n"
           "           the Command_Complete back. Requires root; refuses otherwise.\n"
           "\n"
           "COMMANDS, in this order (the privileged one is the operator's, not this program's)\n"
           "    make skywalk-probe                                  # build; nothing else builds it\n"
           "    ./build/release/skywalk-probe                       # read-only preflight, no root\n"
           "    sudo ./build/release/skywalk-probe                  # preflight AS ROOT: says what\n"
           "                                                        # privilege alone changes, and\n"
           "                                                        # reads the fd count the gate\n"
           "                                                        # needs, before anything stops\n"
           "    sudo ./build/release/skywalk-probe --freeze         # gate F0 itself\n"
           "  Read the preflight before the freeze run: if the \"hci\" UUID is missing there, the\n"
           "  freeze run cannot open it either, and it will spend its 20 s taking Bluetooth down\n"
           "  for nothing.\n"
           "\n"
           "WHAT --FREEZE DOES TO THIS MACHINE\n"
           "  It stops the system's Bluetooth for the length of the run, bounded by alarm(%d).\n"
           "  Audio drops, the headphone disconnects, and the replacement bluetoothd is SIGSTOPped\n"
           "  and then SIGCONT'd by this process. Nothing is booted out and no file is written;\n"
           "  launchd relaunches the daemon exactly as it does after a crash.\n"
           "  This binary carries no entitlements of any kind, which is the point of the gate —\n"
           "  confirm it yourself with:\n"
           "    codesign -d --entitlements - build/release/skywalk-probe\n"
           "\n"
           "IF THIS PROCESS DIES MID-RUN\n"
           "  The handlers and atexit SIGCONT the stopped daemon. If you killed -9 the probe, or\n"
           "  it never got that far, do this by hand (the pid is printed by the [6] lines):\n"
           "    pgrep -x bluetoothd\n"
           "    ps -o pid=,state=,user= -p <each pid>          # the frozen one shows state T\n"
           "    sudo kill -CONT <pid whose state is T>         # unfreeze the stopped replacement\n"
           "    sudo launchctl kickstart -k %s\n"
           "    system_profiler SPBluetoothDataType | grep -A6 'Controller:'\n",
           argv0, FREEZE_ALARM_SECONDS, kBluetoothLabel);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        int freeze = 0, live_only = 0;
        for (int i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--freeze") == 0) freeze = 1;
            else if (strcmp(argv[i], "--live-only") == 0) live_only = 1;
            else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
                usage(argv[0]);
                return 0;
            } else {
                fprintf(stderr, "unknown argument: %s\n", argv[i]);
                usage(argv[0]);
                return 2;
            }
        }
        if (freeze && live_only) {
            fprintf(stderr, "--freeze and --live-only are mutually exclusive\n");
            return 2;
        }

        printf("skywalk-probe — spec 009 T0' (gate F0): open a Skywalk HCI channel, swap one HCI command\n");
        NSOperatingSystemVersion v = [[NSProcessInfo processInfo] operatingSystemVersion];
        printf("euid=%u (%s)  pid=%d  macOS %ld.%ld.%ld  (the numbers below are this version's interface)\n",
               (unsigned)geteuid(), geteuid() == 0 ? "root" : "não-root", (int)getpid(),
               (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion);

        // The refusal comes first, before any discovery and long before any signal: an unprivileged
        // --freeze run must not be able to touch a process.
        if (freeze && geteuid() != 0) {
            fprintf(stderr,
                    "\nREFUSING --freeze: euid=%u, this needs root, and no process has been touched\n"
                    "and no channel has been opened. Nothing below this line was executed.\n"
                    "  read-only look instead:  ./build/release/skywalk-probe\n"
                    "  the gate itself:         sudo ./build/release/skywalk-probe --freeze\n",
                    (unsigned)geteuid());
            return 2;
        }

        g_t_start = now_s();
        discover();
        report_bluetoothd_state(freeze ? "before the freeze" : "as seen now");

        if (!freeze) {
            printf("\n[3] non-invasive channel attempt (the daemon is still holding the channel)\n");
            try_open_live("hci");
            try_open_live("acl");
            printf("\nREADOUT\n"
                   "  This run was %s and it did NOT freeze anything, so it cannot answer\n"
                   "  gate F0: an os_channel_create() refusal here is consistent with 'the holder\n"
                   "  is bluetoothd' and with 'no entitlement, no channel' — the two are told apart\n"
                   "  only by the --freeze run as root.\n",
                   geteuid() == 0 ? "as root" : "unprivileged");
            if (g_live_ebusy) {
                printf("  The lead this run did produce: the refusal came back EBUSY (resource busy),\n"
                       "  not EPERM/EACCES. Something holds those channels rather than declining us\n"
                       "  on privilege — INFERIDO from that errno alone, and exactly what --freeze\n"
                       "  is there to confirm or break.\n");
            }
            printf("  Anything the preflight could not see as uid %u is marked INVISIBLE above;\n"
                   "  that is absent observation, not an absent channel.\n", (unsigned)geteuid());
            return 0;
        }

        // ---- the gate, root only from here on --------------------------------
        printf("\n[4] freeze mode\n  alarm(%d): nothing in this path may run longer than that\n",
               FREEZE_ALARM_SECONDS);
        alarm(FREEZE_ALARM_SECONDS);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_handler = on_signal;      // no SA_RESTART: kevent must come back with EINTR
        sigemptyset(&sa.sa_mask);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGHUP, &sa, NULL);
        sigaction(SIGALRM, &sa, NULL);
        atexit(at_restore);

        pid_t pids[8];
        int perm = 0;
        int n = bluetoothd_pids(pids, 8, &perm);
        pid_t origPid = (n > 0) ? pids[0] : bluetoothd_pid_by_pgrep();
        printf("  current holder pid=%d\n", (int)origPid);

        printf("  [live] trying a channel while the holder is still alive (expected to fail)\n");
        try_open_live("hci");

        if (origPid > 1) {
            printf("\n[5] kill -TERM %d, then wait for it to leave (<= %d ms)\n",
                   (int)origPid, TERM_WAIT_MS);
            errno = 0;
            g_t_term = now_s();
            if (kill(origPid, SIGTERM) != 0) print_errno("  kill(SIGTERM)");
            bool died = false;
            double t0 = now_s();
            while ((now_s() - t0) * 1000.0 < (double)TERM_WAIT_MS) {
                if (kill(origPid, 0) != 0) { died = true; break; }
                usleep(25 * 1000);
            }
            printf("  original pid %d %s after %.0f ms\n", (int)origPid,
                   died ? "is gone" : "STILL ALIVE", (now_s() - t0) * 1000.0);
            if (!died) {
                printf("  ABORT: the holder never left, so opening now would test nothing.\n");
                restore_bluetoothd("holder still alive");
                return 1;
            }
        } else {
            printf("\n[5] no bluetoothd was running; nothing to TERM\n");
        }
        if (g_stop_requested) {
            printf("  interrupted before the freeze; restoring and leaving\n");
            restore_bluetoothd("interrupted");
            return 1;
        }

        printf("\n[6] find launchd's replacement and SIGSTOP it immediately\n");
        pid_t replPid = wait_for_replacement(origPid);
        if (replPid <= 1) {
            printf("  no replacement process appeared within %d ms — aborting without opening.\n",
                   REPLACEMENT_WAIT_MS);
            restore_bluetoothd("no replacement");
            return 1;
        }
        if (g_stop_requested) {
            restore_bluetoothd("interrupted");
            return 1;
        }

        if (!guard_replacement_stopped(replPid)) {
            printf("  VERDICT: NOT TESTED — the guard is the point of the gate; opening a channel\n"
                   "  against a daemon that was not provably suspended would prove nothing.\n");
            restore_bluetoothd("guard failed");
            return 1;
        }

        bool verdict = false;
        chan_t chans[3];
        int nchans = 0;
        chan_t *hci_c = NULL;
        printf("\n[7] os_channel_create, with the replacement suspended\n");
        if (!iface_for("hci"))
            printf("  no \"hci\" UUID was discovered in step [1], so there is nothing to open.\n"
                   "  That is a discovery failure, not a refusal — see the notes in [1].\n");

        // Hold every skywalk channel the way the interface's own client does — hci, acl and sco open
        // and kept, each with its own rings — because destroying acl straight after opening (what the
        // previous run did) is a difference we could not otherwise rule out. The geometry printed
        // here is also an independent check: this machine's log shows the same client reading 512 for
        // "hci", 4096 for "acl" and 1024 for "sco", so matching numbers mean we are looking at the
        // same three objects rather than three placeholders.
        static const char *kHold[] = { "hci", "acl", "sco" };
        for (int i = 0; i < 3; i++) {
            iface_t *ifc = iface_for(kHold[i]);
            if (!ifc) { printf("  \"%s\": no UUID discovered, so not attempted\n", kHold[i]); continue; }
            errno = 0;
            channel_t ch = os_channel_create(ifc->uuid, NULL);
            if (ch == NULL) {
                printf("  \"%s\" uuid=%s -> NULL\n", kHold[i], ifc->uuid_str);
                print_errno("  os_channel_create");
                continue;
            }
            printf("  \"%s\" uuid=%s -> channel %p\n", kHold[i], ifc->uuid_str, (void *)ch);
            chan_init(&chans[nchans], kHold[i], ch);
            if (strcmp(kHold[i], "hci") == 0) hci_c = &chans[nchans];
            else { dump_geometry(ch); chan_prepare(&chans[nchans], false); }
            nchans++;   // hci prepares itself verbosely inside hci_exchange
        }
        if (hci_c != NULL && hci_c->ch != NULL) {
            dump_geometry(hci_c->ch);
            // others = every non-hci channel index, packed at the front
            chan_t others[2];
            int nothers = 0;
            for (int i = 0; i < nchans; i++)
                if (&chans[i] != hci_c && chans[i].ch != NULL) others[nothers++] = chans[i];
            verdict = hci_exchange(hci_c, others, nothers);
            for (int i = 0; i < nchans; i++) {
                chan_close(&chans[i]);
                if (chans[i].ch != NULL) {
                    os_channel_destroy(chans[i].ch);
                    printf("  os_channel_destroy(\"%s\") done\n", chans[i].label);
                }
            }
        }

        restore_bluetoothd("end of freeze path");
        printf("\n[12] recovery verification\n");
        bool recovered = verify_recovery();
        // Measured from the SIGTERM, which is what the acceptance criterion times; if nothing was
        // running to TERM, fall back to the start of this run and say so.
        double t0freeze = (g_t_term > 0.0) ? g_t_term : g_t_start;
        printf("  freeze window (SIGTERM -> restore): %.0f ms   criterion: <= %d s\n",
               (now_s() - t0freeze) * 1000.0, FREEZE_ALARM_SECONDS);
        if (g_t_term <= 0.0) printf("  (no daemon was TERM'd here, so that window is the whole run)\n");

        printf("\nVERDICT\n");
        if (verdict && recovered) {
            printf("  GATE F0: VERIFICADO — our own root process, with no private entitlement,\n"
                   "  opened the Skywalk \"hci\" channel and received Command_Complete for\n"
                   "  HCI_Read_Local_Version_Information (opcode 0x1001) on it, and the system\n"
                   "  came back inside the budget.\n");
        } else if (verdict && !recovered) {
            printf("  GATE F0: the exchange WORKED but recovery did not verify. That is the\n"
                   "  dangerous half: run the commands in [12] by hand before anything else.\n");
        } else if (hci_c != NULL && hci_c->ch != NULL) {
            printf("  GATE F0: UNCONFIRMED — the channel OPENED (os_channel_create returned %p)\n"
                   "  but no Command_Complete for opcode 0x%04x came back. Opening is proven;\n"
                   "  the exchange is not, and the slot-layout assumptions above are the first\n"
                   "  suspects because every raw value they came from is printed in [10]/[11].\n",
                   (void *)hci_c->ch, HCI_OPCODE_READ_LOCAL_VERSION);
        } else {
            printf("  GATE F0: DENIED — no channel could be opened while the replacement daemon\n"
                   "  sat suspended (see the errno in [7]). The blocker is privilege or the kext,\n"
                   "  not a race for the slot.\n");
        }
        fflush(stdout);
        return (verdict && recovered) ? 0 : 1;
    }
}
