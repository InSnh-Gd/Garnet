# Garnet

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS 26 graphics and display driver for AMD Radeon RX 9000 series (RDNA 4) cards on x86_64 OpenCore systems. It works on its own without `Lilu.kext` or external display plugins.

> [!WARNING]
> Garnet drives GPU hardware directly. A mismatched macOS version, unsupported card, or faulty build can freeze the machine, trigger a reboot, or produce blank or corrupted video. Use it only on a dedicated machine you can recover, at your own risk; see [LICENSE](LICENSE).

## Highlights

- **Metal 3 and Metal 4 GPU acceleration**: Full desktop and app acceleration with Metal 4 enabled by default for apps (while `WindowServer` stays on Metal 3), hardware ray tracing with motion blur, and RDNA 4 matrix compute (WMMA).
- **Built-in AMD FSR 3.1.6 for MetalFX**: Automatically backs MetalFX spatial scaling, temporal upscaling, and frame generation out of the box, with optional plugin support for external FSR 4 providers.
- **OpenGL 4.1 and Vulkan 1.4 acceleration**: Hardware OpenGL for macOS apps and games (verified on Minecraft across OpenGL, Vulkan, and MoltenVK), plus optional RADV Vulkan support.
- **Hardware video decode and encode**: H.264, HEVC, AV1, and VP9 decode and H.264, HEVC, and AV1 encode, with an embedded macOS MediaExtension for system-wide AV1/VP9 playback and VideoToolbox acceleration.
- **High-refresh displays, 10-bit color, HDR10, audio, and dual monitors**: Gated default-on 10-bit SDR and HDR10 on DisplayPort and HDMI (including paired HDR10 sibling modes for high-refresh DisplayID/CVT-RB2 timings), DSC, DisplayPort/HDMI audio (`GarnetDisplayAudio.driver`), double-buffered 128x128 hardware cursors, opt-in scaled HiDPI (`garnet-scaler=1`), experimental dual display, GPU temperature/fan telemetry, and sleep safeguards.
- **Simple setup, Full SIP BootKC, and safe recovery**: No `Lilu.kext` or extra boot arguments required for basic setup, guided `Garnet.app` installer supporting both AuxKC (`SIP 0x0003`) and Full SIP (`0x00000000`) BootKC modes while preserving OpenCore `SecureBootModel`, per-app launch profiles (`garnetctl app-profile`), sandbox-safe persistent shader caching, default `AMFIAnchor` signing when `Lilu.kext` and a CA-signed payload are present, `garnetctl verify` health check and `garnetctl rebuild-aux`, automatic boot watchdog, and one-key `GarnetRecover.efi` recovery in OpenCore.

## Supported GPUs

| Graphics card | PCI ID | Status |
| --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Verified on real hardware |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Ready in code, awaiting real-hardware tests |
| Radeon RX 9070 XT / RX 9070 (16 GB), RX 9070 GRE (12 GB) | `1002:7550` | Experimental, awaiting real-hardware tests |
| Radeon AI PRO R9700 (32 GB, non-kicker) | `1002:7551` | Experimental, awaiting real-hardware tests (`rev 0xC8` R9600D kicker blocked) |

The release installer ships firmware for both Navi 44 and Navi 48 (embedded in `Garnet.kext` for AuxKC, or staged under `/Library/Application Support/Garnet/firmware/` for Full SIP BootKC) and picks the right set at boot. Current macOS 26.x support is verified on build `25G332`.

## Known limits

- **Untested cards**: RX 9060 XT 8 GB, the RX 9070 series (`1002:7550`), and non-kicker AI PRO R9700 (`1002:7551`) have not finished physical hardware testing yet. The Radeon AI PRO R9600D kicker revision (`1002:7551 rev 0xC8`) is not supported.
- **Experimental display and audio features**: DisplayPort/HDMI audio is enabled by default (`garnet-audio=0` disables it; `garnet-ddc=0`/`garnet-i2c=0` disable DDC volume/mute I/O only without stopping PCM playback). Scaled HiDPI synthesis (`garnet-scaler=1`), VRR/FreeSync (`garnet-vrr=1`), 2:1 ODM combine (`garnet-odm=1`), DisplayPort MST (`garnet-mst=1`), and HDMI 2.1 FRL modesetting (`garnet-hdmi-frl=1`) are opt-in and pending full hardware verification. Multi-display beyond two outputs is still experimental.
- **Optional compute APIs**: The standalone OpenCL 3.0 ICD (`src/garnet-opencl`) runs over Vulkan 1.4 and is pending live macOS hardware verification. Apple Silicon-specific Metal families (`Apple1` to `Apple10`) remain out of scope.

