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

## 2. Default H.264 VideoToolbox Encode Reordering to Flat 2-B (`maxB = 2`) Over 3-B Hierarchical Pyramid

- **Status**: Accepted
- **Date**: 2026-12-12
- **Repos**: `Garnet` (`src/garnet-vt/garnet_vt_encoder.c`, `src/garnet-vt/garnet_vt_reorder.c`, `src/garnet-vt/garnet_vt_h264_encode.c`)

### Context & Measured Evidence
- `garnet_vt_reorder` + `garnet_vt_h264_encode` implement full H.264 3-B hierarchical pyramid support (middle reference B-frame `B_ref`, explicit `RefPicList0` modification `RPLM L0`, `MMCO op=1` unmarking, and SPS VUI `bitstream_restriction_flag` / `max_num_reorder_frames`), verified at `minPSNR = 88.98 dB` across 32-frame scene-cut round-trips on both Apple software and Garnet VCN 5.0 hardware decoders.
- However, live testing with Adobe Premiere Pro 2026 (`VideoToolboxHwCodecHelper::OnEncodeCompletion` -> MainConcept `mc_mux_mp4` v14) showed that Premiere Pro strips `CMSampleBuffer` attachments (except `NotSync`), converts frames to raw Annex B, and lets `mc_mux_mp4` synthesize the ISO BMFF `sdtp` box itself. For H.264 3-B hierarchical pyramid streams (`I, P, B_ref, B1, B3`), `mc_mux_mp4` systematically writes `sdtp = 0x18` (`sample_is_depended_on = NO`) on every `B_ref` (`nal_ref_idc = 2`, which `B1`/`B3` depend on and which advances `frame_num`).
- During QuickTime Player scrubbing and `AVAssetImageGenerator` random-access seeks, `AVFoundation` honors `sdtp = 0x18` and skips `B_ref` before invoking VideoToolbox, producing visible macroblock corruption even on Apple's own software H.264 decoder (`PSNR = 30.76 dB`, `MSE = 54.59` on `B1`) and fail-closed `frame_num` discontinuity errors (`-12911` / `-11821`) on Garnet's hardware decoder.
- Probing Apple's own H.264 VideoToolbox encoder confirmed Apple itself never emits H.264 reference B-frames (`B_ref`), using flat non-reference B-frames (`reorder_depth = 1`) instead.

### Decision & Retirement Criteria
- Keep H.264 default `AllowFrameReordering` encoding at **flat 2-B** (`maxB = 2`, `I P B B`, `reorder_depth = 1`, `max_num_ref_frames = 2`, zero `B_ref`, zero `MMCO` needed), while retaining HEVC 3-B hierarchical pyramid (`maxB = 3`) and keeping the H.264 3-B pyramid + `RPLM L0` + `MMCO` implementation tested in `garnet_vt_reorder` / `garnet_vt_h264_encode`.
- Revisit enabling H.264 3-B pyramid by default only if NLE MP4 muxers (including MainConcept `mc_mux_mp4`) correctly preserve `sdtp` dependency flags for H.264 reference B-frames.

## 3. Adaptive `GarnetVT` Memory Placement, Process-Wide Import Budgeting, and Pre-Submit DPB Invalidation

- **Status**: Accepted
- **Date**: 2026-12-12
- **Repos**: `Garnet` (`src/garnet/src/amd/garnet_multisession_pure.h`, `src/garnet/src/amd/garnet_session_vm.cpp`, `src/garnet-vt/garnet_vt_{session,pipeline,import,nal,sample,vp9,av1_decode,engine,decoder}.*`, `src/garnet-media-ext/GarnetMediaExtDecoder.m`)

### Context & Root Cause
- High-bitrate 4K 10-bit HEVC dynamic wallpapers and multi-session VideoToolbox decode workloads could exhaust the global kernel system-memory pool (`gSysHeldBytes` cap) because:
  1. `n1c_query_info()` reported per-session GTT usage instead of global `gSysHeldBytes + gSysPendingBytes`, hiding cross-process GTT pressure from userspace budgets.
  2. `GarnetVT` placed decode bitstream buffers in GTT even on Full-BAR GPUs, destroyed existing ring buffers before allocating replacements during growth, and let per-device `garnet_vt_import` caches accumulate uncompressed surfaces across sessions without a process-wide cap or staging spill to visible VRAM.
  3. When a frame failed before VCN submission (for example, pixel-buffer allocation or IOSurface import failure under memory pressure), the decode frontends returned an error without invalidating the codec DPB. Subsequent inter frames then referenced un-decoded or stale DPB slots, producing horizontal CTU motion-compensation corruption until the next IDR.

### Decision
- **Global GTT reporting**: `n1c_query_info()` reports `gtt_reported_used(gSysHeldBytes, gSysPendingBytes, gttLim.cap)` under `Session::lock -> gVramPoolLock` without changing `rdna4n_info` ABI layout.
- **Hardware-general memory placement & non-destructive ring growth**: On Full-BAR GPUs, decode bitstream buffers prefer visible `DEVICE_LOCAL|HOST_VISIBLE|HOST_COHERENT` VRAM with fallback across all compatible heaps; on Small-BAR GPUs and for encode, bitstreams prefer `HOST_CACHED` GTT. Session backing prefers pure `DEVICE_LOCAL` and avoids Small-BAR BAR0 until last resort. Ring bitstream and optimal-image growth allocate replacements before releasing old buffers and downgrade `2x` OOM to exact required bytes.
- **Process-wide import budget & staging spill**: `garnet_vt_import` enforces a `768 MiB` process-wide cap (`GARNET_VT_PROCESS_IMPORT_BUDGET`) with cross-session LRU eviction, single-retry OOM self-reclaim (covering `-ENOMEM` mapped to `VK_ERROR_INVALID_EXTERNAL_HANDLE`), and staging spill from cached GTT to visible VRAM.
- **Fail-closed pre-submit DPB invalidation**: All three decode frontends (`garnet_vt_engine.c`, `garnet_vt_decoder.c`, `GarnetMediaExtDecoder.m`) inspect failed pre-submit frames across H.264, HEVC, VP9, and AV1. Failures on DPB-mutating frames reset DPB state so decode resyncs cleanly at the next IDR/keyframe; failures on non-reference or non-VCL units leave DPB intact.

## Change Log
- `2026-12-12`: Documented adaptive `GarnetVT` memory placement, `768 MiB` process-wide import budget, global `QueryInfo.gtt_used` reporting, and pre-submit DPB invalidation.
- `2026-12-12`: Documented flat 2-B H.264 default decision based on Premiere Pro / MainConcept `mc_mux_mp4` `sdtp` hardware evidence.
- `2026-12-10`: Created functional-domain wrapper indexing existing [ADR-0001](../adr/0001-defer-vcn5-native-decode.md) without breaking legacy links.
