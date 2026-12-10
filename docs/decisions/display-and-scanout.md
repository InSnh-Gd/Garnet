# Display, Framebuffer, Scanout, AGDC, VRR, and Brightness

## 1. Inherit `IOFramebuffer` Directly (Do Not Use `IONDRVFramebuffer`)

- **Status**: Accepted (since initial public release `c7ea4958`)
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/GarnetPrimaryFb*.cpp`, `src/garnet/src/GarnetDisplayNub.*`, `src/garnet/src/GarnetDisplayGate.cpp`, `src/garnet/src/syskc_latebind.cpp`)

### Context
macOS provides both the legacy PowerPC/EFI-GOP `IONDRVFramebuffer` (`DoDriverIO`) shell and full `IOFramebuffer` + `AppleGraphicsDeviceControl` (AGDC) subclassing used by Apple's `AMDRadeonX6000Framebuffer` and `AppleIntelFramebuffer`.

### Decision
Implement primary (`AMDGarnetPrimaryFramebuffer`) and secondary (`GarnetDisplayNub`) displays as direct `IOFramebuffer` subclasses paired with AGDC. Explicitly reject `IONDRVFramebuffer` in `GarnetDisplayGate.cpp` while leaving Apple's system `IONDRVFramebuffer` intact (never calling `terminate()` on it under BootKC late-bind) so Safe Mode and recovery watchdog boots fall back cleanly to EFI GOP.

### Alternatives Considered
- **Hook/wrap `IONDRVFramebuffer` (`IOBootNDRV`)**:
  - Rejected: `CoreDisplay` treats `IONDRVFramebuffer` as a legacy static 8-bit framebuffer, constraining native DCN 4.01 dynamic DP 2.1 UHBR / HDMI DML 2.1 modesetting, 10-bit HDR10/PQ metadata, independent dual-display hotplug, VRR range reporting, and DDC/CI brightness.

### Consequences
- Full parity with modern macOS display features, at the cost of answering modern `CoreDisplay`/`IOPresentment` AGDC capability queries accurately.

---

## 2. Graduate `GarnetDisplayPipe` Zero-Copy VRAM Flips Over Sideband `rdna4scan` and SysMem Copy

- **Status**: Held out of `0.2.6` — Deferred to `0.2.7` (`feat/disp-vram-flip`, `1866655b`; kill-switch `garnet-disp-vram-flip=0`)
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/amd/native_disp*.{cpp,h}`, `src/garnet/src/dcn/dcn_scanout_mt.{h,cpp}`, `src/garnet/src/GarnetPrimaryFbFams2Pm.cpp`, `src/garnet-metal/garnet_textures.m`, `src/garnet-metal/garnet_command_buffer.m`)

### Context
Apple's `AMDRadeonX6000_AMDAccelDisplayPipe::performTransaction` scans out `IOAccelResource2` VRAM buffers directly across all heads. Previously, Garnet's `native_disp_flow.h::perform_inner` copied `IOAccelSysMemory` scanlines synchronously into BAR0 console memory on the CPU whenever sideband `rdna4scan` was inactive (Display 1, non-native scaled modes, resize/format transitions).

The prototype on `feat/disp-vram-flip` (`1866655b`) confirmed sound low-level invariants: DCN 4.01 HUBP addressing (`dcn41_hubp_program_flip`, `hubp_addr_allowed`, FAMS2 `build_graphics_flip`) is fully 48-bit across the aperture window, `vram_flip_validate` checks pitch, linear/no-DCC, HUBP/CNVC format parity, bounds, and console overlap, and `scanAcquire` keeps its `hwPend || earliest != primary` refusal. However, static audit before `0.2.6` identified three critical blockers and four supporting hardening items that require fixes before merge.

### Decision
Hold `feat/disp-vram-flip` (`1866655b`) out of `0.2.6` and target **`0.2.7`**, keeping `WindowServer` `_disp` sync (`isWs && rdna4IsDisp` in `gm_cb_has_non_ioaccel_ios_write`) intact until all blockers below are resolved and live-verified:

1. **P0-1 — BO retire timeout UAF while HUBP scans out** (`native_disp_pure.h:1013,1235-1239`, `native_disp_flow.h:765-771,780-783`, `GarnetPrimaryFbFams2Pm.cpp:834`):
   - *Root cause*: `kFlipRetireTimeoutNs` (`250 ms`) releases the old BO into `PureVramRecyclePool` (un-zeroed) even when `earliestMc == r.mc`, and failed `pipe_flip_begin_restore` or DPMS blank (`rdna4disp_on_primary_modeset(false)`) triggers `forceRelease=true` / `restoreHw=false` while HUBP still holds the BO address.
   - *Fix criteria*: Release only when HUBP has provably moved away (`!hwPend && earliestMc != r.mc`) or OTG/HUBP is disabled and drained; move timed-out BOs to a quarantine list and retry later instead of calling `release_bo_internal`; on DPMS blank, restore the console address first or retain the BO until unblank; add an offline unit test proving a timeout while `earliestMc == bo` keeps the BO retained.
