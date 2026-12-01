# Garnet AppleGVA Bridge (`GarnetVADriver.bundle`)

`GarnetVADriver.bundle` is an **optional, default-off** macOS `AppleGVA` plugin bundle that bridges legacy H.264 and HEVC `AppleGVA` clients onto Garnet's existing RADV Vulkan Video VCN 5.0 stack (`src/garnet-vt/`).

Garnet's primary video stack (`GarnetVideoDecoder.appex` MediaExtension for AV1/VP9 plus `libgarnetvt` for in-process VideoToolbox) does not depend on `AppleGVA`. Enable this bundle only with `garnet-gva=1` when you want H.264/HEVC hardware coverage for system clients that still route through `AppleGVA` (such as QuickTime Player, Photos, or Safari direct MP4/HLS) or cold-start `VTIsHardwareDecodeSupported` probes.

## How AppleGVA Discovers and Loads This Bundle

Analysis of macOS 26.7.2 (`x86_64`) `AppleGVA.framework` shows that `/Library/GPUBundles/` is searched **first**, before `/System/Library/Extensions/`, so no Sealed System Volume (SSV) edits are needed:

1. `AppleGVA` enumerates GPU `IOService` entries via Metal (`MTLCopyAllDevices`), falling back to an `IORegistry` scan for services carrying `IOGVACodec` if no Metal devices are active.
2. For each service, `AppleGVA` reads `IODVDBundleName` and resolves `<prefix><IODVDBundleName>.bundle/Contents/MacOS/<IODVDBundleName>` under `/Library/GPUBundles/` first, then `/System/Library/Extensions/`.
3. Before calling `dlopen`, `AppleGVA` validates the path with `_gpu_bundle_is_path_trusted()` and checks `IOVARendererID` against its legacy vendor whitelist. Custom third-party renderer IDs are rejected; `0x01020000` (AMD) is accepted.
4. Once loaded, `AppleGVA` resolves `AVD_CreateAVDAccelerator` and `AVD_DestroyAVDAccelerator`.

## Required IORegistry Keys (`garnet-gva=1` only)

When `garnet-gva=1` is active and VCN 5.0 is healthy, `Garnet.kext` should publish these keys on `GarnetAccelerator` (withhold all of them when `garnet-gva` is off):

- `IODVDBundleName` (`OSString`): `"GarnetVADriver"`
- `IOVARendererID` (`OSNumber`, 32-bit): `0x01020000` (`16908288`)
- `IOVARendererSubID` (`OSNumber`, 32-bit): `3`
- `IOGVACodec` (`OSString`): `"AMDVCN2"`
- `IOGVAHEVCDecode` (`OSString`): `"1"` plus `IOGVAHEVCDecodeCapabilities` (`OSDictionary`)
- `IOGVAHEVCEncode` (`OSString`): `"1"` plus `IOGVAHEVCEncodeCapabilities` (`OSDictionary`) when encode is enabled
- Omit `IOGVAXDecode` by default so VP9 stays on MediaExtension and `libgarnetvt`; never advertise AV1 through `AppleGVA`.

## Fail-Closed Guards and Current Boundaries

- **OS and ABI lock**: Reuses `src/garnet-media-ext/garnet_gva_guard_pure.h`. `AVD_CreateAVDAccelerator` refuses initialization unless the OS major is macOS 26 (within the verified minor ceiling), `IODVDBundleName` equals `"GarnetVADriver"`, `IOVARendererID` matches the AMD whitelist, kernel ABI is at least 1.15 with VCN active and no kill-switch/hung/VT-denied flag, and the `AVD_Accelerator` vtable size equals `0x88`.
- **Strict codec filter**: Only H.264/HEVC decode (and encode when advertised) plus NV12 post-processing are routed. VP9, AV1, DRM (`domain = 0x80`), MPEG-2, VC-1, and JPEG are rejected cleanly.
- **Zero duplicate kernel VCN protocol**: All GPU work routes through the shared `garnet-vt` Vulkan Video backend seam (`struct garnet_va_gva_backend`).
- **Live macOS verification still required**:
  - `VTDecoderXPCService` / `VTEncoderXPCService` sandbox (`file-map-executable`) and Library Validation / AMFI trust on `/Library/GPUBundles/GarnetVADriver.bundle`.
  - Cold-start non-Metal selection (`hasMetalId == 0`) depends on `AppleGVA`'s SMBIOS `board-id` check or `gvaForceAMD*` preference overrides.
  - Per-frame H.264/HEVC `codecParams` bitstream byte-length offsets are not yet live-captured on macOS 26, so the macOS `submit_command` hook currently fails closed (`GARNET_AVD_ERR_UNSUPPORTED`) instead of guessing struct offsets.

## Building on macOS

With Apple Command Line Tools and a locked Mesa Vulkan include directory (`VK_INCLUDE`):

```bash
make -C src/garnet-va-gva \
  VK_INCLUDE=/path/to/mesa/include \
  RADV_LIB=/path/to/libvulkan_radeon.dylib
```

Install the signed bundle to `/Library/GPUBundles/GarnetVADriver.bundle`.

## Offline Host Tests

Runs on Linux or macOS under ASan and UBSan without macOS frameworks:

```bash
make -C src/garnet-va-gva/tests test
```