## Installation

> [!IMPORTANT]
> You need a bare-metal x86_64 PC running macOS 26.x. RX 9060 XT (`1002:7590`) passes preflight automatically; RX 9070 cards (`1002:7550`) and non-kicker AI PRO R9700 (`1002:7551`) require turning on experimental Navi 48 support. Virtual machines, Apple Silicon Macs, multiple RDNA 4 GPUs in one host, and kicker `1002:7551 rev 0xC8` (R9600D) are blocked by preflight. Mount your EFI partition before configuring OpenCore.

> [!NOTE]
> **Single RDNA 4 dGPU + headless Intel/AMD iGPU**: Preflight allows a single RDNA 4 GPU alongside an integrated GPU. Set BIOS **Primary Display / Initial Display Output = PCIe / PEG** so the RDNA 4 card owns the display path. On Intel platforms, enable OpenCore `Kernel -> Quirks -> DisableIoMapper = true` (or pass `dart=0`) for VT-d DMA safety; on `iMac19,1`, `iMac20,1`, or `iMac20,2` SMBIOS, keep `WhateverGreen.kext` and `agdpmod=pikera`. If you keep an Intel iGPU for Quick Sync legacy GVA decode/encode, pass `garnet-gva=0` so `GarnetVADriver.bundle` does not claim AppleGVA.

> [!WARNING]
> Before installing any macOS Software Update (even a minor update), disable Garnet with `garnet=0` or uninstall it first. macOS updates rebuild the kernel cache and can break compatibility until a matching release is ready.

### Step 1: BIOS and app setup

1. In your motherboard BIOS, enable **Above 4G Decoding** and **Re-Size BAR Support**, disable **CSM**, and (if an iGPU is enabled) set **Primary Display = PCIe / PEG**.
2. Download `Garnet-<version>-RDNA4-macOS26.dmg` from Releases and drag `Garnet.app` into `/Applications`.
3. Clear macOS quarantine (or right-click **Open**) and start `Garnet.app`:

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### Step 2: Configure OpenCore

1. Mount your EFI partition.
2. In **Garnet.app -> OpenCore Assistant**, choose the BAR mode recommended on the main screen (`Full-BAR (8/16/32 GiB)` or `256 MiB Small-BAR`), select an install mode, and review the AMFI mode:
   - **Install mode**:
     - **AuxKC (SIP `0x0003`, SSV Sealed)**: Installs `Garnet.kext` and `GarnetAccel.kext` into `/Library/Extensions` and the Auxiliary Kernel Collection.
     - **Full SIP BootKC (SIP `0x00000000`, zero AuxKC)**: Injects late-binding `Garnet.kext` and `GarnetAccel.kext` from `EFI/OC/Kexts/`, keeps `/Library/GPUBundles` on the Data volume, and stages externalized GPU firmware under `/Library/Application Support/Garnet/firmware/`.
   - **AMFI mode**:
     - **AMFIAnchor (AMFI Enabled)** is selected by default when you use a CA-signed payload and `Lilu.kext` is present in `EFI/OC/Kexts/` (with `AMFIAnchor.kext` in `EFI/OC/Kexts/` or bundled in the payload).
     - Otherwise **Legacy (`amfi=0x80`)** is selected.
3. Click **Configure OpenCore…** and pick your mounted `EFI` folder or `EFI/OC/config.plist` (CLI: `/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc --mode full --config /Volumes/EFI/EFI/OC/config.plist`; add `--install-mode bootkc` for Full SIP BootKC; omit `--amfi` to auto-select `anchor` when `Lilu.kext` and a CA-signed payload are present, or pass `--amfi anchor` / `--amfi legacy` explicitly). Garnet saves a timestamped backup and an untouched pre-Garnet baseline (`config.plist.garnet-pre-garnet`), copies the helper files it needs, and validates the result.
4. If preflight reports `SIP SETUP NEEDED`, reboot once so the updated `csr-active-config` takes effect.

### Step 3: Install and reboot

