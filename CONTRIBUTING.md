# Contributing to Garnet

Thank you for contributing to Garnet, the standalone x86_64 macOS 26 driver stack for AMD RDNA 4 (Navi 44 / Navi 48) GPUs. Because `Garnet.kext` and `GarnetAccel.kext` program GPU hardware and integrate directly with `IOGraphicsFamily` and `IOAcceleratorFamily2`, correctness, fail-closed safety, and clear hardware verification matter more than patch volume.

---

## 1. Getting Started & Reading Order

Read these documents in order before changing code or submitting a pull request:

1. [GLOSSARY.md](GLOSSARY.md) — Canonical component names (`Garnet`, `RDNA4`, `Navi 44`, `Navi 48`), deployment modes (`BootKC` vs `AuxKC`), and terms to avoid.
2. [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Stack architecture, 16-module ownership table, `'GRNT'` ABI `2.1` boundaries, boot arguments, and environment variables.
3. [docs/INVARIANTS.md](docs/INVARIANTS.md) — Subsystem invariants, lock rank hierarchy, historical failure modes, and required regression gates.
4. [docs/decisions/README.md](docs/decisions/README.md) — Functional-domain architecture decisions (`compute-and-compiler`, `display-and-scanout`, `metal-and-surfaces`, `video-and-media`) and the [superseded fallback retirement ledger](docs/decisions/legacy-retirement.md).
5. [BUILDING.md](BUILDING.md) — Build prerequisites (`MacKernelSDK`, `linux-firmware` microcode), Full SIP BootKC vs AuxKC builds, Linux kernel cross-builds, and companion targets.
6. [docs/README.md](docs/README.md) — Full documentation index for subsystem specifications, SDK contracts, and test guides.

Before proposing an architectural change or reversing a default, check `docs/decisions/` and `git log --grep` to understand why the current behavior exists and whether an alternative was already tested or disproven on hardware.

---

## 2. Design Philosophy

- **Safe defaults over option bloat**: Normal installations require no `garnet-*` boot arguments. Completed features are enabled by default and keep an explicit `=0` (or `GARNET_*=0`) kill-switch for triage. Never work around an unverified bug or missing hardware test by silently flipping a default-on capability to opt-in.
- **Clear user-facing terminology**: Keep labels and diagnostics in `Garnet.app` and `garnetctl` (`Status & Denylist`, `OpenCore Assistant`, `Install / Uninstall`) plain, accurate, and aligned with [GLOSSARY.md](GLOSSARY.md). Never emit raw Markdown backticks in `GarnetCLI` `print(...)` strings or SwiftUI `Text`/`Label` literals.
- **Multi-SKU and deployment parity**: Maintain parity across Navi 44 (`gfx1200`, RX 9060 XT 8 GB / 16 GB) and Navi 48 (`gfx1201`, RX 9070 XT / RX 9070 / RX 9070 GRE / non-kicker R9700), both 256 MiB Small-BAR and 64-bit Full-BAR apertures, and both Full SIP BootKC (`0x00000000`) and AuxKC (`0x0003`) modes. Shared headers across `src/garnet/src/` and `src/garnet-accel/src/` (`GarnetDisplayOps.h`, `GarnetMetalOps.h`, `GarnetBootArgs.h`, `GarnetPciIds.h`, `GarnetUserspaceABI.h`) must remain byte-identical.
- **Fail-closed hardware and ABI boundaries**: Validate PCI IDs/revisions, kernel-collection vtable layouts (`tools/ioaccel-layout/`), `'GRNT'` ABI `2.1` payloads, firmware SHA-256 manifests, and scanout/DMA lifetimes before mutating hardware state. Keep recovery rails (`GarnetBootWatchdog`, `GarnetRecover.efi`, system `IONDRVFramebuffer` fallback) intact.

---

## 3. Style & Comment Discipline

- **Comment *why*, not *what***: Document hardware errata, lock-rank constraints, ABI offsets, and non-obvious lifecycle invariants. Do not restate what the next line of code already says.
- **Keep comments clean and durable**:
  - Do not leave narrative debug-process logs, post-deletion justifications, or historical migration diaries inside source comments.
  - Do not duplicate docstrings between `.h`/`.hpp` headers and `.c`/`.cpp`/`.m` implementations; document public interfaces once on the declaration.
  - Do not include internal planning labels, temporary draft nicknames, or boilerplate filler in code, comments, or commit messages.
- **Kernel floating-point boundary**: Kernel display and accelerator paths (`src/garnet/`, `src/garnet-accel/`, `src/dcn41/`) must remain integer/fixed-point clean outside explicitly isolated host/offline oracle code.
- **Commit format**: Use `component: concise summary explaining why` in the imperative mood (for example, `garnet-metal: fail closed on timed-out producer waits before copy`, `docs: record DisplayPipe flip blockers in display-and-scanout`).

---

## 4. Dependency Projects Policy

External dependencies are pinned in [`deps/deps.lock`](deps/deps.lock) (`SCHEMA=garnet-deps-lock-v1`), fetched with [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh), and never vendored in this repository:

| Dependency | Repository & Branch / Tag | Role |
| --- | --- | --- |
| Mesa RADV Darwin | `https://github.com/InSnh-Gd/mesa.git` on single integration branch `garnet-radv-darwin-v27-hardened` | Darwin Vulkan 1.4 RADV driver (`libvulkan_radeon.dylib`) and Zink OpenGL support |
| `metal2vulkan` | `https://github.com/InSnh-Gd/metal2vulkan.git` on branch `garnet-v02` | External LGPL-3.0-or-later Metal AIR-to-SPIR-V translator (`libgarnetxlate.dylib`) |
| `Vulkan-Loader` | `https://github.com/KhronosGroup/Vulkan-Loader.git` (`v1.4.328`) | Native Vulkan loader |
| `GLFW` | `https://github.com/glfw/glfw.git` (`3.4`) | Windowing helper for optional Zink OpenGL |

Policy for dependency changes:

- Keep Mesa and `metal2vulkan` patches cleanly scoped and upstream-minded against `MESA_UPSTREAM_BASE` and `M2V_UPSTREAM_BASE` recorded in [`deps/deps.lock`](deps/deps.lock).
- Whenever changing `'GRNT'` wire headers or `metal2vulkan` translator signatures, run `python3 tools/rdna4/check-dep-abi.py` to verify cross-repo ABI parity and update [`deps/deps.lock`](deps/deps.lock) alongside the Garnet change.
- Never copy LGPL-3.0 `metal2vulkan` source into this MIT-licensed repository; keep `libgarnetxlate.dylib` dynamically loaded across the C ABI.

---

## 5. AI-Assisted Contribution Guidelines

AI coding assistants are welcome when contributions meet the same engineering bar as human-authored patches:

- **Focused scope**: One pull request or commit series should address one logical bugfix or feature. Avoid unrelated edits, formatting churn, or unsolicited refactors outside the touched module.
- **Mandatory before/after verification**: Include concrete before/after test proof in every PR description, stating:
  - Target macOS version and build (`sw_vers`)
  - Target GPU SKU and aperture mode (e.g., RX 9060 XT 16 GB Full-BAR, RX 9070 XT Small-BAR)
  - Deployment mode (`BootKC` or `AuxKC`)
  - Offline sanitizer gates run (for example: `make -C src/garnet-metal/tests all` with ASan+UBSan, `make -C src/garnet-app test`, `make -C src/garnet-accel/tests`, `make -C src/garnet-vt/tests`, and `make -C src/garnet/tests/dml21-oracle`) plus live test-bench results when touching kernel, display, or runtime GPU paths.
- **Hygiene gate**: Run the repository hygiene check (`check-hygiene.sh`) before submitting to verify zero private host identifiers/paths, shared header byte-parity, clean shell syntax, clean `GarnetCLI`/SwiftUI strings, and compliant commit messages.
- **Attribution**: An optional `Assisted-by:` trailer in commit messages is welcome for transparency; do not include tool links, marketing copy, or badges.
