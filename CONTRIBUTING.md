# Contributing to Garnet

Garnet is a standalone x86_64 macOS 26 driver stack for AMD RDNA 4 (Navi 44 and Navi 48) GPUs. Because `Garnet.kext` and `GarnetAccel.kext` program GPU hardware and integrate directly with `IOGraphicsFamily` and `IOAcceleratorFamily2`, correctness, fail-closed safety, and clear hardware verification matter more than patch volume.

## Reading order

Read these documents before changing code or opening a pull request:

1. [GLOSSARY.md](GLOSSARY.md): canonical names (`Garnet`, `RDNA4`, `Navi 44`, `Navi 48`), deployment modes (`BootKC` and `AuxKC`), and terms to avoid.
2. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): stack architecture, 16-module ownership, `'GRNT'` ABI `2.1`, boot arguments, and environment variables.
3. [docs/INVARIANTS.md](docs/INVARIANTS.md): subsystem invariants, lock rank hierarchy, historical failure modes, and regression gates.
4. [docs/decisions/README.md](docs/decisions/README.md): engineering decisions organized by functional domain (`compute-and-compiler`, `display-and-scanout`, `metal-and-surfaces`, `video-and-media`) and the [superseded fallback retirement ledger](docs/decisions/legacy-retirement.md).
5. [BUILDING.md](BUILDING.md): build prerequisites (`MacKernelSDK`, `linux-firmware`), Full SIP BootKC vs AuxKC builds, Linux kernel cross-builds, and companion targets.
6. [docs/README.md](docs/README.md): index of subsystem specs, SDK contracts, and test guides.

Before proposing an architectural change or reversing a default, check `docs/decisions/` and `git log --grep` to see why the current behavior exists and whether an alternative was already tested or disproven on hardware.

## Design principles

* Normal installations require no `garnet-*` boot arguments. Completed features are enabled by default and keep an explicit `=0` (or `GARNET_*=0`) kill-switch for triage. Do not hide an unverified bug or missing hardware test by silently turning a default-on capability off.
* Keep user-facing labels and diagnostics in `Garnet.app` and `garnetctl` (`Status & Denylist`, `OpenCore Assistant`, `Install / Uninstall`) plain, accurate, and aligned with [GLOSSARY.md](GLOSSARY.md). Never emit raw Markdown backticks in `GarnetCLI` `print(...)` strings or SwiftUI `Text`/`Label` literals.
* Maintain parity across Navi 44 (`gfx1200`, RX 9060 XT 8 GB / 16 GB) and Navi 48 (`gfx1201`, RX 9070 XT / RX 9070 / RX 9070 GRE / non-kicker R9700), both 256 MiB Small-BAR and 64-bit Full-BAR apertures, and both Full SIP BootKC (`0x00000000`) and AuxKC (`0x0003`) modes. Shared headers across `src/garnet/src/` and `src/garnet-accel/src/` (`GarnetDisplayOps.h`, `GarnetMetalOps.h`, `GarnetBootArgs.h`, `GarnetPciIds.h`, `GarnetUserspaceABI.h`) must stay byte-identical.
* Fail closed at hardware and ABI boundaries: validate PCI IDs and revisions, kernel-collection vtable layouts (`tools/ioaccel-layout/`), `'GRNT'` ABI `2.1` payloads, firmware SHA-256 manifests, and scanout/DMA lifetimes before mutating hardware state. Keep recovery rails (`GarnetBootWatchdog`, `GarnetRecover.efi`, and system `IONDRVFramebuffer` fallback) intact.

## Code style and comments

* Comment why, not what. Document hardware errata, lock-rank constraints, ABI offsets, and non-obvious lifecycle invariants; skip comments that restate the next line of code.
* Leave debug diaries, post-deletion justifications, internal planning labels, temporary draft nicknames, and filler out of source comments and commit messages.
* Document public interfaces once on the `.h`/`.hpp` declaration instead of repeating docstrings in `.c`/`.cpp`/`.m` files.
* Keep kernel display and accelerator code (`src/garnet/`, `src/garnet-accel/`, `src/dcn41/`) free of floating-point and SIMD instructions outside isolated host/offline oracle code.
* Format commit messages as `component: concise summary explaining why` in the imperative mood (for example, `garnet-metal: fail closed on timed-out producer waits before copy`).

## Dependency projects

External dependencies are pinned in [deps/deps.lock](deps/deps.lock) (`SCHEMA=garnet-deps-lock-v1`), fetched with [tools/rdna4/fetch-deps.sh](tools/rdna4/fetch-deps.sh), and never vendored in this repository:

| Dependency | Repository and branch / tag | Role |
| --- | --- | --- |
| Mesa RADV Darwin | `https://github.com/InSnh-Gd/mesa.git` on `garnet-radv-darwin-v27-hardened` | Darwin Vulkan 1.4 RADV driver (`libvulkan_radeon.dylib`) and Zink OpenGL support |
| `metal2vulkan` | `https://github.com/InSnh-Gd/metal2vulkan.git` on `garnet-v02` | External LGPL-3.0-or-later Metal AIR-to-SPIR-V translator (`libgarnetxlate.dylib`) |
| `Vulkan-Loader` | `https://github.com/KhronosGroup/Vulkan-Loader.git` (`v1.4.328`) | Native Vulkan loader |
| `GLFW` | `https://github.com/glfw/glfw.git` (`3.4`) | Windowing helper for optional Zink OpenGL |

When changing dependency repositories:

* Keep Mesa and `metal2vulkan` patches cleanly scoped against `MESA_UPSTREAM_BASE` and `M2V_UPSTREAM_BASE` recorded in [deps/deps.lock](deps/deps.lock).
* Whenever changing `'GRNT'` wire headers or `metal2vulkan` translator signatures, run `python3 tools/rdna4/check-dep-abi.py` to verify cross-repo ABI parity and update [deps/deps.lock](deps/deps.lock) alongside the Garnet change.
* Never copy LGPL-3.0 `metal2vulkan` source into this MIT-licensed repository; keep `libgarnetxlate.dylib` dynamically loaded across the C ABI.

## AI-assisted contributions

AI coding assistants are welcome when contributions meet the same engineering bar as human-authored patches:

* Keep each pull request or commit series focused on one logical bugfix or feature, without unrelated formatting churn or unsolicited refactors.
* Include before/after verification in every PR description, listing:
  * Target macOS version and build (`sw_vers`)
  * Target GPU SKU and aperture mode (for example, RX 9060 XT 16 GB Full-BAR or RX 9070 XT Small-BAR)
  * Deployment mode (`BootKC` or `AuxKC`)
  * Offline sanitizer gates run (`make -C src/garnet-metal/tests all` with ASan+UBSan, `make -C src/garnet-app test`, `make -C src/garnet-accel/tests`, `make -C src/garnet-vt/tests`, `make -C src/garnet/tests/dml21-oracle`) and live bench results when touching kernel, display, or runtime GPU paths.
* Run the repository hygiene check (`check-hygiene.sh`) before submitting so shared header byte parity, shell syntax, `GarnetCLI`/SwiftUI strings, and commit messages pass.
* An optional `Assisted-by:` trailer in commit messages is welcome; omit tool links, marketing copy, and badges.