1. Open **Garnet.app -> Install / Uninstall**, wait for `READY`, and click **Install / Upgrade Driver…** (on `1002:7550` or non-kicker `1002:7551`, turn on **Enable experimental Navi 48 support** first). Check the Vulkan option if you also want the RADV Vulkan driver. CLI equivalent: `sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --with-vulkan` (add `--mode bootkc` for Full SIP BootKC, and `--experimental-navi48` on `1002:7550` / non-kicker `1002:7551`).
2. Reboot into macOS. Run `/Applications/Garnet.app/Contents/Resources/garnetctl verify` to confirm everything is healthy.
3. For system-wide AV1 and VP9 video decode, open `/Applications/Garnet.app` once, then turn on Garnet under **System Settings -> General -> Login Items & Extensions -> Media Extensions**.

### Troubleshooting, uninstall, and recovery

- **Exclude a problem app**: Drag any `.app` into **Garnet.app -> Status & Denylist**, or run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`.
- **Export diagnostics**: Click export in **Status & Denylist**, or run `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`.
- **Rebuild AuxKC**: After repairing `/Library/Extensions` or checking kernel layout compatibility, run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux` (add `--dry-run` to preview) for a transactional Auxiliary Kernel Collection rebuild with rollback.
- **Automatic boot watchdog**: If macOS fails to finish booting twice in a row, Garnet automatically pauses itself on the third boot so you can reach a safe desktop. Once a healthy boot stays up for 15 seconds, the counter resets. Hardware UEFI NVRAM is required for persistence across reboots (boards with RAM-backed NVRAM should use `GarnetRecover.efi` below). If Garnet is paused, click **Reset Watchdog & Re-enable** in **Status & Denylist** (or run `sudo garnetctl watchdog reset`) and reboot.
- **OpenCore recovery menu (`GarnetRecover.efi`)**: Pick **Garnet: Safe Boot & Recovery** from the OpenCore boot picker:
  - `[1] Safe Boot Once`: Temporarily disables Garnet for one boot via NVRAM without touching any files on your EFI partition.
  - `[2] Safe Boot & Uninstall Garnet`: Saves your current OpenCore config as `config.plist.garnet-before-recover`, restores `config.plist.garnet-pre-garnet` on the booted EFI partition, and automatically uninstalls Garnet on the next safe desktop boot (logging to `/Library/Logs/Garnet/recovery-complete.txt`). If no valid backup exists, your EFI partition is left untouched.
- **Manual uninstall**: Click **Garnet.app -> Install / Uninstall -> Uninstall Garnet…** (or `sudo garnetctl uninstall`), then mount your EFI partition and click **OpenCore Assistant -> Restore OpenCore…** (or `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`, adding `--strip-only` if no baseline backup exists). `restore-oc` never removes `Lilu.kext` or `AMFIAnchor.kext`.

## Building from source

Binary firmware and upstream forks are not stored in this repository. Before building, prepare:

