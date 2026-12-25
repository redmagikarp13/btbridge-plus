# BTBridge+

> **Status: migrated to [Blue Bloom](https://github.com/bluebloom-app/bluebloom)**
>
> Active development of this fork has stopped. For daily use on macOS, I moved to
> **[Blue Bloom](https://github.com/bluebloom-app/bluebloom)** (MIT), which supports
> LDAC (44.1–96 kHz), LHDC V5, aptX HD, aptX, AAC and SBC XQ out of the box, along with
> AVRCP volume/media controls, HFP battery reporting, Wi-Fi/AWDL coexistence, ACL link
> priority warmup, and declarative `.bbplugin` headset controls. This repository remains
> available as-is for reference.

Enhanced fork of **[BTBridge](https://github.com/br0kenpixel/mac-ldac-btbridge)** — stream your
Mac's audio to Bluetooth headphones over **[LDAC](https://en.wikipedia.org/wiki/LDAC_(codec))** (plus
opt-in **aptX classic** via FFmpeg), with bidirectional **AVRCP** absolute volume/mute sync,
five-step **LDAC Adaptive Bitrate (Auto)**, and an opt-in **Experimental (798 kbps)** mode. No
kernel extension, no driver, System Integrity Protection stays on.

Upstream was tested on an Intel MacBook Pro (`MacBookPro16,3`, macOS 15.8) with Sony WH-1000XM6.
This fork has additionally been tested on Apple Silicon (M1) with Xtra Pro headphones (`48 kHz`).
It relies on private, undocumented macOS interfaces; see [Caveats](#caveats).

> ⚠️ AI Disclosure
> 
> This project was made entirely with Claude Opus 5.5 with pretty much zero manual
> inspection for my own personal use. I do not guarantee that it will work on your
> Mac or with your headphones, nor will I give you any kind of support. Take everything
> as-is.

## LDAC vs. AAC on macOS

LDAC is Sony's high-bitrate Bluetooth codec, open-sourced as part of Android (AOSP)
since Android 8. macOS doesn't support it: with non-Apple headphones it streams AAC
(or SBC as a fallback), using Apple's own AAC encoder.

|                      | macOS AAC                                                               | LDAC via BTBridge                                              |
| -------------------- | ----------------------------------------------------------------------- | -------------------------------------------------------------- |
| Bitrate              | around 256 kbps                                                         | 330, 660 or 990 kbps                                           |
| Sample rate          | 44.1 or 48 kHz; headphones not on Apple's 48 kHz allowlist get 44.1 kHz | 44.1, 48, 88.2 or 96 kHz                                       |
| Lossless             | no                                                                      | no, not even at 990 kbps                                       |
| Connection stability | very robust; macOS gives its own audio stream radio and Wi-Fi priority  | 990 kbps can drop out; BTBridge's stream gets no such priority |
| macOS integration    | normal output device, volume keys, microphone                           | AVRCP volume/mute sync; no microphone/calls while streaming    |

In practice, Apple's AAC encoder is very good and close to transparent for most
listeners and material. LDAC at 990 kbps carries roughly four times the data, and the
difference is real but subtle: you're most likely to hear it with well-recorded music,
good headphones and a quiet room. At 660 kbps the two are broadly comparable, and
330 kbps is generally considered worse than good AAC, so use it only when stability
matters more than quality.

## How it works

macOS has no LDAC encoder, so BTBridge doesn't change macOS's Bluetooth audio; it takes
the audio stream over and runs it itself:

1. **Capture.** A Core Audio process tap (macOS 14.2+) captures everything the Mac
   plays and mutes it locally.
2. **Take over the headphones.** Through `bluetoothd`'s private classic-Bluetooth XPC
   service, BTBridge briefly disconnects the headphones, reconnects them, and opens the
   A2DP signaling channel (L2CAP PSM 25) about half a second before macOS's own A2DP
   service would. The link and the other profiles stay with macOS.
3. **Negotiate LDAC.** BTBridge speaks AVDTP itself: discovers the headphones' endpoints,
   configures their LDAC endpoint, opens the media channel and starts the stream.
4. **Encode and send.** Captured audio is encoded with libldac (AOSP) and sent as RTP
   packets, paced evenly in real time.

Stopping hands the headphones back: they reconnect normally and reappear as a macOS
audio device. While BTBridge streams they don't appear as an output; the Mac's speakers
are the (muted) default output that apps play into.

The private protocol details are in [docs/protocol.md](docs/protocol.md).

## Requirements

- macOS 14.2 or later (tested on 15.8, Intel)
- Headphones with LDAC (e.g. Sony WH/WF-1000X series)
- Xcode Command Line Tools (`xcode-select --install`)

## Build

```sh
git clone --recurse-submodules https://github.com/redmagikarp13/btbridge-plus.git
cd btbridge-plus
./scripts/make-signing-cert.sh   # optional, see below
make                             # build/release/BTBridge.app (display name: BTBridge+)
make install                     # optional: copy to /Applications
```

macOS ties the "System Audio Recording" permission to the app's code signature. An
ad-hoc signature changes on every build, so macOS would ask again after each rebuild.
`scripts/make-signing-cert.sh` creates a self-signed certificate in your login keychain
that the Makefile then uses, so the permission sticks.

Release builds (the default) are compiled with `-O3` and LTO, carry no debug info, and
are stripped; source paths are recorded relative to the repo, so binaries don't contain
the builder's file paths. `make CONFIG=debug` builds an unoptimised build with a dSYM in
`build/debug/`.

Other targets: `make tools`, `make test`, `make test-asan`, `make clean`.

`make test` builds `BTBridge.app` and runs `scripts/check-app-links.sh` on it, so the claim below is
a check and not a comment: the default binary must link neither `libavcodec` nor `libavutil`, and an
aptX flavor bundle that exists in the same build directory must link both.

Optional aptX flavor: `make aptx-app` builds a separate `build/release/BTBridge-aptx.app`
("BTBridge+ (aptX)") that links the aptX (classic) encoder against FFmpeg's libavcodec, found via
`pkg-config` (`brew install pkg-config ffmpeg`). The default `make` needs only the Xcode Command
Line Tools and never links libavcodec; `make install` still installs only the default build, and
the aptX flavor needs that Homebrew FFmpeg present at runtime, so it is for building locally,
not for distributing. Both bundles keep `CFBundleIdentifier` `local.btbridge` so macOS preserves
your System Audio Recording permission.

## Use

1. Open BTBridge. A headphones icon appears in the menu bar. On first launch, allow
   Bluetooth access and System Audio Recording.
2. Choose **Headphones**, **LDAC Quality** and **Sample Rate**.
3. Click **Start LDAC**. The headphones drop out for 3–5 seconds and come back on LDAC.
4. Click **Stop** (or quit) to hand them back to macOS.

| Quality                  | Bitrate            |                                                            |
| ------------------------ | ------------------ | ---------------------------------------------------------- |
| High                     | 990 kbps           | best official quality, may saturate `classic.xpc`          |
| Standard                 | 660 kbps           | stable default balance                                     |
| Connection-first         | 330 kbps           | most robust                                                |
| Adaptive (Auto)          | 330–990 kbps       | 5-step ABR (990/660/492/396/330), soft-caps below 990      |
| Experimental (798 kbps)  | ~798 kbps (48 kHz) | opt-in 2-frame non-standard mode (545 B RTP, `187.5 pkt/s`) |

96 kHz only helps with genuinely high-resolution sources and is best paired with High.
While streaming, the Mac's speakers run at the chosen rate; they're restored afterwards.

## Caveats

- **Private APIs.** The `bluetoothd` interface is undocumented and was reverse-engineered;
  any macOS update can break it.
- **No mic or calls while streaming.** macOS doesn't see the headphones as an audio
  device during streaming. Volume keys (`F10`/`F11`/`F12`) and mute sync over AVRCP
  Absolute Volume when the headset supports `EVENT_VOLUME_CHANGED` (`0x0d`).
- **990 kbps can glitch.** BTBridge+'s channel doesn't get the radio and Wi-Fi coexistence
  priority macOS gives its own A2DP stream. Use **Standard (660 kbps)**, **Adaptive (Auto)**,
  or **Connection-first (330 kbps)** if you hear dropouts.
- **Experimental (798 kbps)** bypasses libldac's fixed 2-DH5 EQMID table to emit 266 B × 2
  frames (545 B RTP) using the same 12-subband preset as 660 kbps. Verified at 48 kHz on a
  single headset; compatibility with other receivers and 96 kHz is untested.
- **Default bundle is LDAC-only.** `BTBridge.app` has no SBC/AAC/aptX fallback; aptX classic requires the separate local `make aptx-app` build (`BTBridge-aptx.app`). See [docs/codecs-and-licensing.md](docs/codecs-and-licensing.md) for aptX HD, aptX Adaptive, and patent/licensing boundaries.

## Troubleshooting

- **Headphones stuck without audio** (e.g. after a crash): relaunch BTBridge. It restores
  them and the speakers' sample rate on launch. Otherwise reconnect them from the
  Bluetooth menu, or `make tools && build/release/reconnect <address>`.
- **No sound but "Streaming"**: check System Settings → Privacy & Security → Screen &
  System Audio Recording → System Audio Recording Only → BTBridge is on.

## Layout

```
app/              menu bar app (AppDelegate, Info.plist)
src/bluetooth/    bluetoothd XPC client, AVDTP signaling, A2DP stream setup
src/audio/        system audio capture, Core Audio device helpers, PCM ring buffer
src/codec/        libldac wrapper + RTP packetizer
src/engine/       BridgeEngine: ties capture, Bluetooth and encoding together
tools/            caps (list codecs), tone (LDAC test tone), reconnect
tests/            AVDTP parser tests
docs/             protocol notes, codec & patent/licensing boundaries
third_party/      libldac (git submodule)
```

## License

BTBridge is free software, licensed under the GNU General Public License v3.0 only
(`GPL-3.0-only`); see [LICENSE](LICENSE). libldac, in `third_party/libldac`, keeps its
own Apache-2.0 license, which is compatible with GPLv3.

For details on FFmpeg (`make aptx-app`), aptX HD / aptX Adaptive exclusions, patent
boundaries, and why further codec/transport work beyond this public baseline is kept
private, see [docs/codecs-and-licensing.md](docs/codecs-and-licensing.md).

## Credits

- Original project: [BTBridge](https://github.com/br0kenpixel/mac-ldac-btbridge) by Fábián Varga (`GPL-3.0-only`).
- [libldac](https://android.googlesource.com/platform/external/libldac) from the Android
  Open Source Project (Apache-2.0); see its `LICENSE` and `NOTICE`.
- The take-over approach was learned from studying the Lucid app's macOS 26 design and
  adapted for macOS 15.

LDAC is a trademark of Sony Corporation. This project is not affiliated with Sony or
Apple. The libldac NOTICE states that products using LDAC require certification by
Sony.
