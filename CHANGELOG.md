# Changelog

All notable user-visible changes to Garnet are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and Garnet adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html) with separate `stable` (`main`) and `cutting-edge` release channels.

## [Unreleased] (cutting-edge -> v0.3.0)

### Added
- **Repository governance and CI/CD**:
  - Added root `VERSION.json` (`garnet-version-v1`) as the single source of truth for SemVer, release channel, monotonic `bundle_build`, Darwin kernel bounds, and component ABI numbers.
  - Added `tools/build/sync-version.py` (with deterministic 128-bit `GARNET_BUILD_UUID` derivation and Apple `CFBundleVersion` validation), `tools/ci/check-public-hygiene.sh`, and `tools/ci/check-all.py`.
  - Added GitHub Actions workflows for Linux Clang ASan+UBSan CI (`ci-linux.yml`), macOS `x86_64` cross-build and Swift/binary-gate CI (`ci-macos.yml`), rolling pre-releases (`release-cutting-edge.yml`), and approval-gated stable releases (`release-stable.yml`).
  - Added structured GitHub issue forms, pull request checklist, `CODEOWNERS`, `CONTRIBUTING.md`, `SECURITY.md`, and `docs/development/github-governance.md`.
- **Kernel and display**:
  - Added UTCL2 fault diagnostics, VRR pacing helpers, and multi-GPU instance-table infrastructure.
  - Gated MES UMQ initialization behind opt-in `garnet-mes-umq=1` boot-arg while hardening bring-up paths.
- **Metal, MetalFX, and build optimizations**:
  - Added opt-in native PM4 fast-paths (`GARNET_NATIVE_PM4=1`), AIR pattern fast-path, modern graphics pipeline/hotpath wiring, and the public MetalFX plugin SDK (`sdk/include/garnet_plugin_v1.h`, `garnet_framegen_v1.h`).
  - Added x86-64-v3 / ThinLTO / PGO build optimization tooling with `GARNET_OPT_BASELINE=1` fallback.

## [0.2.7b1] - 2026-12-17

This section covers every user-visible change since `0.2.5`. The `0.2.6` betas were never published as a stable release, so their changes are included here.

### Upgrade notes
- BootKC users upgrading from `0.2.5` or a `0.2.6` beta must update OpenCore EFI before rebooting. This release needs matching `0.2.7b1` kexts in `EFI/OC/Kexts/`. `Garnet.app` reminds you after installation and offers a one-click OpenCore EFI update.
- Full SIP users need to unlock filesystem protection in `Garnet.app` (or run `garnetctl sip unlock-fs`), reboot, install the update and update OpenCore EFI, then reboot again. You can re-lock Full SIP afterward.
- Disable Garnet (`garnet=0`) or uninstall it before installing a macOS update. If you use Full-BAR, switch back to Small-BAR first (or use `GarnetRecover.efi` option `[4]` if a macOS update breaks Full-BAR booting).