| Dependency | Source / revision | Purpose |
| --- | --- | --- |
| `MacKernelSDK` | Acidanthera `05094e5e88cec7caedbfb35e8449ed0db94bf95b` | Kernel SDK (`MKSDK`) for `Garnet.kext` and `GarnetAccel.kext` |
| `linux-firmware` | Upstream Linux firmware tree | Navi 44 / Navi 48 GPU microcode copied into `src/garnet/firmware/` |
| [Mesa RADV Darwin](https://github.com/InSnh-Gd/mesa) | Locked commit in `deps/deps.lock` | `build-radv.sh` (needs `glslangValidator` >= 12.2, `meson`, `ninja`) |
| [metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan) | Locked commit in `deps/deps.lock` | `build-xlate.sh` (needs Rust >= 1.87) |
| macOS 26.x kernel collection | `BootKernelExtensions.kc` / `SystemKernelExtensions.kc` | Layout generation via `tools/ioaccel-layout/` (`GARNET_KC_WORK` / `GARNET_LAYOUT_OUT`) |

Fetch the pinned Mesa and `metal2vulkan` revisions with [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh), then point `GARNET_MESA_SRC` and `GARNET_M2V_SRC` at those checkouts. Full instructions are in [BUILDING.md](BUILDING.md) and [tools/rdna4/README.md](tools/rdna4/README.md).

Quick kext build (on macOS, or cross-compiled from Linux with `clang` and cctools `ld64`):

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi44 MKSDK=/path/to/MacKernelSDK all
```

For a complete macOS payload and `.dmg` covering both Navi 44 and Navi 48:

```sh
CHIPS="navi48 navi44" bash tools/fetch-firmware.sh /path/to/linux-firmware
RDNA4_RELEASE=1 CHIPS="navi48 navi44" tools/rdna4/build-all.sh OUT_DIR
tools/rdna4/build-release-dmg.sh OUT_DIR/payload OUT_DIR/dmg
```

To build with `AMFIAnchor` signing instead of ad-hoc (`amfi=0x80`), create an out-of-repo signing CA with `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` and pass `GARNET_SIGN_CA_DIR=~/garnet-signing-ca` (plus optional `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`; requires `rcodesign`) to `build-all.sh`.

### Repository layout

| Path | Contents |
| --- | --- |
| `src/garnet` | Core GPU, display, and HD Audio kext (`Garnet.kext`) |
| `src/garnet-accel` | macOS `IOAcceleratorFamily2` integration kext (`GarnetAccel.kext`) |
| `src/garnet-pci-compat` | Early OpenCore Full-BAR helper (`GarnetPCIBarCompat.kext`) |
| `src/garnet-recover-efi` | Standalone UEFI OpenCore Picker recovery tool (`GarnetRecover.efi`) |
| `src/garnet-metal` | `GarnetMetal.bundle` (Metal 3/4, ray tracing, OpenGL bridge) |
| `src/garnet-display-audio` | CoreAudio HAL plug-in for DP/HDMI audio (`GarnetDisplayAudio.driver`) |
| `src/garnet-gl` | Optional Zink OpenGL-on-Vulkan routing libraries and tests |
| `src/garnet-vt` | In-process VideoToolbox Vulkan Video bridge (`libgarnetvt.dylib`) |
| `src/garnet-media-ext` | System-wide AV1/VP9 MediaExtension decoder (`GarnetVideoDecoder.appex`) |
| `src/garnet-va-gva` | Legacy AppleGVA H.264/HEVC bridge (`GarnetVADriver.bundle`) |
| `src/garnet-fx` | MetalFX upscaling/frame-generation bridge and external provider interface |
| `src/garnet-afmf` | Experimental opt-in Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`) |
| `src/garnet-opencl` | Standalone OpenCL 3.0 ICD runtime over Vulkan 1.4 |
| `src/garnet-tet-cages` | Tetrahedral cage interpolation library and Metal shaders |
| `src/garnet-app` | `Garnet.app` GUI installer, `garnetctl` CLI, and unit tests |
| `src/dcn41` | DCN 4.01 display register definitions and write allowlist |
| `sdk/` | Public C11 ABI headers (`v1`) for external MetalFX and AFMF plugins |
| `examples/` | Standalone Vulkan 1.4, Metal 3/4, and FX plugin demos (`dgf-mesh`, `ntbc-decode`, `gi-nrc-shootout`, `fx-plugin-template`) |
| `deps/deps.lock` | Pinned Mesa RADV Darwin and `metal2vulkan` commits |
| `tools/` | Build scripts, `.dmg` packager, layout tools, firmware importer, and tests |
| `docs/` | [Documentation index](docs/README.md) and subsystem specifications |

## Technical details and feature breakdown

### Architecture

```text
  Metal / OpenGL / Vulkan / VideoToolbox / CoreAudio apps
         │                     │                       │
         ▼                     ▼                       ▼
  /Library/GPUBundles/    libvulkan_radeon.dylib   GarnetDisplayAudio.driver
  GarnetMetal.bundle      (Mesa RADV Darwin +      (/Library/Audio/Plug-Ins/HAL)
  (libgarnetxlate.dylib,   VK_EXT_metal_surface)       │
   libgarnetvt.dylib)      ▲                           │
         │                 │ IOConnectCallMethod       │ GarnetHDAUUserClient
         ▼                 │ ('GRNT' user client)      │
  GarnetAccel.kext (AuxKC in /Library/Extensions, or Full SIP BootKC in EFI/OC/Kexts/)
         │  GarnetAccelerator attached directly to IOPCIDevice
         ▼
  Garnet.kext (AuxKC in /Library/Extensions, or Full SIP BootKC + /Library/Application Support/Garnet/firmware/)
         ▲
         │  Early 64-bit Full-BAR (8/16/32 GiB) enumeration (Full-BAR mode only)
  GarnetPCIBarCompat.kext (OpenCore EFI/OC/Kexts/)
```

