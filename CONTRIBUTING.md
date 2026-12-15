# Contributing to Garnet

Garnet is a standalone x86_64 macOS 26 driver stack for AMD RDNA 4 (Navi 44 and Navi 48) GPUs. Because `Garnet.kext` and `GarnetAccel.kext` program GPU hardware and integrate directly with `IOGraphicsFamily` and `IOAcceleratorFamily2`, correctness, fail-closed safety, and clear hardware verification matter more than patch volume.

## Branching model and PR routing

Garnet maintains two long-lived branches:

| Branch | Channel | Purpose | Accepted PRs |
| --- | --- | --- | --- |
| `main` | `stable` | Hardware-verified baseline releases (`vX.Y.Z`) | Only `release/vX.Y` promotion PRs and `hotfix/*` fixes after physical hardware verification |
| `cutting-edge` | `cutting-edge` | Rolling integration branch for active `0.3.0-alpha.0` development | All `feat/*`, `fix/*`, `perf/*`, `refactor/*`, `ci/*`, and `docs/*` PRs |

* Open feature, refactor, and regular bug-fix PRs against **`cutting-edge`**, not `main`.
* Critical production fixes branch from `main` as `hotfix/vX.Y.Z`, merge into `main` after hardware verification, and are back-merged into `cutting-edge`.
* Never force-push `main` or `cutting-edge`.

## Reading order

Read these documents before changing code or opening a pull request:

1. [GLOSSARY.md](GLOSSARY.md): canonical names (`Garnet`, `RDNA4`, `Navi 44`, `Navi 48`), deployment modes (`BootKC` and `AuxKC`), and terms to avoid.
2. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): stack architecture, 16-module ownership, `'GRNT'` ABI `2.2`, boot arguments, and environment variables.
3. [docs/INVARIANTS.md](docs/INVARIANTS.md): subsystem invariants, lock rank hierarchy, historical failure modes, and regression gates.
4. [docs/decisions/README.md](docs/decisions/README.md): engineering decisions organized by functional domain (`compute-and-compiler`, `display-and-scanout`, `metal-and-surfaces`, `video-and-media`) and the [superseded fallback retirement ledger](docs/decisions/legacy-retirement.md).
5. [BUILDING.md](BUILDING.md): build prerequisites (`MacKernelSDK`, `linux-firmware`), Full SIP BootKC vs AuxKC builds, Linux kernel cross-builds, and companion targets.
6. [docs/README.md](docs/README.md): index of subsystem specs, SDK contracts, and test guides.

Before proposing an architectural change or reversing a default, check `docs/decisions/` and `git log --grep` to see why the current behavior exists and whether an alternative was already tested or disproven on hardware.

## Design principles

* Normal installations require no `garnet-*` boot arguments. Completed features are enabled by default and keep an explicit `=0` (or `GARNET_*=0`) kill-switch for triage. Do not hide an unverified bug or missing hardware test by silently turning a default-on capability off.
* Keep user-facing labels and diagnostics in `Garnet.app` and `garnetctl` (`Status & Denylist`, `OpenCore Assistant`, `Install / Uninstall`) plain, accurate, and aligned with [GLOSSARY.md](GLOSSARY.md). Never emit raw Markdown backticks in `GarnetCLI` `print(...)` strings or SwiftUI `Text`/`Label` literals.
* Maintain parity across Navi 44 (`gfx1200`, RX 9060 XT 8 GB / 16 GB) and Navi 48 (`gfx1201`, RX 9070 XT / RX 9070 / RX 9070 GRE / non-kicker R9700), both 256 MiB Small-BAR and 64-bit Full-BAR apertures, and both Full SIP BootKC (`0x00000000`) and AuxKC (`0x0003`) modes. Shared headers across `src/garnet/src/` and `src/garnet-accel/src/` (`GarnetDisplayOps.h`, `GarnetMetalOps.h`, `GarnetBootArgs.h`, `GarnetPciIds.h`, `GarnetUserspaceABI.h`) must stay byte-identical.
* Fail closed at hardware and ABI boundaries: validate PCI IDs and revisions, kernel-collection vtable layouts (`tools/ioaccel-layout/`), `'GRNT'` ABI `2.2` payloads, firmware SHA-256 manifests, and scanout/DMA lifetimes before mutating hardware state. Keep recovery rails (`GarnetBootWatchdog`, `GarnetRecover.efi`, and system `IONDRVFramebuffer` fallback) intact.

## Version SSOT (`VERSION.json`)

* **`VERSION.json`** at the repository root is the single source of truth for SemVer, release channel (`stable`, `rc`, `cutting-edge`), monotonic `bundle_build`, supported Darwin kernel bounds, and component ABI numbers.
* Validate version metadata and live C ABI headers locally with `python3 tools/build/sync-version.py --check`.
* Apple `OSKext` and `pluginkit` require strict numeric/stage bundle versions (`X.Y.Z` or `X.Y.Z[dab]N`). Never put arbitrary hyphenated suffixes (such as `-ce.YYYYMMDD.<sha>`) in `CFBundleShortVersionString` or `CFBundleVersion`; full channel strings belong in `GarnetDisplayVersion`, `GarnetChannel`, and `MANIFEST.txt`.

