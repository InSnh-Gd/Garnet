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

## [0.2.5] - Pending hardware sign-off

### Changed
- Consolidated pre-`v0.3.0` stability, boot watchdog, display pipe hook, MES/VMID/GFXOFF hardening, and Metal timeline sync fixes on `main` (pending final bare-metal RX 9060 XT verification and tag).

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