- **Kernel stack**: `Garnet.kext` handles PCIe BAR bring-up, on-die IP discovery, embedded or externalized firmware loading, VMIDs, 2 MiB huge pages, sparse page tables with write-combined batched PTE updates and out-of-lock host-import unpinning, HDP 7.0 / NBIF 6.3.1 coherency flushes, GFX12 DCC, dedicated async compute queues, VCN 5.0 queues, `RLC_REFCLK` GPU timestamps, async submit-path SMU power hints with temperature/fan telemetry, `GarnetHDAU` HD Audio DMA (`1002:ab40`), and DCN 4.01 modesetting, gated DP/HDMI 10-bit & HDR10 (including paired built-in HDR10 sibling IDs for DisplayID/CVT-RB2 timings), opt-in scaled HiDPI (`garnet-scaler=1`), and double-buffered OTG-locked 128x128 hardware cursors. `GarnetAccel.kext` attaches directly to `IOPCIDevice` (in both AuxKC and Full SIP BootKC modes) and verifies macOS `IOAcceleratorFamily2` layout fingerprints across macOS 26.x.
- **Userspace graphics & audio**: Mesa RADV Darwin compiles `libvulkan_radeon.dylib` with ACO over `'GRNT'` and adds `VK_EXT_metal_surface`, calibrated timestamps (`VK_EXT_calibrated_timestamps`), and Vulkan Video decode/encode. `GarnetMetal.bundle` (installed in `/Library/GPUBundles/`) subclasses `MTLIOAccelDevice` over RADV, routes app RenderTarget `IOSurface` textures through pooled `OPTIMAL` VRAM with async import teardown, supports Full-BAR Shared buffer VRAM residency (`GARNET_SHARED_VRAM`) and Vulkan WSI `vram-shadow` GPU handoff (`GARNET_WSI_PRESENT_MODE=vram-shadow`, default on for Full-BAR `WindowServer`; `GARNET_WSI_ZERO_COPY=0` disables zero-copy and `vram-shadow` for legacy Metal blit fallback), and loads `libgarnetxlate.dylib` (Rust `metal2vulkan` translator) to lower Metal AIR to SPIR-V. `GarnetDisplayAudio.driver` maps `GarnetHDAU` shared PCM buffers for DP/HDMI audio playback and bridges CoreAudio volume/mute to monitor DDC/CI (`garnet-ddc=0`/`garnet-i2c=0` disable DDC volume/mute I/O only).
- **Metal 3/4 and ray tracing**: Supports `MTL4CommandQueue`, `MTL4CommandBuffer`, `MTL4CommandAllocator`, unified argument tables, placement-sparse queue mappings, multi-command-buffer suspending/resuming render passes, tensor copies, indirect GPU compute dispatches, `MTL4Compiler` stitching/linking/specialization, binary archive and pipeline dataset serialization, hardware GFX12 WMMA `matmul2d` (`FP16`/`BF16`/`INT8`/`UINT8`) plus opt-in MPS Conv2D WMMA (`GARNET_MPS_WMMA=1`), multi-level ray-tracing acceleration structures with default-on primitive motion blur, Raster Order Groups, and synthetic reflection fallback for stripped `.metallib` shaders.
- **MetalFX and upscaling**: Bundles 1,485 AMD FidelityFX FSR 3.1.6 compute shaders behind `MTLFXSpatialScaler`, `MTLFXTemporalScaler`, `MTLFXFrameInterpolator`, and `MTL4FX` scalers with automatic routing (`GARNET_METALFX_BACKEND=apple` falls back to Apple's implementation), plus an external C plugin interface (`sdk/`, `GARNET_FSR4_PROVIDER_PATH`) for native FSR 4 and frame-generation providers.
- **OpenGL and hardware video**: Publishes `IOGLBundleName = "AppleMetalOpenGLRenderer"` with a `GLCoreIR`/`GLESIR` -> LLVM AIR bridge, synthetic AIR reflection fallback for GLIR functions without serialized reflection data, and sRGB `ShaderWrite` views for hardware OpenGL 4.1 outside `WindowServer`. Vulkan Video supports 8-bit H.264, 8/10-bit HEVC, 8/10/12-bit AV1, and 8/10-bit VP9 decode, plus H.264, HEVC (I/P/B), and AV1 encode with EFC RGB conversion and B-frame reordering. `libgarnetvt.dylib` runs on an isolated `VkDevice` (`garnetctl vt-run`), `GarnetVideoDecoder.appex` handles system AV1/VP9 MediaExtension decode, and `GarnetVADriver.bundle` is enabled by default (`garnet-gva=0` disables it) for legacy AppleGVA H.264/HEVC apps.
- **Hardware targets**: Navi 44 (`1002:7590`, `gfx1200`, `GC 12.0.0`, `MP0 14.0.2`, `SDMA 7.0.0`); Navi 48 (`1002:7550` and non-kicker `1002:7551`, `gfx1201`, `GC 12.0.1`, `MP0 14.0.3`, `SDMA 7.0.1`; kicker `1002:7551 rev 0xC8` blocked).
- **Optional and emergency boot arguments** (not needed for normal operation):
  - Disable switches: `garnet=0` (`Garnet.kext`), `garnet-aux=0` (`GarnetAccel.kext`), `garnet-rebar-compat=0` (Full-BAR helper), `garnet-watchdog=0` (boot watchdog), `garnet-apps=0` (Metal limited to `WindowServer`), `garnet-vcn=0` (hardware video), `garnet-vt=0` (VideoToolbox routing), `garnet-gva=0` (disable default-on AppleGVA `GarnetVADriver.bundle`), `garnet-fb30=0` (force 8-bit framebuffer instead of gated default-on 10-bit), `garnet-hdradv=0` / `garnet-hdr10=0` (disable gated default-on DP/HDMI HDR10), `garnet-audio=0` (disable default-on DP/HDMI audio), `garnet-ddc=0` / `garnet-i2c=0` (disable DDC/CI monitor control without stopping DP/HDMI audio playback).
  - Opt-in features: `garnet-apps-allowlist=1` (strict app allowlist), `garnet-scaler=1` (CoreDisplay scaled HiDPI synthesis), `garnet-dual-display=1` (experimental dual display), `garnet-vrr=1` (experimental VRR/FreeSync), `garnet-odm=1` (experimental 2:1 ODM combine), `garnet-mst=1` (experimental DP MST), `garnet-hdmi-frl=1` (experimental HDMI 2.1 FRL modeset), `garnet-s3=1` (ACPI S3 sleep; default `garnet-s3=0` prevents macOS 26 idle-sleep blanking), `garnet-runpm=1` (runtime PM BAMACO/BACO), `garnet-pat-wc=1` (IA32_PAT write-combining).
  - Userspace toggles: `GARNET_METAL4=0` disables Metal 4; `GARNET_METALFX_BACKEND=apple` reverts to Apple MetalFX; `GARNET_SHARED_VRAM=0` forces Shared buffers onto host GTT (`=1` prefers BAR0 VRAM on Full-BAR); `GARNET_WSI_PRESENT_MODE=vram-shadow` selects Vulkan WSI `vram-shadow` presentation (default on for Full-BAR `WindowServer`); `GARNET_WSI_ZERO_COPY=0` disables zero-copy and `vram-shadow` (legacy Metal blit fallback).
- **More documentation**: [BUILDING.md](BUILDING.md) · [docs/README.md](docs/README.md) · [GLOSSARY.md](GLOSSARY.md) · [CHANGES.md](CHANGES.md) · [tools/rdna4/README.md](tools/rdna4/README.md).

## Credits and licenses

Garnet is released under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnetxlate.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) pinned in [deps/deps.lock](deps/deps.lock); no LGPL source lives in this repository. Verbatim copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0), [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0), and the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Release builds bundle the selected AMD GPU firmware under `LICENSE.amdgpu`; no AMD binary firmware is stored in this source tree.

Garnet builds on these open-source projects:

- [Cobalt64](https://github.com/Almosst-DEV/Cobalt64) (MIT): Core RDNA 4 bring-up kext, `'GRNT'` user client, Mesa RADV Darwin backend foundation, `GarnetMetal` bundle design, and `GarnetAccel` layout tooling.
- [RDNA4FB](https://github.com/somestupidgirl/RDNA4FB) (BSD 3-Clause, Copyright (c) 2026 Sunneva N. Mariu): On-die IP discovery (`src/garnet/src/ipdiscovery.*`), BAR5 mapping, and indirect VRAM survey logic.
- [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless): RDNA 4 IP-block initialization sequence references.
- [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x): Optional OpenCore trust-anchor kernel extension interface used to keep macOS AMFI enabled without `amfi=0x80`.
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT) and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later), upstream projects for the pinned forks.

Full third-party license texts and notices are in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt). AMD, Apple, and Cobalt64 do not sponsor or endorse Garnet.
