# `GarnetAccel` (`org.garnet.accel`) installation notes (v0.2.7)

`GarnetAccel.kext` (`org.garnet.accel`, version `0.2.7`) attaches `GarnetAccelerator` directly to the GPU's `IOPCIDevice` via `IOPropertyMatch` (`Garnet,AccelLink`), exposes the `'GRNT'` native user client (ABI `2.1`, `GARNET_METAL_ABI` `7`), and pairs with `Garnet.kext` (`org.garnet.driver`), `GarnetHDAU.kext` (`org.garnet.hdau`), and `/Library/GPUBundles/GarnetMetal.bundle`.

Never overwrite a running Auxiliary Kernel Extension bundle in `/Library/Extensions/` while it is loaded. In AuxKC mode, replace the bundle cleanly, remove any superseded auxiliary kext bundle, rebuild only the AuxKC, and verify before rebooting:

NEVER `kmutil install --update-all`

Use `Garnet.app` or `tools/rdna4/install-native.sh` for normal installation; the steps below document the underlying manual layout for `v0.2.7`.

## Full SIP (`0x00000000`) BootKC mode (recommended)

Full SIP BootKC mode injects late-binding builds of `Garnet.kext`, `GarnetHDAU.kext`, and `GarnetAccel.kext` directly from OpenCore `EFI/OC/Kexts/` with zero `/Library/Extensions/` kexts and no AuxKC.

1. Build or obtain the late-binding BootKC kexts (`GARNET_BOOTKC_LATEBIND=1` for `src/garnet-accel` and `src/garnet-hdau`, `GARNET_BOOTKC_LATEBIND=1 GARNET_EMBED_FW=0` for `src/garnet`), staged under `optional/bootkc/` in a `GARNET_BUILD_BOOTKC=1` release payload alongside externalized SHA-256 firmware under `firmware/`.
2. Temporarily unlock Filesystem Protections (`csr-active-config` `0x0002` via `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist` and reboot) before mutating `/Library/GPUBundles`, then run the matched installer in BootKC mode:

   ```sh
   sudo bash tools/rdna4/install-native.sh --mode bootkc /Volumes/EFI
   ```

   This copies `optional/bootkc/{Garnet,GarnetHDAU,GarnetAccel}.kext` into `EFI/OC/Kexts/`, stages `/Library/Application Support/Garnet/firmware/`, installs `/Library/GPUBundles/GarnetMetal.bundle`, and sets `csr-active-config` to `AAAAAA==` (`0x00000000`).
3. Reboot, then verify IORegistry attachment (`GarnetAccelerator` on `IOPCIDevice`) and self-checks with `garnetctl verify`.

## AuxKC mode (`SIP 0x0003`)

AuxKC mode installs `Garnet.kext` (with embedded firmware), `GarnetHDAU.kext`, and `GarnetAccel.kext` into `/Library/Extensions/` with SSV sealed (`csr-active-config` `AwAAAA==` = `0x0003`) and links them into the Auxiliary Kernel Collection without a `Lilu.kext` dependency.

1. Confirm `GarnetAccel.kext` matches the target macOS build's `IOAcceleratorFamily2` layout fingerprint (`variants/index.json`, 15-class check via `tools/ioaccel-layout/`).
2. Remove any superseded `GarnetAccel*.kext` from `/Library/Extensions/` after booting safely (or via `tools/rdna4/uninstall-native.sh`), then stage `GarnetAccel.kext` at `/Library/Extensions/GarnetAccel.kext`:

   ```sh
   sudo cp -R build/GarnetAccel.kext /Library/Extensions/GarnetAccel.kext
   sudo chown -R root:wheel /Library/Extensions/GarnetAccel.kext
   sudo chmod -R go-w /Library/Extensions/GarnetAccel.kext
   sudo xattr -cr /Library/Extensions/GarnetAccel.kext
   ```

3. Rebuild the AuxKC via `garnetctl rebuild-aux` or `tools/rdna4/install-native.sh --mode auxkc /Volumes/EFI` (approve System Settings Privacy & Security if prompted; foreign AuxKC extensions are preserved). NEVER `kmutil install --update-all`.
4. Reboot and verify with `garnetctl verify` (`org.garnet.driver` and `org.garnet.accel` loaded, `GarnetAccelerator` linked directly on `IOPCIDevice`, and sandboxed clients able to open `'GRNT'`).

## Kill switch and recovery

- Boot argument `garnet-aux=0` prevents `GarnetAccel` services from starting (returning `kIOReturnUnsupported` for `'GRNT'` opens on the accelerator).
- Boot argument `garnet=0` disables the entire Garnet stack without modifying disk files.
- If a bad build prevents desktop login, `GarnetBootWatchdog` auto-parks after two incomplete boots, or you can boot `GarnetRecover.efi` from the OpenCore picker (`[1]` one-shot safe boot, `[2]` safe boot and uninstall).
