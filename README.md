# Garnet

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS 26 graphics, display, compute, and video driver for AMD Radeon RX 9000 series (RDNA 4) GPUs on x86_64 OpenCore systems. It runs standalone without `Lilu.kext` or external display plug-ins.

> [!WARNING]
> Garnet talks to GPU hardware directly. A mismatched macOS build, an unsupported card, or a bad build can freeze the machine, reboot it, or output blank or corrupted video. Use it only on a dedicated machine you can recover, at your own risk; see [LICENSE](LICENSE).

## Supported GPUs

| Graphics card | PCI ID | Architecture | Status |
| --- | --- | --- | --- |
| Radeon RX 9060 XT (16 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Verified on hardware |
| Radeon RX 9060 XT (8 GB) | `1002:7590` | Navi 44 (`gfx1200`) | Verified on hardware |
| Radeon RX 9070 XT (16 GB, rev `0xC0`) | `1002:7550` | Navi 48 (`gfx1201`) | Verified on hardware |
| Radeon RX 9070 GRE (12 GB, rev `0xC2`, 192-bit / 48 MiB MALL) | `1002:7550` | Navi 48 (`gfx1201`) | Verified on hardware |
| Radeon RX 9060 (8 GB, rev `0xC7`) | `1002:7590` | Navi 44 (`gfx1200`) | Experimental, unverified on hardware |
| Radeon RX 9070 (16 GB, rev `0xC3`) | `1002:7550` | Navi 48 (`gfx1201`) | Experimental, unverified on hardware |
| Radeon AI PRO R9700 / R9700S (32 GB, rev `0xC0`/`0xC1`) | `1002:7551` | Navi 48 (`gfx1201`) | Experimental, unverified on hardware |
| Radeon AI PRO R9600D kicker (rev `0xC8`) | `1002:7551` | Navi 48 kicker | Blocked by preflight |

The release DMG ships microcode for both Navi 44 and Navi 48 and picks the matching set at boot. Full SIP BootKC mode stages SHA-256 verified firmware files under `/Library/Application Support/Garnet/firmware/`; AuxKC mode embeds them inside `Garnet.kext`. Current macOS 26.x support is verified on build `25G332`. RX 9060 XT 8 GB / 16 GB (`1002:7590`), RX 9070 XT (`1002:7550 rev 0xC0`), and RX 9070 GRE (`1002:7550 rev 0xC2`) pass preflight automatically; unverified Navi 48 SKUs (`1002:7550` other revisions or non-kicker `1002:7551`) require enabling **Enable experimental Navi 48 support** in `Garnet.app` or passing `--experimental-navi48` to `garnetctl install`.

## Core features

The default Garnet `v0.2.5` stack enables the components below out of the box without extra boot arguments.

| Area | Included by default |
| --- | --- |
| Install and security | Primary Full SIP (`0x00000000`) BootKC mode with zero `/Library/Extensions` kexts, bundles in `/Library/GPUBundles`, and external SHA-256 firmware, plus AuxKC (`SIP 0x0003`) compatibility fallback. Preserves OpenCore `SecureBootModel`, auto-selects `AMFIAnchor` when `Lilu.kext` and a CA-signed payload are present, and ships an automatic boot watchdog plus `GarnetRecover.efi` (with Safe Mode `-x` bypass). |
| Metal 2/3/4 and OpenGL 4.1 | Pure C11 core on top of the RADV Vulkan backend in `GarnetMetal.bundle` (plus an opt-in `GARNET_NATIVE_PM4` fast path), Metal 4 on by default for apps (`WindowServer` stays on Metal 3), `GARNET_SHARED_VRAM=auto` on Full-BAR, host-cached staging buffers for IOSurface GPU-to-CPU readback, complete `AppleMetalOpenGLRenderer` pipeline-reflection and indirect stage-in SPI selectors for OpenGL 4.1 apps on Metal, hardware ray tracing with motion blur, and GFX12 WMMA matrix compute. |
| Display and cursor | DCN 4.01 with default-on DAL DMCUB firmware handoff (`garnet-dmcub-fw=0` keeps VBIOS DMUB), DML 2.1 clock planning, DSC, default-on 10-bit SDR and DP/HDMI HDR10 gated by sink EDID (native HDR10 verified live over DisplayPort up to 4K@120Hz), default-on VRR/FreeSync (`garnet-vrr=0`), DP MST (`garnet-mst=0`), automatic DP+HDMI dual display with dynamic single/dual DET0 and UCLK handoff (`garnet-dual-display=0`), default-on CoreDisplay scaled HiDPI synthesis (`garnet-scaler=0`), DDC/CI System Settings and Control Center brightness slider (`garnet-ddc-edm`), and a 128 KiB double-buffered 128x128 hardware cursor. |
| Display audio | `GarnetDisplayAudio.driver` CoreAudio HAL plug-in paired with kernel `GarnetHDAU` (`1002:ab40`) for DP/HDMI audio playback, enabled by default and decoupled from `garnet-ddc=0` and `garnet-i2c=0`. |
| Vulkan 1.4 WSI | RADV Vulkan ICD (`libvulkan_radeon.dylib`) installed by default (uncheck in `Garnet.app` or pass `--without-vulkan` to skip), with `VK_EXT_metal_surface` and Full-BAR default-on `vram-shadow` zero-copy presentation (`GARNET_WSI_PRESENT_MODE=vram-shadow`; set `GARNET_WSI_ZERO_COPY=0` to fall back to Metal blit). |
| Hardware video | VCN 5.0 VideoToolbox acceleration (`libgarnetvt.dylib`) for H.264, HEVC, AV1, and VP9 decode plus H.264, HEVC (I/P/B), and AV1 encode, default-on VCN/JPEG 5.0 hardware decode (`garnet-jpeg=0`), `GarnetVideoDecoder.appex` MediaExtension for system AV1/VP9, and default-on `GarnetVADriver.bundle` (`garnet-gva=0` disables it) for legacy AppleGVA H.264/HEVC apps. |
| Memory, PCIe, and queues | Default-on all-core `IA32_PAT` PA6=WC write-combining (`garnet-pat-wc=0`), verified PCIe AtomicOps requester enablement (`garnet-pcie-atomic=0`), and per-session MES 12.1 user-mode graphics queues (`garnet-mes-umq=0` reverts to legacy KCQ). |
| MetalFX upscaling | 1,485 bundled AMD FidelityFX FSR 3.1.6 shaders backing `MTLFXSpatialScaler`, `MTLFXTemporalScaler`, `MTLFXFrameInterpolator`, and `MTL4FX`, plus a public C11 plugin SDK (`sdk/`) for external FSR 4 and frame-generation providers. |
| App and CLI tools | `Garnet.app` (Install / Uninstall, OpenCore Assistant, Status & Denylist, Apps & Tuning, Vulkan & OpenGL, MetalFX & Plugins) and `garnetctl` with 26 subcommands, including `sip`, `verify`, `rebuild-aux`, `app-profile`, `vulkan`, `opengl`, `cache`, `plugin`, `fx`, and `trace` (Perfetto protobuf capture). |

## Optional and experimental features

These components and toggles stay opt-in or experimental while hardware coverage expands.

| Area | Entry point or flag | Notes |
| --- | --- | --- |
| Zink OpenGL 4.6 | `src/garnet-gl`, `garnetctl opengl` | OpenGL-on-Vulkan routing for macOS and Wine/CrossOver apps. |
| OpenCL 3.0 | `src/garnet-opencl` | Standalone OpenCL 3.0 ICD over Vulkan 1.4; pending live macOS hardware testing. |
| Vulkan AFMF | `src/garnet-afmf`, `GARNET_AFMF=1` | Opt-in Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`). |
| Display toggles | `garnet-odm=1` (`=0` off; auto when mode requires 2:1 ODM), `garnet-hdmi-frl=1` | 2:1 ODM combine (auto when a mode requires it, force with `=1`, disable with `=0`) and HDMI 2.1 FRL (gated off until PHY training is ready). |
| Power toggles | `garnet-s3=1`, `garnet-gfxoff=1`, `garnet-subvp=1`, `garnet-runpm=1` | Opt-in ACPI S3 sleep, GFXOFF idle power-gating, deprecated SubVP high-refresh memory saving, and BAMACO/BACO runtime PM for headless/secondary GPUs. |
| Unverified SKUs and iGPU setups | `--experimental-navi48`, BIOS `Primary Display = PCIe / PEG` | Unverified Navi 44/48 SKUs listed in the GPU table and single-RDNA-4 plus headless iGPU setups described under Installation. |

## Known limits

RX 9060 (`1002:7590 rev 0xC7`), RX 9070 (`1002:7550 rev 0xC3`), and non-kicker Radeon AI PRO R9700 / R9700S (`1002:7551`) have not completed physical hardware testing yet. Radeon AI PRO R9600D (`1002:7551 rev 0xC8`) is blocked.

Native HDR10 is verified live over DisplayPort up to 4K@120Hz. Paired HDR10 sibling modes for DisplayID/CVT-RB2 4K@144Hz and 4K@160Hz, primary HDMI 10-bit/HDR10, VRR, ODM, MST, and multi-display beyond two outputs remain experimental or pending live verification. HDMI 2.1 FRL stays fail-closed until PHY training is implemented.

The standalone OpenCL 3.0 ICD (`src/garnet-opencl`) awaits live macOS testing. Apple Silicon Metal GPU families (`Apple1` to `Apple10`) are out of scope.

## Installation

> [!IMPORTANT]
> Garnet requires a bare-metal x86_64 PC running macOS 26.x. Preflight passes a single RX 9060 XT 8 GB / 16 GB (`1002:7590`), RX 9070 XT (`1002:7550 rev 0xC0`), or RX 9070 GRE (`1002:7550 rev 0xC2`) automatically and accepts unverified Navi 48 SKUs (`1002:7550` other revisions or non-kicker `1002:7551`) once Navi 48 opt-in is enabled. Preflight blocks virtual machines, Apple Silicon Macs, multiple RDNA 4 GPUs in one host, and kicker `1002:7551 rev 0xC8` (R9600D). Mount your EFI partition before configuring OpenCore.

> [!NOTE]
> Single RDNA 4 dGPU with a headless Intel or AMD iGPU: preflight allows one RDNA 4 GPU alongside one integrated GPU. Set BIOS **Primary Display / Initial Display Output = PCIe / PEG** so the RDNA 4 card owns display output. On Intel platforms, enable OpenCore `Kernel -> Quirks -> DisableIoMapper = true` (or pass `dart=0`) for VT-d DMA safety. On `iMac19,1`, `iMac20,1`, or `iMac20,2` SMBIOS, keep `WhateverGreen.kext` and `agdpmod=pikera` (BootKC coexistence with `WhateverGreen.kext` is still unverified live; Ryzen driverless iGPUs work under `MacPro7,1`). If you keep an Intel iGPU for Quick Sync, pass `garnet-gva=0` so `GarnetVADriver.bundle` does not claim AppleGVA; note that `libgarnetvt.dylib` also takes VideoToolbox priority for H.264/HEVC unless `garnet-vt=0` is set.

> [!WARNING]
> Before installing any macOS Software Update (including minor point updates), disable Garnet with `garnet=0` or uninstall it first. System updates rebuild the kernel collection and can break compatibility until a matching release is ready.

### Install modes

| Mode | SIP setting | Where files live | When to use |
| --- | --- | --- | --- |
| Full SIP BootKC (recommended) | `0x00000000` for daily runtime (temporarily `0x0002` or `0x0003` to stage `/Library/GPUBundles`) | Late-binding `Garnet.kext` and `GarnetAccel.kext` in `EFI/OC/Kexts/`, bundles in `/Library/GPUBundles`, external SHA-256 firmware in `/Library/Application Support/Garnet/firmware/` | Primary mode for daily installs on macOS 26.x without modifying `/Library/Extensions` |
| AuxKC (compatibility fallback) | `0x0003` (SSV sealed) | `Garnet.kext` and `GarnetAccel.kext` in `/Library/Extensions` and the Auxiliary Kernel Collection, bundles in `/Library/GPUBundles` | Fallback if your OpenCore setup requires traditional AuxKC loading (`garnetctl rebuild-aux`) |

### 1. Prepare BIOS and Garnet.app

1. In BIOS, enable **Above 4G Decoding** and **Re-Size BAR Support**, disable **CSM**, and set **Primary Display = PCIe / PEG** if an iGPU is enabled.
2. Download `Garnet-<version>-RDNA4-macOS26.dmg` from Releases and drag `Garnet.app` into `/Applications`.
3. Clear macOS quarantine (or right-click **Open**) and launch `Garnet.app`:

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### 2. Configure OpenCore

1. Mount your EFI partition.
2. In **Garnet.app -> OpenCore Assistant**, choose the BAR mode recommended on the main screen (`Full-BAR (8/16/32 GiB)` or `256 MiB Small-BAR`), pick **Full SIP BootKC (0x00000000)** under **Install Mode** (or **AuxKC (SSV-Sealed, SIP 0x0003)** for the fallback mode), and review **AMFI Mode** (`AMFIAnchor` is chosen automatically when a CA-signed payload and `EFI/OC/Kexts/Lilu.kext` are present; otherwise legacy `amfi=0x80` is selected).
3. Click **Configure OpenCore...** and select your mounted `EFI` directory or `EFI/OC/config.plist`. Garnet writes a timestamped backup and a one-time baseline (`config.plist.garnet-pre-garnet`), copies required kexts and `GarnetRecover.efi`, and validates the result.

   CLI equivalents:

   ```sh
   # Full SIP BootKC (recommended)
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode bootkc \
     --config /Volumes/EFI/EFI/OC/config.plist

   # AuxKC compatibility fallback
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode auxkc \
     --config /Volumes/EFI/EFI/OC/config.plist
   ```

   Omit `--amfi` to auto-select `anchor` when `Lilu.kext` and a CA-signed payload are present, or pass `--amfi anchor` or `--amfi legacy` explicitly.

4. If preflight reports `SIP SETUP NEEDED`, reboot once with Filesystem Protections disabled (`0x0002` or `0x0003` for BootKC staging, or `0x0003` for AuxKC) so the installer can write `/Library/GPUBundles`.

### 3. Install and reboot

Full SIP (`0x00000000`) is for daily BootKC runtime, but macOS protects `/Library/GPUBundles` (`SF_RESTRICTED`) even from `root`. On a Full SIP host, use the one-click **Temporarily Unlock Filesystem Protection (0x0002)** button in `Garnet.app` (or `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist`) and reboot before installing, upgrading, or uninstalling `GarnetMetal.bundle`, then click **Re-lock Full SIP (0x00000000) in OpenCore** (or `garnetctl sip lock --config /Volumes/EFI/EFI/OC/config.plist`) and reboot back into Full SIP.

If you are migrating from a `v0.2.0` AuxKC install to Full SIP BootKC, uninstall the old `/Library/Extensions/Garnet*.kext` first while `SIP 0x0003` is still active (`sudo /Applications/Garnet.app/Contents/Resources/garnetctl uninstall`), install BootKC, then switch OpenCore to Full SIP (`0x00000000`).

1. Open **Garnet.app -> Install / Uninstall**, select **Full SIP BootKC (0x00000000)** (or **AuxKC** for fallback mode), wait for `READY`, and click **Install / Upgrade Driver...**. The RADV Vulkan ICD is enabled by default (uncheck if not needed). On unverified Navi 48 SKUs (`1002:7550` other than RX 9070 XT `rev 0xC0` and RX 9070 GRE `rev 0xC2`, or non-kicker `1002:7551`), check **Enable experimental Navi 48 support** first.

   CLI equivalents (Vulkan ICD is installed by default; pass `--without-vulkan` to skip, and add `--experimental-navi48` on unverified `1002:7550` / non-kicker `1002:7551` SKUs):

   ```sh
   # Full SIP BootKC (recommended)
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc

   # AuxKC compatibility fallback
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode auxkc
   ```

2. Reboot into macOS and run `/Applications/Garnet.app/Contents/Resources/garnetctl verify` to check driver health.
3. For system-wide AV1 and VP9 decode, open `/Applications/Garnet.app` once and enable Garnet under **System Settings -> General -> Login Items & Extensions -> Media Extensions**.

### Troubleshooting, uninstall, and recovery

| Task | GUI or CLI action |
| --- | --- |
| Exclude one app from Metal | Drag the `.app` into **Garnet.app -> Status & Denylist**, or run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`. |
| Export diagnostics | Export from **Status & Denylist**, or run `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`. |
| Rebuild AuxKC (fallback mode) | Run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux` (pass `--dry-run` to preview) for a transactional rebuild with rollback. |
| Reset automatic boot watchdog | After two incomplete boots in a row, Garnet pauses on the third boot so macOS reaches a safe desktop (15 seconds on a healthy desktop clears the counter; hardware UEFI NVRAM is required for persistence). Reset from **Status & Denylist** or run `sudo garnetctl watchdog reset`, then reboot. |
| Recover from OpenCore Picker | Choose **Garnet: Safe Boot & Recovery** (`GarnetRecover.efi`): `[1] Safe Boot Once` disables Garnet via NVRAM for one boot without touching EFI files; `[2] Safe Boot & Uninstall Garnet` backs up the current config to `config.plist.garnet-before-recover`, restores `config.plist.garnet-pre-garnet`, and uninstalls Garnet on the next desktop boot (logged to `/Library/Logs/Garnet/recovery-complete.txt`). Booting macOS Safe Mode (`-x`) also bypasses Garnet automatically. |
| Uninstall manually | On a Full SIP host, temporarily disable Filesystem Protections (`0x0002` or `0x0003`, or Recovery) so `/Library/GPUBundles` can be removed, then click **Install / Uninstall -> Uninstall Garnet...** (or `sudo garnetctl uninstall`), mount your EFI partition, and click **OpenCore Assistant -> Restore OpenCore...** (or `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`, adding `--strip-only` if no baseline backup exists). `restore-oc` never removes `Lilu.kext` or `AMFIAnchor.kext`. |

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

Fetch the pinned external repositories with [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh), then point `GARNET_MESA_SRC` and `GARNET_M2V_SRC` at those checkouts. Full build details live in [BUILDING.md](BUILDING.md) and [tools/rdna4/README.md](tools/rdna4/README.md).

Quick kext build (on macOS, or cross-compiled from Linux with `clang` and cctools `ld64`):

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

To build with `AMFIAnchor` signing instead of ad-hoc (`amfi=0x80`), generate an out-of-repo signing CA with `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` and pass `GARNET_SIGN_CA_DIR=~/garnet-signing-ca` (plus optional `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`; requires `rcodesign`) to `build-all.sh`.

### Repository layout

| Path | Contents |
| --- | --- |
| `src/garnet` | Core GPU, display, and HD Audio kext (`Garnet.kext`) |
| `src/garnet-accel` | macOS `IOAcceleratorFamily2` integration kext (`GarnetAccel.kext`) |
| `src/garnet-pci-compat` | Early OpenCore Full-BAR helper (`GarnetPCIBarCompat.kext`) |
| `src/garnet-recover-efi` | Standalone UEFI OpenCore Picker recovery tool (`GarnetRecover.efi`) |
| `src/garnet-metal` | `GarnetMetal.bundle` (pure C11 core on RADV Vulkan, opt-in PM4 fast path, Metal 2/3/4, ray tracing, OpenGL bridge) |
| `src/garnet-display-audio` | CoreAudio HAL plug-in for DP/HDMI audio (`GarnetDisplayAudio.driver`) |
| `src/garnet-gl` | Optional Zink OpenGL 4.6 routing libraries and tests |
| `src/garnet-vt` | In-process VideoToolbox Vulkan Video bridge (`libgarnetvt.dylib`) |
| `src/garnet-media-ext` | System-wide AV1/VP9 MediaExtension decoder (`GarnetVideoDecoder.appex`) |
| `src/garnet-va-gva` | Legacy AppleGVA H.264/HEVC bridge (`GarnetVADriver.bundle`) |
| `src/garnet-fx` | MetalFX upscaling and frame-generation bridge (FSR 3.1.6 and external plugins) |
| `src/garnet-afmf` | Opt-in Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`) |
| `src/garnet-opencl` | Standalone OpenCL 3.0 ICD runtime over Vulkan 1.4 |
| `src/garnet-tet-cages` | Tetrahedral cage interpolation library and Metal shaders |
| `src/garnet-app` | `Garnet.app` GUI installer, `garnetctl` CLI (26 subcommands), and unit tests |
| `src/dcn41` | DCN 4.01 display register definitions and write allowlist |
| `sdk/` | Public C11 ABI headers (`v1`) for external MetalFX and AFMF plugins |
| `examples/` | Standalone Vulkan 1.4, Metal 3/4, and FX plugin demos (`dgf-mesh`, `ntbc-decode`, `gi-nrc-shootout`, `fx-plugin-template`) |
| `deps/deps.lock` | Pinned Mesa RADV Darwin, `metal2vulkan`, Vulkan-Loader, and GLFW commits |
| `tools/` | Build scripts, `.dmg` packager, layout tools, firmware importer, and tests |
| `docs/` | [Documentation index](docs/README.md) and subsystem specifications |

