# tools/rdna4

Native payload build, verification, installation, and recovery scripts for
x86_64 macOS 26.x (`25G332` verified baseline). Every name, flag, and path
below matches the scripts directly.

## Scripts

- `deploy-common.sh`: sourced by both installers (bash 3.2). Defines standalone Garnet bundle identities
  (`GARNET_BUNDLE=Garnet.kext` / `org.garnet.driver`, `ACCEL_BUNDLE=GarnetAccel.kext` /
  `org.garnet.accel`, `METAL_BUNDLE=GarnetMetal.bundle` / `org.garnet.metal`),
  `DELIVERY_MANIFEST_FORMAT=garnet-delivery-v1`, `RDNA4_ARGS_BASE` (empty — production Garnet
  features default ON in the kexts), `RDNA4_ARGS_NATIVE` (`amfi=0x80` for ad-hoc payloads; omitted
  under `AMFIAnchor`), `RDNA4_ARGS_VM` (`garnet-stage=0`); `strip_args` / `profile_args` /
  `migrate_args` / `legacy_args`; `LEGACY_DAEMONS` (`com.garnet.native
  com.garnet.native-translate com.navi44.native com.navi44.translate
  com.navi48.translate com.navi44.desktop-test com.rdna4.translate
  com.rdna4.native com.rdna4.native-translate`);
  `legacy_moves` / `legacy_deletes` / `remove_legacy`; `AUX_OURS` (`org.garnet.accel` plus retired
  managed IDs `com.rdna4.accelprobe com.rdna4.bringup com.hackintosh.RDNA4FB
  com.navi48.accelprobe org.garnet.driver`) and `rebuild_aux`.
  `AUX_OURS` names managed components to exclude when preserving foreign Aux KC extensions. In
  AuxKC mode (`SIP 0x0003`), the installer places `Garnet.kext` and `GarnetAccel.kext` into
  `/Library/Extensions` and adds both to the Aux KC without a `Lilu.kext` dependency. In Full SIP
  (`0x00000000`) BootKC mode (`--mode bootkc`), late-binding builds (`GARNET_BOOTKC_LATEBIND=1
  GARNET_EMBED_FW=0`) inject `Garnet.kext` and `GarnetAccel.kext` from `EFI/OC/Kexts/` without an
  AuxKC, while externalized firmware is staged under `/Library/Application Support/Garnet/firmware/`.
  Retired pre-Garnet `RDNA4*`/`Navi48*`
  artefacts are backup-and-remove only after bundle identity verification. Never run directly.
- `fetch-deps.sh OUT_DIR`: fetches the commits in [`deps/deps.lock`](../../deps/deps.lock)
  into `OUT_DIR/mesa` and `OUT_DIR/metal2vulkan`, outside the Garnet checkout. Existing
  checkouts must match the pins and be clean. `GARNET_MESA_FETCH_URL` and
  `GARNET_M2V_FETCH_URL` can point to local mirrors.
- `build-radv.sh [MESA_SRC] OUT_DIR` and `build-xlate.sh [M2V_SRC] OUT_DIR` build the
  x86_64 dylibs directly from `GARNET_MESA_SRC` and `GARNET_M2V_SRC` (or the given paths).
  Each writes a `.garnet-rev` sidecar. `GARNET_ALLOW_UNPINNED_DEPS=1` permits a different
  revision or dirty checkout for local testing and records the actual revision and dirty bit.
- `radv-guard.sh` and `xlate-guard.sh` check the dylib exports and sidecars.
  `GARNET_ALLOW_STALE_RADV=1` and `GARNET_ALLOW_STALE_XLATE=1` skip only freshness checks.
  A library built from an unpinned or dirty checkout still needs the corresponding stale opt-in.
  `check-dep-abi.py` compares the native ABI and translator declarations with both forks.
- `build_identity.py`: verifies standalone Garnet/GarnetAccel bundle identities (including
  rejecting any `Lilu` dependency or legacy token), deterministic local tracked-plus-untracked
  source snapshots, and the `garnet-delivery-v1` manifest contract. `build-all.sh` invokes it;
  it uses only Python's standard library and local Git.
