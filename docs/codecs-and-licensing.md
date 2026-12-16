# Codecs, Patents, and Licensing Notes

This document summarizes the codec scope, patent boundaries, and library
licensing considerations for this public fork (`GPL-3.0-only`). It is a technical
engineering note, **not legal advice**.

Further feature work beyond this baseline (direct-HCI experiments and private
codec implementations) is kept private for personal use only. Anyone building on
or forking this repository should review the constraints below before adding or
distributing additional codecs.

---

## 1. Codec Status in This Repository

| Codec | Status here | Notes for contributors |
|---|---|---|
| **LDAC** (`0x0000012d / 0x00aa`) | **Built-in** | Uses `third_party/libldac` (`Apache-2.0`), statically linked into `BTBridge.app`. |
| **aptX classic** (`0x0000004f / 0x0001`) | **Optional local flavor** (`make aptx-app`) | Builds `build/release/BTBridge-aptx.app` dynamically linked against Homebrew `libavcodec` (`aptx`). Not installed by `make install` and not intended for binary redistribution. |
| **aptX HD** (`0x000000d7 / 0x0024`) | **Not implemented** | FFmpeg provides an `aptx_hd` encoder, and `avdtp.h` defines its vendor/codec IDs, but it is out of scope here: it was not tested on target hardware, requires a larger AVDTP codec config buffer (`A2DP_CODEC_MAX_CONFIG` in `src/codec/a2dp_codec.h` is currently `2`), and shares the same FFmpeg binary-distribution constraints below. |
| **aptX Low Latency (legacy A2DP)** | **Not implemented** | Separate from aptX Adaptive's low-latency mode. FFmpeg's `libavcodec` does not ship a legacy aptX LL encoder, so supporting it would require writing or importing a custom encoder plus sink validation. |
| **aptX Adaptive (all variants)** | **Not in public repo** | Requires proprietary tables or independent clean-room reconstruction and cannot be backed by Homebrew FFmpeg (`libavcodec` has no aptX Adaptive encoder). Intentionally excluded from the public fork due to patent exposure. |
| **SBC / AAC** | **Not implemented** | macOS already handles AAC/SBC natively via `bluetoothd`. |

---

## 2. Copyright Licenses vs. Patents

Open-source copyright compatibility does **not** grant patent rights.

### Copyright & Binary Distribution (`GPL-3.0-only` + FFmpeg)

- **Default build (`BTBridge.app`):** links only `third_party/libldac` (`Apache-2.0`,
  compatible with `GPL-3.0-only`). `make test` enforces via `scripts/check-app-links.sh`
  that `BTBridge.app` does not link `libavcodec` or `libavutil`.
- **Optional aptX build (`make aptx-app` → `BTBridge-aptx.app`):** dynamically links
  `libavcodec` and `libavutil` from Homebrew FFmpeg at `/opt/homebrew/...`.
  - **Local personal builds:** do not distribute binaries, so there is no redistribution
    obligation.
  - **Distributing compiled binaries (e.g., DMG/zip releases):** Homebrew's `ffmpeg`
    formula is commonly built with `--enable-gpl --enable-version3` (check `ffmpeg -version`
    on the build host). Any binary distribution linking or bundling FFmpeg must comply
    with all applicable GPL/LGPL obligations (matching source availability, license notices,
    relinking rules if statically linked, and library bundling via `@executable_path`),
    which is why `BTBridge-aptx.app` is treated as local-build only.

### Patents (Qualcomm / Sony)

- **Qualcomm aptX family (`aptX`, `aptX HD`, `aptX Low Latency`, `aptX Adaptive`):**
  these codecs are covered by patents held by Qualcomm. Even a clean-room or
  permissively licensed (`MIT`/`BSD`) reimplementation does **not** eliminate patent
  risk when redistributing code or binaries.
  - Using Homebrew FFmpeg's pre-existing `aptx` (and, if someone adds it locally,
    `aptx_hd`) keeps custom DSP and reconstructed tables out of this repository,
    reducing exposure compared to implementing newer proprietary codecs here, though
    redistribution risk is never zero.
  - Because `aptX Adaptive` lacks a public FFmpeg encoder and would require shipping
    reconstructed tables/DSP, this fork does not accept or publish it.
- **Sony LDAC:** `libldac` carries the AOSP `Apache-2.0` NOTICE stating that
  commercial products using LDAC require Sony certification.

---

## 3. Technical Notes If You Add `aptX HD` Locally Yourself

If you want to experiment with **aptX HD** in your own local fork and have an aptX HD
headphone to verify against:

1. Check `ffmpeg -hide_banner -encoders | grep aptx` (`aptx_hd` is present in modern
   Homebrew FFmpeg builds alongside `aptx`).
2. Raise `A2DP_CODEC_MAX_CONFIG` in `src/codec/a2dp_codec.h` (currently `2`) — and
   separate minimum read capability length vs. written config length in `a2dp_codec_vtable`
   so `LDAC` (2 B) and `aptX` classic (1 B) keep their expected config sizes while `aptX HD`
   uses its full capability element.
3. Verify the exact on-air RTP/media framing (`H_rtp` = 0 vs 12 bytes) against a real
   aptX HD sink (`btbridge` disables the 12-byte RTP header by default for aptX classic
   via `APTX_RTP_HEADER_BYTES = 0`, which must not be assumed unchanged for `aptX HD`).
