# Video Decode, Video Encode, and Media Extensions

## 1. Standardize Userspace Hardware Video on RADV Vulkan Video (Retire Direct Native VCN 5.0 Bypass)

- **Status**: Accepted (Retired userspace native VCN 5.0 bypass)
- **Date**: 2026-12-09 (indexed in domain docs `2026-12-10`)
- **Primary Record**: [ADR-0001: Retire Userspace Direct Native VCN 5.0 and Standardize on Vulkan Video](../adr/0001-defer-vcn5-native-decode.md)
- **Repos**: `Garnet` (`src/garnet-vt/`, `src/garnet-va-gva/`, `src/garnet-media-ext/`, `src/garnet/src/amd/garnet_vcn_*`, `src/garnet/src/vcn/garnet_jpeg_v5.cpp`), `mesa` (`src/amd/vulkan/radv_video.c`)

### Summary
- All userspace hardware video decode and encode across VideoToolbox (`libgarnetvt.dylib`), AppleGVA (`GarnetVADriver.bundle`), and `MediaExtension` (`GarnetVideoDecoder.appex`) standardize exclusively on **RADV Vulkan Video** running over the kernel VCN0/VCN1 scheduler (`99.99 dB` PSNR at 4K60 across H.264, HEVC, and SVT-AV1).
- Apple's legacy `AMDRadeonX6000_AMDAccelVideoContext` targets older VCN2/3 hardware without AV1/VCN 5.0 support and is **not** adopted to replace RADV Vulkan Video.
- The kernel VCN 5.0 scheduler (`garnet_vcn_ring.cpp`, `garnet_vcn_device.cpp`) and hardware JPEG 5.0 engine (`garnet_vt_jpeg.*`, `garnet_jpeg_v5.cpp`) remain active.

## Change Log
- `2026-12-10`: Created functional-domain wrapper indexing existing [ADR-0001](../adr/0001-defer-vcn5-native-decode.md) without breaking legacy links.
