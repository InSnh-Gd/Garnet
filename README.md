# Garnet

English | [简体中文](README.zh-CN.md)

Garnet is an open-source macOS GPU and display driver stack for AMD RDNA 4 graphics cards on x86_64 OpenCore systems. It builds on [Cobalt64](https://github.com/Almosst-DEV/Cobalt64) as a standalone four-layer stack without `Lilu.kext` or external display plugins.

> [!WARNING]
> `Garnet.kext` writes GPU registers directly across PCIe BARs, PSP, SMU, RLC, SDMA, CP, MES, and the DCN display engine. An incompatible build, GPU, or macOS version can freeze, reboot, or corrupt display output. Run it only on a dedicated, recoverable test machine at your own risk; see [LICENSE](LICENSE).

## Supported hardware

| Silicon | Models | PCI device IDs | LLVM / IP targets | Status |
| --- | --- | --- | --- | --- |
| Navi 44 | Radeon RX 9060 XT **16GB** | `1002:7590` | `gfx1200`, `GC 12.0.0`, `MP0 14.0.2`, `SDMA 7.0.0` | Primary physically verified target |
| Navi 44 | Radeon RX 9060 XT **8GB** | `1002:7590` | `gfx1200`, `GC 12.0.0`, `MP0 14.0.2`, `SDMA 7.0.0` | Code-ready, pending physical hardware verification |
| Navi 48 | Radeon RX 9070 XT / RX 9070 (16 GB), RX 9070 GRE (12 GB) | `1002:7550` | `gfx1201`, `GC 12.0.1`, `MP0 14.0.3`, `SDMA 7.0.1` | Experimental. Physical testing is pending. |
| Navi 48 | Radeon AI PRO R9700 (32GB) | `1002:7551` | `gfx1201`, `GC 12.0.1`, `MP0 14.0.3`, `SDMA 7.0.1` | Out of scope for Release installer (32GB BAR/memory validation not covered) |

Driver bundles, boot arguments, and CLI tools use `Garnet` (`garnet-*`) names, while shared GPU-family internals use `RDNA4`. `GarnetAccel.kext` matches x86_64 macOS 26.x kernel collections by layout fingerprint (`25G332` verified baseline). `Garnet-<version>-RDNA4-macOS26.dmg` packages both firmware sets. `Garnet.kext` selects the matching firmware at startup.

## Release v0.2.0

### Highlights in v0.2.0

- **Direct-PCI `GarnetAccelerator`, zero-boot-arg defaults, and `garnetctl verify`**: moved `GarnetAccelerator` directly onto `IOPCIDevice` (`Garnet,AccelLink`, `GarnetMetalOps` ABI 4, `GarnetAGDC`, and `Garnet,BootState` / `BootReason` / `BootTimings` telemetry), updated layout matching to 14-class fingerprints (`variants/index.json` `garnet-accel-variants-v2`), switched core Garnet flags to default ON with `=0` kill-switches, enabled default-allow desktop Metal admission (opt-in `garnet-apps-allowlist=1`), retired boot-activation scripts, and added `mtlprobe-direct selfcheck` plus `garnetctl verify [--vm-load-only]`.
- **Metal 3/4, pure-Rust ABI v4 translator, WMMA, and ray tracing**: switched `GarnetMetal` and `WindowServer` to the pure-Rust ABI v4 translator (`libgarnetxlate.dylib`), enabled Metal 4 (`MTLGPUFamilyMetal4`) by default for all non-`WindowServer` processes (`WindowServer` stays Metal 3; `GARNET_METAL4=0` kill-switch) with `MTL4CommandQueue`, `MTL4CommandBuffer`, `MTL4CommandAllocator`, unified argument tables, placement-sparse queue mappings, multi-command-buffer suspending/resuming render passes, tensor copies, indirect GPU compute dispatches, `MTL4Compiler` stitching/linking/specialization, and `GRBA` v2 `MTL4Archive` / pipeline dataset serialization; wired hardware GFX12 WMMA `matmul2d` (`FP16`, `BF16`, `INT8`, `UINT8`) plus opt-in MPS Conv2D WMMA (`GARNET_MPS_WMMA=1`), multi-level ray-tracing acceleration structures (RT-MLAS) and default-on primitive motion blur, Raster Order Groups (`FragmentShaderPixelInterlock`) on GFX12 POPS, and synthetic ABI v4 reflection fallback for stripped `.metallib` shaders.
- **MetalFX upscaling, FidelityFX FSR 3.1.4, and clean-room FSR 4.1 ABI v2**: implemented `MTLFXSpatialScaler`, `MTLFXTemporalScaler`, `MTLFXFrameInterpolator`, and `MTL4FX` scalers over 1,485 bundled AMD FidelityFX FSR 3.1.4 compute passes with automatic routing, native spatial fallback, and clean-room FSR 4.1 provider ABI v2 (with v2-to-v1 fallback).
- **VCN 5.0 hardware video decode/encode and VideoToolbox**: added Vulkan Video decode (8-bit H.264, 8/10-bit HEVC, 8/10/12-bit AV1, 8/10-bit VP9) and encode (H.264, HEVC I/P with `B=0`, AV1, with EFC RGB conversion, H.264/AV1 B-frame reordering, and fail-closed kernel VCN 5.0 IDR/B-slice IB validation), isolated `libgarnetvt` onto its own `VkDevice`, added SMU Data Fabric C-state and `DCLK0` floor handling while VCN is active, defaulted kernel VT routing ON (`garnet-vt=0` kill-switch), bundled `libgarnetvt.dylib` (`garnetctl vt-run`) and `GarnetVideoDecoder.appex` MediaExtension (AV1/VP9) inside `Garnet.app`, and added optional opt-in `GarnetVADriver.bundle` (`garnet-gva=1`) for legacy AppleGVA H.264/HEVC clients.
- **OpenGL 4.1 acceleration and calibrated GPU timestamps**: published `IOGLBundleName = "AppleMetalOpenGLRenderer"` on `GarnetAccelerator` with `GarnetGLDrawable`, added a `GLCoreIR`/`GLESIR` -> LLVM AIR shader bridge and sRGB `ShaderWrite` UNORM twin views for hardware OpenGL-on-Metal outside `WindowServer` (verified live on Minecraft `26.3` across Classic OpenGL 4.1, direct RADV Vulkan 1.4, and MoltenVK), and added kernel `RLC_REFCLK` timestamp queries with RADV `AMDGPU_INFO_TIMESTAMP` and `VK_EXT_calibrated_timestamps` support.
- **Display, HDR10, dual display, and power management**: added 10-bit SDR (`ARGB2101010`), 10/12-bit DSC 1.2a RC tables, gated DP 1.4 HDR10 signaling (`garnet-hdradv=1`, `garnet-hdr10=1`) with Compute-PQ scanout and DCN 4.01 VPG register fixes, experimental one-click DP + HDMI dual display (`garnet-dual-display=1`), default macOS 26 idle-sleep prevention when `garnet-s3=0`, opt-in ACPI S3 deep sleep (`garnet-s3=1`), opt-in runtime PM BAMACO/BACO (`garnet-runpm=1`), opt-in IA32_PAT `PA6=WC` (`garnet-pat-wc=1`), direct THM temperature/fan telemetry, and 16,384 per-session BO/VA map caps.
- **Installer hardening, compact `< 20 MiB` `ULMO` packaging, and LGPL-3.0 compliance**: preserved the user's OpenCore `SecureBootModel` instead of forcing `Disabled`, fixed concurrent `stdout`/`stderr` pipe draining in `GarnetCore`, fixed boolean `Garnet,DisplayActive` verification in `garnetctl verify`, synchronized OpenCore boot-arg validation and kill-switch lists, added explicit macOS Software Update warnings across `Garnet.app`, `garnetctl`, and release quickstart docs, tolerated Seatbelt `fsync(2)` denial when saving `WebKit.GPU` `T2` pipeline caches, switched release DMG packaging to LZMA (`ULMO`, `< 20 MiB` with all 1,485 FSR 3.1.4 shaders and `GarnetVideoDecoder.appex` embedded), and packaged verbatim `LICENSE-LGPL-3.0`, `LICENSE-GPL-3.0`, and LGPL-3.0 Section 4 corresponding-source notices for `libgarnetxlate.dylib`. See [CHANGES.md](CHANGES.md) for `v0.1.2` and earlier history.

### Known limits and post-v0.2 work

- **Additional RDNA 4 SKUs**: RX 9060 XT 8 GB and RX 9070 / Navi 48 cards (`1002:7550`) still need physical hardware validation.
- **Display and audio features**: DisplayPort/HDMI audio, VRR/FreeSync, general 4-head SST / DP MST, HDMI refresh-rate switching, and 2:1 ODM combine are deferred to post-v0.2 work.
- **Metal and compute extensions**: opt-in `MTLGPUFamilyApple6` and any standalone OpenCL ICD work remain separate post-v0.2 tracks.

## Architecture

```text
  Metal / OpenGL / Vulkan / VideoToolbox apps
        │                     │
        ▼                     ▼
  GarnetMetal.bundle      libvulkan_radeon.dylib (Mesa RADV Darwin + VK_EXT_metal_surface)
  (org.garnet.metal,       ▲
   libgarnetxlate.dylib,   │
   libgarnetvt.dylib)      │ IOConnectCallMethod ('GRNT' ABI 1.16)
        │                  │
        ▼                  │
  GarnetAccel.kext (org.garnet.accel, Auxiliary Kernel Collection in /Library/Extensions)
        │  GarnetAccelerator attached directly to IOPCIDevice (Garnet,AccelLink)
        ▼
  Garnet.kext (org.garnet.driver, Auxiliary Kernel Collection in /Library/Extensions)
        ▲
        │  Early PCI 64-bit Full-BAR (8/16 GiB) enumeration (Full-BAR mode only)
  GarnetPCIBarCompat.kext (org.garnet.pcibarcompat, OpenCore EFI/OC/Kexts/)
```

- `GarnetPCIBarCompat.kext` (`src/garnet-pci-compat/`): Optional early OpenCore kext for Full-BAR (`8 GiB` on 8GB, `16 GiB` on 16GB) mode. Verifies `com.apple.iokit.IOPCIFamily` via `exact-uuid` (`25G332`) or structural checks across macOS `26.x` before enabling large GPU BAR allocation.
- `GarnetRecover.efi` (`src/garnet-recover-efi/`): Standalone OpenCore Picker recovery tool (`EFI/OC/Tools/GarnetRecover.efi`). `[1]` is NVRAM-only and writes zero ESP files. `[2]` restores a validated `config.plist.garnet-pre-garnet` on the exact ESP it booted from, first saving `config.plist.garnet-before-recover`, then arms the self-contained `com.garnet.recovery` system-disk uninstall. With no valid baseline it leaves the ESP untouched.
- Optional `AMFIAnchor` trust-anchor path (`GarnetAnchorInjector.kext`): Payloads built with `GARNET_SIGN_CA_DIR` sign userspace Mach-Os with a dedicated code-signing CA and ship a codeless Schema-1 `GarnetAnchorInjector.kext` (`org.garnet.code-signing`) for upstream BSD-3-Clause `b00t0x/AMFIAnchor` (`Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext`), letting macOS keep AMFI enabled without `amfi=0x80` while `Garnet.kext` and `GarnetAccel.kext` retain zero `Lilu.kext` dependency.
- `Garnet.kext` (`src/garnet/`): Initializes PCIe BARs and IP discovery, loads GPU firmware, manages VMIDs, sparse page tables, VCN 5.0 queues, `RLC_REFCLK` timestamps, and SMU DPM / `GFXOFF` / S3 / runtime PM, handles DP DDC/AUX and HPD recovery, drives DCN 4.01 modesetting, HDR10, dual display, and 128x128 hardware cursors via `AMDGarnetPrimaryFramebuffer`, and exposes the `'GRNT'` ABI `1.16` user client (`IOAccelGarnetNativeClient`).
- `GarnetAccel.kext` (`src/garnet-accel/`): Integrates with `IOAcceleratorFamily2` in the Auxiliary Kernel Collection using versioned 14-class layout fingerprints (`tools/ioaccel-layout/`).
- Mesa RADV Darwin builds `libvulkan_radeon.dylib` with ACO over `'GRNT'` and supports `VK_EXT_metal_surface`, calibrated timestamps, and Vulkan Video decode/encode (`tools/rdna4/radv-app.sh`).
- `GarnetMetal.bundle` (`src/garnet-metal/`) subclasses `MTLIOAccelDevice` over RADV, dynamically loads `libgarnetxlate.dylib` to translate Metal AIR to SPIR-V, integrates MetalFX/FSR 3.1.4 (`src/garnet-fx/`), and provides `GarnetGLDrawable` for OpenGL-on-Metal outside `WindowServer`.
- VideoToolbox and MediaExtension (`src/garnet-vt/`, `src/garnet-media-ext/`, `src/garnet-va-gva/`): `libgarnetvt.dylib` provides in-process VideoToolbox VCN 5.0 decode/encode (`garnetctl vt-run`), `GarnetVideoDecoder.appex` embeds into `Garnet.app` for system-wide AV1/VP9 MediaExtension decode, and optional `GarnetVADriver.bundle` (`garnet-gva=1`) bridges legacy AppleGVA H.264/HEVC clients.
- `Garnet.app` and `garnetctl` (`src/garnet-app/`): SwiftUI installer, CLI, preflight checker, OpenCore configurator/validator, denylist manager, `verify` health runner, and diagnostics exporter.

## Installation (RDNA 4)

> [!IMPORTANT]
> The installer requires bare-metal x86_64 macOS 26.x. The GPU check passes automatically for RX 9060 XT (`1002:7590`). The 16 GB card has passed physical testing and the 8 GB card still needs it. RX 9070 XT, RX 9070 and RX 9070 GRE (`1002:7550`) require experimental opt-in pending [physical testing](docs/rdna4/full-bar-aperture.md). Preflight blocks virtual machines, Apple Silicon, mixed GPU configurations and unsupported GPUs, including `1002:7551` (AI PRO R9700). Mount the EFI partition yourself before configuring OpenCore.

> [!WARNING]
> Before applying any macOS Software Update (including minor or point updates), disable Garnet with `garnet=0` or uninstall it first. macOS updates rebuild the Kernel Collection and can invalidate `GarnetAccel.kext`'s 14-class layout fingerprint and `IOPCIFamily` UUID until a matching layout variant is verified.

### Step 1: BIOS and app launch

1. In motherboard BIOS, enable `Above 4G Decoding` and `Re-Size BAR Support`, and disable `CSM`.
2. Download `Garnet-<version>-RDNA4-macOS26.dmg` from Releases and copy `Garnet.app` to `/Applications`.
3. Clear quarantine (or right-click **Open**) and launch `Garnet.app`:

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### Step 2: Configure OpenCore

1. Mount your EFI partition.
2. In **Garnet.app -> OpenCore Assistant**, select the BAR mode recommended on the main screen (`Full-BAR (8/16 GiB)` or `256 MiB Small-BAR`) and the AMFI mode (`AMFIAnchor (AMFI Enabled)` if your payload was built with `GARNET_SIGN_CA_DIR` and `EFI/OC/Kexts/` has `Lilu.kext` + `AMFIAnchor.kext`, or `Legacy (amfi=0x80)` for ad-hoc payloads). Click **Configure OpenCore…** and select your mounted `EFI` folder or `EFI/OC/config.plist` (CLI equivalent: `/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc --mode full --amfi legacy --config /Volumes/EFI/EFI/OC/config.plist`, or `--amfi anchor`). Garnet saves a timestamped backup and a one-time pre-Garnet baseline (`config.plist.garnet-pre-garnet`), copies `GarnetPCIBarCompat.kext` (Full-BAR), `GarnetRecover.efi` (`EFI/OC/Tools/`), and in `anchor` mode enforces `Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext` (before `AMFIPass.kext` if present) without `amfi=0x80`, then validates the file.
3. If preflight shows `SIP SETUP NEEDED`, reboot once so the updated `csr-active-config` takes effect.

### Step 3: Install and reboot

1. In **Garnet.app -> Install / Uninstall**, wait for `READY` and click **Install / Upgrade Driver…**. On `1002:7550`, turn on **Enable experimental Navi 48 support** first. For CLI installs, run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl install` and add `--experimental-navi48` on `1002:7550`. Enable the Vulkan ICD option or pass `--with-vulkan` to install RADV Vulkan. Upgrading from `v0.1.0` migrates `app-denylist.txt` to `/Library/Application Support/Garnet/native` and removes legacy runtime directories.
2. Reboot. Run `/Applications/Garnet.app/Contents/Resources/garnetctl verify` to check driver health, display attachment, and Metal selfcheck. If `GarnetVideoDecoder.appex` is embedded in `Garnet.app`, launch `/Applications/Garnet.app` once and enable it in **System Settings -> General -> Login Items & Extensions -> Media Extensions** for system-wide AV1/VP9 hardware decode.

### App denylist, uninstall, and recovery

- Exclude an app from Metal acceleration by dropping it onto **Garnet.app -> Status & Denylist**, or run `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`.
- Export redacted diagnostics from **Status & Denylist** or run `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`.
- **Automatic boot watchdog**: two consecutive incomplete boots auto-park Garnet on the third boot. `GarnetDriver` skips PCI/MMIO/GPU bring-up entirely so macOS can reach its safe fallback display. The desktop daemon disarms the counter only after `Garnet.kext`, `GarnetAccel.kext`, and `WindowServer` stay healthy through a 15-second dwell. Cross-reboot counter persistence requires persistent UEFI NVRAM (hardware NVRAM; on boards using volatile RAM NVRAM such as `OpenVariableRuntimeDxe.efi`, use `GarnetRecover.efi` in the OpenCore Picker). If Garnet is parked, **Status & Denylist** shows a warning with **Reset Watchdog & Re-enable**, or run `sudo garnetctl watchdog reset`; reboot once afterward. `garnet-watchdog=0` bypasses the watchdog for development.
- **OpenCore Picker recovery (`GarnetRecover.efi`)**: Select **Garnet: Safe Boot & Recovery** in the OpenCore boot menu:
  - `[1] Safe Boot Once` appends `garnet=0 garnet-aux=0` in UEFI NVRAM (keeping `GarnetPCIBarCompat.kext` active on Full-BAR hosts), clears pending recovery flags, preserves the watchdog counter, and writes zero ESP files.
  - `[2] Safe Boot & Uninstall Garnet` sets the same safe-boot flags, clears the watchdog, and restores the validated `config.plist.garnet-pre-garnet` baseline on the exact booted ESP after saving `config.plist.garnet-before-recover`; the restored file is verified byte-for-byte. On the next macOS boot, `com.garnet.recovery` clears the flags, runs self-contained `garnetctl uninstall`, writes `/Library/Logs/Garnet/recovery-complete.txt`, and stays on the safe desktop without auto-rebooting. If no valid baseline exists, the ESP is untouched and the daemon reports `esp_modified=no`.
- **Restore OpenCore**: After uninstalling (normal or recovery), mount your EFI partition and click **Garnet.app -> OpenCore Assistant -> Restore OpenCore…** or run `/Applications/Garnet.app/Contents/Resources/garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist` (pass `--strip-only` if no `config.plist.garnet-pre-garnet` baseline exists). This restores your pre-Garnet `config.plist`, removes verified Garnet EFI files, and never deletes `Lilu.kext` or `AMFIAnchor.kext`.
- Manual uninstall: click **Garnet.app -> Install / Uninstall -> Uninstall Garnet…** (or run `sudo garnetctl uninstall`), then run `restore-oc` on your mounted EFI and reboot.
- Emergency OpenCore boot-arg overrides (normal boot requires no `garnet-*` boot arguments): `garnet=0` disables `Garnet.kext`, `garnet-aux=0` disables `GarnetAccel.kext`, `garnet-rebar-compat=0` disables the Full-BAR hook, `garnet-watchdog=0` bypasses boot-failure auto-park, `garnet-apps-allowlist=1` switches desktop app Metal admission to a strict allow-list, `garnet-apps=0` restricts Metal acceleration to `WindowServer` only, `garnet-vcn=0` disables VCN hardware video, `garnet-vt=0` disables kernel VideoToolbox routing, and opt-in flags `garnet-gva=1`, `garnet-s3=1`, and `garnet-dual-display=1` enable AppleGVA, ACPI S3, and experimental DP + HDMI dual display.

## Repository layout

| Path | Contents |
| --- | --- |
| `src/garnet` | Primary kext (`Garnet.kext`), DCN 4.01 modeset/HDR10/cursor code, VCN 5.0, VM/sleep helpers, shaders, and host tests |
| `src/garnet-accel` | Auxiliary Kernel Collection kext (`GarnetAccel.kext`) and layout gate tests |
| `src/garnet-pci-compat` | Early OpenCore Full-BAR kext (`GarnetPCIBarCompat.kext`) and `IOPCIFamily` tests |
| `src/garnet-recover-efi` | Freestanding x86_64 UEFI OpenCore Picker recovery tool (`GarnetRecover.efi`) and pure-C host tests |
| `src/garnet-metal` | `GarnetMetal.bundle`, Metal 3/4 and RT runtime, pure-C modules, `spvcache` metadata, and tests |
| `src/garnet-vt` | Userspace VideoToolbox bridge (`libgarnetvt.dylib`) over Vulkan Video and VCN 5.0.0 |
| `src/garnet-media-ext` | System-wide AV1/VP9 MediaExtension decoder (`GarnetVideoDecoder.appex`) over `garnet-vt` |
| `src/garnet-va-gva` | Optional opt-in AppleGVA H.264/HEVC bridge (`GarnetVADriver.bundle`, `garnet-gva=1`) |
| `src/garnet-fx` | Native MetalFX provider ABI, FidelityFX FSR 3.1.4 host bridge, and WMMA tests |
| `src/garnet-app` | Swift `Garnet.app`, `garnetctl` CLI, KC/OpenCore validator and configurator, and `GarnetCoreTests` |
| `src/dcn41` | DCN 4.01 register headers and generated write allowlist |
| `deps/deps.lock` | Pinned source revisions for Mesa RADV Darwin and metal2vulkan |
| `tests/radv` | Mesa RADV Darwin host and integration tests |
| `tools/rdna4` | Payload builder (`build-all.sh`), `.dmg` packager (`build-release-dmg.sh`), installers, and `radv-app.sh` |
| `tools/native` | Userspace translation helpers and diagnostic probes |
| `tools/dcn41` | DCN 4.01 allowlist/register codegen and mutation tests |
| `tools/ioaccel-layout` | Kernel collection carving, layout verification, and fingerprint export tools |
| `tools/fetch-firmware.sh` | Copies RDNA 4 microcode blobs from a local `linux-firmware` checkout |
| `docs` | [Documentation index](docs/README.md) and subsystem specifications |

## Prerequisites and building

External binary dependencies and upstream source trees must be supplied locally before building:

| Dependency | Pinned revision / source | Role |
| --- | --- | --- |
| `MacKernelSDK` | Acidanthera `MacKernelSDK` `05094e5e88cec7caedbfb35e8449ed0db94bf95b` | Kernel SDK passed as `MKSDK` when building `Garnet.kext` and `GarnetAccel.kext` |
| `linux-firmware` | Upstream kernel firmware repository | Source for Navi 44 / Navi 48 microcode copied into `src/garnet/firmware/` |
| [Mesa RADV Darwin](https://github.com/InSnh-Gd/mesa) | `garnet-radv-darwin-vcn5`, locked commit in `deps/deps.lock` | `build-radv.sh` (requires `glslangValidator` >= 12.2, `meson`, `ninja`) |
| [metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan) | `garnet-v02`, locked commit in `deps/deps.lock` | `build-xlate.sh` (requires Rust >= 1.87) |
| Target macOS KC dump | `BootKernelExtensions.kc` / `SystemKernelExtensions.kc` (macOS 26.x) | Input for `tools/ioaccel-layout/` to generate `GarnetAccel` layout headers (`GARNET_KC_WORK` / `GARNET_LAYOUT_OUT`) |

Run [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh) to fetch both revisions from [`deps/deps.lock`](deps/deps.lock), then set `GARNET_MESA_SRC` and `GARNET_M2V_SRC` to the checkout paths. See [BUILDING.md](BUILDING.md).

Fetch Navi 44 (or Navi 48) firmware and build `Garnet.kext` on macOS (or cross-compile from Linux with `clang` and a cctools `ld64` supporting `-kext`):

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi44 MKSDK=/path/to/MacKernelSDK all
# Or experimental Navi 48:
CHIPS=navi48 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi48 MKSDK=/path/to/MacKernelSDK all
```

To build a full matched payload on macOS, follow [BUILDING.md](BUILDING.md) and [tools/rdna4/README.md](tools/rdna4/README.md), then run `tools/rdna4/build-all.sh OUT_DIR`. To build with `AMFIAnchor` trust-anchor signing (eliminating `amfi=0x80`), generate an out-of-repo local CA with `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` and pass `GARNET_SIGN_CA_DIR=~/garnet-signing-ca` (plus optional `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`) to `tools/rdna4/build-all.sh` (requires `rcodesign`); leaving `GARNET_SIGN_CA_DIR` unset preserves default ad-hoc signing (`amfi=0x80`).

For a unified release, fetch firmware with `CHIPS="navi48 navi44"`, then run `RDNA4_RELEASE=1 CHIPS="navi48 navi44" tools/rdna4/build-all.sh OUT_DIR`. Release builds (`RDNA4_RELEASE=1`) build and bundle `libgarnetvt.dylib` from `src/garnet-vt` when Vulkan headers are available, unless `GARNET_VT_LIB` supplies a prebuilt dylib or `GARNET_BUILD_VT=0` disables it. Pass the release payload directory to `tools/rdna4/build-release-dmg.sh` to create the DMG. Single-chip builds still accept `CHIPS=navi44` or `CHIPS=navi48`.

## Documentation

- [BUILDING.md](BUILDING.md): Kext prerequisites, Linux cross-build, firmware handling, and `build-all.sh`
- [docs/README.md](docs/README.md): Index of subsystem specifications and Metal capability matrices
- [GLOSSARY.md](GLOSSARY.md): Component names, chip naming rule, and domain terms
- [CHANGES.md](CHANGES.md): History from the Cobalt64 baseline through standalone Garnet
- [tools/rdna4/README.md](tools/rdna4/README.md): Payload build, verification, installation, and removal scripts

## Credits and licenses

Garnet code is licensed under the [MIT License](LICENSE). `GarnetMetal.bundle` dynamically loads `libgarnetxlate.dylib`, built from the external LGPL-3.0-or-later [metal2vulkan fork](https://github.com/InSnh-Gd/metal2vulkan) (`garnet-v02`, pinned in [deps/deps.lock](deps/deps.lock)); there is no LGPL source in this tree. Verbatim copies of [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0) and [third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) plus the LGPL-3.0 Section 4 corresponding-source notice in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) ship with every release DMG. Kernel-side `src/dcn41/` headers derive from AMD's MIT-licensed `amdgpu` register headers. Release payloads (`RDNA4_RELEASE=1`) and DMG installers bundle the selected AMD firmware under `LICENSE.amdgpu`. The source tree contains no AMD binary firmware.

Garnet builds on these projects:

- [Cobalt64](https://github.com/Almosst-DEV/Cobalt64) (MIT): Core RDNA 4 bring-up kext, `'GRNT'` native user client, Mesa RADV Darwin backend foundation, `GarnetMetal` bundle design, and `GarnetAccel` layout tooling.
- [RDNA4FB](https://github.com/somestupidgirl/RDNA4FB) (BSD 3-Clause, Copyright (c) 2026 Sunneva N. Mariu): On-die IP discovery (`src/garnet/src/ipdiscovery.*`), BAR5 mapping, and indirect VRAM survey logic.
- [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu) (MIT, Copyright (c) 2026 Geramy Loveless): RDNA 4 IP-block initialization sequence references.
- [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor) (BSD 3-Clause, Copyright (c) 2026 b00t0x): Optional OpenCore trust-anchor kernel extension interface (`SchemaVersion = 1` codeless injector contract) used to keep macOS AMFI enabled without `amfi=0x80`.
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (MIT) and [metal2vulkan](https://github.com/steelbrain/metal2vulkan) (LGPL-3.0-or-later), the upstream projects for the pinned forks.

Full third-party license texts and attributions are in [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt). AMD, Apple, and Cobalt64 do not sponsor or endorse Garnet.