- `build-all.sh OUT_DIR`: builds one matched, signed standalone Garnet payload (`$PWD/payload`,
  outside the repo). Needs `MKSDK`, `GARNET_LAYOUT_OUT`, `GARNET_KC_WORK` dirs; `CHIPS`
  (default `navi44`, accepts `navi44`, `navi48`, or unified `'navi48 navi44'`; `RDNA4_RELEASE=1`
  maps those to `TARGET_SILICON` `navi44`, `navi48`, or `rdna4` and implies
  `RDNA4_BUILD_PCIBARCOMPAT=1`); `GARNET_RADV_LIB` or `GARNET_MESA_SRC`;
  `GARNET_XLATE_LIB` or `GARNET_M2V_SRC`; `RDNA4_VK_INC` (default `-I$GARNET_MESA_SRC/include`);
  `RDNA4_RELEASE` (`0` default dev layout, `1` release payload layout requiring
  `src/garnet/firmware/LICENSE.amdgpu` or `RDNA4_AMD_FIRMWARE_LICENSE`); optional
  `GARNET_VT_LIB` (prebuilt thin x86_64 `libgarnetvt.dylib`; when unset under `RDNA4_RELEASE=1` or
  `GARNET_BUILD_VT=1`, auto-built from `src/garnet-vt/` if Vulkan headers are available unless
  `GARNET_BUILD_VT=0`), `GARNET_FFX_SDK` + `GARNET_FSR3_SHADERS` (built-in FSR 3.1 shaders and
  host bridge, recorded as `BUILD_METAL_FSR3=builtin-hlsl` in `MANIFEST.txt`),
  `RDNA4_RECOVER_EFI` (prebuilt x86_64 `GarnetRecover.efi`), `GARNET_SIGN_CA_DIR`, and
  `GARNET_AMFIANCHOR_KEXT` (dual-track `AMFIAnchor` code-signing CA path).
  `GARNET_KC_WORK` is the directory holding `kc/` and `kexts/` carved from the target OS, used by the
  accel trampoline generator. Verifies bundle ids, rejects `Lilu` dependencies and legacy tokens
  (`Navi48Bringup|Navi48Metal|RDNA4Bringup|RDNA4Accel|RDNA4Metal|com.navi48|n48m`),
  and writes `MANIFEST.txt` plus `SHA256SUMS` starting with the `garnet-delivery-v1` installer
  contract plus machine-readable input/output identity keys (`SOURCE_IDENTITY_SHA256`,
  `INPUT_IDENTITIES_SHA256`, `REPOSITORY_DIFF_SHA256` / `REPOSITORY_STATUS_SHA256`,
  `OUTPUT_Garnet_*`, `OUTPUT_GarnetAccel_*`, `OUTPUT_METAL_*`, `OUTPUT_TOOL_*`) and local-source
  snapshots (`LOCAL-SOURCE-MANIFEST.txt`). The manifest records the lockfile digest and dylib
  revisions. A non-empty source `spvcache` with paired `.spv`/`.meta.json`
  files is mandatory, and the extracted bundle must contain the same counts. Never installs or
  loads anything.
- `build-native-tools.sh OUT_DIR`: builds the signed x86_64 userspace tools
  (`native-bundle-check`, `mtlprobe-direct`,
  `garnettest`) without writing into the repo.
- `install-native.sh [--check] [--vm-load-only] [--mode auxkc|bootkc] ESP_MOUNT`: installs a
  standalone `build-all.sh` payload. `--check` prints `PREFLIGHT PASS`, `BOOT_ARGS`,
  `LEGACY_BOOT_ARGS_DROPPED` and `LEGACY_REMOVE` lines and changes nothing.
  In default AuxKC mode (`SIP 0x0003`), both `Garnet.kext` (`org.garnet.driver`) and
  `GarnetAccel.kext` (`org.garnet.accel`) install into `/Library/Extensions` and join the Aux KC
  without requiring `Lilu.kext`, while any retired ESP copy of `Garnet.kext` is removed from
  `EFI/OC/Kexts/` and `Kernel.Add`. In Full SIP BootKC mode (`--mode bootkc`, `SIP 0x00000000`),
  late-bind kexts from `optional/bootkc/` are installed to `EFI/OC/Kexts/`, externalized firmware
  from `firmware/` is staged to `/Library/Application Support/Garnet/firmware/`, and no AuxKC is
  created. Foreign Aux KC extensions are preserved. The installer copies
  `/Library/GPUBundles/GarnetMetal.bundle` and `garnettest`/tools (plus optional display audio and
  AppleGVA bundles), refuses to overwrite mismatched same-name bundles, backs up and retires legacy
  `RDNA4*`/`Navi48*` components (plus retired `com.garnet.native`, `activate-native.sh`, and
  `publish-metal`) after verifying their identities, sets `boot-args` and `csr-active-config`
  (`AwAAAA==` = 0x0003 for AuxKC, or `AAAAAA==` = 0x00000000 for Full SIP BootKC), and keeps both
  in `NVRAM.Delete`.
  Shader translation runs in-process via `libgarnetxlate.dylib` (retired
  `com.garnet.native-translate` daemons and sockets are unloaded and removed on install/upgrade);
  GPU acceleration comes up directly via IOKit without a boot-activation LaunchDaemon. `--vm-load-only` is preflight-only
  in a VM (refuses bare metal); use `garnetctl verify --vm-load-only` for VM load verification.
