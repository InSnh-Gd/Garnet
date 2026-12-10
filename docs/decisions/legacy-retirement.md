# Superseded Fallbacks and Legacy Retirement Ledger

This ledger tracks fallback paths, transitional kill-switches, and superseded compatibility layers grouped by functional domain so they can be **cleanly removed once proven stable** (target cleanup milestone: `0.3.0`) without accidentally deleting permanent hardware/recovery safety rails.

---

## Part A: Slated for Retirement After Stability Graduation (Target: `0.3.0`)

### Display & Scanout

| Fallback / Legacy Path | Location | Superseded By | Graduation Criteria Before Deletion |
| --- | --- | --- | --- |
| Sideband `rdna4scan` primary scanout path | `src/garnet/src/dcn/dcn_scanout_mt.{h,cpp}`, `src/garnet-metal/garnet_surface.m` (`rdna4_disp_flip`) | Unified `GarnetDisplayPipe::performTransaction` + `isTransactionComplete` over `GarnetSharedVramBo` | Zero `0xe00002be` / black-screen regressions across Navi 44 & Navi 48, primary + dual display, HDR10 + SDR, FAMS2 `26–28W` idle, and S3 sleep/wake over full `0.2.6`–`0.2.7` cycle |
| `garnet-disp-vram-flip=0` transitional boot-arg | `src/garnet/src/amd/native_disp.{cpp,h}` | Default-ON unified DisplayPipe VRAM flip | Same as above; remove once unified DisplayPipe VRAM flip is unconditional |
| `native_disp_flow.h::perform_inner` primary SysMem BAR0 CPU row `memcpy` | `src/garnet/src/amd/native_disp_flow.h` | Zero-copy `GarnetSharedVramBo` HUBP flip | Verify whether non-VRAM Boot/Recovery/Installer transitions ever submit SysMem-only transactions; keep minimal cold-boot fallback if required, delete hot-path CPU copy loop |
| Legacy `kResShortcutBit` (`slot 62` SysMem shortcut) | `src/garnet/src/amd/native_disp_flow.h`, `garnet_ioaccel_res_pure.h` (`res62_should_shortcut`) | Active `IOAccelResource2`/`GarnetVidMemory` VRAM takeover (`kValid`) | Only retire if `GarnetOffsetProber` no longer needs a fail-closed SysMem fallback (note: if fail-closed prober safety is retained across macOS 27+, keep in Part B!) |

### Metal Runtime & Cross-Process Surfaces

| Fallback / Legacy Path | Location | Superseded By | Graduation Criteria Before Deletion |
| --- | --- | --- | --- |
| `GARNET_SYNC_WAIT_SCHEDULED=1` synchronous `waitUntilScheduled` override | `src/garnet-metal/garnet_command_buffer.m`, `core/gm_surface_display.h` | Non-blocking ring-submit `waitUntilScheduled` for `ioaccel_vram` surfaces | Zero tearing/blank-frame/sync regressions across XMCL, Safari, AppKit live resize, and `WindowServer` |
| `GARNET_NO_COMMIT_AND_HOLD=1` & legacy immediate-commit fallback | `src/garnet-metal/garnet_command_buffer.m`, `garnet_commands.m` | Deferred-wake `commitAndHold` FIFO batching | Zero hangs or ordering issues across OpenGL/Metal workloads |
| Legacy `GarnetGLDrawable` Mach-port `IOSurface` roundtrip path | `src/garnet-metal/garnet_device.m` (`GarnetGLDrawable`) | Direct `newTextureWithSurface:buffer:` / `initIOAccelSurfaceBufferWithDevice:surface:buffer:` | Confirm all `AppleMetalOpenGLRenderer` GL 2.1/3.2/4.1 windowed & MSAA callers use direct surface binding cleanly |
| `VK_IMAGE_TILING_LINEAR` probe-and-recreate fallback inside `ioaccel_vram` import | `src/garnet-metal/garnet_textures.m` (`gm_ioaccel_vram_import_vk_resources`) | Direct `VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT` creation | Confirm RADV `VK_EXT_image_drm_format_modifier` is unconditionally present across all supported Mesa builds |
| `bar0_memset_vram` large-BO cold zeroing loop (`>= 64 KiB`) | `src/garnet/src/amd/garnet_ioaccel_res.cpp` (`bo_zero_sdma_unlocked`) | Same-task `PureVramRecyclePool` + batched SDMA `COPY_LINEAR` zeroing from `gZeroSrc` | Keep `< 64 KiB` / SDMA-unavailable fallback only; retire large-BO BAR0 loop if SDMA zeroing proves 100% reliable across S3/reset |
| Legacy `rdna4m-*` / `RDNA4_BUILD_*` transition compatibility aliases | `src/garnet-app/`, `tools/rdna4/` | Canonical `garnet-*` identifiers (`GLOSSARY.md`) | Confirm zero upgrade users remain on pre-`0.2.x` config/LaunchAgent paths |