## Code style and comments

* Comment why, not what. Document hardware errata, lock-rank constraints, ABI offsets, and non-obvious lifecycle invariants; skip comments that restate the next line of code.
* Leave debug diaries, post-deletion justifications, internal planning labels, temporary draft nicknames, and filler out of source comments and commit messages.
* Document public interfaces once on the `.h`/`.hpp` declaration instead of repeating docstrings in `.c`/`.cpp`/`.m` files.
* Keep kernel display and accelerator code (`src/garnet/`, `src/garnet-accel/`, `src/dcn41/`) free of floating-point and SIMD instructions outside isolated host/offline oracle code.
* Format commit messages as `component: concise summary explaining why` (or Conventional Commits `<type>(<scope>): <imperative summary>`) in the imperative mood, without internal task trackers, temporary local paths, or machine-specific details.

## Dependency projects

External dependencies are pinned in [deps/deps.lock](deps/deps.lock) (`SCHEMA=garnet-deps-lock-v1`), fetched with [tools/rdna4/fetch-deps.sh](tools/rdna4/fetch-deps.sh), and never vendored in this repository:

| Dependency | Repository and branch / tag | Role |
| --- | --- | --- |
| Mesa RADV Darwin | `https://github.com/InSnh-Gd/mesa.git` on `garnet-radv-darwin-v27-hardened` | Darwin Vulkan 1.4 RADV driver (`libvulkan_radeon.dylib`) and Zink OpenGL support |
| `metal2vulkan` | `https://github.com/InSnh-Gd/metal2vulkan.git` on `garnet-v02` | External LGPL-3.0-or-later Metal AIR-to-SPIR-V translator (`libgarnetxlate.dylib`) |
| `Vulkan-Loader` | `https://github.com/KhronosGroup/Vulkan-Loader.git` (`v1.4.328`) | Native Vulkan loader |
| `GLFW` | `https://github.com/glfw/glfw.git` (`3.4`) | Windowing helper for optional Zink OpenGL |

When changing dependency repositories:

* Pin exact 40-character hexadecimal commit SHAs in [deps/deps.lock](deps/deps.lock) (floating branch names are rejected; before promoting to `main`, pinned Mesa and `metal2vulkan` commits must be tagged upstream).
* Keep Mesa and `metal2vulkan` patches cleanly scoped against `MESA_UPSTREAM_BASE` and `M2V_UPSTREAM_BASE` recorded in [deps/deps.lock](deps/deps.lock).
* Whenever changing `'GRNT'` wire headers or `metal2vulkan` translator signatures, run `python3 tools/rdna4/check-dep-abi.py` to verify cross-repo ABI parity and update [deps/deps.lock](deps/deps.lock) alongside the Garnet change.
* Never copy LGPL-3.0 `metal2vulkan` source into this MIT-licensed repository; keep `libgarnetxlate.dylib` dynamically loaded across the C ABI.

## Local testing and repository hygiene

* On Linux, run `python3 tools/ci/check-all.py --ci-fast`, `python3 tools/build/sync-version.py --check`, `bash tools/ci/check-public-hygiene.sh`, and the offline Clang ASan+UBSan suites (`src/garnet/tests`, `src/garnet-accel/tests`, `src/garnet-metal/tests`, `src/garnet-fx/tests`, `src/garnet-pci-compat`, `src/garnet-vt/tests`, `src/garnet-va-gva/tests`, `src/garnet-gl`, `tools/emu/rdna4`).
* On macOS, run `swift run --package-path src/garnet-app GarnetCoreTests` and `make -C src/garnet-app all`. Distinguish clearly between offline test runs and bare-metal GPU hardware testing.
* Code contributed to this repository is licensed under the MIT License ([LICENSE](LICENSE)). Never copy code from closed-source, source-available, or non-permissive repositories, and never commit personal paths, usernames, private LAN IPs, hardware/ESP UUIDs, build outputs, or diagnostic logs.

## AI-assisted contributions

AI coding assistants are welcome when contributions meet the same engineering bar as human-authored patches:

* Keep each pull request or commit series focused on one logical bugfix or feature, without unrelated formatting churn or unsolicited refactors.
* Include before/after verification in every PR description, listing:
  * Target macOS version and build (`sw_vers`)
  * Target GPU SKU and aperture mode (for example, RX 9060 XT 16 GB Full-BAR or RX 9070 XT Small-BAR)
  * Deployment mode (`BootKC` or `AuxKC`)
  * Offline sanitizer gates run (`make -C src/garnet-metal/tests all` with ASan+UBSan, `make -C src/garnet-app test`, `make -C src/garnet-accel/tests`, `make -C src/garnet-vt/tests`, `make -C src/garnet/tests/dml21-oracle`) and live bench results when touching kernel, display, or runtime GPU paths.
* Run `check-hygiene.sh` and `bash tools/ci/check-public-hygiene.sh` before submitting so shared header byte parity, shell syntax, `GarnetCLI`/SwiftUI strings, and commit messages pass.
* An optional `Assisted-by:` trailer in commit messages is welcome; omit tool links, marketing copy, and badges.