## Architecture and runtime controls

```text
  Metal / OpenGL / Vulkan / VideoToolbox / CoreAudio apps
         │                     │                       │
         ▼                     ▼                       ▼
  /Library/GPUBundles/    libvulkan_radeon.dylib   GarnetDisplayAudio.driver
  GarnetMetal.bundle      (Mesa RADV Darwin +      (/Library/Audio/Plug-Ins/HAL)
  (libgarnetxlate.dylib,   VK_EXT_metal_surface)       │
   libgarnetvt.dylib)      ▲                           │
         │                 │ IOConnectCallMethod       │ GarnetHDAUUserClient
         ▼                 │ ('GRNT' ABI 2.1)          │
  GarnetAccel.kext (Full SIP BootKC in EFI/OC/Kexts/, or AuxKC in /Library/Extensions)
         │  GarnetAccelerator attached directly to IOPCIDevice
         ▼
  Garnet.kext (Full SIP BootKC + /Library/Application Support/Garnet/firmware/, or AuxKC)
         ▲
         │  Early 64-bit Full-BAR (8/16/32 GiB) enumeration (Full-BAR mode only)
  GarnetPCIBarCompat.kext (OpenCore EFI/OC/Kexts/)
```

`Garnet.kext` handles PCIe BAR setup, on-die IP discovery, external SHA-256 or embedded firmware loading, VMIDs, 2 MiB huge pages, sparse page tables, NBIF 6.3.1 / HDP 7.0 coherency flushes, GFX12 DCC, async compute and SDMA rings, timeline syncobjs, VCN 5.0 queues, `RLC_REFCLK` timestamps, SMUIO Golden TSC `garnet_trace_ring` capture, `GarnetHDAU` HD Audio DMA (`1002:ab40`), and DCN 4.01 modesetting with DDC/CI EDM brightness and a 128 KiB double-buffered hardware cursor. `GarnetAccel.kext` attaches directly to `IOPCIDevice` in both Full SIP BootKC (via dynamic `LC_SYMTAB` KC late-binding) and AuxKC (via 15-class `IOAcceleratorFamily2` layout fingerprints) modes.