### Compute & Compiler

| Fallback / Legacy Path | Location | Superseded By | Graduation Criteria Before Deletion |
| --- | --- | --- | --- |
| Experimental `GARNET_GFX12_CS_VMEM_STACK_SCRATCH` / `SOA_LDS_STACK` opt-in passes | `mesa` (`src/amd/common/ac_nir.c`, `radv_shader_compute.c`) | Wave64 VGPR-resident baseline + future `GARNET_NATIVE_PM4` / BDA scalarization | Delete once confirmed unneeded in `0.2.7` Compute follow-up (already disproven as defaults: `-19k` PT and `-23k` overall) |
| Legacy `GARNET_MANAGED_ADAPTIVE=1` lazy promotion on Full-BAR | `src/garnet-metal/core/gm_managed_lifecycle.{h,c}` | Default Full-BAR eager creation-time Managed VRAM + 85%/70% hysteresis demotion | **Caution**: keep lazy adaptive logic for Small-BAR (256 MiB) / low-headroom SKUs; only retire the Full-BAR triage env flag if unused |

---

## Part B: Permanent Safety & Compatibility Rails (DO NOT Delete in `0.3.0`)

These paths are **not** legacy debt; they protect multi-SKU portability, recovery, security, and macOS update resilience and must stay permanently:

1. **System `IONDRVFramebuffer` Safe-Mode / Recovery Watchdog fallback** (`GarnetBootFramebufferHold` / `GarnetDisplayGate.cpp`): mandatory brick-prevention rail when kexts fail or Safe Mode boots.
2. **Fail-closed `GarnetOffsetProber` SysMem fallback** (`garnet_ioaccel_res.cpp` `kFailed` / `garnet-ioaccel-res=0`): protects against kernel panics if a future macOS build alters `IOAccelResource2` internals.
3. **Small-BAR (256 MiB BAR0) & Low-VRAM OOM / GTT fallback paths** (`gm_memory_pool.c`, `gm_managed_lifecycle.c`, `choose_vram_pool` `kHigh` pool): mandatory for users with Resizable BAR disabled in BIOS or 8 GiB cards under heavy memory pressure.
4. **`host_import` CPU staging path for genuine CPU-only / unsupported-format `IOSurface`s** (`garnet_textures.m`): required for exotic/planar/non-VRAM `IOSurface` formats that cannot be directly backed by `GarnetSharedVramBo`.
5. **Cross-task VRAM zeroing & hang/S3 recycle-pool flush** (`PureVramRecyclePool` security boundary): mandatory security invariant preventing cross-process VRAM disclosure.
6. **KCQ fallback (`GARNET_UMQ=0`) and RADV fallback from `GARNET_NATIVE_PM4`**: mandatory triage and unsupported-feature fallback rails.
7. **External monitor DDC/CI `(model(EDM))` brightness path** (`GarnetDisplayDdc.cpp`): required permanently for external DP/HDMI monitors without Apple TCON HIDs.

---

## Change Log
- `2026-12-10`: Created functional-domain retirement ledger (pending enrichment with `opus-native-review` final P0/P1 audit findings).
