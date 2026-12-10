# Garnet glossary

Shared naming and domain terms across the Garnet RDNA 4 driver stack for x86_64 macOS.

## Hardware and naming

### Garnet

Standalone driver stack identity used for bundles (`Garnet.kext`, `GarnetAccel.kext`, `GarnetMetal.bundle`, `GarnetPCIBarCompat.kext`, `GarnetRecover.efi`, `GarnetAnchorInjector.kext`, `GarnetDisplayAudio.driver`, `GarnetVideoDecoder.appex`, `GarnetVADriver.bundle`, `Garnet.app`), bundle IDs (`org.garnet.*`), boot arguments (`garnet-*`), CLI tools (`garnetctl`, `garnettest`), and user-client type `'GRNT'`.

### RDNA4

Shared GPU-family name used for cross-chip driver code, register logic, and documentation under `docs/rdna4/` and `tools/rdna4/`.

### Navi 44

GPU die (`gfx1200`, `GC 12.0.0`, `MP0 14.0.2`, `SDMA 7.0.0`, 32 MiB MALL) used in the Radeon RX 9060 XT (16 GB and 8 GB, both hardware-verified) and Radeon RX 9060 (`1002:7590`, experimental). The chip name appears only where hardware differs: `src/garnet/src/amd/amdgpu_asic.*`, firmware selection (`CHIPS=navi44`), and the Mesa `gfx1200` device entry.

### Navi 48

GPU die (`gfx1201`, `GC 12.0.1`, `MP0 14.0.3`, `SDMA 7.0.1`) used in the Radeon RX 9070 XT (`1002:7550`, 64 MiB MALL, hardware-verified), Radeon RX 9070 (`1002:7550`, experimental), Radeon RX 9070 GRE (`1002:7550`, 48 MiB MALL, experimental), and non-kicker 32 GiB Radeon AI PRO R9700 / R9700S (`1002:7551`, experimental). Kicker revision `1002:7551 rev 0xC8` (Radeon AI PRO R9600D) is blocked fail-closed.

### Test bench

Dedicated recoverable x86_64 macOS 26.x machine running OpenCore with a physical monitor attached, kept separate from the development host.
_Avoid_: test PC, rig.

## Deployment modes

### Full SIP BootKC mode

Primary recommended deployment mode (`--mode bootkc`, `csr-active-config = 0x00000000`, AMFI enabled). `Garnet.kext` (built with `GARNET_BOOTKC_LATEBIND=1 GARNET_EMBED_FW=0`) and `GarnetAccel.kext` (`GARNET_BOOTKC_LATEBIND=1`) load from OpenCore `EFI/OC/Kexts/` with zero `/Library/Extensions` kexts and no AuxKC. SHA-256 verified AMD firmware blobs live in `/Library/Application Support/Garnet/firmware/`, and userspace Metal and GVA bundles live in `/Library/GPUBundles/`. At boot, the kexts resolve `IOGraphicsFamily`, `IODisplayWrangler`, and `IOAcceleratorFamily2` dynamically via `LC_SYMTAB` kernel-collection lookup.

### AuxKC mode

Alternative deployment mode (`--mode auxkc`, `csr-active-config = 0x0003` with SSV sealed). Places `Garnet.kext` (with embedded firmware) and `GarnetAccel.kext` into `/Library/Extensions/` and links both into the Auxiliary Kernel Collection without a `Lilu.kext` dependency.

## Kernel and boot components

### Upstream

