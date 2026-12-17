# Garnet

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/Garnet)
[![GPU: AMD RDNA 4](https://img.shields.io/badge/GPU-AMD%20RDNA%204-ED1C24)](#supported-gpus)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/Garnet?include_prereleases&label=Download)](https://github.com/InSnh-Gd/Garnet/releases)
[![Downloads](https://img.shields.io/github/downloads/InSnh-Gd/Garnet/total?color=2563EB)](https://github.com/InSnh-Gd/Garnet/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS 26 graphics, display, compute, audio, and video driver stack for AMD Radeon RX 9000 series (RDNA 4) GPUs on bare-metal x86_64 OpenCore machines. It works without `WhateverGreen.kext` or external display plug-ins, loads through BootKC under Full SIP (`0x00000000`) or unlocked SIP without modifying `/Library/Extensions`, and keeps AuxKC (`SIP 0x0003`) as a fallback.

## Features at a glance

| Area | Capabilities (`v0.2.7`) |
| --- | --- |
| Display and audio | Up to 4 displays over DisplayPort (including DP 2.0/2.1 UHBR and passive DP++ adapters) and HDMI (default-on HDMI 2.1 FRL with DSC and TMDS YCbCr 4:2:0), up to 4K@160Hz, 10-bit SDR and native HDR10, 5-tile HiDPI, primary and secondary hardware cursors, System Settings and CLI rotation, FreeSync VRR, DDC/CI brightness, and standalone `GarnetHDAU.kext` audio. |
| Graphics and gaming | Native Metal 2, 3, and 4 with hardware ray tracing, GFX12 Inline DCC VRAM compression, and zero-copy tiled VRAM scanout; hardware OpenGL 4.1 on Metal (plus optional Zink OpenGL 4.6); native Vulkan 1.4 via RADV; OpenCL 3.0 ICD; MetalFX upscaling (FSR 3.1.6) and optional AFMF/WMMA frame generation. |
| AI and compute | Apple MLX FP16 and BF16 matrix math on RDNA 4 WMMA units, Metal 4 `matmul2d` WMMA (`FP16`/`BF16`/`INT8`/`UINT8`), MPS, Core ML, per-session MES 12.1 user-mode queues, and Full-BAR VRAM residency. |
| Hardware video | Unified Vulkan Video backend on VCN 5.0 and JPEG 5.0 for decode (H.264, 10-bit HEVC/HEIC, AV1, VP9, JPEG) and encode (H.264, HEVC with B-frames, AV1) across VideoToolbox, MediaExtension, and AppleGVA. |
| Power, sensors, and fans | Dynamic DPM clocks with FAMS2 v2.1, Activity Monitor GPU stats, optional `SMCGarnetGPU.kext` VirtualSMC telemetry (Stats, iStat Menus), 5-point custom fan curve, Zero-RPM control, and GPU power limit offset. |
| Security, install, and recovery | Full SIP (`0x00000000`) BootKC with `AMFIAnchor`, 1 GiB `VMID 0` GART `IODMACommand::kMapped` DMA (physical passthrough verified on AMD AM5; Intel AppleVTD/VT-d compatibility untested), `Garnet.app` and `garnetctl`, privacy-scrubbed diagnostics, 2-failure boot watchdog, and `GarnetRecover.efi` OpenCore Picker recovery. |

### Display and audio

Garnet programs the DCN 4.01 display engine directly for up to four displays across DisplayPort and HDMI:

* Link protocols and high refresh: DisplayPort 1.4/2.0/2.1 (HBR3 and UHBR) and default-on HDMI 2.1 FRL with DSC up to 4K@160Hz. If a cable or monitor cannot hold full speed, Garnet drops to a lower link rate or TMDS automatically.
* Color and HDR: 10-bit SDR with dithering, native DisplayPort HDR10 (PQ and BT.2020) across both native and scaled HiDPI resolutions, and native color profile preservation on HDMI monitors.
* Multi-display and desktop responsiveness: zero-copy GFX12 `SW_64KB_2D` tiled VRAM scanout with Inline DCC compression through `GarnetDisplayPipe` (using dedicated MMHUB VMID 15 `PTE.DCC` mappings and DML 2.1 MCACHE allocation across primary, secondary, and 2:1 ODM pipes), hardware cursors on primary and secondary displays, 90/180/270-degree display rotation, and FreeSync VRR (kept in standby until enabled in macOS System Settings).
* Brightness and audio: native DDC/CI brightness control from System Settings and Control Center on primary and secondary monitors, plus DisplayPort and HDMI audio through standalone `GarnetHDAU.kext` and `GarnetDisplayAudio.driver`.

### Graphics, gaming, and upscaling

* Metal 2, 3, and 4: `GarnetMetal.bundle` runs WindowServer and Metal applications directly on the GPU over Mesa RADV and `libgarnetxlate`. Supported features include hardware ray tracing (multi-level acceleration structures, ray queries, motion blur), Raster Order Groups, argument buffers, indirect command buffers, Metal heaps, Safari/WebKit sandboxed WebGL, and per-app performance profiles and denylists.
* Inline DCC VRAM compression: RDNA 4 (GFX12) lossless delta color compression (`PTE.DCC`, with no separate metadata surface) is on by default for GPU render targets, VRAM textures, and DCN 4.01 zero-copy display scanout (`SW_64KB_2D`, 4-BPP SDR/10-bit and 8-BPP FP16 HDR10), lowering VRAM bandwidth load in both desktop compositing and 3D workloads (`garnet-dcc=0` disables GPU DCC; `garnet-dcc-scanout=0` disables scanout DCC only).
* OpenGL, Vulkan, and OpenCL: macOS OpenGL 4.1 runs on Metal (`AppleMetalOpenGLRenderer`) by default. Optional Zink OpenGL 4.6 / GLES 3.2 (with Minecraft launcher helpers), direct Vulkan 1.4 through RADV (`VK_EXT_metal_surface`, plus Steam and CrossOver/Wine WSI integration), and a standalone OpenCL 3.0 ICD are included.
* MetalFX and frame generation: `MTLFXSpatialScaler`, `MTLFXTemporalScaler`, `MTLFXFrameInterpolator`, and `MTL4FX` run on bundled AMD FidelityFX FSR 3.1.6 compute passes. Optional AFMF and WMMA frame generation and an external FSR 4 provider plugin interface are also supported.

### AI, machine learning, and compute

* Apple MLX: FP16 and BF16 matrix operations run on RDNA 4 WMMA matrix units (7x to 10x faster than scalar shaders in RX 9060 XT tests), and MLX reports the GPU architecture as `amdgpu_gfx12`.
* Metal 4, MPS, and Core ML: hardware 16x16x16 WMMA `matmul2d` (`FP16`, `BF16`, `INT8`, `UINT8`), `MPSMatrixMultiplication` and `MPSCNNConvolution`, and Core ML (`cpuAndGPU` and `all`) run on macOS 26.
* Scheduling and memory: per-session MES 12.1 user-mode queues isolate application work from desktop compositing, and Full-BAR hosts place Metal buffers directly in VRAM.

### Hardware video

VideoToolbox (`libgarnetvt.dylib`), system MediaExtension (`GarnetVideoDecoder.appex`), and AppleGVA (`GarnetVADriver.bundle`) share one Vulkan Video backend on VCN 5.0 and JPEG 5.0 with direct GPU frame writeback:

* Decode: H.264, 8/10-bit HEVC (including HEIC images), 8/10/12-bit AV1 (with film grain), 8/10-bit VP9, and Motion JPEG.
* Encode: H.264, HEVC (with B-frames and VBR), and AV1.

### Power, sensors, and fan control

* Clocks and telemetry: dynamic DPM scaling with FAMS2 v2.1 settles idle power to 26-29 W at 0 RPM on RX 9060 XT. GPU utilization, clocks, temperature, power, and fan metrics feed Activity Monitor (`IOReport` and `PerformanceStatistics`).
* VirtualSMC plugin: optional `SMCGarnetGPU.kext` publishes GPU temperature, power, core voltage, and fan keys to VirtualSMC monitoring apps such as Stats and iStat Menus. When `SMCSuperIO` or another fan plugin is loaded, `SMCGarnetGPU.kext` leaves fan keys to that plugin automatically to avoid conflicts.
* Fan curve and power limit: `Garnet.app` and `garnetctl` configure a 5-point fan curve, Zero-RPM stop temperature and hysteresis, and a GPU power limit (PPT) offset.
* Runtime GFXOFF and ACPI S3: idle GPU power gating (`garnet-gfxoff=0` disables) and ACPI S3 sleep/wake with batched SDMA7 VRAM eviction/restore and post-D3cold display recovery (`garnet-s3=0` disables) are on by default and can be toggled in `Garnet.app`.
* Opt-in power features: runtime PM (`garnet-runpm=1`) stays off by default and can be enabled via boot arguments or `Garnet.app`.

### Security, installation, and recovery

* Full SIP BootKC: `Garnet.kext`, `GarnetAccel.kext`, `GarnetHDAU.kext`, `GarnetPCIBarCompat.kext`, `AMFIAnchor.kext`, and `GarnetAnchorInjector.kext` load from `EFI/OC/Kexts/` under Full SIP (`0x00000000`), a sealed System Volume, and AMFI enabled. AuxKC (`SIP 0x0003`) stays available as a fallback.
* DMA, IOMMU, and Full-BAR: `GarnetPCIBarCompat.kext` preserves 8/16/32 GB Full-BAR apertures on macOS 26. GPU DMA routes through `IODMACommand::kMapped` and a 1 GiB `VMID 0` GART (`32 x 16 MiB` paging slots, lazy TLB invalidation, 256-entry persistent DMA cache, hang quarantine, and S3 teardown). Because macOS `AppleVTD` only drives Intel VT-d (`DMAR`) and lacks a native AMD-Vi (`IVRS`) driver, AMD hosts run physical passthrough with no IOMMU overhead (`Garnet,IommuStatus = "off-no-iommu"`, verified on AMD AM5 with 0 bounce fallbacks and 0 VM faults). Intel hosts with `DisableIoMapper = false` use the same path for hardware IOVA compatibility alongside VT-d peripherals (untested on bare-metal Intel VT-d; see [docs/rdna4/applevtd-iommu.md](docs/rdna4/applevtd-iommu.md)).
* Management and safety: `Garnet.app` and `garnetctl` handle OpenCore configuration, installation, verification, privacy-scrubbed diagnostics export (removing usernames, hostnames, hardware IDs, and private IPs), and per-app controls. A 2-failure boot watchdog pauses the driver after failed boots, and `GarnetRecover.efi` provides Safe Boot, uninstall, and option `[4]` Small-BAR fallback directly from the OpenCore Picker.

## Supported GPUs

| Graphics card | PCI ID | Silicon | Status (`v0.2.7`) |
| --- | --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Verified (BootKC Full SIP and AuxKC) |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Supported |
| Radeon RX 9070 XT (16 GB, rev `0xC0`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported |
| Radeon RX 9070 (16 GB, rev `0xC3`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported |
| Radeon RX 9070 GRE (12 GB, rev `0xC2`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported |
| Radeon RX 9060 (8 GB, rev `0xC7`) | `1002:7590` | Navi 44 (`gfx1200`) | Experimental (unverified) |
| Radeon AI PRO R9700 / R9700S (32 GB, rev `0xC0`/`0xC1`) | `1002:7551` | Navi 48 (`gfx1201`) | Experimental (unverified) |
| Radeon AI PRO R9600D kicker (rev `0xC8`) | `1002:7551` | Navi 48 kicker | Blocked |

Release DMGs bundle both Navi 44 and Navi 48 firmware and select the matching set at boot. Unverified Navi 48 cards require enabling experimental Navi 48 support in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`.

## Bench measurements (RX 9060 XT 16 GB)

Measured on a single Radeon RX 9060 XT 16 GB running macOS 26.x with Full-BAR enabled and AMFI on (`v0.2.7` validation series; full microbenchmark history in [CHANGES.md](CHANGES.md)). Other RDNA 4 cards scale with compute unit count, memory bandwidth, and clock targets.

| Workload | Result |
| --- | --- |
| Geekbench 7 Metal (consecutive 3-run series) | `~120,000` median (`119,934-121,101` medians across consecutive batches; runs `119,380-121,487`) |
| Apple MLX WMMA (`20x 4096^3`) | BF16 `38.31 TFLOPS` (`71.75 ms`, `8.5x`), FP16 `37.83 TFLOPS` (`72.66 ms`, `10.3x`) |
| Metal 4 WMMA GEMM | BF16 `58.06 TFLOPS`, FP16 `57.20 TFLOPS`, INT8 `106.61 TOPS`, UINT8 `105.22 TOPS` |
| MPS and Core ML (`20x 2048^3` / 3x3 CNN) | MPS FP16 matmul `9.74 TFLOPS`, FP32 matmul `6.82 TFLOPS`, FP32 CNN `13.36 TFLOPS`; Core ML `cpuAndGPU`/`all` pass |
| Metal dispatch and memory bandwidth | Submit `p50 = 3.85 us` (`p95 = 7.10 us`), warm PSO `0.36 ms`, compute `498.74 GB/s`, blit `290.22 GB/s` |
| 4K@160Hz HDR10 desktop (`3008x1692@160Hz`, 15 s) | `159.9 FPS` (`p50 = 6.25 ms`, `p99 = 6.77 ms`), dual-display DP 4K@160Hz HDR10 + HDMI 4K@120Hz under Full SIP |
| VCN 5.0 4K10 HEVC hardware decode | 1 stream `383.7 fps`, 2 streams `212-214 fps` each, 8 concurrent streams `58-60 fps` each |
| VCN 5.0 1080p hardware encode | H.264 `70.1 fps`, HEVC `312.4 fps` |
| Idle power (FAMS2 v2.1 + MES UMQ) | `26-29 W`, `0 RPM` (`31 MHz`, `2%` busy) |

## Known limits (`v0.2.7`)

* Runtime PM (`garnet-runpm=1`) remains opt-in (default off); runtime GFXOFF (`garnet-gfxoff=0` disables) and ACPI S3 sleep/wake (`garnet-s3=0` disables) are on by default.
* Hosts with an unclaimed integrated GPU enabled in BIOS can hit a ~90 s macOS sleep delay before entering S3; disable the unused iGPU in BIOS or load an iGPU driver for instant sleep entry.
* Hardware IOMMU (`AppleVTD`): macOS only drives Intel VT-d (`DMAR`) and has no native AMD-Vi (`IVRS`) driver. On AMD hosts (including AM5), GPU DMA runs in physical passthrough mode (`Garnet,IommuStatus = "off-no-iommu"`) over the 1 GiB `VMID 0` GART (verified on AMD AM5). Garnet's hardware IOVA path for Intel VT-d (`DisableIoMapper = false`) is untested on bare-metal Intel hardware.
* RX 9060 (`rev 0xC7`) and Radeon AI PRO R9700 / R9700S (`1002:7551`) have not been tested on physical hardware yet; R9600D (`rev 0xC8`) is blocked.
* Virtual machines, multi-RDNA 4 setups, and Apple Silicon GPU families are unsupported.

## Install

> [!WARNING]
> Disable Garnet with `garnet=0` or uninstall it before installing any macOS Software Update. System updates rebuild the kernel collection and can prevent booting until a matching Garnet release is ready. If you use Full-BAR, switch back to Small-BAR first or use `GarnetRecover.efi` option `[4]` if an update breaks Full-BAR booting.

BootKC (recommended) loads from `EFI/OC/Kexts/` and runs under Full SIP (`0x00000000`) or unlocked SIP without modifying `/Library/Extensions`; AuxKC (`SIP 0x0003`) installs into `/Library/Extensions` as a compatibility fallback. BootKC users upgrading from `0.2.5`, a `0.2.6` beta, or `0.2.7b1`/`0.2.7b2` must update OpenCore EFI before rebooting so EFI kexts match the installed `0.2.7` userspace stack.

### 1. Prepare BIOS and `Garnet.app`

Enable Above 4G Decoding and Re-Size BAR Support in BIOS, disable CSM, and set Primary Display to PCIe / PEG if an iGPU is enabled. Download `Garnet-0.2.7-RDNA4-macOS26.dmg` from [GitHub Releases](https://github.com/InSnh-Gd/Garnet/releases), drag `Garnet.app` to `/Applications`, and clear quarantine:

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

On a Full SIP (`0x00000000`) host, unlock filesystem protection (`0x0002`) from `Garnet.app` (or `garnetctl sip unlock-fs`) and reboot first so `/Library/GPUBundles` can be written. Then install from `Garnet.app` -> Install / Uninstall (or via CLI), update OpenCore EFI if prompted, reboot, and verify:

```sh
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc
# After reboot:
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

Re-lock Full SIP (`0x00000000`) from `Garnet.app` afterward if you want Full SIP active. Full install instructions, iGPU coexistence notes, troubleshooting, OpenCore recovery, uninstall steps, and all `garnetctl` subcommands live in [docs/INSTALL.md](docs/INSTALL.md).

<details>
<summary>Common boot arguments (quick reference)</summary>

| Boot argument | Effect |
| --- | --- |
| `garnet=0` | Disable Garnet completely and boot in basic EFI-GOP mode (safe before macOS updates). |
| `garnet-hdmi-frl=0` | Disable HDMI 2.1 FRL and force legacy HDMI TMDS mode. |
| `garnet-multi-display=0` | Disable automatic secondary DisplayPort/HDMI bring-up (primary display only). |
| `garnet-hdr10=0`, `garnet-vrr=0`, `garnet-hwcursor=0` | Individually disable HDR10, FreeSync VRR, or hardware cursors for triage. |
| `garnet-hdr-refwhite=<80..1000>`, `garnet-hdr-slider=<0\|1\|2>` | Adjust HDR10 SDR desktop white luminance in nits (`0`/unset = `203` nits hardware bypass; also tunable live via `garnetctl display-options set --hdr-refwhite <nits\|auto> --live`), or control HDR10 macOS brightness slider bridging (`0` = off, `1`/unset = auto on locked-DDC monitors, `2` = force in HDR10 while keeping SDR DDC isolated). |
| `garnet-dcc=0`, `garnet-dcc-scanout=0` | Disable default-ON GFX12 Inline DCC VRAM compression globally or for display scanout only. |
| `garnet-gva=0`, `garnet-vt=0` | Disable AppleGVA or VideoToolbox hardware video (useful when keeping an Intel iGPU for Quick Sync). |
| `garnet-gfxoff=0` | Disable default-ON runtime GFXOFF idle GPU power gating. |
| `garnet-s3=0` | Disable default-ON ACPI S3 deep sleep and restore the system sleep veto. |
| `garnet-runpm=1` | Enable opt-in runtime PM (experimental). |
| `garnet-watchdog=0` | Bypass the 2-failure boot watchdog on the current boot. |

Full boot-arg and `GARNET_*` environment variable tables are in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

</details>

## Architecture

```text
  Metal / OpenGL / Vulkan / OpenCL / Video / Audio apps
          │                  │                  │
          ▼                  ▼                  ▼
     GarnetMetal        Mesa RADV ICD     Display Audio HAL
  (Metal, GL, FX, VT)  (Vulkan, Zink, CL)       │
          │                  │                  │
          ▼                  ▼                  ▼
    GarnetAccel  ◄─────── User-kernel ABI   GarnetHDAU
          │                                     │
          ▼                                     ▼
       Garnet  (GPU, DCN 4.01 display, VCN 5.0, SMU) ──► SMCGarnetGPU (optional)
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