2. **P0-2 — Stale / frozen VRAM frame on Display 1 and Display 0 fallback** (`garnet_textures.m:2663`, `garnet_command_buffer.m:47-48`, `garnet_ioaccel_res.cpp:2499,2939,3067,3162,3251+`):
   - *Root cause*: `WindowServer` `_disp` swapchains are SysMem (`!disp &&` excludes them from `ioaccel_vram`) and receive pixels via GPU `host_import` writebacks under read-only locks (unlock seed stays unchanged). Because `vram_valid` is never cleared, `prepare_scanout_bo_for_res` skips paging on after the first frame (`!vram_valid || liveSeed != synced_seed`), freezing Display 1 and Display 0 fallback.
   - *Fix criteria*: Admit a zero-copy VRAM flip only when the BO is **VRAM-authoritative** (`PUBLISH_WRITE` advanced `write_gen` after the last pageon and the producer fence has signalled); for sysmem-authoritative surfaces, page on every transaction or fall back to the copy path; add telemetry counters (`vramFlipAdmit`, `vramFlipStaleReject`, `pageonPerTxn`) and live verification with animated content on Display 1.
3. **P0-3 — `rdna4scan` lockout disables VRR, keepalive, and storm guard** (`dcn_scanout_mt.cpp`, `native_disp_flow.h:722-724`):
   - *Root cause*: `scanAcquire` returns `kBusy` while `gDispVramFlipOwned` is set and DisplayPipe clears ownership only on fallback or teardown. After `rdna4scan`'s normal 3-reject release + `250 ms` cooldown, DisplayPipe holds HUBP0 permanently, silently disabling `rdna4vrrpace` (`garnet-vrr`), keepalive/health logic, and the storm guard while userland health spins on `kBusy`.
   - *Fix criteria*: Reverse precedence so `rdna4scan` acquire asks DisplayPipe to restore the console and drop ownership under `gScan.lock` (or restrict Display 0 VRAM flips to periods when `rdna4scan` is unbound/disabled), and record ownership *before* `program_flip`.
4. **Additional hardening required for `0.2.7`**:
   - Bound submit-time producer wait in `submitTransaction` to one vblank (not `2 s`) before falling back.
   - Copy SysMem before restoring HUBP to console on fallback so old console frames do not flash.
   - Verify `IOSurface::getUnlockSeed` takes no IOSurface lock to avoid `lockSurface -> deviceCacheControl -> accel` lock inversion.
   - Defer BO releases triggered under `fFbLock` (`applyHardwareModeLocked` / `applyDpmsLocked`) to a `thread_call` so `vram_reclaim_or_defer -> wait_gfx_seq` never runs under `fFbLock`.

### Consequences
- `0.2.6` ships without stale Display 1 frames, DPMS UAF risk, or silent `rdna4scan` VRR/health lockout.
- `0.2.7` can safely promote unified `GarnetDisplayPipe` VRAM flips once the three P0 blockers and four hardening items pass live multi-display verification (`IRQFaults=0`, `0xe00002be=0`, idle `26–28W / 0 RPM`, HDR10/SDR zero-glitch, smooth XMCL resize); sideband `rdna4scan` remains permanent until `GarnetDisplayPipe` reaches VRR pacing and health parity (tracked in [legacy-retirement.md](legacy-retirement.md)).

---

## 3. AGDC `0x711` Hardware Pipeline Capabilities: Separate Safe Capabilities from Uncalibrated Color Matrices

