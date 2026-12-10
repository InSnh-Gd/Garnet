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

- **Status**: Proposed / Staged for Live Gate (`feat/disp-vram-flip`, kill-switch `garnet-disp-vram-flip=0`)
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/amd/native_disp*.{cpp,h}`, `src/garnet/src/dcn/dcn_scanout_mt.{h,cpp}`)

### Context
Apple's `AMDRadeonX6000_AMDAccelDisplayPipe::performTransaction` scans out `IOAccelResource2` VRAM buffers directly across all heads. Previously, Garnet's `native_disp_flow.h::perform_inner` copied `IOAccelSysMemory` scanlines synchronously into BAR0 console memory on the CPU whenever sideband `rdna4scan` was inactive (Display 1, non-native scaled modes, resize/format transitions).

### Decision
Wire `GarnetSharedVramBo` zero-copy DCN 4.01 HUBP flips directly into `GarnetDisplayPipe::performTransaction` and `isTransactionComplete` across Display 0 and Display 1, preserving FAMS2 v2.1 passthrough flips (`scan_fams2_passthrough_flip`), explicit BO refcount retention until VBLANK latch, and seamless fallback to `rdna4scan` / SysMem BAR0 copy. Promote into `0.2.6` only after live verification passes (`IRQFaults=0`, `0xe00002be=0`, idle `26–28W / 0 RPM`, HDR10/SDR zero-glitch, smooth XMCL resize).

### Consequences
- Unifies multi-display and scaled-mode zero-copy scanout; once proven stable across releases, positions sideband `rdna4scan` for retirement in `0.3.0` (tracked in [legacy-retirement.md](legacy-retirement.md)).

---

## 3. AGDC `0x711` Hardware Pipeline Capabilities: Separate Safe Capabilities from Uncalibrated Color Matrices

- **Status**: Accepted (`GammaArray 0x2` & `CursorArray 0x8000` active; `CSCArray 0x1` & `DegammaArray 0x4` isolated on `feat/agdc-dpp-color`)
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/dcn/agdc_types.h`, `src/garnet/src/dcn/dcn41_gamma_hw.{hpp,cpp}`)

### Context
`IOPresentment` queries AGDC selector `0x711` (`kAGDCPipelineCapabilities`) for bitmask types `0x1` (CSC), `0x2` (Gamma), `0x4` (Degamma), `0x10` (Scaler), `0x40` (InlineBuffer), and `0x8000` (Cursor). Returning a zeroed struct for `type = 0x2` (`count == 0`) caused `CoreDisplay` to spam `"Attempting to get capabilities from plane with no gamma"` thousands of times in SDR.

### Decision
- Populate `type = 0x2` (`GammaArray`, 256-entry 16-bit LUT matching `dcn41_gamma_hw`) and `type = 0x8000` (`CursorArray`, 128×128 matching `GarnetPrimaryFbCursor`) in `0.2.6`.
- **Do not** advertise `type = 0x1` (`CSCArray`) or `type = 0x4` (`DegammaArray`) in `0.2.6` until transaction-level DCN 4.01 DPP/MPC hardware matrix/LUT programming is live-calibrated against Night Shift, True Tone, and HDR10 PQ. Keep the completed prototype isolated on local branch `feat/agdc-dpp-color` (`garnet-agdc-hw-color=1`, default OFF).

### Alternatives Considered
- **Advertise `0x1` and `0x4` without live-calibrated DPP programming**:
  - Rejected: causes `WindowServer` to stop performing GPU-shader Night Shift / True Tone / EDR transforms and pass raw matrices to DisplayPipe transactions, breaking color accuracy if uncalibrated.

---

## 4. Keep VRR Default-ON in Standby (`garnet-vrr=1`) and External Monitor DDC Brightness (`(model(EDM))`)

- **Status**: Accepted
- **Date**: 2026-12-10
- **Repos**: `Garnet` (`src/garnet/src/GarnetPrimaryFbModeset.cpp`, `src/garnet/src/GarnetDisplayDdc.cpp`)

### Context
Activating DCN VRR timing immediately on boot blocked FAMS2 MCLK downclocking (`~31W` idle) even when macOS VRR was not enabled by the user. Separately, external DP/HDMI monitors lack Apple XDR TCON HIDs for brightness control.

### Decision
- Keep `garnet-vrr` default-ON in **standby** (`Garnet,VrrState = "standby (48-160Hz ready; OS VRR inactive)"`, `fVrr.active = false` until OS enables VRR or `garnet-vrr=2` is forced, `garnet-vrr=0` kill-switch), preserving `26W / 0 RPM` idle power with FAMS2 v2.1 active (`1a6784fb`).
- Retain `GarnetDisplayDdc.cpp` `(model(EDM))` + `IODisplayParameters` readback sync (`27250660`) for external monitor SDR brightness/volume; keep HDR10 EDR brightness bridging as a separate follow-up so SDR/HDR scanout remains decoupled.

---

## Change Log
- `2026-12-10`: Initial functional-domain consolidation (`c7ea4958`, `1a6784fb`, `27250660`, `b10f3daf`, `3ced94ac`, `feat/disp-vram-flip`, `feat/agdc-dpp-color`).