In userspace, Mesa RADV Darwin builds `libvulkan_radeon.dylib` with ACO over `'GRNT'` ABI `2.1`, providing `VK_EXT_metal_surface`, calibrated timestamps, and Vulkan Video. `GarnetMetal.bundle` lives in `/Library/GPUBundles/`, subclasses `MTLIOAccelDevice` over RADV with a pure C11 core and in-process Rust `libgarnetxlate.dylib` shader translation, routes app RenderTarget `IOSurface` textures through pooled `OPTIMAL` VRAM, places large non-`WindowServer` Shared buffers in BAR0 VRAM on Full-BAR (`GARNET_SHARED_VRAM=auto`), keeps internal staging buffers host-cached for fast readback, exposes `AppleMetalOpenGLRenderer` with complete reflection and indirect stage-in SPI selectors, and backs MetalFX with 1,485 bundled FSR 3.1.6 shaders. `GarnetDisplayAudio.driver` streams PCM audio from `GarnetHDAU` and bridges CoreAudio volume/mute over DDC/CI.

Silicon IDs covered by the codebase are Navi 44 (`1002:7590`, `gfx1200`, `GC 12.0.0`, `MP0 14.0.2`, `SDMA 7.0.0`) and Navi 48 (`1002:7550` and non-kicker `1002:7551`, `gfx1201`, `GC 12.0.1`, `MP0 14.0.3`, `SDMA 7.0.1`; kicker `1002:7551 rev 0xC8` is blocked).

