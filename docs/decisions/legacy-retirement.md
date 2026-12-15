# Superseded Fallbacks and Legacy Retirement Ledger

This ledger tracks fallback paths, transitional kill-switches, and superseded compatibility layers grouped by functional domain so they can be **cleanly removed once proven stable** (target cleanup milestone: `0.3.0`, or `0.2.7` where explicitly noted) without accidentally deleting permanent hardware, ABI, security, or recovery safety rails.

---

## Part A: Slated for Retirement / Consolidation After Stability Graduation

### Display & Scanout

| Fallback / Legacy Path | Location | Superseded By | Graduation Criteria Before Deletion |
| --- | --- | --- | --- |
| Constant `isTransactionComplete` (`iscomplete_result()` returning `1`) | `src/garnet/src/amd/native_disp*.h` | Latch-tracked slot 278 (`GarnetDisplayPipe::isTransactionComplete`) | Delete in `0.3.0` after DisplayPipe VRAM flip (`1866655b` with P0 fixes) is default and live-proven across `0.2.7` |
| `perform_inner` SysMem -> BAR0 row `memcpy` **on Display 0/1 hot path** (and 16 KiB-scratch HiDPI special cases) | `src/garnet/src/amd/native_disp_flow.h` | VRAM-authoritative `GarnetDisplayPipe` zero-copy flip | Demote first, then delete hot-path loop and HiDPI scratch cases in `0.3.0` once VRAM-authoritative flips have >= 1 release of live counters with zero stale frames (**keep `perform_inner` + `MdCache` recovery rail permanently in Part B**) |
| `garnet-disp-vram-flip=0` transitional boot-arg | `src/garnet/src/amd/native_disp.{cpp,h}` | Default-ON unified DisplayPipe VRAM flip | Remove in `0.3.0` only after unified VRAM flip graduates without regressions; keep emergency recovery rails in Part B |
| *Already retired*: `rdna4scan` sideband scanout (`dcn_scanout_mt.{h,cpp}`, `scanout_pure.h`, `RDNA4N_SEL_SCAN*`, `garnet_surface.m` sideband, `garnet_dispflip.h`, `garnet_display_commits.h`, `garnet_scanabi.h`, `garnet_scanout_flip_pure.h`, `garnet_hdr_pq.h`, `GARNET_LEGACY_SIDEBAND_SCANOUT`) | `src/garnet/src/dcn/`, `src/garnet-metal/`, `tools/rdna4/radv-guard.sh` | Unified `GarnetDisplayPipe` zero-copy VRAM flips (`dcn_display_pipe.{h,cpp}`) + GFX12 `SW_64KB_2D` tiled scanout + native `FP16` (`'RGhA'`, `SURFACE_PIXEL_FORMAT = 25`) + fixed hardware ST.2084 PQ OETF | **Already retired and deleted** in `85ba5ae7`..`dbefa598` (`85ba5ae7`, `a9825b5f`, `dbefa598`) with `radv_darwin_scanout_` enforced in `tools/rdna4/radv-guard.sh` (**`disp_fams2_passthrough_flip` stays permanently migrated into `GarnetDisplayPipe` in Part B**) |
| 1-segment 256-entry `GammaArray` (`type = 0x2`) | `src/garnet/src/dcn/agdc_types.h`, `dcn41_gamma_hw.{hpp,cpp}` | WindowServer-owned Night Shift / True Tone / EDR + fixed hardware ST.2084 PQ OETF (`MPCC_OGAM`) | Undocumented AGDC `0x1` (`CSCArray`) / `0x4` (`DegammaArray`) / 2-segment `0x2` reverse-engineering is explicitly dropped so WindowServer owns Night Shift, True Tone, and EDR cleanly; retire the legacy 1-segment AGDC path once native `FP16` + fixed hardware PQ OETF graduates (**keep `setGammaTable` / `MPCC_OGAM` permanently in Part B**) |
| Standin `OPTIMAL+DCC` + `rdna4_vs_flush_one` (`g_vsCache` linear copyback) for `_disp` | `src/garnet-metal/garnet_textures.m`, `garnet_surface.m` | Unified `GarnetDisplayPipe` `ioaccel_vram` + GFX12 `SW_64KB_2D` Inline DCC (`bbc36f14`, `f38de368`, `2472e3ae`, `b3c44166`) | Live dual-display HDR10/SDR 3-HUBP Inline DCC soak passed on `b3c44166` (Full SIP `0x0000` + AMFI ON, `421,398+` flips, `hubp_uf=0`, `vm-fault=0`, zero visual corruption); slated for `0.3.0` retirement |

