# Display, Framebuffer, Scanout, AGDC, VRR, and Brightness

## 1. Inherit `IOFramebuffer` Directly (Do Not Use `IONDRVFramebuffer`)

- **Status**: Accepted (since initial public release `c7ea4958`)
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/GarnetPrimaryFb*.cpp`, `src/garnet/src/GarnetDisplayNub.*`, `src/garnet/src/GarnetDisplayGate.cpp`, `src/garnet/src/syskc_latebind.cpp`)

### Context
macOS provides both the legacy PowerPC/EFI-GOP `IONDRVFramebuffer` (`DoDriverIO`) shell and full native `IOFramebuffer` + `AppleGraphicsDeviceControl` (AGDC) subclassing.

### Decision
Implement primary (`AMDGarnetPrimaryFramebuffer`) and secondary (`GarnetDisplayNub`) displays as direct `IOFramebuffer` subclasses paired with AGDC. Explicitly reject `IONDRVFramebuffer` in `GarnetDisplayGate.cpp` while leaving Apple's system `IONDRVFramebuffer` intact (never calling `terminate()` on it under BootKC late-bind) so Safe Mode and recovery watchdog boots fall back cleanly to EFI GOP.

### Alternatives Considered
- **Hook/wrap `IONDRVFramebuffer` (`IOBootNDRV`)**:
  - Rejected: `CoreDisplay` treats `IONDRVFramebuffer` as a legacy static 8-bit framebuffer, constraining native DCN 4.01 dynamic DP 2.1 UHBR / HDMI DML 2.1 modesetting, 10-bit HDR10/PQ metadata, independent dual-display hotplug, VRR range reporting, and DDC/CI brightness.

### Consequences
- Full parity with modern macOS display features, at the cost of answering modern `CoreDisplay`/`IOPresentment` AGDC capability queries accurately.

---

## 2. Graduate `GarnetDisplayPipe` Zero-Copy VRAM Flips Over Sideband `rdna4scan` and SysMem Copy

- **Status**: **Graduated and single-track** (`rdna4scan` deleted in `85ba5ae7` / `a9825b5f` / `dbefa598`; `SW_64KB_2D` zero-copy live-verified on `2a061a5d` / `5e468522`; kill-switch `garnet-disp-vram-flip=0`)
- **Date**: 2026-12-10 (updated 2026-12-15)
- **Repos**: `Garnet` (`src/garnet/src/amd/native_disp*.{cpp,h}`, `src/garnet/src/dcn/dcn_display_pipe.{h,cpp}`, `src/garnet/src/GarnetPrimaryFbFams2Pm.cpp`, `src/garnet-metal/garnet_textures.m`, `src/garnet-metal/garnet_command_buffer.m`)

### Context
Native macOS `IOAccelDisplayPipe2::performTransaction` implementations scan out `IOAccelResource2` VRAM buffers directly across all heads. Previously, Garnet's `native_disp_flow.h::perform_inner` copied `IOAccelSysMemory` scanlines synchronously into BAR0 console memory on the CPU whenever sideband `rdna4scan` was inactive (Display 1, non-native scaled modes, resize/format transitions).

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
- **Keep `type = 0x2` (`GammaArray`, 256-entry 16-bit LUT matching `dcn41_gamma_hw`) active with `flags = RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY (0x4000u)`** (`b10f3daf` + `MaximumSize` field fix + unscaled 1:1 HDR10 overexposure fix): its layout matches the disassembled `IOPresentment` gamma parser at `0x7ff815998a30` (count `@+0x08`, `flags = 0x4000u` `@+0x0c` passed through `AGDCFlagsToIOPresentment` `& 0x803fffff`, entry stride `0x32c`, plane mask `@+0x10`, `NonAtomicApplicationPeriod = 1.0f` `@+0x18`, `Type = 0x2000` `@+0x1c`, `FixedFormat = 1` `@+0x20`, `ConfigurationID = 0` `@+0x24`, `MinimumValue`/`MaximumValue` `@+0x2c/+0x30`, `MaximumSize = 256` `@+0x34`). Leaving `flags = 0` caused `CoreDisplay::DisplayPipe::IsEOTFSupportedInHW()` to take its `0`-flag wildcard (`flags & 0x1f000 == 0`), detach `CoreDisplay` (`DetachCode = 0`) on every unscaled 1:1 HDR10 mode (`px == physical`, where 1:1 Scaler caps pass), and emit raw sRGB/gamma-2.2 pixels alongside an unhandled `IOAccelDisplayPipeTransactionSetPipePostGammaTable` PQ LUT (measured live via MMHUB VMID 15 `HUBP0` VRAM readback: dark wallpaper `(144,148,197)` / white `1023` raw sRGB on unscaled `1920x1080`/`3840x2160`/`2560x1440` 1x vs true ST.2084 PQ `(211,215,258)` / white `~594` on scaled `5120x2880 -> 3840x2160`). Setting `flags = 0x4000u` (bit 14 inside `0x1f000`, atomic bit 2 clear) keeps `GammaChannelTableEntryCountAndType()` valid with zero `"no gamma"` spam while rejecting every non-constant DisplayPipe EOTF curve (`0x9000` increasing, `0x8000` non-decreasing, `0x12000` decreasing, `0x10000` non-increasing) so unscaled 1:1 HDR10 stays on `CoreDisplay`'s GPU PQ path until `perform_inner` implements atomic `PipePostGammaTable` with single-owner `MPCC_OGAM` coordination. **Live-Verified (RX 9060 XT, Full SIP `0x00000000` + AMFI ON, `0.2.7b1`)**: scaled `5120x2880@160Hz` and unscaled `1920x1080@160Hz`, `1920x1080@120Hz`, and `2560x1440@160Hz` all read back true ST.2084 PQ (`HUBP0_FMT=10`, `CNVC0_FMT=10`, `MPCC0_OGAM=0x0`, `DP1_SEC=0x901111`, `DP1_MSA=0x40`, max `476..527` vs raw `1023`), 1:1 SDR detach cleared cleanly (`DP1_SEC=0x801111`, `DP1_MSA=0x0`), zero `"no gamma"` log hits, `IRQFaults=0`, `hubp_uf=0x0`.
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
- Keep `garnet-vrr` default-ON in **standby** (`Garnet,VrrState = "standby (48-160Hz ready; OS VRR inactive)"`, `fVrr.active = false` until OS enables VRR or `garnet-vrr=2` is forced, `garnet-vrr=0` kill-switch), preserving `26W / 0 RPM` idle power with FAMS2 v2.1 active (`1a6784fb`). Defer macOS System Settings `"Variable (48-160 Hz)"` advertisement (`primary_fb_pure.h` VRR sync bit `0x10`) and dynamic `fVrr.osEnabled` toggle callbacks pending `CoreDisplay` / `IOFramebuffer` VRR handshake verification and live FAMS2/VRR toggle testing.
- Retain `GarnetDisplayDdc.cpp` `(model(EDM))` + `IODisplayParameters` readback sync (`27250660`) for external monitor SDR brightness/volume; keep HDR10 EDR brightness bridging as a separate follow-up so SDR/HDR scanout remains decoupled.

---

## 6. AGDC `0x711` Scaler Capabilities & HDR10 Bayer Dithering (10-bit/FP16 WindowServer Composition)

- **Status**: Landed (`0x01070007u` masks + strict 1:1 `[h, w, h, w]` bounds + 4x4 ordered Bayer dithering)
- **Repos**: `Garnet` (`src/garnet/src/dcn/agdc_types.h`, `src/garnet-metal/garnet_hdr_pq.h`, `src/garnet-metal/garnet_surface.m`)

### Context
Under `2560x1440` HiDPI (`5120x2880 -> 3840x2160`) with HDR10 active, `IOFramebuffer` already exposed `maxDepthIndex = 1` (`ARGB2101010`), yet `NSScreen.main.depth` fell back to `520` (8 bpc) and live HUBP0 10-bit VRAM capture showed `2544 / 2544` sampled channels matching exact 8-bit bit-replication `(v8 << 2) | (v8 >> 6)` (step-4 contours across SDR `0..203 nits`).

### Measured Evidence & Root Cause
1. **`RDNA4_AGDC_SCALER_TYPE` (`0x10`) pixel format bitmask mismatch**: `IOPresentment`'s AGDC-to-IOP mask translator discards bit 19 of `0x00080004u` (`out+0x0c`) and maps only bit 2 -> `0x00000010_00000000` (zero overlap with `CoreDisplay`'s `'ARGB'`, `'l10r'`, or `'RGhA'`), while `SourceUpScalingArray[0]`/`SourceDownScalingArray[0]` (`0x00050005u`) omitted `'l10r'` and `'RGhA'`. `IOPresentment` also swaps `[0]<->[1]` and `[2]<->[3]` via `pshufd $0xb1` before `[minW, minH, maxW, maxH]`.
2. **Hardware downscale advertisement contract (live clean-reboot regression)**: Advertising `SourceDownScalingArray > (h, w)` (e.g. `16384x16384`) before implementing display-pipe scaling caused `WindowServer` to bypass Metal HiDPI downscaling and hand raw `5120x2880` IOSurfaces directly to `IOAccelDisplayPipe` (`disp: perform` rejected with `kPfGeom` geometry out of bounds) and `rdna4_scanout_record_in_cb` (`surfW != pw || surfH != ph`), resulting in a black screen on `2560x1440` HiDPI (`3840x2160@160Hz`) while native `1:1` `3840x2160@60Hz` login worked cleanly with `'l10r'`.
3. **Un-dithered PQ quantization in `garnet_hdr_pq_{comp,img_comp}_spv`**: Both `BGRA8_TO_L10R` (`mode == 2`) and PQ float->10-bit quantization used un-dithered `(c << 2) | (c >> 6)` / fixed `+ 0.5` rounding.
4. **HDR10 Double-PQ + Double-Gamut-Matrix on `'l10r'` (`GARNET_CS_SDR`)**: Once `RDNA4_AGDC_FMT_L10R` was advertised, `CoreDisplay` upgraded `'CoreDisplay Scanout'` from 8-bit `'BGRA'` to true 10-bit `'l10r'` (`3840x2160`) and rendered wire-format BT.2020 ST.2084 PQ directly into `'l10r'` while attaching the monitor's custom EDID ICC v2.1 `'RGB '` profile (no `'cicp'` tag -> `GARNET_CS_SDR`). `garnet_scan_classify()` routed `(live_fmt=10, hdr_active=1, 'l10r', GARNET_CS_SDR)` to `GARNET_SCAN_COMPUTE_SRGB_PQ_L10R` (`mode 5`, originally added in `a437b93a` before `'l10r'` was advertised), applying `sRGB_EOTF + Rec.709->BT.2020 + PQ_encode(203 nits)` a second time on already-PQ pixels: SDR white (`594/1023 = 203 nits`) was crushed to `468/1023` (`~60 nits`, decoded `sRGB8 = 148`), dark shadows were lifted ~3-5x (`SDR=13 -> 33`, `p05 (5,15,108) -> (36,33,88)`), and wide-gamut colors were desaturated into washed-out gray.

### Decision
- Set `RDNA4_AGDC_PLANE0_PIXEL_FORMATS = 0x01070007u` (`'ARGB' | 'BGRA' | 'l10r' | 'RGhA'`) on Plane 0 (`out+0x0c`), `SourceUpScalingArray[0]` (`out+0x40`), and `SourceDownScalingArray[0]` (`out+0x1c8`), preserving `[minH, minW, maxH, maxW]` wire order.
- Keep BOTH `SourceUpScalingArray[0]` and `SourceDownScalingArray[0]` strictly 1:1 `(h, w, h, w)` matching the active panel timing (no hardcoded resolution caps, and no advertised hardware downscaling until BOTH `disp: perform` and `rdna4_scanout` implement DCN4 DPP DSCL or GPU downscale).
- Route `fourcc == RDNA4S_FOURCC_L10R` under `hdr_active != 0` with `cs == GARNET_CS_ITUR_2100_PQ || cs == GARNET_CS_SDR` directly to `GARNET_SCAN_RAW_COPY` (bit-exact 10-bit PQ pass-through matching `CoreDisplay` / `IOAccelDisplayPipe` semantics and `GARNET_SCAN_BGRA_TO_L10R`), reserving `GARNET_SCAN_COMPUTE_SRGB_PQ_L10R` strictly for `GARNET_CS_EXT_SRGB` and keeping `GARNET_CS_UNKNOWN` (HLG/YCbCr/limited-range) fail-closed (`GARNET_SCAN_REJECT`), while preserving `'RGhA'`/`'w30r'` Compute-PQ paths untouched.
- Keep centered 4x4 ordered Bayer dithering (`((b + 0.5) / 16.0)`) in `garnet_hdr_pq_comp_spv` and `garnet_hdr_pq_img_comp_spv` for float->10-bit quantization and HDR-active `BGRA8` fallback (`GARNET_HDR_PQ_MODE_BGRA8_TO_L10R_HDR = 10u`, preserving `0->0`, `255->1023`, neutral gray, and bit-exact SDR `mode == 2`).

### Rejected Alternatives
- **Advertise `SourceDownScalingArray > (h, w)` without implementing display-pipe / GPU downscale**:
  - Rejected on live RX 9060 XT hardware: causes `WindowServer` to skip Metal HiDPI downscaling and emit `5120x2880` surfaces into `1:1` `disp: perform` (`kPfGeom`) and `rdna4_scanout`, producing a black screen.
- **Run `GARNET_SCAN_COMPUTE_SRGB_PQ_L10R` on `GARNET_CS_SDR` `'l10r'` surfaces under HDR10**:
  - Rejected on live RX 9060 XT hardware: `CoreDisplay` already writes BT.2020 ST.2084 PQ into `'l10r'` under HDR10 while tagging it with the display's EDID ICC profile; re-running sRGB->PQ crushes 203-nit white (`594 -> 468`), lifts dark shadows, and washes out HDR output to gray.

---

## Cold link sequencing and scanout acquisition

The reported dual-display hangs show all-ones reads in the SMU, DMUB and display blocks before the desktop stops progressing. DP and HDMI fail before normal timing verification. Clock-gated access is a sequencing defect common to both paths; the HDMI mode-field error is independent and does not explain DP. The capture does not identify the first transaction that caused the broader loss of MMIO.

Use the DCN 4.01 split between plane power and DIO clocks. Bring up the DPP root before the plane PGFSM request; force the link and stream SYMCLK roots and program their routing before accessing DIG. Keep `DIG_BE_CLK_CNTL.DIG_BE_MODE` separate from HPD and FE selection. Record the first unreadable register and stop the attempt before any fallback or rollback can re-enter the inaccessible blocks. Keep rollback for ordinary failures. Do not treat an unavailable register as conclusive proof of physical BAR loss: the adapter also reports that sentinel on lease failures.

For scanout, a yielded exclusive lease during a live mode change is not permission to register slots. `scanAcquire` returns busy until the display-transition guard clears; clients retry with fresh plane geometry. This preserves both the lease yield and the HUBP/CNVC agreement check, rather than accepting stale geometry to force a rebind.

---

## OS-Level VRR, FAMS2↔VRR Mutual Exclusion, 4-Way Rotation, and Secondary `'hdrm'` Parity

### Decision & Invariants
1. **Strict FAMS2↔VRR mutual exclusion across all active DCN pipes**:
   - DCN 4.01 FAMS2 microscheduling / SubVP and active VRR DRR (`OTG_V_TOTAL_MIN/MAX` frame stretching) MUST NEVER coexist on any pipe (`!(fams2Armed && vrrActiveMask != 0)`).
   - Before arming VRR on any primary or secondary pipe, the driver MUST first pin UCLK (if unpinned) and cleanly disarm FAMS2 (`DisarmReason::VrrActive`, `"fallback:vrr"`) strictly outside any display lease (`rdna4_display_txn`).
   - FAMS2 re-arm is permitted ONLY when `vrrAnyPipeActive() == false` (VRR inactive across every OTG pipe).
   - OS VRR range (`kRangeSupportsVariableRefreshRate = 0x10` in `IODisplayTimingRangeV2.supportedSyncFlags`) and runtime toggle (`kIOFBVariableRefreshRate = 'vrr?'`, `Garnet,VrrEnabled`, and `verticalBlankingExtension`) are advertised on both primary and secondary VRR-capable displays (DP Adaptive-Sync / AMD FreeSync VSDB / HDMI 2.1 HF-VSDB / HF-SCDB) with default-ON capability gate (`garnet-vrr=1`, kill-switch `garnet-vrr=0`, bench force-arm `garnet-vrr=2`).
2. **4-way display rotation (`0° / 90° / 180° / 270°`) with fail-closed scanout admission**:
   - Both primary and secondary displays advertise `kIOScaleCanRotate` (`0x20`) in `IODisplayScalerInformation` with symmetric 7680 portrait vertical ceiling on Full-BAR (`garnet-rotate=1` default-ON, `garnet-rotate=0` kill-switch) and handle `kIOFBTransformAttribute` (`'trfm'`) and `IODetailedTimingInformationV2.scalerFlags` (`0x00/0x30/0x60/0x50`) with zero hardcoded resolution assumptions.
   - Because DCN 4.01 HUBP forbids 90°/270° vertical HW rotation on `SW_LINEAR` surfaces, `WindowServer` composites rotated desktops into physical-orientation `pipeW x pipeH` IOSurfaces (`CompositorTransform`), while any transposed surface without `SW_64KB_2D` + matching rotated DML solve fails closed to `FallbackCompositor`.
   - Primary HW cursor suspends (`kIOHardwareCursorAttribute = 0`) while `fTransform != 0` so macOS renders a properly rotated software cursor without sideways/inverted cursor sprites; secondary `GarnetFramebuffer` HW cursor follows the same `fTransform != 0` suspension invariant.
3. **Secondary `'hdrm'` (`kIOFBHDRMetaDataAttribute` / `Garnet,HdrMetaV1`) parity**:
   - Secondary `GarnetFramebuffer` (both AuxKC and BootKC late-bind, adding `IOFramebuffer::setProperties` slot 96) forwards privileged `Garnet,HdrMetaV1` and scalar `'hdrm'` clear (failing closed on non-zero scalar) over existing `GARNET_DISP_FN_MODES` (`GARNET_DISP_MODE_OP_CONN_SET`, keeping `GarnetDisplayOps.h` / `GarnetMetalOps.h` ABI unchanged and byte-identical) to `GarnetDisplayNub`, which updates secondary DP/HDMI HDR10 signaling, `sharedDisplayGammaController().setHdr10Active(otg, ...)`, and `garnet_ddc_set_hdr_active(dispIdx, ...)` strictly outside `gNubLock`.
4. **Live Hardware Verification Status**: **Live-Verified (RX 9060 XT, Full SIP `0x0000` + AMFI ON, `b3c44166`)** — Linux offline ASan+UBSan unit tests, `tools/emu/rdna4` (16/16), unsigned MacKernelSDK kext cross-builds (AuxKC + BootKC, 0 compiler warnings, Mach-O Gates A/B/C), and live RX 9060 XT Full-SIP hardware verification all pass: OS-level VRR (`garnet-vrr=2`, DP `60–240 Hz` + HDMI `48–160 Hz` LFC with FAMS2↔VRR mutual exclusion), 4-way rotation (`0°/90°/180°/270°` on both primary DP and secondary HDMI), and secondary HDR10 metadata signaling.

---

## 7. Single-Track `GarnetDisplayPipe` Zero-Copy Scanout, GFX12 `SW_64KB_2D` + Inline DCC, HPO HDMI 2.1 FRL 2:1 ODM Dual-DSC, and DCN 4.01 `DPPCLK`/`DET` Rollback Order

- **Status**: **Live-Verified (RX 9060 XT, Full SIP `0x0000` + AMFI ON, `b3c44166`)** for single-track `GarnetDisplayPipe` (`rdna4scan` deleted in `85ba5ae7`..`dbefa598`), 3-HUBP GFX12 `SW_64KB_2D` + Inline DCC, OS-level VRR, 4-way rotation, and `DPPCLK`/`DET` rollback ordering; **physical HDMI 2.1 FRL `4K@160Hz` 8-slice 2:1 ODM Dual-DSC visual output & 2:1 ODM gamma/HDR10 symmetry pending live RX 9060 XT visual re-test** after fixing 6 HDMI FRL Dual-DSC silicon register mismatches + 2:1 ODM gamma mirroring/lease bugs discovered on first physical monitor inspection
- **Date**: 2026-12-16
- **Repos**: `Garnet` (`src/garnet/src/dcn/dcn_display_pipe.{h,cpp}`, `src/garnet/src/dcn/dcn41_det_pure.h`, `src/garnet/src/dcn/dcn_secondary_plane_pure.h`, `src/garnet/src/dcn/dcn_hdmi_modeset*.{h,cpp}`, `src/garnet/src/dcn/dcn41_hdmi_auto.cpp`, `src/garnet/src/dcn/dcn41_modeset*.h`, `src/garnet/src/dcn/dcn41_multihead_dml.h`, `src/garnet/src/dcn/dcn41_i2c_aux_xfer.{hpp,cpp}`, `src/garnet/src/amd/native_disp*.{cpp,h}`, `src/garnet/src/amd/garnet_ioaccel_res.cpp`, `src/garnet-metal/garnet_textures.m`, `src/garnet-metal/garnet_surface.m`)

### Decisions & Hardware Invariants

1. **Single-Track `GarnetDisplayPipe` Zero-Copy Scanout (`rdna4scan` Retired)**:
   - Sideband `rdna4scan`, Compute-PQ, `GARNET_LEGACY_SIDEBAND_SCANOUT`, and `gm_cb_allow_ws_async_sched` / `GARNET_NO_VS_ASYNC_SCHED` have been completely removed from `Garnet.kext`, `GarnetMetal`, ABI headers, and enforced via `tools/rdna4/radv-guard.sh` (`85ba5ae7`, `a9825b5f`, `dbefa598`).
   - All primary and secondary display scanouts run through unified `GarnetDisplayPipe` (`dcn_display_pipe.{h,cpp}`) with `disp_fams2_passthrough_flip` migrated inside it and `perform_inner` + `MdCache` preserved permanently as the fail-closed recovery rail.
2. **GFX12 `SW_64KB_2D` Tiled Scanout & 3-HUBP Inline DCC (`dcn_mrq_present=0`, MMHUB VMID 15 VRAM-Only `PTE.DCC`)**:
   - `ioaccel_vram` scanout surfaces use native GFX12 `SW_64KB_2D` (`SW_MODE=3`) tiled VRAM (`6edd0e6a`, `9bec8c8b`, `0d3595c1`, `2a061a5d`), with recycled tiled BOs clearing their full aligned tile-padding region (`5e468522`) so stale pixels never leak across reuse.
   - For GFX12 Inline DCC scanout (`39620bf4`, `bbc36f14`, `f38de368`, `2472e3ae`, `0eda8192`): DCN 4.01 / Navi 44 has no MRQ (`dcn_mrq_present=0`), so DML 2.1 programs HUBP mcache parameters directly and MMHUB VMID 15 serves as the dedicated DCN display VM. **`PTE.DCC` MUST be set strictly on VRAM-backed display mappings only** (never on GTT/system pages, which risks memory-controller faults). Keep explicit kill-switches (`garnet-dcc-scanout=0`, `GARNET_GFX12_INLINE_DCC=0`) and optional `dlsym` v2 VRAM-import fallback for Mesa compatibility.
   - **Live-proven dual-head & 2:1 ODM Inline DCC invariants (`5e64fc16`, `01e6bda0`, `b3c44166`)**:
     - Strictly serialize `pipe_bpp_dml_worker_cb` via atomic single-runner `gPipeDmlWorkerActive` (`5e64fc16`) so overlapping XNU `thread_call_enter` callbacks cannot solve concurrently against stale peer DCC state and collide on MCACHE `0`.
     - Resolve peer DCC state via `resolve_peer_dcc_state()` (`01e6bda0`), checking cached DML, queued `gPipeDmlReqDcc`, and live `HUBP` `PRIMARY_SURFACE_DCC_EN` so post-modeset invalidation never drops an active DCC peer from the joint DML solve (deferring live peer HUBP writes when only a queued request is present).
     - Enforce head/plane-level `dcc_mcaches_disjoint()` (`b3c44166`): sibling 2:1 ODM pipes (`PIPE2` + `PIPE3`) scanning the same surface legitimately share that plane's DML 2.1 MCACHE ID (`1`), while distinct heads (`HUBP0` DP `2560x1600@240Hz` HDR10+DSC on MCACHE `0` vs `HUBP2`/`HUBP3` HDMI `3840x2160@160Hz` 2:1 ODM on MCACHE `1`) must remain strictly disjoint.
   - Live multi-display HDR10/SDR 3-HUBP Inline DCC soak passed on `b3c44166` (Full SIP `0x0000` + AMFI ON); `g_vsCache` linear copyback is slated for `0.3.0` retirement (tracked in [legacy-retirement.md](legacy-retirement.md)).
3. **HPO HDMI 2.1 FRL Clocking (`DTBCLK_P` / `DP_DTO`), 2:1 ODM Dual-DSC, PHY-Before-Charclk Sequencing, & SCDC Serialization (`gDcnI2cLock -> display-lease`)**:
   - DCN 4.01 HPO HDMI 2.1 FRL drives `HDMISTREAMCLK` via DCCG `DTBCLK_P` / `DP_DTO` (`6bea0f20`, `93f3df08`, `a399f53d`), paired with multi-block HF-EEODB EDID parsing and graceful FRL fallback in `autoSecondarySwitchMode` (compressed FRL + DSC 1.2a at lower FRL rate for 10-bpc/HDR10 when supported, or 8-bpc TMDS for SDR; never silently downgrading HDR10 to 8-bpc TMDS).
   - **Mandatory DCN 4.01 HPO FRL clock/PHY sequencing (`9437af0a`, `829e065b`)**: `DTBCLK_P[otg]` MUST select live `DPREFCLK` (`DCN41_DTBCLK_P_SRC_DPREFCLK = 0`, matching `DP_DTO` modulo — never unclocked `DTBCLK0 = 2`), `HDMISTREAMCLK0_DTO_PARAM` MUST stay bypassed (`0`), `HPO_TOP_CLOCK_CONTROL` MUST ungate `HPO_SOCCLK` alongside `DISPCLK`/`HDMISTREAMCLK`/`HDMICHARCLK` (`0x00003333`), `dcn41_hpo_hdmi_enable_stream_clocks()` runs pre-PHY while `dcn41_hpo_hdmi_enable_char_clocks()` (`HDMICHARCLK0` / `PHY{phy}SYMCLK -> PHYD18CLK`) runs strictly *after* DMUB PHY enable inside `hdmi_frl_phy_op(1)` (muxing onto a disabled PHY hangs DCN 4.01), and disable/rollback runs `dcn41_hpo_hdmi_link_disable` -> `disable_char_clocks` -> DMUB PHY disable strictly *before* `dcn41_hpo_hdmi_disable_clocks`.
   - **Live-proven DCN 4.01 2:1 ODM Dual-DSC & FRL->FRL silicon invariants (`5e64fc16`, `01e6bda0`)**:
     - Program 2:1 ODM `OPTC_MEMORY_CONFIG` with 2 bits per OPP pipe (`0x50` for `PIPE2+PIPE3` at `3840`, `0` on 1:1 bypass) and `OPTC_WIDTH_CONTROL` with per-segment pixel width in `[12:0]` (`OPTC_SEGMENT_WIDTH = 1920`) and DSC slice pixel width in `[28:16]` (`OPTC_DSC_SLICE_WIDTH = 480`), never compressed byte counts (`5e64fc16`).
     - Gate off `OTG_CLOCK_CONTROL`/`OPTC_INPUT_CLOCK_CONTROL` and toggle `DP_DTO_ENABLE` (`0 -> 1`) across **both** live `TMDS -> FRL` and `FRL -> FRL` switches before reprogramming `DP_DTO`/`DPDTO_INT`, and allow a `1500 ms` SCDC NACK budget (`2000 ms` total cap) in `FltReadyPoll` (`5e64fc16`).
     - Address `DSCCLK0..3_DTO_PARAM` strictly via `seg1DscClkDtoParam(dscInst)` (`0x006c..0x006e`, `DSCCLK3_DTO_PARAM = seg1 + 0x0045`; never `0x006c + 3 = 0x006f`, which aliases `OTG_PIXEL_RATE_DIV`, starves `DSC3` of clock, and wipes sibling `OTG0` `DPDTO0_INT` on rollback) (`01e6bda0`).
     - **Physical HDMI 2.1 FRL Dual-DSC visual & 2:1 ODM gamma fixes (pending live RX 9060 XT visual re-test)**: first physical monitor forensics on `b3c44166` identified and fixed 6 HDMI FRL Dual-DSC register defects plus 2:1 ODM gamma/HDR10 asymmetry: (1) program per-engine `DSCC_PPS_CONFIG2.PIC_WIDTH = picWidth / 2` (`1920`) on both DSCC engines in 2:1 ODM Dual-DSC while keeping full `3840` in wire CVTEM EMP / DP PPS SDP; (2) derive `HDMI_TB_ENC_PIXEL_FORMAT.HDMI_DSC_MODE` (`1` for RGB444/YCbCr444, `2` only for YCbCr420/422) and `HDMI_STREAM_ENC_FIFO_CTRL0.{COMP_FMT,UNCOMP_FMT}` strictly from pixel encoding rather than `odm_combine`; (3) fix `dcn41_frl_borrow_mode` hardware encoding (`0 = NONE`, `1 = FROM_ACTIVE`, `2 = FROM_BLANK`); (4) set `OTG_V_SYNC_A_CNTL.OTG_V_SYNC_MODE` (bit 8) to `1` for HDMI FRL + DSC (and `0` otherwise) while RMW-preserving `OPTC_SEGMENT_WIDTH` in `configureOptcDsc`; (5) transmit CVTEM EMP slots on VBI line 2 with `is_emp = false` (`0x00020002`); and (6) wrap secondary post-modeset `setHdr10Active` in a display lease and mirror all `DisplayGammaController` gamma/CLUT/HDR10/HPD/S3 calls across both lead and active 2:1 ODM partner pipes (calling `releaseOdmPartner()` when leaving 2:1 ODM).
     - Link-level FRL training, OTG timing lock, 3-HUBP DCC flips, and 48 kHz Azalia audio passed on RX 9060 XT (`b3c44166`); physical HDMI monitor visual confirmation after these register fixes remains **`UNTESTED / RELEASE-BLOCKING`** until re-tested on the bench.
   - All HDMI SCDC I2C accesses (`hdmi_scdc_read_bytes`, `hdmi_scdc_write_bytes`, and `scdcProbeLine`) MUST follow strict **`gDcnI2cLock -> display-lease`** lock ordering matching `ddc_execute_xfer` (`edd62abf`, `45dcdd5f`), pause background DDC/CI polling on the active DDC line during modesets (`ScopedHdmiDdcModesetGuard`), confirm `DC_I2C_ARBITRATION` idle after `SW_DONE_USING`, allow a 15 ms sink RX settle after TMDS xmit disable, bound transient SCDC retries (`5 × 2 ms`), clear stale `Update_Flags_0` before `Config_1`, and preserve/update per-lane LTPs alongside `0x0E` FFE increments during LTS:3.
4. **DCN 4.01 `rollback_secondary_plane` `DPPCLK` / `DET` Ordering (`a9b8f91b`)**:
   - On DCN 4.01 silicon, `DCHUBBUB_DET<pipe>_CTRL` (`DET_SIZE_CURRENT`) stalls and refuses to latch to `0` across `VUPDATE` if `DPPCLK<pipe>` (`DPPCLK_CTRL` bit `3*pipe` or `DPPCLK<pipe>_DTO_PARAM`) or `HUBP<pipe>_HUBP_CLK_CNTL` is gated off first.
   - `rollback_secondary_plane()` MUST zero `DET<pipe>` immediately after `HUBP_BLANK_EN` + `NO_OUTSTANDING_REQ` drain while `DPPCLK<pipe>` and `HUBP<pipe>` clocks are still active (before clock gating). Standalone `zero_blanked_pipe_det()` / `rollback_blanked_secondary_det_hw()` MUST temporarily restore `DPPCLK<pipe>_DTO_PARAM` + `DPPCLK_CTRL` bit `3*pipe` ahead of `HUBP_CLK_CNTL` and restore both symmetrically on exit.
5. **Live Full-SIP Hardware Soak & Benchmark Evidence (RX 9060 XT, Full SIP `0x0000` + AMFI ON, `b3c44166`)**:
   - **Dual-display stability**: `421,398+` dual-head zero-copy Inline DCC flips (`HUBP0` DP `2560x1600@240Hz` HDR10+DSC + `HUBP2`/`HUBP3` HDMI `3840x2160@160Hz` `4x8G` 8-slice 2:1 ODM Dual-DSC + 48 kHz Azalia audio), `2,218,888` GFX submits, `5,376` KCQ submits, `hubp_uf=0` across all 4 pipes, `txnTo=0`, `boQuar=0`, `vm-fault=0`, `IRQFaults=0`, `IRQCPErrors=0`, `hangstat: hung=no`.
   - **Compute, AI, Graphics & Display Verification**:
     - `CoreML`: `max_abs=0.000389` / `0.000426` (`PASS`).
     - `MPS`: `FP32 6.66` / `FP16 8.51` / `Conv2D 13.20 TFLOP/s`.
     - `MLX`: `20x 2048^3` FP32/FP16/BF16 + 64-step Transformer decode (`PASS`).
     - `Metal 4 GEMM`: `f16 56.18` / `bf16 57.36 TFLOPS`, `i8 106.88` / `u8 108.03 TOPS` (all `exact=PASS`).
     - `garnet_perf_bench`: `submit_p50=3.80 us`, `blit=333.39 GB/s`, `compute=475.93 GB/s`.
     - Graphics & API coverage: `OpenGL 11/11 PASS`, `MetalFX Native ALL PASS`, `PathTracer` `1440p 216.0 FPS` / `4K 100.6 FPS`, `RenderBox PASS`, `NoCopy PASS`, `ArgumentEncoder 18/18 PASS`, `WS_LUT PASS`.
     - **Pending interactive prompt**: Full-SIP execution of the external third-party Metal GPU benchmark app on this boot is blocked pending interactive user Gatekeeper prompt approval (`syspolicyd: Evaluation needs to prompt`), so that app remains pending user confirmation.

## 8. Secondary `GarnetFramebuffer` DCN 4.01 Hardware Cursor (Incl. 2:1 ODM Dual-Pipe) & HDMI Native Color Profile (`NativeRGB`)

- **Status**: **Live-Verified (RX 9060 XT, Full SIP `0x00000000` + AMFI ON, `0.2.7b1`)** (physical-monitor visual inspection of pointer across the 1920 px 2:1 ODM seam remains manual sign-off)
- **Date**: 2026-12-16
- **Repos**: `Garnet` (`src/garnet/src/dcn/dcn41_cursor_pure.h`, `src/garnet/src/dcn/primary_fb_pure.h`, `src/garnet/src/GarnetDisplayOps.h`, `src/garnet/src/GarnetDisplayNub.{hpp,cpp}`, `src/garnet-accel/src/GarnetDisplayOps.h`, `src/garnet-accel/src/garnetaccel_pure.h`, `src/garnet-accel/src/GarnetAccel.cpp`, `src/garnet-accel/src/garnet_accel_display_impl.inc`, `src/garnet-accel/src/accel_latebind*.{h,cpp,inc}`, `src/garnet-accel/gates/leaves.py`)

### Context
Live RX 9060 XT forensics on `45e85da2` with `Mi Monitor` (`5120x2880` scaled HiDPI @ `160 Hz`, 2:1 ODM Dual-DSC over HDMI) as Main Display identified two user-visible regressions:
1. **50–81% `WindowServer` CPU & severe mouse lag on HDMI**: Secondary `GarnetFramebuffer` hardcoded `kIOHardwareCursorAttribute = 0`, did not override `setCursorImage`/`setCursorState`, and published empty `"IOFBCursorInfo" = ()`, forcing `WindowServer` to software-composite a full 5K 30-bit frame (`CARenderOGLRenderDisplayWithOptions`) on every pointer event.
2. **HDMI lost native `Mi Monitor` ICC profile -> forced `Rec. ITU-R BT.2020-1`**: `CGDisplayCopyColorSpace(HDMI)` reported `kCGColorSpaceITUR_2020` while DP reported `None` (native EDID ICC) despite both having `PreferHDRModes = True` and valid 256B EDIDs. `builtinTimingColorInfo()` emitted `kIOColorimetryNativeRGB (0x0001)` for DP SDR/HDR10 but `kIOColorimetryBT709 (0x0080)` / `kIOColorimetryBT2020 (0x0100)` for HDMI SDR/HDR10; `CoreDisplay` copied that `BT2020` colorimetry onto derived `5120x2880@160Hz` modes and bypassed the native EDID ICC profile.

### Decision
1. **Secondary DCN 4.01 Hardware Cursor with Atomic 2:1 ODM Dual-Pipe Support**:
   - Extend `rdna4cursor::CursorPlaneConfig` with `partnerHubp`, `segmentWidth`, and `rasterHeight`, and add `plan_odm_cursor_segments()` so `program_cursor_plane()` and `move_cursor_plane()` atomically program both `HUBP{hubp}` (`[0..segW)`) and `HUBP{partnerHubp}` (`[segW..2*segW)`) under a single `OTG_MASTER_UPDATE_LOCK(pipe)`, adjusting right-pipe `X_POSITION` / `HOT_SPOT_X` across the `x = segW` seam (`segPixClkKhz = pixClkKhz / 2`) so the cursor never clips, disappears, or doubles across the 1920 px seam.
   - Add `GARNET_DISP_FN_CURSOR` (`"garnet.disp.cursor-v1"`, `GarnetDispCursorReq`) to both byte-identical `GarnetDisplayOps.h` headers; wire `setCursorImage`, `setCursorState`, and dynamic `kIOHardwareCursorAttribute` into both AuxKC (`GarnetFramebuffer`) and BootKC late-bind (strictly resolving `IOFramebuffer::{convertCursorImage,setCursorImage,setCursorState}` from `IOGraphicsFamily` `LC_SYMTAB` + live vtable, zero guessed slots, fail-closed).
   - Reuse double-buffered 128 KiB VRAM cursor slots allocated lazily outside `gNubLock` (honoring `garnet-hwcursor=0` kill-switch), HiDPI cursor scaling, `fTransform != 0` suspension, and DPMS/modeset/HPD/S3 quiesce & restore.
2. **Unify `builtinTimingColorInfo()` to `kIOColorimetryNativeRGB (0x0001)` for Both DP and HDMI**:
   - Emit `0x0001` (`kIOColorimetryNativeRGB`) for both DP and HDMI in `builtinTimingColorInfo()` across SDR (`0x0001`) and HDR10 (`0x0002`) so macOS `CoreDisplay` preserves the monitor's native EDID ICC profile (matching DP) on DisplayID/CVT-RB2 modes and derived scaled HiDPI modes.
   - Preserve `IODisplayTimingRangeV2::supportedColorimetryModes` (`NativeRGB | sRGB | BT709 | BT2020`) so `CoreDisplay` HDMI CTA-861 `0x80001xxx` modes continue passing `fbRange_b` (`8726cd31`), preserve `ef6bf1d2` `builtinTimingWireInfoForMode()` scoping so standard EDID/CTA modes never shadow `0x80001xxx` Default modes, and keep physical HDMI AVI (`Bt2020Rgb`) / DRM (`ST.2084 PQ`) InfoFrames driven strictly by `modeIsHdr10()`.

## Change Log
- `2026-12-10`: Initial functional-domain consolidation (`c7ea4958`, `1a6784fb`, `27250660`, `b10f3daf`, `3ced94ac`, `feat/disp-vram-flip`, `feat/agdc-dpp-color`).
- `2026-12-10`: Recorded Opus static audit findings: held `feat/disp-vram-flip` (`1866655b`) out of `0.2.6` for `0.2.7` (three P0 blockers and four hardening items), removed unverified `CursorArray 0x8000` (`3ced94ac`) from `0.2.6` pending `IOPresentment` `0x8000` disassembly, and documented `0.2.7` AGDC CSC/Degamma/2-segment gamma prerequisites.
- `2026-12-11`: Fixed AGDC `0x711` `RDNA4_AGDC_SCALER_TYPE` pixel format mask (`0x01070007u`, `[minH, minW, maxH, maxW]`) with strict 1:1 `(h, w, h, w)` bounds (after live clean-reboot verified `> (h, w)` triggers `kPfGeom` black screen on HiDPI), added 4x4 ordered Bayer dithering in `garnet_hdr_pq.h` (`mode == 10` for HDR `BGRA8` fallback + float->10-bit quantization), and fixed HDR10 Double-PQ on `'l10r'` by routing `(hdr_active=1, 'l10r', GARNET_CS_SDR)` to `GARNET_SCAN_RAW_COPY`.
- `2026-12-15`: Added OS-level VRR (`'vrr?'`, `Garnet,VrrEnabled`, TimingRangeV2 VRR bit) with strict multi-pipe FAMS2↔VRR mutual exclusion (`DisarmReason::VrrActive`), 4-way rotation (`0°/90°/180°/270°`, `garnet-rotate=1`) with fail-closed scanout admission and rotated SW cursor fallback, and secondary `'hdrm'` / `Garnet,HdrMetaV1` parity across AuxKC + BootKC (`UNTESTED / RELEASE-BLOCKING` on live macOS hardware).
- `2026-12-15`: Added Decision 7 documenting single-track `GarnetDisplayPipe` (`rdna4scan` removal `85ba5ae7`..`dbefa598`), GFX12 `SW_64KB_2D` + Inline DCC (`dcn_mrq_present=0`, MMHUB VMID 15 VRAM-only `PTE.DCC`), HPO HDMI 2.1 FRL DCCG `DTBCLK_P`/`DP_DTO` clocking & SCDC `gDcnI2cLock -> display-lease` serialization (`edd62abf`, `45dcdd5f`), and the DCN 4.01 `rollback_secondary_plane` `DPPCLK`-before-`DET` hardware invariant (`a9b8f91b`).
- `2026-12-15`: Recorded DCN 4.01 HPO HDMI 2.1 FRL clock/PHY sequencing invariants (`9437af0a`, `829e065b`): `DTBCLK_P` `SRC_SEL=0` (`DPREFCLK`), `HPO_TOP_CLOCK_CONTROL=0x00003333` (`HPO_SOCCLK` ungate), `HDMISTREAMCLK0_DTO_PARAM=0`, live TMDS->FRL `OTG`/`OPTC` clock gating across `DP_DTO`, strict pre-PHY stream clocks -> DMUB PHY enable -> post-PHY char clocks ordering, and reverse teardown before HPO clock disable (`UNTESTED / RELEASE-BLOCKING` on live macOS hardware).
- `2026-12-16`: Promoted HDMI 2.1 FRL `4K@160Hz` 8-slice 2:1 ODM Dual-DSC link/timing bring-up + 48 kHz Azalia audio, 3-HUBP GFX12 Inline DCC (`HUBP0` DP `2560x1600@240Hz` HDR10+DSC + `HUBP2`/`HUBP3` HDMI `3840x2160@160Hz`), OS-level VRR (`garnet-vrr=2`), and 4-way rotation to **Live-Verified (RX 9060 XT, Full SIP `0x0000` + AMFI ON, `b3c44166`)**; documented silicon invariants (`5e64fc16`, `01e6bda0`, `b3c44166`) and Full-SIP soak/benchmark evidence (noting the external third-party Metal GPU benchmark app awaits interactive Gatekeeper prompt approval).
- `2026-12-16`: Fixed 6 physical HDMI 2.1 FRL Dual-DSC register defects (per-engine `DSCC_PPS_CONFIG2.PIC_WIDTH = picWidth / 2`, pixel-encoding-based `HDMI_DSC_MODE` & `HDMI_STREAM_ENC_FIFO_CTRL0`, DCN 4.01 `dcn41_frl_borrow_mode` `1=FROM_ACTIVE / 2=FROM_BLANK`, `OTG_V_SYNC_A_CNTL.OTG_V_SYNC_MODE=1` + `configureOptcDsc` RMW, and CVTEM `line=2, is_emp=false`) plus missing post-modeset display lease and 2:1 ODM partner-pipe gamma/HDR10 mirroring; marked physical HDMI visual output pending live RX 9060 XT re-test (`UNTESTED / RELEASE-BLOCKING`).
- `2026-12-16`: Added Decision 8 documenting secondary `GarnetFramebuffer` DCN 4.01 hardware cursor (1:1 and atomic 2:1 ODM dual-pipe across AuxKC + BootKC late-bind via `GARNET_DISP_FN_CURSOR`, kill-switch `garnet-hwcursor=0`) and unifying `builtinTimingColorInfo()` to `kIOColorimetryNativeRGB (0x0001)` for HDMI. Live RX 9060 XT verification (`BootKC`, AMFI ON, FS-SIP `0x0003`, `BootState = ARMED`, `IRQFaults = 0`, 60s stability pass) confirmed secondary `GarnetFramebuffer` advertises `128x128x32bpp` `IOFBCursorInfo` cleanly and completes 200-step 2:1 ODM seam sweeps across `5120x2880@160Hz` without WindowServer CPU spikes or crashes; live inspection of `/usr/libexec/colorsync.displayservices` further confirmed that when an HDMI monitor's EDID carries an HDMI VSDB (`03 0C 00`) plus CEA-861 `BT2020RGB`, macOS sets `IODisplayIsHDMISink = 1` and natively registers `HDMI HD -> ITU-2020.icc` alongside the EDID-derived monitor ICC profile (do not strip HDMI VSDB, as HDMI audio/FRL/DSC/HDR10 depend on it). Physical-monitor visual check of pointer rendering across the 1920px seam remains manual sign-off.
- `2026-12-16`: Fixed same-timing 2:1 ODM Dual-DSC HDMI dark-screen / `kIOReturnUnsupported` regression on `autoSecondarySwitchMode` (`dcn41_hdmi_auto.cpp`) and `GarnetPrimaryFbModeset.cpp`: removed the redundant `programPlaneFormat(hw, partnerPipe, depth)` call that polled disabled partner `OTG3_MASTER_UPDATE_LOCK` (since `programPlaneFormat(hw, otg, depth)` already updates all `ODM{otg}_OPTC_DATA_SOURCE_SELECT` pipes atomically), added fail-closed short-circuits before HDR10 signaling/gamma mutation on both HDMI and DP `!needLinkRetrain` paths, and switched live HPO HDMI 2.1 FRL `sync_hdmi_hdr10_signaling` VPG4 updates to frame-synchronized `VPG4_GSP_FRAME_UPDATE_CTRL` (`waitFrames(3)` on exit). Live RX 9060 XT verification (`BootKC`, AMFI ON, FS-SIP `0x0003`, `BootState = ARMED`, `IRQFaults = 0`) confirmed atomic `HUBP2/HUBP3` depth `0x0a <-> 0x08` switching, clean `HDR10 -> SDR -> HDR10` round-trip at `3840x2160@160Hz` 2:1 ODM Dual-DSC (`HDMI_TB_ENC_GEN_PKT_CONTROL0`: `0x33333003 -> 0x33330003 -> 0x33333003`, `CONTROL1 = 0x33` CVTEM slots 4..9 intact, `VPG4_STATUS = 0`, `SE_FIFO0 = 0x01000101`, SCDC `0x40 = 0x5e`), and live `HUBP2`/`HUBP3` 2:1 ODM HW cursor handoff across the 1920 px seam (`HUBP2 0x0679=0x03000205` left / `HUBP3 0x0679=0x03000205` right).
- `2026-12-16`: Fixed unscaled 1:1 HDR10 overexposure (`src/garnet/src/dcn/agdc_types.h`) by setting `RDNA4_AGDC_GAMMA_FLAG_FLAT_ONLY (0x4000u)` at `out+0x0c` in AGDC `0x711` `RDNA4_AGDC_GAMMA_TYPE`: prevents `CoreDisplay::DisplayPipe::IsEOTFSupportedInHW()` from taking its `0`-flag wildcard and detaching (`DetachCode = 0`) onto unhandled `IOAccelDisplayPipeTransactionSetPipePostGammaTable` on unscaled 1:1 modes while preserving `GammaChannelTableEntryCountAndType()` (zero `"no gamma"` spam) and neutral unscaled SDR detach. Added regression checks in `src/garnet/tests/native_agdc_test.cpp`.
- `2026-12-17`: Completed `0.2.7b1` Full-SIP (`0x00000000`) + SSV Sealed + AMFI ON live sign-off on RX 9060 XT: verified unscaled 1:1 DP HDR10 PQ readback across `1920x1080@160Hz/120Hz` and `2560x1440@160Hz` plus clean 1:1 SDR detach (`no gamma` = `0`, `IRQFaults = 0`, `hubp_uf = 0x0`), secondary `GarnetFramebuffer` `128x128x32bpp` HW cursor + 200-step seam sweep + clean HDMI native EDID ICC, `GarnetAccelerator` `KextBuild=207` + `DisplayPipeScanout=Yes`, and dual-display boot (`DP 5K@160Hz HDR10` + `HDMI 4K@120Hz`). Recorded two follow-up findings for `0.2.7b2`: runtime `4K@60Hz 10bpc -> 4K@160Hz 10bpc` HDMI 2.1 FRL Dual-DSC transition logged `dsc=1 allm=0 status=0` then hit partner-pipe 3 underflow (`det=7`, `uf=0x8`), and rapid primary DP `IOServiceRequestProbe` 4-way rotation cycling hit `status=3` after `180°` (secondary 4-way rotation passed `4/4`).