### Added
- DisplayPort 2.0/2.1 (UHBR) and HDMI 2.1 (FRL with DSC) output, which enables high refresh 4K modes such as 4K at 160 Hz with HDR10. Garnet drops to a lower link rate automatically when a cable or display cannot hold full speed. (a60d7495, 93f3df08, 13bb0b09, 45e85da2, e7e76782)
- Secondary displays now get a hardware cursor, which fixes choppy pointer movement and high WindowServer CPU use. They also support DDC/CI brightness, DisplayPort and HDMI audio, HDR10, variable refresh rate, and rotation. (a1b23916, b09cc46b, 47e7ec0e, 57847061)
- Display rotation (90, 180, and 270 degrees) and macOS variable refresh rate (FreeSync) on primary and secondary displays. VRR stays in standby until you turn it on in macOS, so idle power stays low. (728bc54c, 57847061)
- Fan and power controls in `Garnet.app` and `garnetctl`: a 5-point custom fan curve, Zero-RPM temperature and hysteresis settings, and a GPU power limit offset. (992471c9, c53509f7)
- `SMCGarnetGPU.kext` reports GPU temperatures, board and rail power, core voltage, and fan speeds through VirtualSMC, so monitoring apps such as Stats and iStat Menus can show them. When `SMCSuperIO` or another fan plugin is installed, it leaves fan readings to that plugin to avoid a boot panic. OpenCore Assistant installs and enables it when `Lilu.kext` and `VirtualSMC.kext` 1.3.8 or newer are present. (e0f11f2e, 358a8abb, 269daccd)
- Apple MLX FP16 and BF16 matrix math now runs on the RDNA 4 matrix units under Metal 3. In our tests this was about 7x to 10x faster than scalar shaders, reaching about 38 TFLOP/s on an RX 9060 XT 16 GB. MLX now reports the GPU architecture as `amdgpu_gfx12` instead of `Unknown`. (6efd17ae, a20bf540)
- Exported diagnostics from `Garnet.app` have usernames, hostnames, hardware IDs, and private IP addresses removed automatically. (ef128fbf, b8d9eafd)
- `GarnetRecover.efi` has a new option `[4]` that switches OpenCore to Small-BAR from the boot menu, for when a macOS update breaks Full-BAR patching. (fe143052)
- Support for systems with the IOMMU (AppleVTD) enabled. This was tested on AMD AM5; Intel VT-d systems have not been tested yet. (7c5765e6, d0b857c8, dd4be832)
- GPU usage statistics are now reported to Activity Monitor. (3ced94ac)
- Radeon RX 9070 GRE and RX 9060 XT 8 GB are now supported instead of experimental. (ff1ee26b)

### Changed
- `Garnet.app` has a simpler layout with plain-language guidance on the Install, OpenCore, Status, App Tuning, Vulkan, and MetalFX tabs, and prompts you with next steps after installation. (7a4c818e)
- The desktop now uses a single zero-copy display pipeline that can show tiled and compressed VRAM directly on one or two monitors. (64e93c02, 6019ec65, 85ba5ae7, f38de368, 2472e3ae)
- HDMI 2.1 FRL output is on by default (it was off in `0.2.5`). If negotiation fails, Garnet falls back to a lower rate or to TMDS. (13bb0b09, 269daccd)
- DisplayPort and HDMI audio moved into its own kext, `GarnetHDAU.kext`. (1064f6f1)
- Hardware video decoding for VideoToolbox, AppleGVA, and MediaExtension now uses one Vulkan Video backend, and the GPU writes decoded frames back without CPU copies. (1b8c4209, a11f355a)
- On Full-BAR systems, managed Metal buffers move to VRAM right away for faster compute. Small-BAR systems still move them on demand. (baf78041)
- Runtime GPU power saving received stability fixes. It is still off by default and can be turned on in `Garnet.app`. Display power saving stays on by default; an RX 9060 XT idled at about 26 to 29 W in testing. (6e3082d5, d2e7e75c)
- OpenCore Assistant removes retired pre-Garnet kexts from `EFI/OC/Kexts/` and from recovery backups, and drops obsolete boot arguments. Switching between AuxKC and BootKC removes leftover Garnet kexts and leaves third-party kexts alone. (269daccd, fe143052)
- Updated the bundled Mesa RADV and `metal2vulkan` builds. (65cbcf08, dbefa598, 6efd17ae)

