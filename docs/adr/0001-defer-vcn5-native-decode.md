# ADR-0001: Defer Direct Native VCN 5.0 Decode Primary Path

- **Status**: Accepted
- **Date**: 2026-12-06
- **Scope**: `src/garnet-vt/`, `src/garnet-media-ext/`

## Context

Garnet's kernel video engine (`src/garnet/src/amd/garnet_vcn_ring.cpp` and `src/garnet/src/amd/garnet_vcn_device.cpp`) already supports dual-instance VCN0/VCN1 discovery, unified ring submission, frame-level IB validation, short-VBLANK UCLK P-state guards, per-instance soft reset, S3 suspend/resume, and per-session GPU time accounting. RADV Vulkan Video uses this kernel path directly.

Userspace VideoToolbox and MediaExtension decoders also contain an experimental Direct Native VCN 5.0 path, but three concrete defects make it unsuitable as the default decode path in this release:

1. **Zero hit rate in `VTVideoDecoder`**: `src/garnet-vt/garnet_vt_decoder.c` skips H.264, HEVC, and AV1 (commenting that only VP9 attempts the native path), while `src/garnet-vt/garnet_vcn5_native.c` rejects VP9 in its `default:` branch. No codec actually executes on the native path.
2. **AV1 inter-frame DPB corruption**: `src/garnet-media-ext/GarnetMediaExtDecoder.m` pins `nativeActive = false` because native AV1 inter-frame DPB reference tracking repeats reference pixels after an IDR frame (recorded in commit `267ceaa`).
3. **CPU writeback bottleneck**: `src/garnet-vt/garnet_vt_engine.c` and `src/garnet-vt/garnet_vt_encoder.c` still lock output `IOSurface` planes on the CPU, copy rows with `memcpy`, and wait synchronously on fences.

## Decision

Keep Direct Native VCN 5.0 decoding disabled for this release. Video decoding continues through RADV Vulkan Video on top of the kernel VCN0/VCN1 scheduler. Remove the misleading VP9 native-path comment and dead-branch attempt in `src/garnet-vt/garnet_vt_decoder.c` so the active path matches the code.

## Re-enablement Gates

Direct Native VCN 5.0 decoding may be re-enabled as a default path only after all three gates pass:

1. **DPB lifecycle correctness**: Fix multi-codec inter-frame DPB reference slot management across H.264, HEVC, AV1, and VP9 in `garnet_vcn5_codecs.c` and `garnet_vcn5_native.c`.
2. **Bit-exact or PSNR-verified long streams**: Add automated frame-by-frame CRC/PSNR parity checks against software decode covering multi-IDR sequences, B-frame reordering, and dynamic resolution changes.
3. **Zero-CPU output writeback**: Replace CPU-locked `IOSurface` row-by-row `memcpy` with host-page import or SDMA zero-CPU copy while retaining RADV Vulkan Video as the fallback path.
