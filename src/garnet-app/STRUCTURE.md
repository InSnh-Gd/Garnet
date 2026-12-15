# `src/garnet-app` structure

`src/garnet-app` builds `Garnet.app` (SwiftUI GUI) and `garnetctl` (CLI) from a shared Swift 5 `GarnetCore` library using Apple Command Line Tools (`Makefile` and `Package.swift`, targeting `x86_64-apple-macosx14.0`). `Garnet.app` also embeds the release payload and `GarnetVideoDecoder.appex` when packaged via `tools/rdna4/build-release-dmg.sh`.

## Targets and file groups

### Shared logic library (`Sources/GarnetCore/`)

| Files | Responsibilities |
| --- | --- |
| `GarnetPaths.swift`, `SystemEnv.swift` | Canonical system-disk runtime paths, legacy cleanup paths, shell/command runners, and `launchctl` environment helpers |
| `MachOKCParser.swift`, `PCIBarCompatCheck.swift`, `PreflightChecker.swift`, `PayloadVerifier.swift` | Kernel-collection Mach-O/vtable fingerprint parsing, Full-BAR compatibility checks, host preflight, and `SHA256SUMS` / `garnet-delivery-v1` manifest validation |
| `OpenCoreValidator.swift`, `SystemDiskInstaller.swift` | OpenCore `config.plist` inspection and editing (BootKC Full SIP vs AuxKC, `AMFIAnchor`, `GarnetRecover.efi`), backup/restore, and system-disk install/uninstall |
| `StatusAndDiagnostics.swift`, `DenylistManager.swift`, `HardwareVideoSelfcheck.swift`, `VideoToolboxLaunch.swift` | Live IORegistry and SMU telemetry reading, `GarnetBootWatchdog` reset/status, diagnostic bundle export, per-app denylist sync, and VideoToolbox selfcheck/launch helpers |
| `AppColdCacheConfig.swift`, `CacheJanitor.swift` | Per-app performance profiles (`app-profiles.json`: async PSO, GPL, AFMF) and shader/pipeline cache inspection and pruning |
| `VulkanRoutingManager.swift`, `VulkanAppScannerAndBottles.swift`, `OpenGLRoutingManager.swift`, `FXPluginManager.swift` | Vulkan ICD/WSI routing, Wine/CrossOver bottle scanning, Zink OpenGL session toggles, and external `.garnetfx` plugin install/verify |

### Command-line interface (`Sources/GarnetCLI/`)

| Files | Responsibilities |
| --- | --- |
| `main.swift` | Entrypoint dispatching `preflight`, `validate-oc`, `configure-oc`, `restore-oc`, `multi-display`, `display-options`, `install`, `rebuild-aux`, `uninstall`, `status`, `verify`, `watchdog`, `vt-run`, `app-profile`, `launch`, `denylist`, and `export-*` |
| `CacheCLI.swift`, `FXCLI.swift`, `OpenGLCLI.swift`, `VulkanCLI.swift` | Subcommand handlers for `cache`, `fx` / `plugin`, `opengl`, and `vulkan` management |
| `TraceCLI.swift` | `garnetctl trace` reader for `'GRNT'` ABI 2.1 dual-clock GPU timeline trace ring (selectors `57` and `58`) |

### SwiftUI desktop app (`Sources/GarnetApp/` and `Resources/`)

| Files | Responsibilities |
| --- | --- |
| `GarnetApp.swift`, `Resources/Info.plist` | App lifecycle, navigation shell, shared view-model state, and bundle metadata |
| `InstallView.swift`, `OpenCoreAssistantView.swift`, `StatusTroubleshootView.swift` | Guided payload install/uninstall, OpenCore ESP validation/patching, live GPU telemetry, watchdog recovery, and diagnostic export |
| `AppsTuningView.swift`, `CacheManagementSectionView.swift`, `VulkanRoutingView.swift`, `MetalFXPluginsView.swift`, `FileDropRow.swift` | Per-app Metal/AFMF tuning, shader cache janitor UI, Vulkan/Wine bottle routing, and `.garnetfx` plugin manager |

## Core logic and test suite pairing (`Tests/GarnetCoreTests/`)

`GarnetCoreTests` runs offline on macOS against temporary filesystem fixtures (no live GPU or ESP writes):

| `GarnetCore` module(s) | Test file (`Tests/GarnetCoreTests/`) |
| --- | --- |
| `PCIBarCompatCheck`, `MachOKCParser`, `PreflightChecker`, `PayloadVerifier`, `OpenCoreValidator`, `SystemDiskInstaller`, `DenylistManager`, `StatusAndDiagnostics` | `main.swift` (BootKC Full SIP, AuxKC SIP `0x0003`, AMFI/watchdog arming, power features, dual display, and command runner suites) |
| `AppColdCacheConfig.swift` | `AppColdCacheTests.swift` |
| `CacheJanitor.swift` | `CacheJanitorTests.swift` |
| `FXPluginManager.swift` | `FXPluginManagerTests.swift` |
| `HardwareVideoSelfcheck.swift` | `HardwareVideoSelfcheckTests.swift` |
| `OpenGLRoutingManager.swift` | `OpenGLRoutingTests.swift` |
| `VideoToolboxLaunch.swift` | `VideoToolboxLaunchTests.swift` |
| `VulkanRoutingManager.swift`, `VulkanAppScannerAndBottles.swift` | `VulkanRoutingTests.swift` |

## Building and testing (macOS)

```sh
make -C src/garnet-app test
make -C src/garnet-app all
```