### Fixed
- Upgrading a BootKC install without updating OpenCore EFI first no longer boots to a black screen with only a cursor. If an older kext is still loaded, Garnet falls back to software graphics so the desktop stays visible. (9ab2db1b, 7a4c818e)
- HDR10 on DisplayPort no longer looks overexposed or clips brightness at unscaled resolutions such as 1080p, 1440p, and native 4K. Washed-out HDR10 colors are fixed, and new dithering removes visible banding in 10-bit gradients. (ad68081e, 2a49f7f4)
- HDMI monitors keep their own color profile instead of falling back to Rec. 2020. (a1b23916)
- Fixed black screens on cold boot, hangs when plugging in a display, and freezes or flicker during mode switches and brightness changes. (7177a5ac, 7f661cb7, ad68081e)
- The brightness slider stays in sync with DDC monitors, secondary display audio keeps working after a mode change, and HDR10 no longer stays active after you unplug an HDR display. (27250660, 4b6ce268, ad68081e)
- Fixed a hang during early boot when `SMCGarnetGPU.kext` loaded alongside Lilu and other VirtualSMC plugins. (6a78efe5)
- The boot watchdog no longer misreads slow boots from slower drives or FileVault volumes as failures. Machines with emulated NVRAM get a disk-based watchdog fallback. (a43b4e83, 9437af0a, 278747f7)
- Fixed a kernel panic during display mode switches. (824cca66)
- Fixed memory allocation errors (`0xe00002be`) on GPUs with more than 4 GiB of VRAM and in AuxKC installs. (1da3af80, b10f3daf)
- Fixed corruption while live-resizing windows and visual artifacts from reused graphics memory. (47d6c187, 5e468522)
- Fixed Metal and OpenGL rendering and stability bugs, including missing screen clears, corrupted frames in apps that draw into an image they also read, stalls while compiling shaders for some compute workloads, shader cache permission errors in sandboxed apps such as Safari, and broken desktop widget rendering. (077efa8b, e72d1db7, 1e656ff9, 5ea76122, b9fafc8d)
- Fixed hardware video export problems in video editors with H.264 and HEVC variable bitrate, HEVC streams that change resolution partway through, video with an alpha channel, and AV1 film grain. (3f3c10b9, 98e85cd3)
- Garnet's video acceleration no longer interferes with Wine and CrossOver apps. (7c31d78a)
- `Garnet.app` now shows negative GPU power limit minimums correctly on macOS 26 instead of `0%`. (269daccd)
- Kexts (including BootKC builds), bundles, tools, and `GarnetRecover.efi` install without macOS quarantine flags. (05b46a9a, 269daccd, 841a9a3d)

### Known issues
- HDMI 2.1 at 4K 160 Hz can still stutter or tear while you drag windows, and switching into 4K 160 Hz at runtime can briefly glitch the display. Setups with two monitors are affected most, and DisplayPort handles this mode better. Fixes are planned for `0.2.7b2`.
- Rotating the primary DisplayPort monitor through several angles in quick succession can fail a mode switch and require a reboot. Rotating a secondary display works.
- Runtime GPU power saving and ACPI S3 deep sleep are off by default. macOS idle sleep prevention stays on by default.
- Passive DisplayPort-to-HDMI (DP++) adapters and HDMI YCbCr 4:2:0 modes are not supported yet. Both are planned for `0.2.7b2`.
- Radeon RX 9060, RX 9070, and Radeon AI PRO R9700 / R9700S are still experimental and have not been tested on real hardware. Radeon AI PRO R9600D is still blocked.

## [0.2.5] - Pending hardware sign-off

### Changed
- Consolidated pre-`v0.2.6` stability, boot watchdog, display pipe hook, MES/VMID/GFXOFF hardening, and Metal timeline sync fixes on `main`.

## [0.2.0] - 2026-11-30

### Added
- Standalone `Garnet.kext`, `GarnetAccel.kext` (direct-PCI `GarnetAccelerator` with `GarnetMetalOps` ABI 4+ and pure-IOKit boot sequencing), `GarnetPCIBarCompat.kext`, and `GarnetRecover.efi`.
- Default-ON zero-boot-arg desktop configuration, default-allow app policy with `app-denylist.txt`, and `garnetctl verify`.
- Metal 3 and Metal 4 acceleration via Rust `libgarnetxlate.dylib`, GFX12 WMMA `matmul2d`, multi-level ray tracing with motion blur, Raster Order Groups, and persistent shader/pipeline caching.
- Built-in AMD FidelityFX FSR 3.1.4/3.1.6 MetalFX backend and external FSR 4 provider interface.
- OpenGL 4.1 acceleration, calibrated `RLC_REFCLK` GPU timestamps, VCN 5.0 hardware video decode/encode (`libgarnetvt.dylib`, `GarnetVideoDecoder.appex`, optional `GarnetVADriver.bundle`).
- 10-bit SDR, 10/12-bit DSC, gated DisplayPort HDR10, experimental DP + HDMI dual display, idle-sleep safeguard, opt-in ACPI S3, and compact LZMA (`ULMO`) `.dmg` packaging with LGPL-3.0 Section 4 notices.

---

For detailed `v0.2.0` and earlier (`v0.1.2`, `v0.1.1`, pre-Garnet) historical release notes, see [CHANGES.md](CHANGES.md).