### Boot arguments and environment variables

Normal installations do not need any `garnet-*` boot arguments. The switches below are for troubleshooting or enabling experimental paths.

| Category | Flags |
| --- | --- |
| Emergency and feature disable switches | `garnet=0` (`Garnet.kext`), `garnet-aux=0` (`GarnetAccel.kext`), `garnet-rebar-compat=0` (Full-BAR helper), `garnet-watchdog=0` (boot watchdog), `garnet-apps=0` (Metal limited to `WindowServer`), `garnet-mes-umq=0` (MES 12.1 user-mode graphics queues; reverts to legacy KCQ), `garnet-pat-wc=0` (`IA32_PAT` PA6=WC write-combining), `garnet-pcie-atomic=0` (PCIe AtomicOps), `garnet-vcn=0` (VCN 5.0), `garnet-vt=0` (VideoToolbox routing), `garnet-jpeg=0` (VCN 5.0 hardware JPEG decode), `garnet-gva=0` (AppleGVA `GarnetVADriver.bundle`), `garnet-dmcub-fw=0` (DAL DMCUB display firmware; retains VBIOS DMUB), `garnet-dual-display=0` (automatic DP+HDMI dual display), `garnet-dmubcmd=0` (DMUB display command submission override), `garnet-vrr=0` (VRR/FreeSync), `garnet-mst=0` (DP MST), `garnet-fb30=0` (force 8-bit SDR), `garnet-hdradv=0` / `garnet-hdr10=0` (disable HDR10), `garnet-scaler=0` (disable CoreDisplay scaled HiDPI), `garnet-audio=0` (DP/HDMI audio), `garnet-ddc=0` / `garnet-i2c=0` (DDC/CI control only; PCM audio stays on), `garnet-ddc-edm=0` (System Settings brightness capability tag) |
| Opt-in and override boot arguments | `garnet-apps-allowlist=1` (strict app allowlist), `garnet-odm=1` / `=0` (2:1 ODM combine; auto when a mode requires it), `garnet-hdmi-frl=1` (HDMI 2.1 FRL, gated off), `garnet-s3=1` (ACPI S3 sleep), `garnet-gfxoff=1` (GFXOFF idle gating), `garnet-subvp=1` / `garnet-subvp-stage=4` (SubVP memory saving, deprecated / opt-in), `garnet-runpm=1` (BAMACO/BACO runtime PM) |
| Userspace environment variables | `GARNET_SHARED_VRAM=auto` (default on Full-BAR; `=0` forces host GTT, `=1` forces BAR0 VRAM), `GARNET_WSI_PRESENT_MODE=vram-shadow` (Full-BAR default; `iosurface` or `metal` overrides), `GARNET_WSI_ZERO_COPY=0` (disables zero-copy and `vram-shadow` for Metal blit fallback), `GARNET_METAL4=0` (disables Metal 4), `GARNET_NO_DGC=1` (disables Vulkan device-generated commands), `GARNET_METALFX_BACKEND=apple` (reverts to Apple MetalFX), `GARNET_DISPLAY_AUDIO=0` (disables HAL audio plug-in), `GARNET_AFMF=1` (enables Vulkan AFMF layer) |

More documentation: [BUILDING.md](BUILDING.md), [docs/README.md](docs/README.md), [GLOSSARY.md](GLOSSARY.md), [CHANGES.md](CHANGES.md), [tools/rdna4/README.md](tools/rdna4/README.md), and [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md).

## Credits and licenses

Garnet is licensed under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnetxlate.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) pinned in [deps/deps.lock](deps/deps.lock); no LGPL source lives in this repository. Verbatim copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0), [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0), and the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Release builds bundle the selected AMD GPU microcode under `LICENSE.amdgpu`; no binary firmware is stored in this tree.

Garnet builds on open-source work from [Cobalt64](https://github.com/Almosst-DEV/Cobalt64) (MIT), [RDNA4FB](https://github.com/somestupidgirl/RDNA4FB) (BSD 3-Clause, Copyright (c) 2026 Sunneva N. Mariu), [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless), [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x), [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT), and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later). See [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) and [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) for full attributions and license texts. AMD, Apple, Khronos, Mesa, and Cobalt64 do not sponsor or endorse Garnet.