- `uninstall-native.sh [--check] [--legacy-only] ESP_MOUNT`: removes the install
  (everything into `/Library/Application Support/Garnet/backups/uninstall.*`; removes any
  `/Library/Extensions/Garnet*.kext` and residual ESP `Garnet.kext`). `--legacy-only` removes
  only retired artefacts (`Navi48*`/`RDNA4*`) and migrates legacy boot-args to
  `garnet-*`, preserving standalone Garnet.
- `make-signing-ca.sh CA_DIR`: generates an out-of-repo local code-signing CA for optional
  `AMFIAnchor` signing (`GARNET_SIGN_CA_DIR`).
- `make_anchor_injector.py`: builds and verifies codeless Schema-1 `GarnetAnchorInjector.kext`
  (`org.garnet.code-signing`) from the signing CA certificate.
- `sign-with-anchor.sh`: signs userspace Mach-O binaries with the local CA via `rcodesign`.
- `recover-uninstall.sh` / `com.garnet.recovery.plist`: self-contained boot recovery LaunchDaemon
  triggered by `GarnetRecover.efi` `[2] Safe Boot & Uninstall Garnet` via UEFI NVRAM. It clears all
  recovery keys first, consumes `GarnetRecoverEspStatus` to report `esp_modified=yes|no`, uninstalls
  Garnet, writes `/Library/Logs/Garnet/recovery-complete.txt`, and leaves the system on the safe
  desktop without rebooting. Before uninstall or watchdog checks it syncs `proc:` entries from
  `app-denylist.txt` (or `default-app-denylist.txt`) into the kernel via `garnettest`. On ordinary
  boots it disarms `GarnetBootWatchdog` only after `org.garnet.driver`, `org.garnet.accel` (attached
  directly to `IOPCIDevice` with `Garnet,BootState` in `ARMED`/`READY_HEADLESS`), and `WindowServer`
  remain healthy through a 15-second dwell; parked boots and hung desktops keep the counter.
- `Garnet.kext` arms `GarnetBootWatchdog` before any GPU hardware touch. Two incomplete boots
  auto-park the third boot without claiming the PCI device. `garnetctl watchdog reset` (or the
  Garnet.app parked banner) clears the counter and requires no ESP access; `garnet-watchdog=0`
  bypasses counting. `GarnetRecover.efi` `[2]` restores a validated
  `config.plist.garnet-pre-garnet` on its own booted ESP after saving
  `config.plist.garnet-before-recover`; a missing or invalid baseline leaves the ESP untouched
  and falls back to `garnetctl restore-oc --strip-only`.
- `garnetctl verify [--vm-load-only]`: runs `native-bundle-check`, verifies IORegistry boot state
  (`Garnet,BootState`, direct-PCI `GarnetAccelerator`, `GarnetAGDC`, `Garnet,DisplayActive`), and
  executes `mtlprobe-direct selfcheck` (`compute`, `quad`, `sysdraw`, `windowserver-lut`) in one
  process.
- `collect-app-diagnostics.sh [OUT_DIR]`: macOS-only collector that gathers the last 60 minutes of
  unified logs for desktop apps (`Discord`, `Spotlight`, `Weather`, `coreaudiod`, `ReportCrash`,
  `GarnetMetal`, and kernel `Garnet:` entries), recent crash reports, and installed payload metadata
  into a `.tar.gz` archive on the Desktop (or `OUT_DIR`).
- `curate-ws-spvcache.sh`: maintainer curation helper for pairing `.spv` payloads with tracked
  `.meta.json` sidecars under `src/garnet-metal/spvcache/`.
- `build-vulkan-loader.sh`: builds the Khronos `libvulkan.1.dylib` loader from upstream source when
  packaging optional Vulkan ICD support.

## Payload layout (`build-all.sh` output)

`Garnet.kext`, `GarnetAccel.kext`, `GarnetMetal.bundle.tar`,
`native-bundle-check`, `mtlprobe-direct`,
`garnettest`, `install-native.sh`, `uninstall-native.sh`, `deploy-common.sh`,
`collect-installed.sh`, `recover-uninstall.sh`,
`com.garnet.recovery.plist`,
optional `optional/GarnetRecover.efi`, `optional/GarnetAnchorInjector.kext`,
`optional/GarnetDisplayAudio.driver`, `optional/GarnetVADriver.bundle`, `optional/bootkc/`,
`optional/gl/`, `optional/opencl/`, `optional/afmf/`, and `firmware/` (BootKC externalized
firmware + `manifest.sha256`), plus sibling `OUT_DIR/GarnetVideoDecoder.appex` (embedded into
`Garnet.app/Contents/PlugIns/` by `build-release-dmg.sh`),
`LOCAL-SOURCE-MANIFEST.txt`, `MANIFEST.txt`, `SHA256SUMS`.

