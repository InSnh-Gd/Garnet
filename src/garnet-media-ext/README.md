# Garnet MediaExtension video decoder (`GarnetVideoDecoder.appex`)

`GarnetVideoDecoder.appex` is a macOS `MediaExtension.framework` (`MEVideoDecoder`) app extension embedded inside `Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex`. It exposes Garnet's RDNA 4 VCN 5.0 hardware AV1 (`av01`) and VP9 (`vp09`) decoder globally to AVFoundation, QuickTime Player, Photos, Safari, Final Cut Pro, and other system media clients without disabling SIP or patching private Apple binaries.

## Architecture

The extension declares the public ExtensionKit `com.apple.mediaextension.videodecoder` point with `CFBundleExecutable = GarnetVideoDec`, matching `Garnet.kext`'s video helper allowlist under `GarnetAccelerator` (`'GRNT'`, ABI `2.1`).

It compiles and links the shared RADV Vulkan Video decoder core from `src/garnet-vt/` (`garnet_vt_av1*`, `garnet_vt_vp9`, `garnet_vt_session`, `garnet_vt_images`, `garnet_vt_import`, `garnet_vt_iosurface`, `garnet_vt_sample`, `garnet_vt_device`) directly into the extension binary so there is only one bitstream parser and VCN 5.0 decode path.

macOS's `media-extension-video-decoder.sb` sandbox profile allows `(system-graphics)` (`IOAccelerator` and `IOSurfaceRoot`) and executable mapping inside the extension bundle. `GarnetVideoDec` loads `Contents/Resources/libvulkan_radeon.dylib` via `garnet_me_radv_path()`, binds it to `GarnetAccelerator`, and allocates output `CVPixelBuffer` frames through `MEVideoDecoderPixelBufferManager` with 256-byte row alignment.

Safety gates fail closed on `euid < 501`, `GARNET_NO_VT=1`, the kill file, kernel `RDNA4N_INFO_KILL_SWITCH` / `RDNA4N_INFO_HUNG` / `RDNA4N_INFO_VT_DENIED` flags, missing `RDNA4N_CAP_VCN_UNIFIED`, and GPU fence retirement timeouts (quarantining timed-out work).

## Building on macOS

Requires Apple Command Line Tools, a locked Mesa Vulkan include directory (`VK_INCLUDE`), and Garnet's built `libvulkan_radeon.dylib` (`RADV_LIB`):

```bash
make -C src/garnet-media-ext \
  VK_INCLUDE=/path/to/mesa/include \
  RADV_LIB=/path/to/libvulkan_radeon.dylib
```

Embed the resulting `GarnetVideoDecoder.appex` under `Garnet.app/Contents/PlugIns/GarnetVideoDecoder.appex` before signing the outer `Garnet.app` bundle.

## Activating on macOS

macOS leaves third-party `MediaExtension` plugins unelected by default (`EXDefaultUserElection = 0`). After installing `Garnet.app` into `/Applications` and launching it once inside an active Aqua desktop session:

1. Register or verify discovery: `pluginkit -m -p com.apple.mediaextension.videodecoder -v`
2. Enable **Garnet Video Decoder** in **System Settings -> General -> Login Items & Extensions -> Media Extensions**.

## Offline host tests

Pure C boundary logic (`garnet_me_pure.h` and `garnet_gva_guard_pure.h`) runs offline on Linux or macOS under ASan and UBSan:

```bash
make -C src/garnet-media-ext/tests test
```

## Read-only AppleGVA host probe

To inspect macOS's `AppleGVA` symbols, vendor `VADriver` bundles, and `VTDecoderXPCService` sandbox rules on a target Mac without making system changes:

```bash
bash src/garnet-media-ext/tools/probe-applegva.sh
```