The [Cobalt64](https://github.com/Almosst-DEV/Cobalt64) project this repository originated from.

### Garnet kext

Standalone primary kernel extension built from `src/garnet/` (`Garnet.kext`, `org.garnet.driver`). Brings the GPU up from PCIe enumeration through IP discovery, firmware load, VMID and page-table management, DCN 4.01 modesetting and primary framebuffer (`AMDGarnetPrimaryFramebuffer`, using the `AMD*` prefix for CoreDisplay vendor classification; `GarnetDisplayNub`), the `'GRNT'` user client (`IOAccelGarnetNativeClient`, ABI `2.1`), `GarnetHDAU` audio, and the boot sequencer that links `GarnetAccelerator` on the GPU's `IOPCIDevice`. Requires no `Lilu.kext` or external display plugin.
_Avoid_: driver (ambiguous).

### Accelerator kext

Kernel extension built from `src/garnet-accel/` (`GarnetAccel.kext`, `org.garnet.accel`) deployed in Full SIP (`0x00000000`) BootKC late-bind mode (`EFI/OC/Kexts/`) or AuxKC mode (`/Library/Extensions`, SIP `0x0003`). It attaches `GarnetAccelerator` directly to the GPU's `IOPCIDevice` via `IOPropertyMatch` (`Garnet,AccelLink`) and is verified against target `IOAcceleratorFamily2` vtable layouts via `tools/ioaccel-layout/`.

### GarnetHDAU

PCIe HD Audio controller personality inside `Garnet.kext` matching AMD RDNA 4 audio function `1002:ab40`. Owns the HDA register block, CORB/RIRB codec transport, pin/converter routing, and a cyclic 192 KiB PCM DMA buffer, coordinating link rates with `AMDGarnetPrimaryFramebuffer` and serving `GarnetDisplayAudio.driver` over `GarnetHDAUUserClient`.

### PCI BAR compat kext

Optional early OpenCore kernel extension built from `src/garnet-pci-compat/` (`GarnetPCIBarCompat.kext`, `org.garnet.pcibarcompat`) that enables 64-bit Full-BAR (`8 GiB` / `16 GiB` / `32 GiB`) VRAM aperture allocation after structurally verifying `IOPCIFamily`.

### Recovery EFI tool

Standalone x86_64 UEFI binary (`GarnetRecover.efi`, built from `src/garnet-recover-efi/` and installed into `EFI/OC/Tools/`). Option `[1]` triggers one-shot safe boot via UEFI NVRAM with zero ESP writes. Option `[2]` restores a validated `config.plist.garnet-pre-garnet` baseline on the booted ESP (saving `config.plist.garnet-before-recover` first) before arming `com.garnet.recovery` to uninstall system-disk files on the next boot; without a valid baseline it leaves the ESP untouched.

### Trust-anchor injector

Optional codeless Schema-1 kext (`GarnetAnchorInjector.kext`, `org.garnet.code-signing`, generated by `tools/rdna4/make_anchor_injector.py`) paired with `b00t0x/AMFIAnchor` and `GARNET_SIGN_CA_DIR` so userspace Garnet binaries run without `amfi=0x80`.

### Display peer

Runtime coordination state (`Garnet,DisplayPeer*` and `Garnet,DisplayPrimary*` via `GarnetDisplayGate` / `GarnetDisplayNub`) that serializes primary framebuffer ownership and scanout handoff.

## Userspace graphics, audio, and video components

### Metal bundle

Userspace Metal driver bundle (`GarnetMetal.bundle`, `org.garnet.metal`) built from `src/garnet-metal/`, installed in `/Library/GPUBundles/`, subclassing `MTLIOAccelDevice` over `libvulkan_radeon.dylib` and `libgarnetxlate.dylib`.

### GarnetDisplayAudio.driver

Userspace CoreAudio `AudioServerPlugIn` built from `src/garnet-display-audio/` and installed under `/Library/Audio/Plug-Ins/HAL/`. Streams PCM audio through `GarnetHDAUUserClient` and drives monitor amplifier volume and mute over DDC/CI (`VCP 0x62` and `VCP 0x8D`). Enabled by default (`garnet-audio=0` disables audio; `garnet-ddc=0` and `garnet-i2c=0` disable DDC monitor control only).

### GarnetVADriver.bundle

Legacy AppleGVA video acceleration bundle built from `src/garnet-va-gva/` and installed under `/Library/GPUBundles/`. Bridges AppleGVA H.264 and HEVC decode sessions to RADV Vulkan Video on VCN 5.0 hardware. Enabled by default (`garnet-gva=0` disables it).

### GarnetVideoDecoder.appex

macOS `MediaExtension.framework` (`MEVideoDecoder`) app extension built from `src/garnet-media-ext/` and embedded in `Garnet.app/Contents/PlugIns/`. Exposes VCN 5.0 hardware AV1 and VP9 decode through RADV Vulkan Video to AVFoundation, Safari, QuickTime Player, and other system media clients.

### GarnetGL (Zink)

Optional OpenGL 4.6 and OpenGL ES 3.2 runtime built from Mesa Zink (`tools/rdna4/build-zink-gl.sh`, policy and denylist helpers in `src/garnet-gl/`) layered over Garnet's RADV Vulkan driver, with optional Win64 WGL Zink DLLs (`tools/rdna4/build-wine-wgl-zink.sh`) for Wine and CrossOver bottles.

### GarnetOpenCL

Optional standalone OpenCL 3.0 ICD (`libgarnetopencl.dylib` and `garnet.icd`, built from `src/garnet-opencl/`) executing OpenCL kernels over RADV Vulkan 1.4 via `clspv`.

### GarnetAFMF

Opt-in Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`, built from `src/garnet-afmf/`, enabled via `GARNET_AFMF=1`).

## Architecture and Metal concepts

### Native route

Running Metal on Mesa's RADV Vulkan driver (ported to Darwin) directly on top of `Garnet.kext` and `GarnetAccel.kext`.

### Substitution route

Upstream's retired approach that swapped shaders inside Apple's AMD accelerator kext. Out of scope.

### Compute test

Minimal end-to-end GPU check: a shader dispatched through the command processor writes a known pattern to GPU memory that the CPU reads back.

### GPU-composited desktop

macOS desktop with `WindowServer`'s Metal compositor rendering on the Garnet stack instead of software fallback.
_Avoid_: acceleration, QE/CI.

### Sampler configuration

The filter, address, comparison, coordinate, LOD, and anisotropy settings of a Metal sampler. Equivalent configurations share backend handles and one public argument-sampler capacity reservation, regardless of how many sampler objects exist.

### Sampler binding

A sampler configuration bound on an encoder, optionally with effective LOD clamps. A clamp override changes the binding without changing the public sampler token.

### Shared-VRAM IOSurface (`ioaccel_vram`)

Zero-copy `MTLIOAccelTexture` backing backed by `IOAccelResource2` and `GarnetVidMemory` linear shared VRAM (`RDNA4N_SEL_IOACCEL_RES_IMPORT`), enabling direct cross-process GPU sharing between apps and `WindowServer` with kernel-managed `pageon`/`pageoff` CPU coherency.
_Avoid_: Path A, Path B.

### Host-import IOSurface (`host_import`)

Fallback `RDNA4Texture` backing for `IOSurface` objects that cannot use linear shared VRAM (for example multi-plane YUV, unaligned row strides, or incompatible usages), backed by host-imported BOs or `OPTIMAL` VRAM with explicit staging/copy-back.
_Avoid_: Path 3, standin Path 3.
