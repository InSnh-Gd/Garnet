# Changelog

All notable user-visible changes to Garnet are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and Garnet adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html) with separate `stable` (`main`) and `cutting-edge` release channels.

## [Unreleased] (cutting-edge -> v0.3.0-alpha.0)

### Added
- **Kernel and display**:
  - Added UTCL2 fault diagnostics, VRR pacing helpers, and multi-GPU instance-table infrastructure.
  - Gated MES UMQ initialization behind opt-in `garnet-mes-umq=1` boot-arg while hardening bring-up paths.
- **Metal, MetalFX, and build optimizations**:
  - Added opt-in native PM4 fast-paths (`GARNET_NATIVE_PM4=1`), AIR pattern fast-path, modern graphics pipeline/hotpath wiring, and the public MetalFX plugin SDK (`sdk/include/garnet_plugin_v1.h`, `garnet_framegen_v1.h`).
  - Added x86-64-v3 / ThinLTO / PGO build optimization tooling with `GARNET_OPT_BASELINE=1` fallback.

## [0.2.6] - Pending hardware sign-off

### Added
- **Repository governance and CI/CD**:
  - Added root `VERSION.json` (`garnet-version-v1`) as the single source of truth for SemVer, release channel, monotonic `bundle_build`, Darwin kernel bounds, and component ABI numbers (`'GRNT'` `2.2`).
  - Added `tools/build/sync-version.py` (with deterministic 128-bit `GARNET_BUILD_UUID` derivation and Apple `CFBundleVersion` validation), `tools/ci/check-public-hygiene.sh`, and `tools/ci/check-all.py`.
  - Added GitHub Actions workflows for Linux Clang ASan+UBSan CI (`ci-linux.yml`), macOS `x86_64` cross-build and Swift/binary-gate CI (`ci-macos.yml`), rolling pre-releases (`release-cutting-edge.yml`), and approval-gated stable releases (`release-stable.yml`).
  - Added structured GitHub issue forms, `CODEOWNERS`, `CONTRIBUTING.md`, `SECURITY.md`, `PULL_REQUEST_TEMPLATE.md`, `hardware_report.yml`, and `docs/development/github-governance.md`.
- **Telemetry and AGDC**:
  - Wired `GarnetStatistics` IOReport channels (`garnet-ioreport=0` kill-switch) with optional IOReport late-binding and `CursorArray` `0x8000` support.

### Fixed
- **Kernel, VRAM, and display**:
  - Unified component versions to `0.2.6` (`GARNET_KEXT_BUILD = 206`).
  - Fixed `>4 GiB` VRAM `0xe00002be` (`IOAccelMemory::getLength`), AuxKC `IOAccelMemory::getLength`, AGDC `GammaArray` `MaximumSize` (`0x711`), live-resize zero-copy pitch, and non-256-byte-aligned IOSurface VRAM import.
  - Hardened same-task VRAM recycle pool, paging safety, user-client default locking, monotonic `submitTimeline` signaling, HDMI DML2.1 resize/underflow, and DDC brightness readback synchronization.
  - Kept `garnet-vrr` in default-ON standby until OS VRR activates (while deferring the macOS System Settings VRR UI handshake to `0.2.7`).
- **Metal, OpenGL, and dependencies**:
  - Decoupled `waitUntilScheduled` completion handlers, added `commitAndHold` batching, defaulted eager Full-BAR managed VRAM, and completed OpenGL 2.1/3.2/4.1 SPIs (`GarnetMetal` + `garnet-gl` Zink fallback hardening).
  - Hardened `MTLSharedEvent` timelines, IOAccel VRAM cache admission/barriers, clear-pass page-on skipping, and 16-byte IOSurface stride preflight alignment.
  - Updated pinned Mesa RADV Darwin (`016a93b8a7d`) and `metal2vulkan` (`886384f91`) revisions in `deps/deps.lock`.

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
