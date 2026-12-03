# Contributing to Garnet

Thank you for contributing to Garnet. This repository contains kernel extensions, userspace graphics and video libraries, and the macOS installer/CLI for AMD Radeon RX 9000 (RDNA 4) GPUs on x86_64 macOS.

## Branching Model and PR Routing

Garnet maintains two long-lived branches:

| Branch | Channel | Purpose | Accepted PRs |
| --- | --- | --- | --- |
| `main` | `stable` | Hardware-verified baseline releases (`vX.Y.Z`) | Only `release/vX.Y` promotion PRs and `hotfix/*` fixes after physical hardware verification |
| `cutting-edge` | `cutting-edge` | Rolling integration branch for active development | All `feat/*`, `fix/*`, `perf/*`, `refactor/*`, `ci/*`, and `docs/*` PRs |

- Open feature, refactor, and regular bug-fix PRs against **`cutting-edge`**, not `main`.
- Critical production fixes branch from `main` as `hotfix/vX.Y.Z`, merge into `main` after hardware verification, and are back-merged into `cutting-edge`.
- Never force-push `main` or `cutting-edge`.

## Commit Message Format

Use [Conventional Commits](https://www.conventionalcommits.org/):

```text
<type>(<scope>): <imperative summary>
```

- **Types**: `feat`, `fix`, `perf`, `refactor`, `build`, `ci`, `docs`, `test`, `chore`.
- **Common scopes**: `kernel`, `display`, `accel`, `metal`, `pm4`, `fx`, `afmf`, `video`, `audio`, `gl`, `opencl`, `app`, `recovery`, `version`, `ci`, `docs`.
- Keep commit messages durable and self-contained. Do not include internal task trackers, temporary local paths, or machine-specific details.

## Version SSOT (`VERSION.json`) and `deps/deps.lock`

- **`VERSION.json`** at the repository root is the single source of truth for SemVer, release channel (`stable`, `rc`, `cutting-edge`), monotonic `bundle_build`, supported Darwin kernel bounds, and component ABI numbers.
- Validate version metadata and live C ABI headers locally with:

  ```sh
  python3 tools/build/sync-version.py --check
  ```

- Apple `OSKext` and `pluginkit` require strict numeric/stage bundle versions (`X.Y.Z` or `X.Y.Z[dab]N`). Never put arbitrary hyphenated suffixes (such as `-ce.YYYYMMDD.<sha>`) in `CFBundleShortVersionString` or `CFBundleVersion`; full channel strings belong in `GarnetDisplayVersion`, `GarnetChannel`, and `MANIFEST.txt`.
- **`deps/deps.lock`** must pin exact 40-character hexadecimal commit SHAs for Mesa, `metal2vulkan`, Vulkan-Loader, and GLFW. Floating branch names are rejected. Before promoting to `main`, the pinned Mesa and `metal2vulkan` commits must be tagged upstream.
- Keep `src/garnet/src/GarnetMetalOps.h` and `src/garnet/src/GarnetDisplayOps.h` byte-identical with their counterparts in `src/garnet-accel/src/`.

## Local Testing

### Linux (offline host suites and static checks)

Requires `clang`, `clang++`, `make`, `python3`, `llvm` tools, and (for AFMF shaders) `glslangValidator` / `spirv-val`:

```sh
python3 tools/ci/check-all.py --ci-fast
make -C src/garnet/tests all large-pt system-memory prt-sparse
make -C src/garnet-accel/tests test
make -C src/garnet-metal/tests CC=clang all
make -C src/garnet-fx/tests test
make -C src/garnet-pci-compat test
make -C src/garnet-vt/tests test
make -C src/garnet-va-gva/tests test
make -C src/garnet-gl test
```

If you have local checkouts of the pinned Mesa and `metal2vulkan` forks, also verify wire and translator ABI parity:

```sh
GARNET_MESA_SRC=/path/to/mesa GARNET_M2V_SRC=/path/to/metal2vulkan \
  python3 tools/rdna4/check-dep-abi.py
```

### macOS (Xcode Command Line Tools)

See [BUILDING.md](BUILDING.md) for prerequisites (`MacKernelSDK`, `linux-firmware`, and layout inputs). Run Swift and macOS component checks on macOS:

```sh
swift run --package-path src/garnet-app GarnetCoreTests
make -C src/garnet-app all
```

When reporting verification in a PR, distinguish clearly between offline Linux/macOS test runs and bare-metal GPU hardware testing.

## Licensing and Repository Hygiene

- Code contributed to this repository is licensed under the MIT License ([LICENSE](LICENSE)).
- External `metal2vulkan` (`libgarnetxlate.dylib`) is LGPL-3.0-or-later and stays outside this repository (`deps/deps.lock`); preserve all corresponding-source notices in `third-party/`.
- AMD GPU microcode is distributed under AMD's firmware license and is never committed to Git.
- Never copy code from closed-source, source-available, or non-permissive repositories into Garnet.
- Never commit personal paths, usernames, private LAN IPs, hardware/ESP UUIDs, build outputs, or diagnostic logs. Run `bash tools/ci/check-public-hygiene.sh` before opening a PR.