### Metal Runtime & Legacy Migration Aliases

| Fallback / Legacy Path | Location | Superseded By | Graduation Criteria Before Deletion |
| --- | --- | --- | --- |
| *Already retired*: `gm_cb_allow_ws_async_sched` & `GARNET_NO_VS_ASYNC_SCHED` (and remaining 4-arg `wait-sched` cleanup) | `src/garnet-metal/garnet_command_buffer.m`, `core/gm_surface_display.h` | Single consolidated `_ex` `waitUntilScheduled` policy + unified `gm_cb_needs_display_pipe_sync` | `gm_cb_allow_ws_async_sched` and `GARNET_NO_VS_ASYNC_SCHED` **already retired** alongside `rdna4scan`; keep unified `_ex` `waitUntilScheduled` display-sync, `_eventSegments`, and `!noSchedHandlers` guards intact |
| `GM_PATH_KILL_LEGACY` (`/private/tmp/rdna4m-off`) & `rdna4m-spv` legacy cache sweep | `src/garnet-app/Sources/GarnetCore/GarnetPaths.swift:129`, `tools/rdna4/deploy-common.sh:16,217`, uninstall scripts | Canonical `garnet-*` paths (`GLOSSARY.md`) | Delete in `0.3.0` (past pre-Garnet migration window; keep only if pre-Garnet -> `0.3.0` direct upgrades remain supported) |
| Legacy `GarnetGLDrawable` Mach-port `IOSurface` roundtrip path | `src/garnet-metal/garnet_device.m` (`GarnetGLDrawable`) | Direct `newTextureWithSurface:buffer:` / `initIOAccelSurfaceBufferWithDevice:surface:buffer:` | Confirm all `AppleMetalOpenGLRenderer` GL 2.1/3.2/4.1 windowed & MSAA callers use direct surface binding cleanly |
| `VK_IMAGE_TILING_LINEAR` probe-and-recreate fallback inside `ioaccel_vram` import | `src/garnet-metal/garnet_textures.m` (`gm_ioaccel_vram_import_vk_resources`) | Direct `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` creation | Confirm RADV `VK_EXT_image_drm_format_modifier` is unconditionally present across all supported Mesa builds |
| *Already retired*: `host_import` alignment reject for standard single-plane 2D `IOSurface`s with non-256B `bytesPerRow` | `src/garnet/src/amd/garnet_ioaccel_res.cpp` (`47d6c187`) | `ioaccel_vram` + kernel `vram_pitch` | **Already retired** in `47d6c187`; generic `host_import` stays permanently in Part B |

### Compute & Compiler

