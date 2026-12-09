# Garnet

[![Platform: macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000?style=flat-square)](https://github.com/InSnh-Gd/Garnet)
[![Architecture: AMD RDNA 4 / GFX12](https://img.shields.io/badge/GPU-AMD%20RDNA%204%20(GFX12)-ED1C24?style=flat-square)](#supported-gpus)
[![Release: v0.2.5](https://img.shields.io/badge/release-v0.2.5-2563EB?style=flat-square)](CHANGES.md)
[![License: MIT](https://img.shields.io/badge/license-MIT-16A34A?style=flat-square)](LICENSE)

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS 26 graphics, display, compute, audio, and video driver stack for AMD Radeon RX 9000 series (RDNA 4) GPUs on x86_64 OpenCore machines. It runs without `WhateverGreen.kext` or external display plug-ins, and supports BootKC loading (under Full SIP `0x00000000` or with SIP unlocked) alongside traditional AuxKC installs.

## Highlights

| Experience | What works on macOS 26 |
| --- | --- |
| High-refresh desktop and HDR10 | 4K@160Hz desktop compositing, native 30-bit DisplayPort HDR10, CoreDisplay scaled HiDPI, System Settings and Control Center DDC/CI brightness sliders, hardware cursor, and DP/HDMI display audio. |
| Full SIP without `/Library/Extensions` | BootKC loads from `EFI/OC/Kexts/` under Full SIP (`0x00000000`) or unlocked SIP, backed by an automatic boot watchdog and `GarnetRecover.efi` in the OpenCore Picker. |
| Modern GPU APIs and compute | Metal 2/3/4 with GFX12 WMMA and hardware ray tracing, native RADV Vulkan 1.4 ICD, OpenGL 4.1 (plus optional Zink OpenGL 4.6 and OpenCL 3.0), per-session MES 12.1 user-mode queues, Full-BAR Shared VRAM (`5.00x` matmul speedup), and `0.69 ms` IOSurface readback. |
| Upscaling and frame generation | MetalFX backed by 1,485 AMD FidelityFX FSR 3.1.6 shaders, WMMA ML frame generation, Vulkan AFMF (`GARNET_AFMF=1`), and a public v1 plugin SDK. |
| Hardware video and media | VCN 5.0 and JPEG 5.0 acceleration for H.264, 10-bit HEVC (including B-frame encode), AV1, and VP9, sustaining 8 concurrent 4K10 HEVC decode streams around 60 fps each on RX 9060 XT. |
| Guided app and CLI tooling | `Garnet.app` and `garnetctl` (26 subcommands) handle preflight, OpenCore setup, one-click FS-SIP toggling, per-app profiles and denylist, shader cache cleanup, and Perfetto GPU trace capture. |

## Contents

- [Highlights](#highlights)
- [Supported GPUs](#supported-gpus)
- [Feature overview](#feature-overview)
- [Hardware measurements (RX 9060 XT 16 GB)](#hardware-measurements-rx-9060-xt-16-gb)
- [Known limits](#known-limits)
- [Installation](#installation)
- [Architecture and runtime controls](#architecture-and-runtime-controls)
- [Building from source](#building-from-source)
- [Credits and licenses](#credits-and-licenses)

## Supported GPUs

| Graphics card | PCI ID | Silicon | Status |
| --- | --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Verified live (AuxKC and Full SIP BootKC) |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Supported (passes preflight automatically) |
| Radeon RX 9070 XT (16 GB, rev `0xC0`) | `1002:7550` | Navi 48 (`gfx1201`) | Supported (passes preflight automatically) |
| Radeon RX 9070 GRE (12 GB, rev `0xC2`, 192-bit / 48 MiB MALL) | `1002:7550` | Navi 48 (`gfx1201`) | Supported (passes preflight automatically) |
| Radeon RX 9060 (8 GB, rev `0xC7`) | `1002:7590` | Navi 44 (`gfx1200`) | Experimental, unverified on hardware |
| Radeon RX 9070 (16 GB, rev `0xC3`) | `1002:7550` | Navi 48 (`gfx1201`) | Experimental, unverified on hardware |
| Radeon AI PRO R9700 / R9700S (32 GB, rev `0xC0`/`0xC1`) | `1002:7551` | Navi 48 (`gfx1201`) | Experimental, unverified on hardware |
| Radeon AI PRO R9600D kicker (rev `0xC8`) | `1002:7551` | Navi 48 kicker | Blocked by preflight |

Each release DMG bundles microcode for both Navi 44 and Navi 48 and selects the matching set at boot. BootKC mode loads SHA-256 verified firmware from `/Library/Application Support/Garnet/firmware/`; AuxKC mode embeds it inside `Garnet.kext`. Unverified Navi 48 SKUs (`1002:7550` outside `0xC0`/`0xC2`, or non-kicker `1002:7551`) require enabling **Enable experimental Navi 48 support** in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`.

## Feature overview

Normal installations need no `garnet-*` boot arguments. Every default-on component has an explicit `=0` kill-switch for troubleshooting.

### Graphics and compute APIs

| API / component | Default | Behavior |
| --- | --- | --- |
| Metal 2, 3, and 4 (`GarnetMetal.bundle`) | On | Modular runtime (`core/` and `pm4/`) over Mesa RADV Darwin with in-process Rust shader translation (`libgarnetxlate.dylib`), built with `x86-64-v3`, ThinLTO, Apple Clang direct/ARC/unfair-lock paths, and PGO. Apps default to Metal 4 (`GARNET_METAL4=0` disables); `WindowServer` stays on Metal 3. |
| Metal 4 ML, tensors, and logging | On | `MTL4CommandQueue`/`Buffer`/`Allocator`, unified argument tables, placement-sparse queues, `Int4`/`UInt4` `MTLTensor`, `MTL4MachineLearning*` MPSGraph bridge, `MTLLogState`, and GFX12 WMMA (`FP16`, `BF16`, `INT8`, `UINT8`, plus opt-in `GARNET_MPS_WMMA=1`). |
| Hardware ray tracing | On | Multi-level acceleration structures (RT-MLAS), `intersection_query`, `@air.intersect`, primitive and instance motion blur, curve geometry (`GARNET_RT_CURVES=0`), IFT ABI v2, and GFX12 POPS Raster Order Groups. |
| Vulkan 1.4 ICD (`libvulkan_radeon.dylib`) | Installed by default | Mesa RADV Darwin with ACO, `VK_EXT_metal_surface`, calibrated `RLC_REFCLK` timestamps, and Full-BAR default-on Tier 2 `vram-shadow` zero-copy presentation (`GARNET_WSI_ZERO_COPY=0` falls back to Metal blit). Non-`WindowServer` clients default to `VK_KHR_dynamic_rendering` (`local_read`), `VK_EXT_host_image_copy` (Full-BAR), `VK_EXT_descriptor_buffer`, `VK_EXT_shader_object` + `EDS3`, `VK_EXT_device_generated_commands`, `GARNET_SDMA_BLIT`, `MTLStorageModeMemoryless`, native `A8Unorm` render targets, and async timeline-gated recycled VRAM zero-fill. `VK_KHR_unified_image_layouts` stays opt-in (`GARNET_UNIFIED_LAYOUT=1`). |
| Shared VRAM and fast readback | Auto (Full-BAR) | `GARNET_SHARED_VRAM=auto` places non-`WindowServer` Shared buffers and heaps `>= 1.5 MiB` in BAR0 VRAM with a 90% budget and bidirectional GTT/VRAM spill (`=0` forces GTT). Host-cached GTT (`RDNA4_OPT_HOST_CACHED`) accelerates IOSurface GPU-to-CPU readback. |
| OpenGL 4.1 (on Metal) | On | Exposes `AppleMetalOpenGLRenderer` with pipeline reflection, indirect stage-in SPI selectors, `GLCoreIR`/`GLESIR` to LLVM AIR bridging, and an LLVM AIRR `0.4.0` synthesizer. |
| OpenGL 4.6 (Zink on Vulkan) | Opt-in | `src/garnet-gl` and `garnetctl opengl` run OpenGL 4.6 over Vulkan for macOS apps (with GLFW 3.4 EGL helpers) and Wine/CrossOver WGL workloads. |
| OpenCL 3.0 ICD | Opt-in | Standalone OpenCL 3.0 ICD over Vulkan 1.4 (`src/garnet-opencl`), live smoke-tested on macOS. |

### Upscaling, frame generation, and plugin SDK

- MetalFX (`src/garnet-fx`) bundles 1,485 AMD FidelityFX FSR 3.1.6 shaders backing `MTLFXSpatialScaler`, `MTLFXTemporalScaler`, `MTLFXFrameInterpolator`, and `MTL4FX` temporal denoised scalers (`GARNET_METALFX_BACKEND=apple` reverts to Apple MetalFX).
- WMMA ML frame generation is built into `src/garnet-fx` and enables with `GARNET_MLFG_ENABLE=1` plus user-supplied weights.
- Vulkan AFMF (`src/garnet-afmf`) builds and installs by default as an implicit Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`), enabled per app with `GARNET_AFMF=1`.
- The public plugin SDK (`sdk/garnet_plugin_v1.h` and `sdk/garnet_framegen_v1.h`) exposes a stable v1 ABI for external FSR 4 and frame-generation plug-ins, paired with four standalone demos under `examples/` (`dgf-mesh`, `ntbc`, `gi-nrc`, `fx-plugin-template`).

### Display, HDR10, HiDPI, cursor, and display audio

- DCN 4.01 (`src/dcn41`) uses DML 2.1 clock and bandwidth planning (`garnet-dalsmc=4` default), DSC 1.2a 10/12-bit RC tables, and default-on DAL DMCUB firmware handoff (`garnet-dmcub-fw=0` keeps VBIOS DMUB).
- 10-bit SDR (`garnet-fb30`) and native HDR10 (`garnet-hdradv`, `garnet-hdr10`) activate when the sink EDID advertises 10-bit and CTA-861 HDR10 support, using 1-pass GPU `BGRA -> l10r` and Compute-PQ scanout. DisplayPort HDR10 and scaled HiDPI are verified live up to 4K@160Hz (`3008x1692@160Hz`).
- `garnet-scaler` publishes `kIOFBScalerInfoKey` (up to 512 scaled HiDPI modes, capped safely on Small-BAR). The 128x128 hardware cursor uses 128 KiB ping-pong double-buffering, HiDPI position and bilinear surface scaling, and far-edge tip clamping.
- `garnet-ddc-edm` publishes 12-byte `OSData` `"(model(EDM))"` via a late-bound `GarnetDisplayParameterHandler` so macOS System Settings and Control Center brightness sliders adjust external monitors directly over DDC/CI.
- `garnet-dual-display` (cold-start secondary DP/HDMI bringup, dynamic DET0/UCLK handoff and rollback, pin-filtered HPD and DPCD `IRQ_HPD`, serialized async teardown), `garnet-vrr` (FreeSync), and `garnet-mst` default on (`=0` disables); 2:1 ODM combine activates automatically when a mode requires it (`garnet-odm=1` forces, `=0` disables). Four-head topology transitions, hotplug cycles, ODM downgrade, MST VCPI compaction, and secondary fault isolation pass end-to-end DML 2.1 and DCN 4.01 simulation; HDMI 2.1 FRL stays fail-closed until PHY training is ready.
- `GarnetHDAU` (`1002:ab40`) and `GarnetDisplayAudio.driver` build and install by default (`garnet-audio=0` or `GARNET_DISPLAY_AUDIO=0` disables), supporting DP/HDMI PCM playback (verified live at 48 kHz 2-channel over DisplayPort), PCI PM tree integration, and CoreAudio volume/mute bridging over DDC/CI while staying independent of `garnet-ddc=0`/`garnet-i2c=0`.

### Hardware video decode and encode (VCN 5.0 and JPEG 5.0)

VCN 5.0 hardware decode covers H.264 (8-bit), HEVC (8/10-bit), AV1 (8/10/12-bit), VP9 (8/10-bit), and baseline JPEG 5.0 (`garnet-jpeg=0` disables); hardware encode covers H.264, HEVC (I/P/B-frames), and AV1 with EFC RGB conversion.

- `GarnetVADriver.bundle` / AppleGVA (`garnet-gva`, default on) handles system H.264 and HEVC clients (`VTDecoderXPCService`, QuickTime, Safari, aerial wallpapers) via `garnet_vt_engine.c`, using the Direct Native VCN 5.0 `'GRNT'` backend by default (`GARNET_VCN_NATIVE=0` falls back to RADV Vulkan Video). Decode DPB (17 slots, ~403 MiB per 4K10 session) and encode recon buffers sit in `VRAM + NO_CPU_ACCESS` (with GTT fallback on VRAM OOM) and retry transient `kIOReturnBusy` with bounded backoff so concurrent 4K10 streams do not exhaust global GTT.
- VideoToolbox SPI (`libgarnetvt.dylib`) and `GarnetVideoDecoder.appex` (CA-signed, sandboxed system AV1/VP9 MediaExtension built by default and registered via `lsregister`/`pluginkit`) route through RADV Vulkan Video over the kernel VCN0/VCN1 scheduler.

### Kernel engine, queues, power, tracing, and security

- BootKC loads late-binding `Garnet.kext` and `GarnetAccel.kext` from `EFI/OC/Kexts/` via `LC_SYMTAB` kernel-collection lookup and runtime vtable delegation without modifying `/Library/Extensions` or `AuxiliaryKernelExtensions.kc`. It works both under Full SIP (`0x00000000`, recommended) and with SIP partially or fully disabled. AuxKC (`SIP 0x0003`) stays available as a compatibility mode with 15-class `IOAcceleratorFamily2` layout verification and transactional `garnetctl rebuild-aux`.
- Per-session MES 12.1 multi-queue UMQ defaults on for non-`WindowServer` clients (`garnet-mes-umq=0` reverts to legacy KCQ), with disjoint 4 KiB BAR2 doorbell pages for GFX and Compute, mandatory `EXEC` PTE checks on ring and EOP buffers, per-session VMID `1..7` UTCL2 fault isolation (`MES_RESET_QUEUE`), and clean drain on `SIGKILL`.
- `'GRNT'` ABI `2.1` (59 selectors) supports 2 MiB huge pages, GFX12 `PTE.DCC`, NBIF 6.3.1 / HDP 7.0 CPU-completion invalidation (`HdpInvTracker`), default-on all-core `IA32_PAT` PA6=WC (`garnet-pat-wc=0`), PCIe AtomicOps (`garnet-pcie-atomic=0`), user SDMA v7.0 transfer rings, and kernel 64-bit timeline syncobjs with cross-session export/import.
- `GarnetMetalOps` ABI `7` exposes 80-byte extended telemetry and per-process GPU time for Activity Monitor. Kernel power and recovery cover stutter-free SMU polling, idempotent S5 `systemWillShutdown()` quiesce across GPU, display, and `GarnetHDAU`, SMUIO Golden TSC `garnet_trace_ring` for Perfetto capture (`garnetctl trace`), a 2-failure NVRAM auto-park boot watchdog, boot-hang watchdog reboot (`garnet-boot-hang-reboot`), and standalone UEFI `GarnetRecover.efi` with macOS Safe Mode (`-x`) bypass. Opt-in power toggles remain `garnet-s3=1` (ACPI S3), `garnet-gfxoff=1` (GFXOFF), `garnet-runpm=1` (BAMACO/BACO), and `garnet-subvp=1`.

### Management tools (`Garnet.app` and `garnetctl`)

`Garnet.app` has six tabs covering Install / Uninstall, OpenCore Assistant (with one-click FS-SIP `0x0002` unlock and `0x00000000` re-lock), Status & Denylist (per-app Metal exclusion, watchdog reset, diagnostics archive export), Apps & Tuning (per-app profiles and a 24-hour zero-TCC shader cache janitor), Vulkan & OpenGL, and MetalFX & Plugins (with MediaExtension registration guidance).

`garnetctl` ships 26 subcommands covering preflight, OpenCore configuration and rollback, SIP control, installation, verification, tracing, app profiling, cache cleanup, and diagnostics.

<details>
<summary>All 26 <code>garnetctl</code> subcommands</summary>

| Group | Subcommands |
| --- | --- |
| Preflight and OpenCore | `preflight`, `validate-oc`, `configure-oc`, `restore-oc`, `dual-display`, `sip` |
| Install, health, and recovery | `install`, `rebuild-aux`, `uninstall`, `status`, `verify`, `watchdog` |
| Runtime, APIs, and profiling | `vt-run`, `app-profile`, `launch`, `denylist`, `vulkan`, `opengl`, `cache`, `plugin`, `fx`, `trace` |
| Export and diagnostics | `export-pcibarcompat`, `export-recovery-tool`, `export-anchor-injector`, `export-diag` |

</details>

## Hardware measurements (RX 9060 XT 16 GB)

The numbers below come from a single Radeon RX 9060 XT 16 GB (`1002:7590`, Navi 44) bench running macOS 26.x with Full-BAR enabled and `v0.2.5` PGO release binaries. Other RDNA 4 SKUs will scale with CU count, memory bandwidth, and clock targets.

| Workload | Measured result | Verification |
| --- | --- | --- |
| 160 Hz desktop UI and 30-bit HDR10 (`3008x1692@160Hz`, 15 s) | `159.9 FPS` (`2,559` frames, `p50 = 6.25 ms`, `p99 = 6.77 ms`) | Live RX 9060 XT |
| Metal PGO microbenchmarks (`submit` / `compute` / `blit` / `cb300` / `draw`) | `submit_p50 = 3.78-3.98 us`, `compute = 501.6-503.6 GB/s`, `blit = 323.9-327.6 GB/s`, `cb300 = 4.10-4.46 us/CB`, `draw_encode = 10.82 ms` | Live RX 9060 XT |
| SMU / PMFW 1 ms telemetry polling (`2,000` samples) | `max = 1.351 ms` | Live RX 9060 XT |
| MES 12.1 UMQ idle and `SIGKILL` recovery | Idle settles to `31 MHz / 2% / 26-27 W` | Live RX 9060 XT |
| VCN 5.0 4K10 HEVC decode (VRAM DPB, 240 frames/stream) | `N=1`: `383.7 fps`, `N=2`: `214.2 / 212.2 fps`, `N=8`: `58.2-60.1 fps/stream` (210 s continuous aerial playback) | Live RX 9060 XT |
| VCN 5.0 1080p encode (VRAM recon, 30 frames) | H.264 `70.1 fps`, HEVC `312.4 fps` | Live RX 9060 XT |
| `GARNET_SHARED_VRAM=auto` matmul (`20x 2048^3`) | `5.00x` speedup (`47.25 ms` / `7.27 TFLOP/s` vs `236.07 ms` with `=0`) | Live RX 9060 XT (Full SIP BootKC) |
| Host-cached IOSurface GPU-to-CPU readback (`1910x1048 BGRA`, 7,820 KiB) | `160-260 ms` down to `0.69 ms` median | Live RX 9060 XT (Full SIP BootKC) |
| Metal 4 WMMA GEMM (`test-metal4-gemm`) | BF16 `58.06 TFLOPS`, FP16 `57.20 TFLOPS`, INT8 `106.61 TOPS`, UINT8 `105.22 TOPS` | Live RX 9060 XT |
| Compute BVH ray microbenchmark (`uint[32]` stack, 24 CBs x 524K rays) | `1,205.1 MRays/s` (`10.44 ms`) | Live RX 9060 XT |
| Private VRAM async recycle zero-fill (`500 x 1 MiB`) | `13.86x` speedup (`0.388 ms/CB` down to `0.028 ms/CB`) | Live RX 9060 XT |

## Known limits

RX 9060 (`1002:7590 rev 0xC7`), RX 9070 (`1002:7550 rev 0xC3`), and non-kicker Radeon AI PRO R9700 / R9700S (`1002:7551`) have not completed physical hardware testing yet. Radeon AI PRO R9600D (`1002:7551 rev 0xC8`) is blocked fail-closed.

Native DisplayPort 10-bit/HDR10 and scaled HiDPI are verified live up to 4K@160Hz on a single RX 9060 XT display. Multi-display topologies (1 to 4 heads, DP+HDMI hotplug, 2:1 ODM, DP 1.4/2.1 MST, and secondary fault rollback) pass end-to-end DML 2.1 + DCN 4.01 simulation (`230/230`), while physical multi-monitor setups, FreeSync VRR monitors, DP MST hubs, 2:1 ODM sinks, and primary HDMI 10-bit/HDR10 sinks still await multi-sink hardware testing. HDMI 2.1 FRL stays disabled until PHY training is implemented.

Default-on `garnet-gfxoff` stays deferred past `v0.2.5` (`garnet-gfxoff=1` remains opt-in). Apple Silicon Metal GPU families (`Apple1` through `Apple10`) are out of scope.

## Installation

> [!IMPORTANT]
> Garnet requires a bare-metal x86_64 PC running macOS 26.x. Virtual machines, Apple Silicon Macs, multiple RDNA 4 GPUs in one host, and kicker `1002:7551 rev 0xC8` (R9600D) are blocked by preflight. Mount your EFI partition before configuring OpenCore.

> [!NOTE]
> Single RDNA 4 dGPU with a headless Intel or AMD iGPU: preflight allows one RDNA 4 card alongside one integrated GPU. Set BIOS **Primary Display / Initial Display Output = PCIe / PEG** so the RDNA 4 card owns display output. On Intel platforms, enable OpenCore `Kernel -> Quirks -> DisableIoMapper = true` (or pass `dart=0`) for VT-d DMA safety. On `iMac19,1`, `iMac20,1`, or `iMac20,2` SMBIOS, keep `WhateverGreen.kext` and `agdpmod=pikera` (BootKC coexistence with `WhateverGreen.kext` is still unverified live; driverless Ryzen iGPUs work under `MacPro7,1`). If you keep an Intel iGPU for Quick Sync, pass `garnet-gva=0` (and `garnet-vt=0` if you also want Quick Sync to own VideoToolbox H.264/HEVC).

> [!WARNING]
> Before installing any macOS Software Update (including minor point updates), disable Garnet with `garnet=0` or uninstall it first. System updates rebuild the kernel collection and can break compatibility until a matching release is ready.

### Install modes

| Mode | SIP requirement | Where files live | Notes |
| --- | --- | --- | --- |
| **BootKC (recommended)** | Works under Full SIP (`0x00000000`) as well as partially or fully disabled SIP (`0x0002` / `0x0003`). Writing `/Library/GPUBundles` requires FS-SIP unlocked (`0x0002` or `0x0003`) during install/upgrade/uninstall. | Late-binding `Garnet.kext` and `GarnetAccel.kext` in `EFI/OC/Kexts/`, bundles in `/Library/GPUBundles`, external SHA-256 firmware in `/Library/Application Support/Garnet/firmware/`. | Recommended daily path. Leaves `/Library/Extensions` and AuxKC untouched. Requires `AMFIAnchor` and `Lilu.kext` in `EFI/OC/Kexts/`. |
| **AuxKC (retained for compatibility)** | `0x0003` (SSV sealed) | `Garnet.kext` and `GarnetAccel.kext` in `/Library/Extensions` + Auxiliary Kernel Collection, bundles in `/Library/GPUBundles`. | Compatibility fallback (`garnetctl rebuild-aux`). Supports `AMFIAnchor` or legacy `amfi=0x80` without `Lilu.kext`. `garnetctl` without `--mode` keeps `auxkc` as its CLI default for script compatibility. |

### 1. Prepare BIOS and Garnet.app

1. In BIOS, enable **Above 4G Decoding** and **Re-Size BAR Support**, disable **CSM**, and set **Primary Display = PCIe / PEG** if an iGPU is enabled.
2. Download `Garnet-<version>-RDNA4-macOS26.dmg` from Releases and drag `Garnet.app` into `/Applications`.
3. Clear quarantine (or right-click **Open**) and launch `Garnet.app`:

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### 2. Configure OpenCore

1. Mount your EFI partition.
2. In **Garnet.app -> OpenCore Assistant**, choose the BAR mode recommended on the main screen (`Full-BAR (8/16/32 GiB)` or `256 MiB Small-BAR`), pick **BootKC** under **Install Mode** (or **AuxKC** for compatibility mode), and review **AMFI Mode** (BootKC uses `AMFIAnchor` with `EFI/OC/Kexts/Lilu.kext`; AuxKC auto-selects `AMFIAnchor` when `Lilu.kext` and a CA-signed payload are present, or falls back to `amfi=0x80`).
3. Click **Configure OpenCore...** and select your mounted `EFI` directory or `EFI/OC/config.plist`. Garnet writes a timestamped backup and a one-time baseline (`config.plist.garnet-pre-garnet`), copies required kexts and `GarnetRecover.efi`, and validates the plist.

   ```sh
   # BootKC (recommended; works with Full SIP 0x00000000 or SIP unlocked)
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode bootkc \
     --config /Volumes/EFI/EFI/OC/config.plist

   # AuxKC (compatibility mode)
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode auxkc \
     --config /Volumes/EFI/EFI/OC/config.plist
   ```

4. If preflight reports `SIP SETUP NEEDED`, reboot once with Filesystem Protections disabled (`0x0002` or `0x0003`) so the installer can write `/Library/GPUBundles`.

### 3. Install and reboot

macOS protects `/Library/GPUBundles` (`SF_RESTRICTED`) even from `root` while Full SIP (`0x00000000`) is active. On a Full SIP host, click **Temporarily Unlock Filesystem Protection (0x0002)** in `Garnet.app` (or run `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist`) and reboot before installing, upgrading, or uninstalling. Afterward, click **Re-lock Full SIP (0x00000000) in OpenCore** (or `garnetctl sip lock`) and reboot into Full SIP, or leave SIP unlocked if you prefer.

If you are migrating from a `v0.2.0` AuxKC install to BootKC, uninstall the old `/Library/Extensions/Garnet*.kext` first while `SIP 0x0003` is active (`sudo /Applications/Garnet.app/Contents/Resources/garnetctl uninstall`), install BootKC, then optionally lock SIP back to `0x00000000`.

1. Open **Garnet.app -> Install / Uninstall**, pick **BootKC** (or **AuxKC**), wait for `READY`, and click **Install / Upgrade Driver...**. The RADV Vulkan ICD is checked by default. On unverified Navi 48 SKUs, check **Enable experimental Navi 48 support** first.

   ```sh
   # BootKC (recommended; add --without-vulkan to skip ICD, --experimental-navi48 for unverified SKUs)
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc

   # AuxKC (compatibility mode)
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode auxkc
   ```

2. Reboot into macOS and verify driver health:

   ```sh
   /Applications/Garnet.app/Contents/Resources/garnetctl verify
   ```

3. For system-wide AV1 and VP9 decode, open `/Applications/Garnet.app` once and enable Garnet under **System Settings -> General -> Login Items & Extensions -> Media Extensions**.

### Troubleshooting, uninstall, and recovery

| Task | GUI or CLI action |
| --- | --- |
| Exclude one app from Metal | Drag the `.app` into **Garnet.app -> Status & Denylist**, or run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`. |
| Export diagnostics | Export from **Status & Denylist**, or run `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`. |
| Rebuild AuxKC (compatibility mode) | Run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux` (add `--dry-run` to preview) for a transactional rebuild with rollback. |
| Reset automatic boot watchdog | After two incomplete boots in a row, Garnet parks on the third boot so macOS reaches a safe desktop (15 seconds on a healthy desktop clears the counter; hardware UEFI NVRAM is required). Reset in **Status & Denylist** or run `sudo garnetctl watchdog reset` and reboot. |
| Recover from OpenCore Picker | Choose **Garnet: Safe Boot & Recovery** (`GarnetRecover.efi`): `[1] Safe Boot Once` disables Garnet via NVRAM for one boot without touching EFI files; `[2] Safe Boot & Uninstall Garnet` backs up the current config to `config.plist.garnet-before-recover`, restores `config.plist.garnet-pre-garnet`, and uninstalls Garnet on the next boot (logged to `/Library/Logs/Garnet/recovery-complete.txt`). macOS Safe Mode (`-x`) also bypasses Garnet automatically. |
| Uninstall manually | Ensure FS-SIP is unlocked (`0x0002` or `0x0003`) so `/Library/GPUBundles` can be removed, click **Install / Uninstall -> Uninstall Garnet...** (or `sudo garnetctl uninstall`), mount your EFI partition, and click **OpenCore Assistant -> Restore OpenCore...** (or `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`, adding `--strip-only` if no baseline backup exists). `restore-oc` never removes `Lilu.kext` or `AMFIAnchor.kext`. |

## Architecture and runtime controls

```text
  Metal / OpenGL / Vulkan / OpenCL / VideoToolbox / CoreAudio apps
         │                        │                         │
         ▼                        ▼                         ▼
  /Library/GPUBundles/       libvulkan_radeon.dylib    GarnetDisplayAudio.driver
  GarnetMetal.bundle         (Mesa RADV Darwin +       (/Library/Audio/Plug-Ins/HAL)
  (libgarnetxlate.dylib,      VK_EXT_metal_surface,         │
   libgarnetvt.dylib,         optional AFMF / Zink / CL)    │
   GarnetVADriver.bundle)         ▲                         │ GarnetHDAUUserClient
         │                        │ IOConnectCallMethod     │
         ▼                        │ ('GRNT' ABI 2.1)        │
  GarnetAccel.kext (BootKC in EFI/OC/Kexts/, or AuxKC in /Library/Extensions)
         │  GarnetAccelerator attached directly to IOPCIDevice
         ▼
  Garnet.kext (BootKC + /Library/Application Support/Garnet/firmware/, or AuxKC)
         ▲
         │  Early 64-bit Full-BAR (8/16/32 GiB) enumeration (Full-BAR mode only)
  GarnetPCIBarCompat.kext (OpenCore EFI/OC/Kexts/)
```

`Garnet.kext` owns PCIe BAR setup, IP discovery, external SHA-256 or embedded microcode loading, VMIDs, 2 MiB huge pages, sparse page tables, NBIF 6.3.1 / HDP 7.0 coherency flushes, GFX12 DCC, MES 12.1 user-mode queues, async compute and SDMA rings, 64-bit timeline syncobjs, VCN 5.0 queues, `RLC_REFCLK` timestamps, SMUIO Golden TSC `garnet_trace_ring` capture, `GarnetHDAU` HD Audio DMA (`1002:ab40`), and DCN 4.01 modesetting with DDC/CI EDM brightness and double-buffered hardware cursor. `GarnetAccel.kext` attaches directly to `IOPCIDevice` in both BootKC (dynamic `LC_SYMTAB` late-binding) and AuxKC (15-class `IOAcceleratorFamily2` layout fingerprints) modes.

Silicon targets covered by the codebase are Navi 44 (`1002:7590`, `gfx1200`, `GC 12.0.0`, `MP0 14.0.2`, `SDMA 7.0.0`) and Navi 48 (`1002:7550` and non-kicker `1002:7551`, `gfx1201`, `GC 12.0.1`, `MP0 14.0.3`, `SDMA 7.0.1`; kicker `1002:7551 rev 0xC8` is blocked).

<details>
<summary>Boot arguments and runtime environment variable reference</summary>

| Category | Flags |
| --- | --- |
| Emergency and feature disable switches (`=0`) | `garnet=0` (`Garnet.kext`), `garnet-aux=0` (`GarnetAccel.kext`), `garnet-rebar-compat=0` (Full-BAR helper), `garnet-watchdog=0` (boot watchdog), `garnet-apps=0` (Metal limited to `WindowServer`), `garnet-mes-umq=0` (MES 12.1 user-mode queues; reverts to legacy KCQ), `garnet-pat-wc=0` (`IA32_PAT` PA6=WC), `garnet-pcie-atomic=0` (PCIe AtomicOps), `garnet-vcn=0` (VCN 5.0), `garnet-vt=0` (VideoToolbox routing), `garnet-jpeg=0` (JPEG 5.0 decode), `garnet-gva=0` (AppleGVA `GarnetVADriver.bundle`), `garnet-dmcub-fw=0` (DAL DMCUB firmware; keeps VBIOS DMUB), `garnet-dual-display=0` (automatic DP+HDMI dual display), `garnet-dmubcmd=0` (DMUB command submission), `garnet-vrr=0` (VRR/FreeSync), `garnet-mst=0` (DP MST), `garnet-fb30=0` (force 8-bit SDR), `garnet-hdradv=0` / `garnet-hdr10=0` (HDR10), `garnet-scaler=0` (CoreDisplay scaled HiDPI), `garnet-audio=0` (DP/HDMI audio), `garnet-ddc=0` / `garnet-i2c=0` (DDC/CI control only; PCM audio stays on), `garnet-ddc-edm=0` (System Settings brightness capability tag), `garnet-disp=0` (emergency BootKC display kill-switch) |
| Opt-in and override boot arguments | `garnet-apps-allowlist=1` (strict app allowlist), `garnet-odm=1` / `=0` (2:1 ODM combine; auto when required), `garnet-hdmi-frl=1` (HDMI 2.1 FRL, gated off), `garnet-s3=1` (ACPI S3 sleep), `garnet-gfxoff=1` (GFXOFF idle gating), `garnet-subvp=1` / `garnet-subvp-stage=4` (SubVP, deprecated / opt-in), `garnet-runpm=1` (BAMACO/BACO runtime PM), `garnet-boot-hang-reboot=1` / `garnet-boot-timeout=<sec>` (boot-hang watchdog reboot) |
| Userspace environment variables | `GARNET_SHARED_VRAM=auto` (Full-BAR default; `=0` forces GTT, `=1` forces BAR0 VRAM), `GARNET_WSI_PRESENT_MODE=vram-shadow` (`iosurface` or `metal` overrides), `GARNET_WSI_ZERO_COPY=0` (Metal blit fallback), `GARNET_METAL4=0` (disables Metal 4), `GARNET_DYNAMIC_RENDERING=0`, `GARNET_HIC=0` / `GARNET_NO_HIC=1`, `GARNET_DESC_BUFFER=0`, `GARNET_SHADER_OBJECT=0`, `GARNET_SDMA_BLIT=0`, `GARNET_RT_CURVES=0`, `GARNET_NO_DGC=1`, `GARNET_UNIFIED_LAYOUT=1` (opt-in), `GARNET_NATIVE_PM4=1` (opt-in), `GARNET_VCN_NATIVE=0` (disables Direct Native VCN 5.0 in AppleGVA / `garnet_vt_engine.c` and falls back to RADV Vulkan Video), `GARNET_METALFX_BACKEND=apple` (reverts to Apple MetalFX), `GARNET_MLFG_ENABLE=1` (WMMA MLFG), `GARNET_DISPLAY_AUDIO=0` (disables HAL audio plug-in), `GARNET_AFMF=1` (enables Vulkan AFMF layer), `GARNET_GL_ZINK=1` (Zink OpenGL 4.6) |

</details>

More documentation: [BUILDING.md](BUILDING.md), [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md), [docs/INVARIANTS.md](docs/INVARIANTS.md), [docs/README.md](docs/README.md), [GLOSSARY.md](GLOSSARY.md), [CHANGES.md](CHANGES.md), [tools/rdna4/README.md](tools/rdna4/README.md), and [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md).

## Building from source

Binary firmware and upstream forks are not stored in this repository. Prepare these inputs before building:

| Dependency | Source / revision | Purpose |
| --- | --- | --- |
| `MacKernelSDK` | Acidanthera `05094e5e88cec7caedbfb35e8449ed0db94bf95b` | Kernel SDK (`MKSDK`) for `Garnet.kext` and `GarnetAccel.kext` |
| `linux-firmware` | Upstream Linux firmware tree | Navi 44 and Navi 48 microcode copied into `src/garnet/firmware/` |
| [Mesa RADV Darwin](https://github.com/InSnh-Gd/mesa) | Pinned commit in [deps/deps.lock](deps/deps.lock) | `build-radv.sh` (needs `glslangValidator` >= 12.2, `meson`, `ninja`) |
| [metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan) | Pinned commit in [deps/deps.lock](deps/deps.lock) | `build-xlate.sh` (needs Rust >= 1.87) |
| Khronos `Vulkan-Loader` and `GLFW` | Pinned commits in [deps/deps.lock](deps/deps.lock) | Native Vulkan loader (`build-vulkan-loader.sh`) and Zink OpenGL helper (`build-zink-gl.sh`) |
| macOS 26.x kernel collection | `BootKernelExtensions.kc` / `SystemKernelExtensions.kc` | Layout generation via `tools/ioaccel-layout/` (`GARNET_KC_WORK` / `GARNET_LAYOUT_OUT`) |

Fetch the pinned external repositories with [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh), then point `GARNET_MESA_SRC` and `GARNET_M2V_SRC` at those checkouts. Full build instructions live in [BUILDING.md](BUILDING.md) and [tools/rdna4/README.md](tools/rdna4/README.md).

Quick kext build (on macOS, or cross-compiled on Linux with `clang` and cctools `ld64`):

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi44 MKSDK=/path/to/MacKernelSDK all
```

Full macOS release payload and `.dmg` covering both Navi 44 and Navi 48:

```sh
CHIPS="navi48 navi44" bash tools/fetch-firmware.sh /path/to/linux-firmware
RDNA4_RELEASE=1 CHIPS="navi48 navi44" tools/rdna4/build-all.sh OUT_DIR
tools/rdna4/build-release-dmg.sh OUT_DIR/payload OUT_DIR/dmg
```

To build with `AMFIAnchor` signing instead of ad-hoc (`amfi=0x80`), create an out-of-repo signing CA with `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` and pass `GARNET_SIGN_CA_DIR=~/garnet-signing-ca` (plus optional `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`; requires `rcodesign`) to `build-all.sh`.

<details>
<summary>Repository layout</summary>

| Path | Contents |
| --- | --- |
| `src/garnet` | Core GPU, display, and HD Audio kext (`Garnet.kext`) |
| `src/garnet-accel` | macOS `IOAcceleratorFamily2` integration kext (`GarnetAccel.kext`) |
| `src/garnet-pci-compat` | Early OpenCore Full-BAR helper (`GarnetPCIBarCompat.kext`) |
| `src/garnet-recover-efi` | Standalone UEFI OpenCore Picker recovery tool (`GarnetRecover.efi`) |
| `src/garnet-metal` | `GarnetMetal.bundle` (modular `core/` and `pm4/` runtime over RADV, Metal 2/3/4, ray tracing, OpenGL bridge) |
| `src/garnet-display-audio` | CoreAudio HAL plug-in for DP/HDMI audio (`GarnetDisplayAudio.driver`) |
| `src/garnet-gl` | Optional Zink OpenGL 4.6 runtime, GLFW 3.4 EGL helpers, and Wine WGL support |
| `src/garnet-vt` | In-process VideoToolbox and VCN 5.0 / JPEG 5.0 codec engine (`libgarnetvt.dylib`) |
| `src/garnet-media-ext` | System-wide CA-signed AV1/VP9 MediaExtension decoder (`GarnetVideoDecoder.appex`) |
| `src/garnet-va-gva` | AppleGVA H.264/HEVC bridge (`GarnetVADriver.bundle`) |
| `src/garnet-fx` | MetalFX upscaling and frame-generation bridge (FSR 3.1.6, WMMA MLFG, external v1 plug-ins) |
| `src/garnet-afmf` | Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`) |
| `src/garnet-opencl` | Standalone OpenCL 3.0 ICD runtime over Vulkan 1.4 |
| `src/garnet-tet-cages` | Tetrahedral cage interpolation library and Metal shaders |
| `src/garnet-app` | `Garnet.app` GUI installer, `garnetctl` CLI (26 subcommands), and unit tests |
| `src/dcn41` | DCN 4.01 display register definitions and write allowlist |
| `sdk/` | Public ABI headers (`v1`) for external MetalFX and AFMF plug-ins |
| `examples/` | Standalone Vulkan 1.4, Metal 3/4, and FX plug-in demos (`dgf-mesh`, `ntbc`, `gi-nrc`, `fx-plugin-template`) |
| `deps/deps.lock` | Pinned Mesa RADV Darwin, `metal2vulkan`, Vulkan-Loader, and GLFW commits |
| `tools/` | Build scripts, `.dmg` packager, layout tools, firmware importer, and test suites |
| `docs/` | [Documentation index](docs/README.md), architecture map, invariants ledger, and ADRs |

</details>

## Credits and licenses

Garnet is licensed under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnetxlate.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) pinned in [deps/deps.lock](deps/deps.lock); no LGPL source lives in this repository. Verbatim copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0), [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0), and the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Release builds bundle the selected AMD GPU microcode under `LICENSE.amdgpu`; no binary firmware is stored in this tree.

Garnet builds on open-source work from [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless), [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x), [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT), and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later). See [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) and [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) for full attributions and license texts. AMD, Apple, Khronos, and Mesa do not sponsor or endorse Garnet.
