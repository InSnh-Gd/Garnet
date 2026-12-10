# Garnet

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/Garnet)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/Garnet?include_prereleases&label=Download)](https://github.com/InSnh-Gd/Garnet/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS 26 graphics, display, compute, audio, and video driver stack for AMD Radeon RX 9000 series (RDNA 4) GPUs on bare-metal x86_64 OpenCore machines. It works without `WhateverGreen.kext` or external display plug-ins, loads through BootKC under Full SIP (`0x00000000`) or unlocked SIP, and keeps AuxKC (`SIP 0x0003`) as a fallback.

## Features

| Area | Capabilities |
| --- | --- |
| Graphics and compute | Metal 2, 3, and 4 with hardware ray tracing and WMMA; native Vulkan 1.4; OpenGL 4.1 on Metal (with optional Zink OpenGL 4.6 and OpenCL 3.0); MetalFX upscaling (FSR 3.1.6) and optional frame generation (AFMF and WMMA); per-session user-mode queues and Full-BAR VRAM residency. |
| Display and audio | Native DisplayPort and HDMI output up to 4K@160Hz, 10-bit SDR and native DisplayPort HDR10, scaled HiDPI, hardware cursor, System Settings and Control Center DDC/CI brightness control, and DisplayPort/HDMI audio. |
| Hardware video | VCN 5.0 and JPEG 5.0 hardware decode (H.264, 10-bit HEVC, AV1, VP9, JPEG) and encode (H.264, HEVC with B-frames, AV1) across AppleGVA, VideoToolbox, and system MediaExtension. |
| Kernel, install, and recovery | Full SIP BootKC loading from OpenCore EFI without touching `/Library/Extensions`, AuxKC compatibility mode, `Garnet.app` installer and `garnetctl` CLI, per-app Metal denylist and profiles, 2-failure boot watchdog, and OpenCore Picker recovery. |

## Supported GPUs

| Graphics card | PCI ID | Silicon | Status |
| --- | --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Navi 44 | Verified (BootKC and AuxKC) |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Navi 44 | Supported |
| Radeon RX 9070 XT (16 GB, rev `0xC0`) | `1002:7550` | Navi 48 | Supported |
| Radeon RX 9070 GRE (12 GB, rev `0xC2`) | `1002:7550` | Navi 48 | Supported |
| Radeon RX 9060 (8 GB, rev `0xC7`) | `1002:7590` | Navi 44 | Experimental (unverified) |
| Radeon RX 9070 (16 GB, rev `0xC3`) | `1002:7550` | Navi 48 | Experimental (unverified) |
| Radeon AI PRO R9700 / R9700S (32 GB, rev `0xC0`/`0xC1`) | `1002:7551` | Navi 48 | Experimental (unverified) |
| Radeon AI PRO R9600D kicker (rev `0xC8`) | `1002:7551` | Navi 48 kicker | Blocked |

Release DMGs bundle both Navi 44 and Navi 48 firmware and select the matching set at boot. Unverified Navi 48 cards require enabling experimental Navi 48 support in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`.

## Bench measurements (RX 9060 XT 16 GB)

Measured on a single Radeon RX 9060 XT 16 GB running macOS 26.x with Full-BAR enabled (`v0.2.5` release build; full microbenchmark ledger in [CHANGES.md](CHANGES.md)). Other RDNA 4 cards scale with CU count, memory bandwidth, and clock targets.

| Workload | Result |
| --- | --- |
| 4K@160Hz HDR10 desktop (`3008x1692@160Hz`, 15 s) | `159.9 FPS` (`p50 = 6.25 ms`, `p99 = 6.77 ms`) |
| Metal 4 WMMA GEMM | BF16 `58.06 TFLOPS`, FP16 `57.20 TFLOPS`, INT8 `106.61 TOPS`, UINT8 `105.22 TOPS` |
| VCN 5.0 4K10 HEVC hardware decode | 1 stream `383.7 fps`, 2 streams `212-214 fps` each, 8 concurrent streams `58-60 fps` each |
| VCN 5.0 1080p hardware encode | H.264 `70.1 fps`, HEVC `312.4 fps` |
| Full-BAR Shared VRAM matmul (`20x 2048^3`) | `5.00x` faster than GTT (`47.25 ms` vs `236.07 ms`) |
| Idle power with MES user-mode queues | Settles to `31 MHz`, `2%` busy, `26-27 W` |

## Known limits

* RX 9060 (`rev 0xC7`), RX 9070 (`rev 0xC3`), and Radeon AI PRO R9700 / R9700S (`1002:7551`) have not been tested on physical hardware yet; R9600D (`rev 0xC8`) is blocked.
* Single-display DisplayPort HDR10 and HiDPI are verified up to 4K@160Hz on RX 9060 XT. Multi-monitor setups, FreeSync VRR monitors, DP MST hubs, 2:1 ODM displays, and HDMI 10-bit/HDR10 sinks still await multi-sink hardware testing; HDMI 2.1 FRL is disabled.
* GFXOFF (`garnet-gfxoff=1`), ACPI S3 (`garnet-s3=1`), and runtime PM (`garnet-runpm=1`) remain opt-in.
* Virtual machines, multi-RDNA 4 setups, and Apple Silicon GPU families are unsupported.

## Install

> [!WARNING]
> Disable Garnet with `garnet=0` or uninstall it before installing any macOS Software Update. System updates rebuild the kernel collection and can prevent booting until a matching Garnet release is ready.

BootKC (recommended) loads from `EFI/OC/Kexts/` and runs under Full SIP (`0x00000000`) or unlocked SIP without modifying `/Library/Extensions`; AuxKC (`SIP 0x0003`) installs into `/Library/Extensions` as a compatibility fallback.

### 1. Prepare BIOS and `Garnet.app`

Enable Above 4G Decoding and Re-Size BAR Support in BIOS, disable CSM, and set Primary Display to PCIe / PEG if an iGPU is enabled. Download the latest DMG from [GitHub Releases](https://github.com/InSnh-Gd/Garnet/releases), drag `Garnet.app` to `/Applications`, and clear quarantine:

```sh
xattr -dr com.apple.quarantine /Applications/Garnet.app
```

### 2. Configure OpenCore

Mount your EFI partition, open `Garnet.app` -> OpenCore Assistant, pick BootKC (recommended) or AuxKC, and click Configure OpenCore.... CLI equivalent:

```sh
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode bootkc \
  --config /Volumes/EFI/EFI/OC/config.plist
```

### 3. Install, reboot, and verify

On a Full SIP (`0x00000000`) host, unlock filesystem protection (`0x0002`) from `Garnet.app` and reboot first so `/Library/GPUBundles` can be written. Then install from `Garnet.app` -> Install / Uninstall (or via CLI), reboot, and verify:

```sh
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc
# After reboot:
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

Re-lock Full SIP (`0x00000000`) from `Garnet.app` afterward if you want Full SIP active. Full install instructions, iGPU coexistence notes, troubleshooting, OpenCore recovery, uninstall steps, and all 26 `garnetctl` subcommands live in [docs/INSTALL.md](docs/INSTALL.md).

## Architecture

```text
  Metal / OpenGL / Vulkan / OpenCL / Video / Audio apps
          │                  │                  │
          ▼                  ▼                  ▼
     GarnetMetal        Mesa RADV ICD     Display Audio HAL
  (Metal, GL, FX, VT)  (Vulkan, Zink, CL)       │
          │                  │                  │
          ▼                  ▼                  │
    GarnetAccel  ◄─────── User-kernel ABI       │
          │                                     │
          ▼                                     ▼
       Garnet  (GPU, DCN 4.01 display, VCN 5.0, HD Audio)
          ▲
          │  Full-BAR 64-bit PCI aperture helper (optional)
  GarnetPCIBarCompat
```

Full module ownership, `'GRNT'` ABI `2.1`, `garnet-*` boot arguments, and `GARNET_*` environment variables are documented in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Development

* [Building from source](BUILDING.md)
* [Contributing](CONTRIBUTING.md)
* [Engineering decisions](docs/decisions/README.md) and [Invariants](docs/INVARIANTS.md)
* [Changelog](CHANGES.md) and [Documentation index](docs/README.md)

## Related projects

* [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless)
* [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x)
* [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT; Garnet fork at [InSnh-Gd/mesa](https://github.com/InSnh-Gd/mesa))
* [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later; Garnet fork at [InSnh-Gd/metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan))

Full attributions live in [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md).

## License

Garnet is licensed under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnetxlate.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) pinned in [deps/deps.lock](deps/deps.lock); no LGPL source is stored in this repository. Copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0), [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0), and the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Release builds bundle AMD GPU microcode under `LICENSE.amdgpu`; no binary firmware is stored in this repository.

AMD, Apple, Khronos, and Mesa do not sponsor or endorse Garnet.
