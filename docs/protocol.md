# bluetoothd classic XPC protocol (as used by BTBridge)

Private and undocumented. Recovered from Lucid's `LPCClassicSession` (MonitorEngine)
and verified against `bluetoothd` on macOS 15.8, Intel (MacBookPro16,3, BCM4377).
Any macOS update can change it.

## Connection

Mach service `com.apple.server.bluetooth.classic.xpc`. Every message is a dictionary
`{ kCBMsgId: int64, kCBMsgArgs: dictionary }`. Unsigned, unentitled x86_64 clients are
accepted; Bluetooth TCC permission is requested for the client app.

## Messages we send

| Id | Name (bluetoothd log) | Args |
|----|------|------|
| 1  | CBClassicMsgIdCheckIn | `kCBMsgArgName`, `kCBMsgArgType` = 3, `kCBMsgArgVersion` = 20161219, `kCBMsgArgOptions` = {} |
| 10 | CBClassicMsgIdPairingAgentRegistered | {} |
| 12 | CBClassicMsgIdPairingAgentRetrievePairedDevices | none (with reply) |
| 29 | CBClassicMsgIdOpenL2CAPChannel | `kCBMsgArgDeviceUUID`, `kCBMsgArgPSM`, `kCBMsgArgOptions` = {} |
| 30 | CBClassicMsgIdCloseL2CAPChannel | `kCBMsgArgDeviceUUID`, `kCBMsgArgPSM` |
| 44 | CBMsgIdRetrievePeerWithAddress | `kCBMsgArgAddressString` = "aa:bb:cc:dd:ee:ff" (colons only), with reply |
| 45 | CBMsgIdConnectPeer | `kCBMsgArgDeviceUUID`, options `kCBConnectOptionConnectionOptionResetDisconnectionHistory` = 1 |
| 46 | CBMsgIdCancelPeerConnection | `kCBMsgArgDeviceUUID`, options `kCBCancelConnectOptionForce` = 1 |

The reply to 44 is `{ kCBMsgArgDevices: { kCBMsgArgDeviceUUID, kCBMsgArgPairingState
(1 = paired), kCBMsgArgInternalState (2 = connected), … } }`. bluetoothd creates a
record for any address asked about, so the pairing state must be checked.

Without `ResetDisconnectionHistory`, a connect shortly after a forced disconnect is
refused (event 55, result 3).

## Events we handle

| Id | Meaning | Args |
|----|---------|------|
| 6  | state | `kCBMsgArgState` (5 = powered on) |
| 27 | channel opened | `kCBMsgArgResult` (0 = ok), `kCBMsgArgPSM`, `kCBMsgArgCID`, `kCBMsgArgOutMTU`, `kCBMsgArgSocket` (fd), `kCBMsgArgDeviceUUID` |
| 28 | channel closed | `kCBMsgArgPSM`, `kCBMsgArgDeviceUUID`, `kCBMsgArgResult` |
| 55 | peer connected | `kCBMsgArgDeviceUUID`, `kCBMsgArgResult` |
| 57 | peer disconnected | `kCBMsgArgDeviceUUID`, `kCBMsgArgResult` |

Events arrive for every device a session has seen, so they must be filtered by
`kCBMsgArgDeviceUUID`. An XPC error event means bluetoothd went away; the session and
all its channels are dead.

Channel-open results seen: 0 = ok; 1804 = no ACL to the device yet; 454 = refused, and
transient (see "What 454 is" below).

## What 454 is

VERIFICADO (bluetoothd's own log, macOS 26 / BCM_4378, 2026-12-10, while one of our sessions was
active on the same device): bluetoothd tried to connect on its own and got the same result we
do.

    19:28:47.632  Stack.AVDTP  AVDTP_Connect(addr=...)
    19:28:48.139  Stack.AVDTP  AVDTP_CONNECT_CFM(..., result= STATUS 454)
    19:28:48.139  Stack.AVDTP  AVDTP did not find a2dp handle from CID with result STATUS 454
    19:28:53.049  Stack.AVDTP  No signal (status=65535)
    19:40:06.596  Stack.AVDTP  AVDTP_CONNECT_CFM(..., result= STATUS ...)
    19:40:14.996  Stack.AVDTP  AVDTP_CONNECT_CFM(..., result=OI_OK)

The 19:40:06 line is a second 454 (its result value is elided in the capture); 19:40:14 is about
8 s later.

So 454 is **not** "PSM 25 already owned by macOS's A2DP", the reading this file carried until
2026-12-10: bluetoothd, which owns macOS's A2DP, was refused as well, and the same stack got
through about 8 s later. It is not a permanent reservation either.

INFERIDO: 454 is the **peer** refusing the L2CAP connection on PSM 25 now, and possibly
accepting it later. Premise: our open (event 27's `kCBMsgArgResult`) and bluetoothd's own AVDTP
connect report the same code for the same PSM, and the log shows no local reservation behind
it. Refute it on the air: capture the L2CAP connection response for a 454 - a peer-side refusal
confirms the reading, a 454 synthesized by bluetoothd for its own bookkeeping would refute it.

Consequence, VERIFICADO: macOS contends for the device during our runs - bluetoothd issues its
own `AVDTP_Connect` in the middle of our stream and takes a 454. That is interference the
bridged socket gives us no control over.

Consequence, INFERIDO and not measured: what that contention costs on the media path. What the
same window does support is the policy - a bounded retry window stays right, and 454 is not a
structural dead end.

## Sockets

The fd from event 27 is an `AF_UNIX` `SOCK_STREAM` socket that bluetoothd bridges to the
L2CAP channel (`packetBased:0`). bluetoothd re-cuts the byte stream into L2CAP SDUs as
it reads, so message boundaries are not preserved:

- AVDTP signaling has no length field; messages are split by grammar (`avdtp.c`).
- Media packets must not be written back to back (they can be merged); BTBridge paces
  them on its own clock.

Ignored for classic channels: `kCBL2CAPChannelPriority`,
`kCBManagerRequiresPacketBasedLEL2CAPInterface`, `kCBOptionServicesKey`,
`kCBMsgArgServiceMask` (macOS 15.8).

## Taking over A2DP

macOS's A2DP service reconnects ~0.5 s after the ACL comes up and owns PSM 25. On
macOS 15 there is no way to connect without it (Lucid's `kCBOptionServicesKey = [0x1000]`
is a macOS 26 feature). BTBridge therefore:

1. force-disconnects the device (46) and waits for event 57,
2. connects it (45),
3. sends an open for PSM 25 every ~15 ms. Each fails with 1804 until the ACL exists; the
   first one after that gets the AVDTP signaling channel before macOS does.

The media transport is a second PSM 25 channel, opened from a separate session after
AVDTP OPEN. Handing back = force-disconnect + connect, after which macOS restores
A2DP/HFP/AVRCP itself; `IOBluetoothDevice -openConnection` is the fallback.