The Metal bundle carries `libvulkan_radeon.dylib`, `libgarnetxlate.dylib`, and (when supplied via
`GARNET_VT_LIB` or built automatically) `Contents/MacOS/libgarnetvt.dylib`; the default dev build
(`RDNA4_RELEASE=0`) does not supply a Vulkan loader, `vulkaninfo`, or an ICD JSON manifest.

### Release payload layout (`RDNA4_RELEASE=1 build-all.sh OUT_DIR`)

Adds release provenance and layout selection assets while placing `GarnetAccel.kext` under a single
variant path (`SHA256SUMS` covers 100% of payload files and `build_identity.py verify-release-payload`
enforces completeness):

- `Garnet.kext` (embedded firmware for `CHIPS=navi44`, `CHIPS=navi48`, or unified
  `CHIPS="navi48 navi44"`) + `LICENSE.amdgpu`
- `GarnetMetal.bundle.tar` (bundles `Contents/MacOS/libgarnetvt.dylib` automatically when Vulkan
  headers are available unless `GARNET_BUILD_VT=0` is set, and optional built-in FSR 3.1 when
  `GARNET_FFX_SDK` and `GARNET_FSR3_SHADERS` are set)
- `variants/index.json` (`garnet-accel-variants-v2`, `metalAbi: 4`), top-level `layout-fingerprint.json`, and
  `variants/<shortId>/{GarnetAccel.kext,layout-fingerprint.json}`
- `optional/bootkc/{Garnet.kext,GarnetAccel.kext}` and `firmware/{*.bin,manifest.sha256}` (Full SIP
  `0x00000000` BootKC late-bind kexts with externalized firmware)
- `optional/GarnetPCIBarCompat.kext` (installed into OpenCore `EFI/OC/Kexts/` for Full-BAR 8/16/32 GiB)
- `optional/GarnetDisplayAudio.driver` (DP/HDMI CoreAudio HAL plug-in)
- `optional/GarnetVADriver.bundle` (legacy AppleGVA H.264/HEVC bridge, default ON unless `garnet-gva=0`)
- `optional/gl/` (optional Zink OpenGL-on-Vulkan runtime libraries and test harness)
- `optional/opencl/` and `optional/afmf/` (optional OpenCL 3.0 ICD and Vulkan AFMF layer)
- `optional/vulkan/radeon_icd.x86_64.json` and `optional/vulkan/radv-app.sh` (optional, default OFF)
- Sibling `OUT_DIR/GarnetVideoDecoder.appex` (system-wide AV1/VP9 MediaExtension embedded into `Garnet.app`)
- `default-app-denylist.txt` (template initialized to `/Library/Application Support/Garnet/native/app-denylist.txt`)
- `MANIFEST.txt` includes `RELEASE_MODE=1`, `TARGET_SILICON` (`navi44`, `navi48`, or `rdna4`),
  `TARGET_PCI_IDS` (`1002:7590`, `1002:7550,1002:7551`, or `1002:7590,1002:7550,1002:7551`),
  `DEFAULT_LAYOUT_ID=<sha256>`, and `AMD_FIRMWARE_LICENSE=LICENSE.amdgpu`.

## Build identity and recovery tests

`python3 tools/rdna4/tests/build-identity-test.py -v`,
`python3 tools/rdna4/tests/anchor-injector-test.py -v`, and
`bash tools/rdna4/tests/recover-uninstall-test.sh` use local Git, plist, CA, and
object fixtures to verify standalone `Garnet`/`GarnetAccel` identity rules, `Lilu`-dependency
and legacy-token rejection, `GarnetAnchorInjector.kext` generation, recovery uninstall behavior,
ESP status reporting, watchdog disarm/preserve behavior,
the `garnet-delivery-v1` manifest contract, and local-source detection of dirty/untracked inputs
while ignoring build outputs. The tests do not build or load a kext.

## Safety

- Installers need root, a supported x86_64 macOS 26.x build, and a verified payload
  (`shasum -a 256 -c SHA256SUMS`); they touch the ESP `config.plist` only after
  copying `config-before.plist` into the backup, and roll the EFI, Aux KC and files
  back on failure.
- Never run in a VM except `--check` / `--vm-load-only` (`--vm-load-only` refuses
  bare metal). Reboot afterwards; a kext is never loaded by the installer.
