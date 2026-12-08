# Garnet engineering invariants

Hard invariants and historical failure modes across the Garnet stack. Read the matching section before editing a shared hot path, lock, ABI, state machine, or installer gate. For stack layout and file ownership, see [ARCHITECTURE.md](ARCHITECTURE.md).

## Subsystem map

| Section | Subsystem scope | Primary directories | Offline test gate |
| --- | --- | --- | --- |
| [1. Locking, IRQ, and hot-path latency](#1-locking-irq-and-hot-path-latency) | Lock ranks, GFXOFF, IH IRQ, SMU RPC | `src/garnet/src/amd/`, `src/garnet/src/dcn/` | `make -C src/garnet/tests all` |
| [2. Display, DCN 4.01, HDR10, and multi-display](#2-display-dcn-401-hdr10-and-multi-display) | Primary FB, HDR10, secondary DP, VBL, scaler | `src/garnet/src/GarnetPrimaryFb*.cpp`, `src/garnet/src/dcn/` | `make -C src/garnet/tests all` |
| [3. Power, clocks, MES UMQ, and GFXOFF](#3-power-clocks-mes-umq-and-gfxoff) | Doorbells, DPM, compute profile, VCN P-state, S3/S5 | `src/garnet/src/amd/` | `make -C src/garnet/tests all` |
| [4. Metal, scanout, and heaps](#4-metal-scanout-and-heaps) | `rdna4scan` health, dual display, `MTLHeap` | `src/garnet-metal/`, `src/garnet/src/dcn/dcn_scanout_mt.cpp` | `make -C src/garnet-metal/tests CC=clang all` |
| [5. Video (GarnetVT and VCN 5.0)](#5-video-garnetvt-and-vcn-50) | Async invalidation, pixel buffer pool, AV1 DPB | `src/garnet-vt/` | `make -C src/garnet-vt/tests test` |
| [6. Installer, multi-SKU, AMFI, watchdog, and repo contracts](#6-installer-multi-sku-amfi-watchdog-and-repo-contracts) | SKU gates, AMFIAnchor, watchdog, shared ops headers | `src/garnet-app/`, `tools/rdna4/`, `src/garnet-accel/` | `make -C src/garnet-app test` (macOS); `tools/rdna4/tests/` |

## 1. Locking, IRQ, and hot-path latency

### Lock rank hierarchy

Acquire locks strictly in ascending rank order and never wait on GPU fences while holding Ranks 1 to 3 (`src/garnet/src/amd/garnet_submit_internal.hpp`):

| Rank | Locks | Nesting constraint |
| --- | --- | --- |
| Rank 0 | `ScopedGfxOffGuard` (`SmuSeq`) | Acquire outside Ranks 2 to 4 and outside `rdna4_display_txn`; never acquire on `irqWorkLoop`. |
| Rank 1 | `Session::lock` | Per-session BO, VA, context, fence, and execHint tables; never nest a second session lock. |
| Rank 2 | `gSessionTableLock` -> `gVramPoolLock` -> `gVmidLock` | Follow this intra-rank order; never nest `gMesUmq.lock_` inside `gVmidLock`. |
| Rank 3 | `gRingLock`, `gKcqRingLock`, `gSdmaLock` | Independent sibling queue locks; never re-enter Rank 0 while held. |
| Rank 4 | `gHangLock`, `gTlbLock`, `gWaitLock` | Leaf locks; acquire no lock underneath. |

### Invariants

| Invariant | Failure mode | Guarded files and symbols | Regression test |
| --- | --- | --- | --- |
| Never invert Ranks 0 to 4 or sleep on GPU fences under Ranks 1 to 3. | AB-BA deadlock across submission, telemetry, hang recovery, and VMID teardown. | `src/garnet/src/amd/garnet_submit_internal.hpp`, `garnet_session_vm.cpp`, `garnet_ring_compute.cpp`, `garnet_hang_recovery.cpp` | `src/garnet/tests/native_g2_test.cpp`, `garnet_kcq_reset_test.cpp` |
| Hold one outer `ScopedGfxOffGuard` before Rank 3 locks and pass `callerHoldsGfxOff=true` into MES, CP, and SDMA helpers. | Rank 3 to Rank 0 (`gRingLock`/`gKcqRingLock`/`gSdmaLock` -> `SmuSeq`) deadlock during hang recovery or queue teardown. | `src/garnet/src/amd/garnet_hang_recovery.cpp` (`g2_recover`), `garnet_ring_compute.cpp` (`kcq_recover`), `sdma_user_ring.cpp`, `cp_v12_0.cpp` (`cp_map_gfx_kgq_mes`, `cp_compute_queue_map_mes`), `mes_v12_1.cpp` (`mes_add_hw_queue`, `mes_remove_hw_queue_flags`, `mes_reset_legacy_gfx_queue`, `mes_reset_legacy_compute_queue`), `sdma_v7_0.cpp` | `src/garnet/tests/garnet_kcq_reset_test.cpp`, `sdma_user_ring_test.cpp`, `mes_resources_test.cpp` |
| Pin UCLK and run DML 2.1 solves outside `rdna4_display_txn` (`DisplayLeaseGuard`). | `SmuSeq` nests inside a display lease and deadlocks against display-power transitions. | `src/garnet/src/GarnetPrimaryFbFams2Pm.cpp`, `src/garnet/src/dcn/dcn41_fams2_runtime.cpp` | `src/garnet/tests/dcn_txn_boundary_test.cpp` |
| Dispatch healed HPD events through a coalesced per-pin `thread_call` (`healed_hpd_dispatch_cb`), never calling `setTimeoutMS` under `fFbLock`. | `fFbLock` <-> `fWorkLoop` AB-BA deadlock when releasing a display lease while a timer callback waits on `fFbLock`. | `src/garnet/src/dcn/dcn.cpp` (`healed_hpd_dispatch_cb`, `primaryHpdRecoverAck`, `primaryHpdShutdown`), `src/garnet/src/dcn/dcn41_hpd_pure.h` | `src/garnet/tests/dcn41_hpd_test.cpp` |
| Dispatch DisplayPipe `onAccelUnavailable` asynchronously via `autoFallbackCall` `thread_call`. | `fFbLock` <-> `fWorkLoop` deadlock or synchronous stall during WindowServer client teardown. | `src/garnet/src/amd/native_disp.cpp` (`autoFallbackCall`), `src/garnet/src/GarnetPrimaryFbCore.cpp` (`onAccelUnavailable`) | `src/garnet/tests/native_disp_test.cpp` |
| Keep `irqWorkLoop` free of `IOSleep`, SMU RPC, `ScopedGfxOffGuard`, and GC MMIO: `n1c_handle_utcl2_fault` only enqueues under `gHangLock` and `onHardwareVbl` takes only `fVblLock`. | Stalled IH interrupt ring, missed EOP/VBL notifications, or hard deadlock on GFXOFF wake. | `src/garnet/src/GarnetDriverIrq.cpp`, `src/garnet/src/amd/garnet_hang_recovery.cpp` (`n1c_handle_utcl2_fault`), `src/garnet/src/GarnetPrimaryFbVblHpd.cpp` (`onHardwareVbl`) | `src/garnet/tests/utcl2_fault_test.cpp`, `thm_telemetry_test.cpp`, `dcn41_vbl_irq_test.cpp` |
| Fast-bypass `ScopedGfxOffGuard` without locking `SmuSeq` when `DeviceContext::gfxoffGuardNeeded` is false; update and fence it under `SmuSeq` before arming, `WillSleep`/`Shutdown`, and teardown. | WindowServer submits stall behind periodic SMU metrics RPCs even when GFXOFF is inactive. | `src/garnet/src/amd/amdgpu_regs.h`, `amdgpu_smu.h`, `garnet_gfxoff_pure.h` (`GuardState::guard_needed`), `smu_v14_0_power.cpp` | `src/garnet/tests/garnet_gfxoff_guard_test.cpp`, `native_s2_dal_test.cpp` |
| Spin-poll `smu_send_msg_with_param` with `IODelay(10)` for up to 1000 us (100 iterations) before `IOSleep(1)`, and cache `driver_if_version` and `DriverDramAddr` in `smu_read_metrics` (1 RPC steady state) with invalidation across init, reset, and S3. | XNU `IOSleep(1)` timer coalescing adds ~25 ms per SMU RPC and drops frames during active desktop compositing. | `src/garnet/src/amd/smu_v14_0.cpp` (`smu_send_msg_with_param`), `src/garnet/src/amd/smu_v14_0_power.cpp` (`smu_read_metrics`) | `src/garnet/tests/native_s2_dal_test.cpp`, `smu_setup_test.cpp` |

## 2. Display, DCN 4.01, HDR10, and multi-display

### Cold-start secondary DP bringup sequence

`bringup_secondary_dp_link` (`src/garnet/src/dcn/dcn41_hdmi_auto_pure.h`, called from `dcn41_hdmi_auto.cpp`) executes in this order and releases the exclusive display lease across waits >= 1 ms:

1. Raise `DISPCLK`/`DPPCLK` floors outside the display lease to cover the secondary pixel clock.
2. Ungate `DOMAIN<otg>_PG`, restoring `DC_IP_REQUEST_CNTL` bit 0 via read-modify-write (writing a cached `ipReq` clobbers concurrent power-domain bits).
3. Enable `DIG_BE` clocks, `SYMCLK`, `DIG_BE_CNTL` (HPD + DP mode + FE route), and DMUB `DIG1_ENCODER_CONTROL` before link training.
4. Run `trainDpLinkWithFallback` (automatic rate downgrade fallback), re-assert `DIG_BE`/`SYMCLK` routing, and bind `DIG_FE` to the OTG.
5. Enable DCCG pipe clocks and `DTBCLK_P`, program `DP_DTO` with live `DPREFCLK` (never 100 MHz `XTALIN`), verify `OPTC`/`OTG` `CLK_ON` bits, and program `OPTC`/`OTG`/`OPP`/`VTG`/`FMT`.
6. Program DP MSA and `DP_VID_M`/`N`, verify steer and DIG FIFO reset handshakes, and unblank the DP video stream.

### Invariants

| Invariant | Failure mode | Guarded files and symbols | Regression test |
| --- | --- | --- | --- |
| Allow HDR10 wire signaling on both `depth == 0` and `depth == 1` when `hdr10Gate && ctaHdr10Supported && linkBpc >= 10 && hdrRequested`. | WindowServer renders PQ HDR frames while leaving `IOFramebuffer` at `depth == 0`; requiring `depth == 1` drops wire signaling to 8-bit SDR and washes out colors. | `src/garnet/src/dcn/primary_fb_pure.h` (`hdr10_preconditions_met`), `src/garnet/src/GarnetPrimaryFbModeset.cpp` | `src/garnet/tests/primary_fb_test.cpp` |
| Keep `garnet-fb30=0` fail-closed: cap advertised link bpc, timing range, and `dscMaxBPC` at 8 bpc SDR and emit zero HDR10 siblings. | Escape hatch leaks 10 bpc or HDR10 modes onto links where 30-bit framebuffer depth was explicitly disabled. | `src/garnet/src/dcn/primary_fb_pure.h` (`fb30_enabled`, `gatedColorLinkBpcCap`), `src/garnet/src/GarnetPrimaryFbCore.cpp` | `src/garnet/tests/primary_fb_test.cpp` |
| Resolve live `DPREFCLK` from `CLK0` PLL/DFS or primary `DP_DTO_MODULO` with a 720 MHz fallback; reject 100 MHz `XTALIN`. | Wrong `DP_DTO` ratio and pixel-per-cycle packing cause black screen or horizontal corruption on secondary DisplayPort monitors. | `src/garnet/src/dcn/dcn41_hdmi_auto_pure.h` (`resolve_dpref_clk_hz`), `src/garnet/src/dcn/dcn41_hdmi_auto.cpp` | `src/garnet/tests/dcn_hdmi_auto_test.cpp` |
| On any secondary DP failure, run `failCleanup` to tear down only secondary state and zero `DET1`; allow `onSecondaryDisplayInactive` to reclaim `DET0` even before `fControllerUp` is true. | Leaked `DET1` segments starve primary `DET0` and block UCLK P-state switching, or cleanup disturbs primary OTG0/DIG0/LINK1. | `src/garnet/src/dcn/dcn41_hdmi_auto_pure.h` (`failCleanup`), `src/garnet/src/dcn/dcn41_det_pure.h` (`expand_single_pipe_det`), `src/garnet/src/GarnetPrimaryFbFams2Pm.cpp` (`onSecondaryDisplayInactive`) | `src/garnet/tests/dcn_hdmi_auto_test.cpp`, `dcn41_det_test.cpp` |
| Cold-start secondary HDMI (`coldStart=true`) must raise `DISPCLK`/`DPPCLK` outside display lease, ungate `DOMAIN<otg>_PG` (RMW `DC_IP_REQUEST_CNTL`), enable DIG BE/SYMCLK/DCCG3/5/OPTC/OTG/OPP clocks and `VTG_ENABLE` bit 31, release exclusive display lease across waits >= 1 ms, and disable clocks/PHY on rollback (`prior.pixelClockKhz == 0`). | Unlit HDMI secondary OTG1 times out in `OtgEnableTimeout`, clobbers concurrent `DC_IP_REQUEST_CNTL` bits, stalls IH/scanout across 50–100 ms `verifyFrames` sleeps, or re-enables an inactive PHY on failure. | `src/garnet/src/dcn/dcn_hdmi_modeset_pure.h` (`switch_hdmi_mode`), `dcn_hdmi_modeset.cpp` (`switchHdmiRefreshRate`, `HdmiLeaseHolder`), `dcn_secondary_plane_pure.h` (`ensure_pipe_power_domain_on`), `dcn41_hdmi_auto.cpp` (`bringup_route`) | `src/garnet/tests/dcn_hdmi_modeset_test.cpp`, `dcn_secondary_plane_test.cpp` |
| Test `rdna4aux::dpcdRead(...)` directly as `bool` (never `== rdna4aux::kOk`) in secondary DP `IRQ_HPD` recovery and bringup diagnostics. | Inverted polarity (`true == 0u`) suppresses real link-loss recovery on DPCD success and triggers spurious secondary teardown or bogus `dpcd=1(0x00/0x00/0x00)` logs on transient AUX errors. | `src/garnet/src/dcn/dcn41_hdmi_auto_pure.h` (`probe_secondary_dp_link_status`, `bringup_secondary_dp_link`), `dcn41_hdmi_auto.cpp` (`check_active_secondary_dp_link`) | `src/garnet/tests/dcn_hdmi_auto_test.cpp` |
| Filter secondary HPD events by pin (`on_hpd_event_for_pin`) against `activeRoute.hpd`, `probingHpd`, and `reprobeHpd` across all non-primary HPD pins. | Disconnect or short-pulse noise on an unused 3rd/4th port tears down live Display 1 or cancels an in-flight probe on another pin. | `src/garnet/src/dcn/dcn41_hdmi_auto_pure.h` (`DualDisplayStateMachine::on_hpd_event_for_pin`), `dcn41_hdmi_auto.cpp` (`autoSecondaryOnHpd`) | `src/garnet/tests/dcn_hdmi_auto_test.cpp` |
| Call `autoSecondarySuspendForS3(this)` (draining `gAutoWorkerRunning` boundedly) BEFORE `garnet_primary_fb_block_system_transitions(true)` in every S3 `WillSleep` and S5 early-shutdown path. | Blocking transitions first causes `disable_secondary_otg_hw` and `rollback_secondary_det_hw` to early-return, leaving OTG1 lit and DET1 leaked across S3/S5 or racing `auto_worker_main` against `performS3Suspend`. | `src/garnet/src/GarnetDriverPmS3.cpp` (`quiesceForEarlyShutdown`, `handleSystemSleepMessage`), `src/garnet/src/dcn/dcn41_hdmi_auto.cpp` (`autoSecondarySuspendForS3`) | `src/garnet/tests/dcn_hdmi_auto_test.cpp` |
| Compute completed VBL timestamp `t <= nowAbs` and `next == t + periodAbs` in `vbl_plan()`, rejecting `delayNs > periodNs`. | Reporting a future VBL timestamp as `actual_host_time` breaks CoreAnimation pacing and triggers `Invalid actual_host_time` frame drops. | `src/garnet/src/amd/native_disp_pure.h` (`vbl_plan`), `src/garnet/src/amd/native_disp.cpp` | `src/garnet/tests/native_disp_test.cpp` |
| Bound per-boot `kAdWsClose` respawn re-arms to `kWsRearmBudget = 2`; publish `"Garnet,AutoDisarmCause"` as `"none"` while armed and a non-`"none"` cause string on disarm. | Unbounded crash-loop re-arming hangs login recovery, and stale `"none"` telemetry misleads boot-watchdog health checks. | `src/garnet/src/amd/native_disp_pure.h` (`kWsRearmBudget`, `kAdWsClose`, `auto_cause_name`), `native_disp_flow.h`, `native_disp.cpp` | `src/garnet/tests/native_disp_test.cpp` |
| On permanent DisplayPipe disarm or GPU hang, invoke `onAccelUnavailable()` to clear HDR state and restore a 10-bit plane (`depth == 1`) back to 8-bit ARGB8888 sRGB (`depth == 0`). | Leaving a 10-bit plane armed when WindowServer falls back to 8-bit software framebuffer writes produces corrupted desktop colors. | `src/garnet/src/GarnetPrimaryFbCore.cpp` (`onAccelUnavailable`, `applyPlaneDepthOnlyLocked`), `src/garnet/src/amd/native_disp.cpp` | `src/garnet/tests/native_disp_test.cpp` |
| Enforce `scaledW * 4 <= kDisplayPipeScratchRowBytes` (`16384` bytes) and DisplayPipe copy/aperture bounds on Small-BAR (`256 MiB`) boots without restricting Full-BAR (`garnet-scaler=1` stays default-ON). | Small-BAR HiDPI backing stores overflow the 16384-byte DisplayPipe BAR0 copy row buffer or 64 MiB console aperture. | `src/garnet/src/dcn/primary_fb_pure.h` (`kDisplayPipeScratchRowBytes`, `buildScalerInfoSpec`, `scaler_enabled`), `src/garnet/src/GarnetPrimaryFbModeset.cpp` | `src/garnet/tests/primary_fb_test.cpp` |

## 3. Power, clocks, MES UMQ, and GFXOFF

### GFX12 Page-0 doorbell partition

BAR2 Page 0 doorbell ranges stay disjoint regardless of `garnet-mes-umq` (`src/garnet/src/amd/amdgpu_doorbell.cpp`, `cp_v12_0.cpp`, `mes_umq_pure.h`):

| Region | Dword / byte range | Purpose |
| --- | --- | --- |
| `CP_MEC_DOORBELL_RANGE` | Byte `[0x000..0x450]` (qwords `0x000..0x08A`) | KIQ, MEC rings (`0x003..0x00A`), MES pipes (`0x00B`, `0x00C`), compute userqueues |
| `CP_RB_DOORBELL_RANGE` | Byte `[0x458..0x7F8]` (qwords `0x08B..0x0FF`) | GFX KGQ ring0 (`0x08B`), ring1 (`0x08C`), GFX userqueues |
| `mes_aggregated[0..4]` | Dwords `0x340, 0x342, 0x344, 0x346, 0x348` | Kernel Page-0 slots above VCN/VPE, outside `CP_RB` and `CP_MEC` |
| User-mode queues (UMQ) | BAR2 Page >= 1 (`RDNA4N_MEM_UMQ_DOORBELL_PAGE`) | Exclusive per-queue page; Page 0 (`RDNA4N_MEM_BAR2_DOORBELL_DENY`) is always refused |

### Clock and governor thresholds

| Constant | Value | Role |
| --- | --- | --- |
| `kIdleDpmTimeoutNs` / `kIdleDpmLowMaxMhz` | `4000 ms` / `600 MHz` | Idle delay before dropping to `SMUPowerState::Low` and soft GFXCLK ceiling in `Low` |
| `kIdleDpmWsAnimSubmits` / `kIdleDpmLowActivityMaxPct` | `24 / 250 ms` / `15%` | WindowServer burst rate that holds/wakes `Auto` vs low-duty activity threshold that allows `Low` |
| `kGfxComputeMinActivityPct` / `kGfxEnterWindows` | `60%` / `3` windows | Sustained non-WS GFX activity required before entering `COMPUTE` (`0x20`) and suppressing `DS_GFXCLK` |
| `kUclkUnpinMinVblankUs` | `350 us` | Minimum single-pipe non-VRR vblank required for safe UCLK unpin on `ScopedPowerUpPstateGuard` restore |

### Invariants

| Invariant | Failure mode | Guarded files and symbols | Regression test |
| --- | --- | --- | --- |
| Keep `CP_RB_DOORBELL_RANGE`, `CP_MEC_DOORBELL_RANGE`, and `mes_aggregated[0..4]` strictly disjoint on Page 0 even when `garnet-mes-umq=0`. | Overlapping GFX/MEC or aggregated doorbells permanently latch `CP_CPF_STATUS` and `GRBM_STATUS` at 100% busy. | `src/garnet/src/amd/amdgpu_doorbell.cpp`, `cp_v12_0.cpp` (`cp_set_doorbell_range`), `mes_v12_1.cpp`, `mes_umq_pure.h` | `src/garnet/tests/mes_resources_test.cpp`, `sdma_doorbell_test.cpp`, `garnet_power_policy_test.cpp` |
| Track WindowServer GFX submits separately in `IdleDpmGovernor` so high-refresh UI animations hold `SMUPowerState::Auto` and wake out of `Low` immediately, while static desktop and `<= 15%` 30 FPS submits settle in `Low`. | Clamping `GFXCLK` to 600 MHz during desktop animations drops frames; waking on every light 30 FPS submit breaks idle power savings. | `src/garnet/src/amd/garnet_power_policy_pure.h` (`IdleDpmGovernor`, `idle_dpm_light_burst_boost`, `idle_dpm_submit_heavy`), `smu_v14_0_power.cpp`, `garnet_ring_gfx.cpp` | `src/garnet/tests/garnet_power_policy_test.cpp`, `smu_setup_test.cpp` |
| Enable `COMPUTE` (`0x20`) workload and suppress `DS_GFXCLK` only on explicit compute queues (`RDNA4N_HW_IP_COMPUTE`) or sustained non-WindowServer GFX (`>= 60%` across 3 windows), excluding VCN sessions. | Low-duty 30 FPS apps or VCN NV12/P010 detile copies pin `GFXCLK` high and disable deep sleep unnecessarily. | `src/garnet/src/amd/garnet_compute_power_pure.h` (`observe_gfx`, `should_note_compute_submit`, `plan`), `smu_v14_0_power.cpp` | `src/garnet/tests/garnet_power_policy_test.cpp` |
| Track compute UMQ progress with its own `lastObservedComputeWptr` watermark in `MesUmqManager::anyComputeQueueBusy`, separate from `anyQueueBusy`'s `lastObservedWptr`. | Idle-DPM polling consumes the shared `wptr` watermark first, so `garnet_compute_power` misses active compute UMQ traffic. | `src/garnet/src/amd/mes_umq.cpp` (`anyQueueBusy`, `anyComputeQueueBusy`), `mes_umq.hpp` | `src/garnet/tests/kernel_tiers_test.cpp` |
| In `ScopedPowerUpPstateGuard`, pin UCLK before forcing `DCHUBBUB_ARB_DRAM_STATE_CNTL` allow-pstate; on restore, restore `DCHUBBUB_ARB_DRAM_STATE_CNTL` first and unpin UCLK only when `uclkPinnedByGuard` is true on a single non-VRR pipe with `vblank >= 350 us`, failing closed on `0xFFFFFFFF` MMIO reads. | Unpinning before register restore causes mid-frame UCLK switch flicker, unpinning on VRR or short-vblank pipes causes underflow, and treating `0xFFFFFFFF` as a valid watermark skips protection. | `src/garnet/src/amd/garnet_vcn_pstate_guard_pure.h` (`ScopedPowerUpPstateGuard`, `probe_short_vblank`, `should_unpin_uclk_on_restore`), `garnet_vcn_device.cpp` | `src/garnet/tests/vcn_ring_test.cpp` |
| Check `dev.gfxoffHwAwakeForTeardown()` inside `rlc_set_clock_gating(..., false, ...)` when `callerOwnsGfxOff=true` after `WillSleep`/`Shutdown` quarantine. | Teardown writes GC clock-gating registers to a GFXOFF-powered-down tile during S3 sleep or S5 shutdown and triggers an unrecoverable bus hang. | `src/garnet/src/amd/rlc_v12_0.cpp` (`rlc_set_clock_gating`), `amdgpu_init.cpp`, `amdgpu_regs.h` (`gfxoffHwAwakeForTeardown`) | `src/garnet/tests/native_s2_dal_test.cpp` |

## 4. Metal, scanout, and heaps

### Scanout constants and ABI flags

| Symbol | Value | Role |
| --- | --- | --- |
| `GARNET_SCAN_MAX_CONSEC_REJECTS` | `3` | Consecutive Display 0 rejects before releasing HUBP0 to `GM_SCANOUT_UNBOUND` |
| `GARNET_SCAN_REACQUIRE_COOLDOWN_NS` | `250 ms` | Cooldown after release before `rdna4scan` can re-acquire HUBP0 |
| `rdna4scan::kIdleNs` | `5 s` | Kernel idle watchdog before `scan_restore` falls back to console/DisplayPipe |
| `RDNA4N_SCANQ_DUAL_SAME_GEOM` / `RDNA4N_SCANQ_DUAL_ACTIVE` | Bit `9` / Bit `10` | Identical-geometry dual-display `rdna4scan` decline vs active secondary-display isolation |

### Invariants

| Invariant | Failure mode | Guarded files and symbols | Regression test |
| --- | --- | --- | --- |
| Release `rdna4scan` to `GM_SCANOUT_UNBOUND` with a 250 ms cooldown after 3 consecutive Display 0 rejects or unrecoverable scratch, slot, or pipeline failures. | Stale scanout frame stays latched on HUBP0 and never returns presentation to DisplayPipe. | `src/garnet-metal/garnet_hdr_pq.h` (`garnet_scan_health_note_reject`, `garnet_scan_health_on_release`), `garnet_scanout_flip_pure.h`, `garnet_surface.m` | `src/garnet-metal/tests/test-hdr-pq.c` |
| Keep periodic keepalive active on a healthy static desktop (`consec_rejects == 0 && last_present_ok && !releasing`), and stop pings immediately once rejects or release begin. | Stopping keepalive on a static desktop trips the 5 s `kIdleNs` `scan_restore` timeout and flashes black; pinging during release fights DisplayPipe handoff. | `src/garnet-metal/garnet_hdr_pq.h` (`garnet_scan_health_allow_keepalive`), `garnet_surface.m`, `src/garnet/src/dcn/scanout_pure.h` (`kIdleNs`), `dcn_scanout_mt.cpp` (`scan_restore`) | `src/garnet-metal/tests/test-hdr-pq.c`, `src/garnet/tests/scan_present_guard_test.cpp` |
| Isolate dual displays with `RDNA4N_SCANQ_DUAL_ACTIVE` and `RDNA4N_SCANQ_DUAL_SAME_GEOM`, and keep `rdna4_scanout_needs_vs_flush` surface-aware for Display 1. | Secondary-display surfaces poison Display 0 `consec_rejects`, freeze Display 1 updates, or steal HUBP0 on identical-geometry monitors. | `src/garnet/src/GarnetNativeABI.h`, `src/garnet-metal/garnet_hdr_pq.h` (`garnet_scan_health_set_dual_active`, `garnet_scan_health_is_secondary_surface`, `garnet_scan_health_note_dual_same_geom`), `garnet_surface.m` | `src/garnet-metal/tests/test-hdr-pq.c`, `src/garnet/tests/primary_vbl_test.cpp` |
| Gate WindowServer CB async scheduling and `commit`/`commitAndWaitUntilSubmitted`/`waitUntilScheduled` completion waits on per-CB `gm_cb_needs_display_pipe_sync` (not global `rdna4_scanout_is_active`). | On different-geometry dual displays, Display 0's active `rdna4scan` skips completion wait for Display 1 CBs, letting `GarnetDisplayPipe` read stale DRAM before `rdna4_vs_flush_one` completes. | `src/garnet-metal/core/gm_surface_display.h` (`gm_cb_needs_display_pipe_sync`, `gm_cb_allow_ws_async_sched`), `garnet_commands_internal.h` (`_needsDisplayPipeSync`), `garnet_command_buffer.m` | `src/garnet-metal/tests/test-core-surface-display.c` |
| Deduplicate `record_in_cb` -> `try_present` rejects by IOSurface ID (`garnet_scan_health_note_in_cb_reject` / `garnet_scan_health_note_try_present_reject`). | One rejected frame increments `consec_rejects` twice, releasing HUBP0 prematurely on transient single-frame rejects. | `src/garnet-metal/garnet_hdr_pq.h`, `src/garnet-metal/garnet_surface.m` | `src/garnet-metal/tests/test-hdr-pq.c` |
| Unlatch `native_l10r_seen` after 250 ms of native 10-bit absence (`garnet_scan_should_unlatch_l10r`) in both SDR 10-bit and HDR10 modes. | One transient `'l10r'` surface permanently rejects subsequent `'BGRA'` frames after apps switch formats. | `src/garnet-metal/garnet_hdr_pq.h` (`garnet_scan_should_unlatch_l10r`), `src/garnet-metal/garnet_surface.m` | `src/garnet-metal/tests/test-hdr-pq.c` |
| Validate `MTLHeap` placement allocations: reject `length == 0`, storage/CPU-cache/explicit-hazard mismatches, dedicated-memory requirements, and misaligned/OOB/wraparound ranges; retire idle spans on `makeAliasable`. | Corrupted Vulkan memory bindings, silent aliasing hazards, or leaked placement spans under Metal 3 workloads. | `src/garnet-metal/core/gm_memory_pool.{h,c}` (`gm_heap_validate_resource_options`, `gm_heap_validate_placement_range`), `garnet_heaps.m`, `garnet_resources.m`, `garnet_textures.m` | `src/garnet-metal/tests/test-core-memory-managed.c`, `test-metal3-placement-heap.m` |
| Propagate `_hpHeap`, `_hpOff`, and `_hpSize` onto texture views created from heap-backed textures. | Placement-heap texture views lose `heap` and `heapOffset` identity and break aliasing and tracking checks. | `src/garnet-metal/garnet_textures.m` | `src/garnet-metal/tests/test-metal3-placement-heap.m` |

## 5. Video (`GarnetVT` and VCN 5.0)

### Invariants

| Invariant | Failure mode | Guarded files and symbols | Regression test |
| --- | --- | --- | --- |
| Always emit completion via `VTDecoderSessionEmitDecodedFrame` for queued async frames in `retire_one_async` and `finish_delayed_frames` even when `state->invalidated` is true (using a 1 ns drain timeout on invalidation). | Skipping frame emission strands in-flight decode tokens and deadlocks `VTDecompressionSessionInvalidate`. | `src/garnet-vt/garnet_vt_decoder.c` (`retire_one_async`, `finish_delayed_frames`), `src/garnet-vt/spi/VTVideoDecoderSPI.h` | `src/garnet-vt/tests/test-vt-hardening.c` |
| Allocate session output buffers via the confirmed `VTDecoderSessionSetPixelBufferAttributes` + `VTDecoderSessionGetPixelBufferPool` + `CVPixelBufferPoolCreatePixelBuffer` path (attribute fallback order: `{metal+gl, metal, bare}`). | Unverified private SPI symbols crash or return incompatible surfaces that force per-frame `VTPixelTransferSession` copies. | `src/garnet-vt/garnet_vt_decoder.c`, `src/garnet-vt/garnet_vt_decoder_policy.h` (`GARNET_VT_PIXEL_SOURCE_SESSION_POOL`, `GARNET_VT_PIXEL_SOURCE_FALLBACK_POOL`) | `src/garnet-vt/tests/test-vt-hardening.c` |
| Keep `#define COREVIDEO_SILENCE_GL_DEPRECATION 1` before header includes in `garnet_vt_decoder.c`. | `kCVPixelBufferOpenGLCompatibilityKey` fails macOS `-Wall -Wextra -Werror` compilation without the guard. | `src/garnet-vt/garnet_vt_decoder.c` | `make -C src/garnet-vt` (macOS) |
| Include all live mapped AV1 DPB slots in `garnet_vt_av1_conflict_dpb_mask` whenever the TU does not reset the DPB (`!(keyReset && hasOutput)`). | VCN0 transitions a shared coincide DPB slot's Vulkan image layout ahead of an in-flight deferred KCQ download, corrupting output frames or faulting the queue. | `src/garnet-vt/garnet_vt_decoder_policy.h` (`garnet_vt_av1_conflict_dpb_mask`), `src/garnet-vt/garnet_vt_decoder.c`, `garnet_vt_pipeline.c` | `src/garnet-vt/tests/test-vt-hardening.c` |

## 6. Installer, multi-SKU, AMFI, watchdog, and repo contracts

### SKU admission matrix

`src/garnet/src/amd/amdgpu_asic.cpp`, `src/garnet/src/amd/garnet_boot_seq_pure.h`, and `src/garnet-app/Sources/GarnetCore/SystemEnv.swift` enforce the same PCI admission table:

| PCI ID and revision | Product | Admission policy | Notes |
| --- | --- | --- | --- |
| `1002:7590` (all revs) | RX 9060 XT (8/16 GB), RX 9060 | First-class supported | No experimental gate; 32 MiB MALL / 16 ch |
| `1002:7550` rev `0xC0` | RX 9070 XT | First-class supported | No experimental gate; 64 MiB MALL / 32 ch |
| `1002:7550` rev `0xC2` | RX 9070 GRE | First-class supported | No experimental gate; 48 MiB MALL / 32 ch |
| `1002:7550` other/missing rev, `1002:7551` non-`0xC8` | RX 9070 (`0xC3`), AI PRO R9700 (`0xC0`) | Opt-in experimental Navi 48 gate | Missing `revision-id` on `7550` fails closed to experimental |
| `1002:7551` rev `0xC8` or missing rev | AI PRO R9600D (kicker) | Strictly blocked (fail-closed) | Refused by `asic_is_kicker`, `probe_gate`, and `PCIGPUInfo.isNavi48Kicker` |

### Invariants

| Invariant | Failure mode | Guarded files and symbols | Regression test |
| --- | --- | --- | --- |
| Admit RX 9060 XT (8/16 GB), RX 9070 XT (`0xC0`), and RX 9070 GRE (`0xC2`) directly without an experimental prompt, and hard-block `AI PRO R9600D` kicker (`1002:7551 rev 0xC8` or missing rev). | Valid supported cards hit false install blocks, or unsupported kicker silicon loads incompatible Navi 48 firmware. | `src/garnet/src/amd/amdgpu_asic.cpp` (`asic_is_kicker`), `garnet_boot_seq_pure.h` (`probe_gate`), `src/garnet-app/Sources/GarnetCore/SystemEnv.swift` (`isVerifiedNavi48`, `isNavi48Kicker`), `PreflightChecker.swift`, `SystemDiskInstaller.swift` | `src/garnet/tests/garnet_boot_seq_test.cpp`, `src/garnet-app/Tests/GarnetCoreTests/main.swift`, `tools/rdna4/tests/install-native-test.sh` |
| Fail release builds (`RDNA4_RELEASE=1` with `GARNET_SIGN_CA_DIR`) unless `AMFIANCHOR_BUNDLED=1` and `optional/AMFIAnchor.kext` is packaged. | Shipping a CA-signed release without `AMFIAnchor.kext` breaks Full SIP BootKC installation on end-user machines. | `tools/rdna4/build-all.sh`, `tools/rdna4/build_identity.py`, `src/garnet-app/Sources/GarnetCore/PayloadVerifier.swift` | `tools/rdna4/tests/build-identity-test.py`, `src/garnet-app/Tests/GarnetCoreTests/main.swift` |
| Require `Lilu.kext >= 1.7.2` for AMFIAnchor mode and forbid Full SIP BootKC (`0x00000000`) combined with `amfi=0x80`. | Older `Lilu.kext` fails to load `AMFIAnchor.kext`; pairing Full SIP BootKC with `amfi=0x80` breaks AMFI policy expectations. | `src/garnet-app/Sources/GarnetCore/OpenCoreValidator.swift` (`minimumLiluVersionForAMFIAnchor`) | `src/garnet-app/Tests/GarnetCoreTests/main.swift`, `tools/rdna4/tests/install-native-test.sh` |
| Require `IOAccelGarnetSubmitter` or `IOAccelGarnetNativeClient` (never standalone `IOAccelDisplayPipeUserClient`) and `Garnet,AutoDisarmCause == "none"` in `healthy_accelerated_desktop`. | A half-bound or disarmed DisplayPipe passes the desktop health check and disarms the boot watchdog on a broken graphical session. | `tools/rdna4/recover-uninstall.sh` (`healthy_accelerated_desktop`), `src/garnet/src/amd/native_disp.cpp` | `tools/rdna4/tests/recover-uninstall-test.sh` |
| Keep first-boot post-install recovery active when `GarnetBootWatchdog=1` increments to `2` in `start()` with `Garnet,Watchdog == "armed"`: `park_and_recover_reboot` skips reboot only when `cur_wd >= 2 && !driver_watchdog_armed`. | First boot after install sits at counter `2` while armed; treating counter `2` as already parked disables one-shot recovery on the exact boot that needs it. | `tools/rdna4/recover-uninstall.sh` (`park_and_recover_reboot`, `driver_watchdog_armed`), `src/garnet/src/amd/garnet_boot_watchdog_pure.h`, `src/garnet/src/GarnetDriverCore.cpp`, `src/garnet-app/Sources/GarnetCore/SystemDiskInstaller.swift` | `tools/rdna4/tests/recover-uninstall-test.sh`, `src/garnet/tests/garnet_boot_watchdog_test.cpp`, `tools/rdna4/tests/install-native-test.sh` |
| Gate `GarnetHDAU::probe()` and `GarnetHDAU::start()` on `garnet=0`, `garnet-audio=0`, and `garnet_boot_watchdog_is_parked()` before opening PCI or allocating DMA buffers. | On parked or disabled boots, `GarnetHDAU` attaches to `1002:ab40`, enables HDA BusMaster/MMIO, allocates >200 KiB DMA buffers, and pins `org.garnet.driver` in `kmutil showloaded` so UI reports green `Loaded` while `GarnetDriver` is parked. | `src/garnet/src/dcn/GarnetHDAU.{h,cpp}` (`rdna4hda::probe_gate`, `GarnetHDAU::probe`, `GarnetHDAU::start`), `src/garnet/src/GarnetDriverCore.cpp` (`garnet_boot_watchdog_is_parked`), `src/garnet-app/Sources/GarnetCore/StatusAndDiagnostics.swift` (`driverAttached`) | `src/garnet/tests/garnet_boot_watchdog_test.cpp`, `src/garnet-app/Tests/GarnetCoreTests/main.swift` |
| Clear `GarnetBootWatchdog`, `GarnetRecoverAction`, and `GarnetRecoverEspStatus` NVRAM keys best-effort after live-root uninstall commit, verify NVRAM readback after post-install `GarnetBootWatchdog=1` arming, and re-arm parked watchdog (`>= 2 -> 1`) on `rebuildAuxKC()`. | Uninstall leaves a parked `GarnetBootWatchdog=2` in NVRAM that silently pauses a subsequent reinstall, or a silent NVRAM write failure leaves the user stuck in safe VESA mode without recovery guidance. | `src/garnet-app/Sources/GarnetCore/SystemDiskInstaller.swift` (`clearBootWatchdogAndRecoveryNVRAMBestEffort`, `armPostInstallBootWatchdog`, `rebuildAuxKC`), `tools/rdna4/uninstall-native.sh`, `tools/rdna4/install-native.sh` | `src/garnet-app/Tests/GarnetCoreTests/main.swift`, `tools/rdna4/tests/install-native-test.sh` |
| Keep `GarnetDisplayOps.h`, `GarnetMetalOps.h`, and `GarnetBootArgs.h` byte-identical across `src/garnet/src/` and `src/garnet-accel/src/` (`cmp -s`). | ABI struct or boot-arg drift between `Garnet.kext` and `GarnetAccel.kext` corrupts cross-kext function pointer tables at runtime. | `src/garnet/src/{GarnetDisplayOps,GarnetMetalOps,GarnetBootArgs}.h`, `src/garnet-accel/src/{GarnetDisplayOps,GarnetMetalOps,GarnetBootArgs}.h` | `cmp -s` pre-commit check, `make -C src/garnet-accel/tests test` |
| Derive pipe/encoder/AUX indices, display timings, DET budgets, MALL capacity, and DPM tables dynamically at runtime; keep silicon differences inside `amdgpu_asic.*` and firmware selection. | Hardcoding one monitor timing or single-SKU MALL geometry breaks multi-pipe displays and other Navi 44/48 boards. | `src/garnet/src/amd/amdgpu_asic.*`, `src/garnet/src/dcn/dcn41_dml21_soc.cpp`, `src/garnet/src/GarnetPrimaryFb*.cpp` | `src/garnet/tests/dcn41_atom_test.cpp`, `src/garnet/tests/primary_fb_test.cpp` |
| Never silently disable default-ON features, flip them to opt-in (`=1`), or remove `=0` kill-switches; keep private hosts, paths, UUIDs, dead local log links, and internal planning labels out of tracked files and commit messages. | Regresses working production features without visibility or leaks private bench metadata into public repository history. | Tracked docs, build scripts, boot-arg defaults (`GarnetBootArgs.h`, `garnet_power_policy_pure.h`, `primary_fb_pure.h`), and commit messages | Pre-commit hygiene gate and `git diff` audit before commit |
