# ADR-0001: Retire Userspace Direct Native VCN 5.0 and Standardize on Vulkan Video

- **Status**: Accepted (Userspace Native VCN 5.0 Retired)
- **Date**: 2026-12-09 (originally 2026-12-06)
- **Scope**: `src/garnet-vt/`, `src/garnet-va-gva/`, `src/garnet-media-ext/`

## Context

Garnet's kernel video engine (`src/garnet/src/amd/garnet_vcn_ring.cpp` and `src/garnet/src/amd/garnet_vcn_device.cpp`) provides dual-instance VCN0/VCN1 discovery, unified ring submission, frame-level IB validation, short-VBLANK UCLK P-state guards, per-instance soft reset, S3 suspend/resume, and per-session GPU time accounting. RADV Vulkan Video runs directly on top of this kernel path.

An experimental userspace Direct Native VCN 5.0 bypass (`garnet_vcn5_native.{h,c}`, `garnet_vcn5_codecs.c`, `garnet_vcn5_abi.h`, `garnet_vcn5_av1_cdf.h`) duplicated firmware message packing, DPB surface swizzle math, and codec control tables already maintained upstream in Mesa RADV Vulkan Video, while repeatedly hitting DPB swizzle / inter-frame corruption issues across codecs. Live RX 9060 XT verification confirmed RADV Vulkan Video achieves 99.99 dB PSNR at 4K60 across H.264, HEVC, and SVT-AV1 (including dual concurrent 4K60 streams at ~69–77 fps).

## Decision

Permanently retire and delete the userspace Direct Native VCN 5.0 bypass (`garnet_vcn5_*` and `GARNET_VCN_NATIVE`). All userspace hardware video decode and encode across VideoToolbox SPI (`libgarnetvt.dylib`), AppleGVA (`GarnetVADriver.bundle` / `garnet_vt_engine.c`), and MediaExtension (`GarnetVideoDecoder.appex`) standardize exclusively on **RADV Vulkan Video** over the kernel VCN0/VCN1 scheduler.

The kernel VCN 5.0 engine (`src/garnet/src/amd/garnet_vcn_*`, `vcn_v5_0_0.cpp`) and hardware JPEG 5.0 decoder (`src/garnet-vt/garnet_vt_jpeg.*`, `src/garnet/src/vcn/garnet_jpeg_v5.cpp`) remain active and unchanged.