- **Status**: `GammaArray 0x2` active; `CursorArray 0x8000` removed from `0.2.6` (zeroed pending `IOPresentment` `0x8000` disassembly); `CSCArray 0x1` & `DegammaArray 0x4` isolated on `feat/agdc-dpp-color` for `0.2.7`
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/dcn/agdc_types.h`, `src/garnet/src/dcn/dcn41_gamma_hw.{hpp,cpp}`)

### Context
`IOPresentment` queries AGDC selector `0x711` (`kAGDCPipelineCapabilities`) for bitmask types `0x1` (CSC), `0x2` (Gamma), `0x4` (Degamma), `0x10` (Scaler), `0x40` (InlineBuffer), and `0x8000` (Cursor). Returning a zeroed struct for `type = 0x2` (`count == 0`) caused `CoreDisplay` to spam `"Attempting to get capabilities from plane with no gamma"` thousands of times in SDR.

### Decision
- **Keep `type = 0x2` (`GammaArray`, 256-entry 16-bit LUT matching `dcn41_gamma_hw`) active** (`b10f3daf` + `MaximumSize` field fix): its layout matches the disassembled `IOPresentment` gamma parser at `0x7ff815998a30` (count `@+0x08`, entry stride `0x32c`, plane mask `@+0x10`, `NonAtomicApplicationPeriod = 1.0f` `@+0x18`, `Type = 0x2000` `@+0x1c`, `FixedFormat = 1` `@+0x20`, `ConfigurationID = 0` `@+0x24`, `MinimumValue`/`MaximumValue` `@+0x2c/+0x30`, `MaximumSize = 256` `@+0x34`). Verify live that `fbTelemetryRecordGamma` (`GarnetPrimaryFbCore.cpp:2002`) still increments on Night Shift and ColorSync changes, and plan 2-segment gamma in `0.2.7` to eliminate 10-bit panel banding.
- **Remove `type = 0x8000` (`CursorArray`) from `0.2.6`** (originally prototyped in `3ced94ac` with `flags=0xe5`, `max=128`; removed in the Opus kernel hardening pass): DCN 4.01 supports a 256x256 hardware cursor, `perform_inner` currently honors only `kDirtyPlane0`, and no `IOPresentment` `0x8000` parser disassembly artifact exists yet. Leave `0x8000` zeroed until `IOPresentment` `0x8000` struct offsets are disassembled and live-verified (cursor visibility/movement, large accessibility cursor, `setCursorImage`/`setCursorState` counters).
- **Do not advertise `type = 0x1` (`CSCArray`) or `type = 0x4` (`DegammaArray`) in `0.2.6`**: keep the prototype isolated on `feat/agdc-dpp-color` until all `0.2.7` prerequisites are satisfied:
  1. Disassemble `IOPresentment` parser layouts for `0x1` CSC (`+0x440`), `0x4` Degamma (`+0x3718`), and 2-segment gamma (segment-2 count `0x200`), documenting stride, types, and range fields.
  2. Confirm `IOAccelDisplayPipeTransaction2` dirty bits and payload offsets for CSC/Degamma/Gamma (`perform_inner` currently honors `kDirtyPlane0` only).
  3. Advertise and honor atomically with identity fallback so `WindowServer` does not drop shader-side color transforms silently.
  4. Establish a single owner for `MPCC_OGAM` between `IOFramebuffer::setGammaTable` and DisplayPipe gamma, including HDR10 (PQ) behavior.
  5. Enforce DCN 4.01 fixed-point-only kernel programming, double-buffered latch under `OTG_MASTER_UPDATE_LOCK`, dual-DPP updates under ODM, FAMS2/DMCUB window safety, and S3/DPMS LUT restore.
  6. Complete live colorimeter / pattern calibration across Night Shift, True Tone, ICC profiles, and EDR headroom (with explicit user sign-off before choosing default state).

### Alternatives Considered
- **Advertise `0x1`, `0x4`, or unverified `0x8000` before `IOPresentment` disassembly and calibration**:
  - Rejected: advertising `0x1`/`0x4` stops `WindowServer` GPU-shader Night Shift / True Tone / EDR transforms prematurely, and an unverified `CursorArray` contract risks routing the cursor onto an unhandled `IOPresentment` cursor-plane transaction path (`kWsRearmBudget` crash loop).

---

## 4. Keep VRR Default-ON in Standby (`garnet-vrr=1`) and External Monitor DDC Brightness (`(model(EDM))`)

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/GarnetPrimaryFbModeset.cpp`, `src/garnet/src/GarnetDisplayDdc.cpp`)

### Context
Activating DCN VRR timing immediately on boot blocked FAMS2 MCLK downclocking (`~31W` idle) even when macOS VRR was not enabled by the user. Separately, external DP/HDMI monitors lack Apple XDR TCON HIDs for brightness control.

### Decision
- Keep `garnet-vrr` default-ON in **standby** (`Garnet,VrrState = "standby (48-160Hz ready; OS VRR inactive)"`, `fVrr.active = false` until OS enables VRR or `garnet-vrr=2` is forced, `garnet-vrr=0` kill-switch), preserving `26W / 0 RPM` idle power with FAMS2 v2.1 active (`1a6784fb`). Defer macOS System Settings `"Variable (48-160 Hz)"` advertisement (`primary_fb_pure.h` VRR sync bit `0x10`) and dynamic `fVrr.osEnabled` toggle callbacks to `0.2.7` pending `CoreDisplay` / `AMDRadeonX6000Framebuffer` VRR handshake disassembly and live FAMS2/VRR toggle verification.
- Retain `GarnetDisplayDdc.cpp` `(model(EDM))` + `IODisplayParameters` readback sync (`27250660`) for external monitor SDR brightness/volume; keep HDR10 EDR brightness bridging as a separate follow-up so SDR/HDR scanout remains decoupled.

---

## Change Log
- `2026-12-10`: Initial functional-domain consolidation (`c7ea4958`, `1a6784fb`, `27250660`, `b10f3daf`, `3ced94ac`, `feat/disp-vram-flip`, `feat/agdc-dpp-color`).
- `2026-12-10`: Recorded Opus static audit findings: held `feat/disp-vram-flip` (`1866655b`) out of `0.2.6` for `0.2.7` (three P0 blockers and four hardening items), removed unverified `CursorArray 0x8000` (`3ced94ac`) from `0.2.6` pending `IOPresentment` `0x8000` disassembly, and documented `0.2.7` AGDC CSC/Degamma/2-segment gamma prerequisites.