| Fallback / Legacy Path | Location | Superseded By | Graduation Criteria Before Deletion |
| --- | --- | --- | --- |
| Experimental `GARNET_GFX12_CS_VMEM_STACK_SCRATCH` / `SOA_LDS_STACK` opt-in passes | `mesa` (`src/amd/common/ac_nir.c`, `radv_shader_compute.c`) | Wave64 VGPR-resident baseline + future `GARNET_NATIVE_PM4` / BDA scalarization | Delete once confirmed unneeded in `0.2.7` Compute follow-up (already disproven as defaults: `-19k` PT and `-23k` overall) |
| `gm_decompose_compute_grid` multi-region remainder loop on `dispatchThreads:` | `src/garnet-metal/garnet_compute_blit_encoder.m` | `RDNA4X_V4_OPT_PARTIAL_THREADGROUPS` (`metal2vulkan` `LoweringInputs::partial_threadgroups`) | Keep fail-closed fallback for `GARNET_PARTIAL_TG=0` / `GARNETX_RC_REFUSED` during `0.2.x`; delete once `partial_threadgroups` and `metal2vulkan-runtime` cover all dispatch variants in `0.3.0` |
| `garnetxlate` ABI v4 shims (`garnet_xlate_v4.h`, `garnet_xlate_v4_bind.h`, `rdna4x_v4_*`, `GARNET_M2V_HW_EXTS=0`) and transitional ABI v5 bridge (`garnet_xlate_v5.h`) | `src/garnet-metal/garnet_xlate_v4*.h`, `garnet_shaders.m`, `garnet_pipeline_bindings.m` | Direct upstream `metal2vulkan-runtime` integration (`0.3.0`) | Remove ABI v4 entries once ABI v5 adoption graduates across render/tile/mesh/compute; remove ABI v5 C bridge & bespoke `GarnetMetal` pipeline/descriptor glue upon `0.3.0` `metal2vulkan-runtime` cutover |
| Bespoke single-stage mesh/object translator wrapper (`rdna4mesh_*` `garnetx_v4_translate_stage` loop) & missing `MTLTileRenderPipelineDescriptor` runtime wiring | `src/garnet-metal/garnet_mesh.m`, `garnet_compute_pipelines.m` | ABI v5 `garnetx_v5_compile_mesh` / `garnetx_v5_compile_tile` -> `metal2vulkan-runtime` (`0.3.0`) | Retire single-stage mesh stitching once ABI v5 linked mesh/object/fragment compilation graduates, then migrate to `metal2vulkan-runtime` in `0.3.0` |

---

## Part B: Permanent Safety, Compatibility & Recovery Rails (DO NOT Delete in `0.3.0`)

These paths are **not** legacy debt; they protect multi-SKU portability, BootKC/AuxKC parity, recovery, security, and macOS update resilience and **must stay permanently**:

1. **`perform_inner` + `MdCache` display recovery rail** (`src/garnet/src/amd/native_disp_flow.h`): permanent fallback when `GarnetOffsetProber` is `kFailed`, `garnet-ioaccel-res=0`, `garnet-disp-vram-flip=0`, no BO is present, or a format mismatch occurs (`INVARIANTS.md` rows 73 & 145).
2. **`disp_fams2_passthrough_flip`** (migrated into `GarnetDisplayPipe` / `dcn_display_pipe.{h,cpp}`): permanent idle-power invariant (`26–28 W / 0 RPM`).
3. **BAR0 memset & paging fallbacks** (`bar0_memset_vram` for `< 64 KiB`, `dma_unconfirmed`, hang, early boot, and `gZeroSrc` S3 re-zero; `bar0_fallback_transfer` when SDMA is down or Small-BAR visible): permanent hardware recovery and Small-BAR fallback rails.
4. **Generic `host_import` CPU staging & `_scheduleAfterPublish -> waitUntilCompleted`** (`garnet_textures.m`, `garnet_command_buffer.m`): required permanently for multi-plane, sub-rect, compressed, depth, `_disp`, and `GARNET_NO_IOACCEL_VRAM_CACHE` `IOSurface`s, and for CPU publish ordering while `host_import` exists.
5. **`res62_should_shortcut` / legacy `rdna4disp_res62` sizing** (`native_disp_flow.h`, `garnet_ioaccel_res_pure.h`): permanent prober-fail recovery rail for `ioaccel_res` slot 62.
6. **`> 512 MiB` `handle_vidmem_alloc` fall-through to legacy SysMem / family base `allocPhysical`**: permanent bounded-BO safety rail (verify live >512 MiB IOSurface behavior).
7. **Small-BAR (256 MiB BAR0) adaptive (lazy) Managed promotion & OOM/GTT fallback** (`gm_memory_pool.c`, `gm_managed_lifecycle.c`, `choose_vram_pool` `kHigh` pool): permanent default for Small-BAR and low-headroom SKUs (align `INVARIANTS.md` wording with `baf78041` Full-BAR eager vs Small-BAR adaptive behavior).
8. **Slot-267 stand-in memory objects (`gStandIn`) & dual-target `ioaccel_mem_get_length`** (`select_mem_get_length_target`): `gStandIn` stays permanently until real `IOAccel` framebuffer resources exist; dual-target `ioaccel_mem_get_length` stays permanently for AuxKC vs BootKC structural parity.
9. **System `IONDRVFramebuffer` Safe-Mode / Recovery Watchdog fallback** (`GarnetBootFramebufferHold` / `GarnetDisplayGate.cpp`): mandatory brick-prevention rail when kexts fail or Safe Mode boots.
10. **Fail-closed `GarnetOffsetProber` SysMem fallback** (`garnet_ioaccel_res.cpp` `kFailed` / `garnet-ioaccel-res=0`): protects against kernel panics if a future macOS build alters `IOAccelResource2` internals.
11. **Cross-task VRAM zeroing & hang/S3 recycle-pool flush** (`PureVramRecyclePool` security boundary): mandatory security invariant preventing cross-process VRAM disclosure (key cross-task ownership by `proc_uniqueid()`, SDMA-zero or pageon before cross-task import/flip, quarantine on SDMA-zero timeout).
12. **`commitAndHold` immediate-commit fail-closed branch & cheap triage switches** (`GARNET_SYNC_WAIT_SCHEDULED=1`, `GARNET_NO_COMMIT_AND_HOLD=1`, `GARNET_UMQ=0`, RADV fallback from `GARNET_NATIVE_PM4`): permanent deadlock-safety and triage rails.
13. **`IOFramebuffer::setGammaTable` / `MPCC_OGAM` & external monitor DDC/CI `(model(EDM))`** (`GarnetPrimaryFbCore.cpp`, `GarnetDisplayDdc.cpp`): permanent support for legacy CoreDisplay, HDR `NotPermitted`, and external DP/HDMI monitors without Apple TCON HIDs.

