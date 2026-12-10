# Garnet

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/Garnet)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/Garnet?include_prereleases&label=Download)](https://github.com/InSnh-Gd/Garnet/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS 26 graphics, display, compute, audio, and video driver stack for AMD Radeon RX 9000 series (RDNA 4) GPUs on bare-metal x86_64 OpenCore machines. It runs without `WhateverGreen.kext` or external display plug-ins. BootKC loads directly from `EFI/OC/Kexts/` under Full SIP (`0x00000000`) or unlocked SIP, and AuxKC (`SIP 0x0003`) remains available for compatibility.

## Features

* Display output over DCN 4.01 up to 4K@160Hz, with 10-bit SDR, native DisplayPort HDR10, CoreDisplay scaled HiDPI, double-buffered 128x128 hardware cursor, DDC/CI brightness in System Settings and Control Center, and DP/HDMI display audio (`GarnetHDAU` + CoreAudio HAL)
* Metal 2, 3, and 4 runtime (`GarnetMetal.bundle`) over Mesa RADV Darwin and `libgarnetxlate.dylib`, including GFX12 WMMA (`FP16`, `BF16`, `INT8`, `UINT8`), hardware ray tracing (RT-MLAS, curves, motion blur), Full-BAR VRAM residency, and per-session MES 12.1 user-mode queues
* Native RADV Vulkan 1.4 ICD (`libvulkan_radeon.dylib`) with Full-BAR Direct IOSurface presentation, OpenGL 4.1 on Metal (`AppleMetalOpenGLRenderer`), plus opt-in Zink OpenGL 4.6 (`src/garnet-gl`) and OpenCL 3.0 (`src/garnet-opencl`)
* MetalFX upscaling backed by AMD FidelityFX FSR 3.1.6 shaders, opt-in WMMA ML frame generation (`GARNET_MLFG_ENABLE=1`), an implicit Vulkan AFMF layer (`GARNET_AFMF=1`), and a public v1 plugin SDK (`sdk/`)
* VCN 5.0 and JPEG 5.0 hardware video decode (H.264, 8/10-bit HEVC, 8/10/12-bit AV1, 8/10-bit VP9, baseline JPEG) and encode (H.264, HEVC with B-frames, AV1) across AppleGVA, VideoToolbox, and the `GarnetVideoDecoder.appex` MediaExtension
* `Garnet.app` installer and `garnetctl` CLI (26 subcommands) for preflight checks, OpenCore configuration, filesystem SIP toggling, per-app profiles and denylist, Perfetto GPU trace capture, a 2-failure boot watchdog, and `GarnetRecover.efi` in OpenCore Picker

Normal installations need no `garnet-*` boot arguments. Every default-on component has an explicit `=0` kill-switch documented in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Supported GPUs

| Graphics card | PCI ID | Silicon | Status |
| --- | --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Verified on hardware (AuxKC and Full SIP BootKC) |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Supported (passes preflight automatically) |
| Radeon RX 9070 XT (16 GB, rev `0xC0`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported (passes preflight automatically) |
| Radeon RX 9070 GRE (12 GB, rev `0xC2`, 192-bit / 48 MiB MALL) | `1002:7550` | Navi 48 (`gfx1201`) | Supported (passes preflight automatically) |
| Radeon RX 9060 (8 GB, rev `0xC7`) | `1002:7590` | Navi 44 (`gfx1200`) | Experimental, unverified on hardware |
| Radeon RX 9070 (16 GB, rev `0xC3`) | `1002:7550` | Navi 48 (`gfx1201`) | Experimental, unverified on hardware |
| Radeon AI PRO R9700 / R9700S (32 GB, rev `0xC0`/`0xC1`) | `1002:7551` | Navi 48 (`gfx1201`) | Experimental, unverified on hardware |
| Radeon AI PRO R9600D kicker (rev `0xC8`) | `1002:7551` | Navi 48 kicker | Blocked by preflight |

Release DMGs bundle both Navi 44 and Navi 48 microcode and select the matching set at boot. Unverified Navi 48 SKUs require enabling experimental Navi 48 support in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`.

## Known limits

* RX 9060 (`rev 0xC7`), RX 9070 (`rev 0xC3`), and non-kicker Radeon AI PRO R9700 / R9700S (`1002:7551`) have not been tested on physical hardware yet; R9600D (`rev 0xC8`) is blocked.
* DisplayPort 10-bit/HDR10 and scaled HiDPI up to 4K@160Hz are verified on a single RX 9060 XT display. Multi-head topologies (1 to 4 displays, DP+HDMI hotplug, 2:1 ODM, DP 1.4/2.1 MST, and fault rollback) pass DML 2.1 + DCN 4.01 offline simulation, while physical multi-monitor rigs, FreeSync VRR monitors, DP MST hubs, 2:1 ODM displays, and primary HDMI 10-bit/HDR10 sinks still await multi-sink hardware testing. HDMI 2.1 FRL stays disabled until PHY training is implemented.
* `garnet-gfxoff=1` (GFXOFF), `garnet-s3=1`, and `garnet-runpm=1` remain opt-in.
* Virtual machines, multi-RDNA 4 setups, and Apple Silicon GPU families (`Apple1` through `Apple10`) are unsupported.

## Install

> [!WARNING]
> Disable Garnet with `garnet=0` or uninstall it before installing any macOS Software Update. System updates rebuild the kernel collection and can prevent booting until a matching Garnet release is available.

1. In BIOS, enable Above 4G Decoding and Re-Size BAR Support, disable CSM, and set Primary Display to PCIe / PEG if an iGPU is present.
2. Download the latest DMG from [GitHub Releases](https://github.com/InSnh-Gd/Garnet/releases), drag `Garnet.app` to `/Applications`, and run `xattr -dr com.apple.quarantine /Applications/Garnet.app`.
3. Mount your EFI partition, open `Garnet.app` -> OpenCore Assistant, pick BootKC (recommended) or AuxKC, and configure OpenCore. On a Full SIP (`0x00000000`) host, unlock filesystem SIP (`0x0002`) from `Garnet.app` and reboot before writing `/Library/GPUBundles`.
4. Install from `Garnet.app` -> Install / Uninstall, reboot, and verify with `/Applications/Garnet.app/Contents/Resources/garnetctl verify` (then optionally re-lock Full SIP to `0x00000000`).

Full instructions, iGPU coexistence notes, `garnetctl` subcommands, recovery, and uninstall steps live in [docs/INSTALL.md](docs/INSTALL.md).

## Development

* [Building from source](BUILDING.md) (prerequisites, firmware import, Full SIP BootKC vs AuxKC builds, Linux kernel cross-build, and release DMG packaging)
* [Contributing](CONTRIBUTING.md) (reading order, design principles, dependency policy, and verification gates)
* [Architecture and runtime flags](docs/ARCHITECTURE.md) (stack diagram, module ownership, `'GRNT'` ABI `2.1`, `garnet-*` boot-args, and `GARNET_*` environment variables)
* [Engineering decisions](docs/decisions/README.md) and [Invariants](docs/INVARIANTS.md)
* [Changelog and RX 9060 XT bench measurements](CHANGES.md)
* [Full documentation index](docs/README.md)

## Related projects

Garnet builds on open-source work from:

* [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless)
* [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x)
* [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT; Garnet fork at [InSnh-Gd/mesa](https://github.com/InSnh-Gd/mesa))
* [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later; Garnet fork at [InSnh-Gd/metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan))

See [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) for full attributions.

## License

Garnet is distributed under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnetxlate.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) pinned in [deps/deps.lock](deps/deps.lock); no LGPL source is stored in this repository. Verbatim copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0), [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0), and the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Release builds bundle the selected AMD GPU microcode under `LICENSE.amdgpu`, and no binary firmware is stored in this repository.

AMD, Apple, Khronos, and Mesa do not sponsor or endorse Garnet.