---

## Change Log
- `2026-12-10`: Created functional-domain retirement ledger.
- `2026-12-10`: Aligned Part A and Part B with static audit (`iscomplete_result`, legacy `wait-sched`, `rdna4m-off`/`rdna4m-spv`, 1-segment gamma gate; keeping `perform_inner`/`MdCache`, BAR0 memset/paging, `host_import`, `res62`, `>512 MiB` fallback, Small-BAR adaptive Managed, `gStandIn`, and `scan_fams2_passthrough_flip` permanent).
- `2026-12-11`: Added Compute & Compiler retirement entries for `gm_decompose_compute_grid`, `garnetxlate` ABI v4/v5 bridges, and bespoke `GarnetMetal` mesh/tile/pipeline-binding shims slated for `0.3.0` `metal2vulkan-runtime` cutover.
- `2026-12-14`: Moved `rdna4scan` sideband scanout from Part B to Part A slated for immediate deletion once unified `GarnetDisplayPipe` zero-copy flips and native `FP16` (`'RGhA'`) + fixed hardware ST.2084 PQ OETF graduate; tied `Standin OPTIMAL+DCC` / `rdna4_vs_flush_one` retirement directly to `ioaccel_vram` convergence; recorded dropping undocumented AGDC `0x1`/`0x4`/2-segment `0x2` reverse-engineering while keeping `scan_fams2_passthrough_flip` (migrated into `GarnetDisplayPipe`) and `perform_inner` + `MdCache` permanently in Part B.
- `2026-12-15`: Completed `rdna4scan` sideband scanout, Compute-PQ, `GARNET_LEGACY_SIDEBAND_SCANOUT`, `gm_cb_allow_ws_async_sched`, and `GARNET_NO_VS_ASYNC_SCHED` deletion from `Garnet.kext` and `GarnetMetal` (`85ba5ae7`..`dbefa598`, with `radv_darwin_scanout_` added to `tools/rdna4/radv-guard.sh` retired-symbol checks), preserving `GARNET_NATIVE_PM4_WS`, `ioaccel_vram` zero-copy, fallback `_vsOwned` / `host_import` coherence, and `disp_fams2_passthrough_flip` inside `GarnetDisplayPipe`. Tightened `g_vsCache` linear copyback retirement criteria to require live multi-display GFX12 Inline DCC soak sign-off (`bbc36f14`/`f38de368`/`2472e3ae`).
- `2026-12-16`: Recorded live dual-display HDR10/SDR 3-HUBP GFX12 Inline DCC soak sign-off on `b3c44166` (Full SIP `0x0000` + AMFI ON) for row 18 (`Standin OPTIMAL+DCC` / `g_vsCache`), slating it for `0.3.0` retirement.
