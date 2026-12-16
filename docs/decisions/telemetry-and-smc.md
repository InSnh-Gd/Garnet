# Telemetry & VirtualSMC Decisions

Domain ledger for SMU 14.0.2/14.0.3 telemetry decoding, `GarnetAccelerator::PerformanceStatistics`, and `SMCGarnetGPU.kext` (`org.garnet.smc`) VirtualSMC integration.

## 1. Conflict-Free Auto Fan Policy & Competing `FNum` Owner Deferral

- **Status**: Active
- **Context**: `VirtualSMC` ships `FNum` (`ui8 = 00`) in its core keystore. Inside `acidanthera/VirtualSMC`'s `VirtualSMCKeystore::loadPlugin`, the first plugin to submit `FNum` (typically `SMCSuperIO` on desktop boards with Super I/O fans) overrides the core entry and saves the original in `backup`. Any second plugin submitting `FNum` triggers an unconditional `PANIC("attempt to override twice")`, and `VirtualSMC` exposes no API to inspect or merge `FNum` / fan indices across plugins. Meanwhile, `SMCGarnetGPU` previously hardcoded `FNum = 1` and required manual `garnet-smc-fans=1` opt-in (risking a boot panic whenever a user also ran `SMCSuperIO`).
- **Decision**:
  1. Replace opt-in `garnet-smc-fans=1` with a conflict-free automatic policy (`smc_decide_fan_policy` in `src/garnet-smc/src/smc_keys_pure.h`): auto-enable `FNum = gpu_count`, `F{i}*`, and `FS! ` by default when `SMCGarnetGPU` is the sole VirtualSMC fan owner, and automatically defer fan SMC keys when a competing fan owner (`SMCSuperIO`, `SMCDellSensors`, `YogaSMC`, `AsusSMC`) is detected via `OSMetaClass::getMetaClassWithName` or IORegistry.
  2. Retain `garnet-smc-fans=0` as an explicit kill-switch, and always defer when a competing fan owner is present (even if `garnet-smc-fans=1` is passed) so users cannot accidentally panic VirtualSMC.
  3. Surface transparent diagnostics on `SMCGarnetGPU` (`Garnet,SMCFansEnabled`, `Garnet,SMCFanMode`, `Garnet,SMCFanConflictOwner`). GPU fan RPM and PWM % remain continuously available via `GarnetAccelerator::PerformanceStatistics` regardless of whether SMC fan keys are deferred.
- **Alternatives Considered**:
  - *Register `F{n}*` without `FNum` alongside `SMCSuperIO`*: Monitoring apps (`Stats`, `iStat Menus`, `Macs Fan Control`) iterate `0 .. FNum - 1` exclusively and ignore keys beyond `FNum`, so unregistered fan indices are invisible while risking index collisions with motherboard fans.
  - *Patch or hook `VirtualSMC` / `SMCSuperIO` at runtime*: Violates `SMCGarnetGPU`'s dependency isolation boundary and creates fragile coupling to third-party kext internals.
- **Consequences**: Hosts without `SMCSuperIO` get GPU fan SMC keys and fan control automatically across 1–4 GPUs; desktop hosts with `SMCSuperIO` boot safely without kernel panics while keeping all GPU thermal, power, and voltage SMC keys plus `PerformanceStatistics` fan telemetry. **Live-Verified (`0.2.7b1`, Full SIP `0x00000000` + AMFI ON, RX 9060 XT)**: after adding missing `lilu.releaseAccess()` in `smc_garnet_gpu_kmod_start()`, `SMCGarnetGPU` (`REL-027-2026-12-16`) booted cleanly alongside `Lilu 1.7.2`, `VirtualSMC 1.3.8`, and `SMCSuperIO 1.3.8` (`Garnet,SMCBound = 1`, `Garnet,SMCFanMode = "deferred-conflict"`, `Garnet,SMCFanConflictOwner = "SMCSuperIO"`) with live AppleSMC readback (`TG0D = 50.00 C`, `TG0P = 47.00 C`, `TG0M = 52.00 C`, `PG0R/PGTR = 33.00 W`, `VG0C = 0.90 V`, `FNum = 5`).

## 2. Deferred VirtualSMC Registration & Multi-GPU `GarnetSmcOpsV2`

- **Status**: Active
- **Context**: `SMCGarnetGPU::start()` runs early on `IOResources` before all PCI RDNA 4 devices and competing VirtualSMC plugins have matched. Hardcoding single-GPU singleton state (`gSmcOps`) broke secondary GPUs and registered ghost SMC keys when `GarnetDriver` was parked or absent.
- **Decision**:
  1. Extend `GarnetSmcOpsV1` via prefix-compatible `GarnetSmcOpsV2` (`GARNET_SMC_OPS_VERSION_V2`, 56 bytes, adding `gpu_index` and `pci_bdf`) backed by per-GPU epoch-gated slots (`gSmcSlots[kMaxGarnetGpus]` in `GarnetDriverCore.cpp`) and `GarnetSmcMultiBinding` (`0..3`) in `SMCGarnetGPU`.
  2. Defer `VirtualSMCAPI::registerHandler` until the first `GarnetDriver` publishes (safe because `VirtualSMCKeystore::loadPlugin` supports dynamic post-start registration just like `SMCSuperIO`), dynamically count supported RDNA 4 PCI devices (`garnet-smc-gpus=<1..4>` override available), and expose per-GPU `TG{i}D/P/M/V`, `PG{i}R/C`, `VG{i}C`, legacy `TGDD` (GPU 0), and aggregate `PGTR` (sum of rail power across all bound GPUs).
- **Consequences**: Multi-GPU hosts get isolated per-GPU keys and aggregate `PGTR`; parked/disabled boots leave zero ghost SMC keys.

## 3. Real SVI3 Core Voltage (`VG{i}C`) & Fail-Closed Current (`IG{i}C`)

- **Status**: Active (live `AvgCurrent[]` unit calibration pending)
- **Context**: Monitoring tools (`Stats`, `iStat Menus`) read `TG0P`, `PG0C`, `PGTR`, and `VG0C` (IEEE-754 `flt ` in volts) alongside `TG0D`/`PG0R`. Upstream Linux `smu_v14_0_2_ppt.c` reads `metrics->AvgVoltage[SVI_PLANE_VDD_GFX]` directly in millivolts (`AMDGPU_PP_SENSOR_VDDGFX`), whereas `AvgCurrent[]` is not exposed by upstream Linux `smu_v14_0_2_ppt.c` and its raw scale/units on SMU 14.0.2/14.0.3 silicon are unverified.
- **Decision**:
  1. Extend `GarnetTelemetryV3` (keeping `sizeof == 80` bytes by consuming `reserved0` and half of `reserved1`) with `GARNET_TELEM3_GFX_VOLTAGE` (`gfx_voltage_mv`) and `GARNET_TELEM3_GFX_CURRENT` (`gfx_current_ma`), and mirror `"Core Voltage(mV)"` into `GarnetAccelerator::PerformanceStatistics`.
  2. Validate `AvgVoltage[SMUSviPlane::VDD_GFX]` fail-closed to `200..2000 mV` and encode `VG{i}C` using pure-integer bit-exact IEEE-754 `smc_encode_flt_milli` (zero kernel FPU/SSE instructions).
  3. Keep `gfx_current_ma = 0` (`GARNET_TELEM3_GFX_CURRENT` unset, `IG{i}C` omitted from SMC key table) until raw `AvgCurrent[SMUSviPlane::VDD_GFX]` values are logged by `smu_log_metrics` under idle/load on live RDNA 4 hardware and calibrated against measured `SocketPower / VddGfx`.
- **Consequences**: No synthetic or uncalibrated current values are ever published to userspace; enabling `IG{i}C` after live calibration only requires filling the verified unit conversion and toggling `include_current`.

## 4. Runtime Power Management (`garnet-gfxoff=1` Opt-In), Direct-IOVA `VMID 0` DMA / AppleVTD Status, and ACPI S3 Deep Sleep (`garnet-s3=0` Opt-In)

- **Status**: `garnet-gfxoff=1` **Opt-In (default OFF; live-verified when enabled on RX 9060 XT, Full SIP `0x0000` + AMFI ON, `b3c44166`; default `opt-in-off` verified at `26–29 W` idle with FAMS2 v2.1 on `0.2.7b1`)**; Direct-IOVA `VMID 0` GART **Live-Verified on AMD AM5** (Intel VT-d `DMAR` **`UNTESTED`**); `garnet-s3` **Opt-In (`garnet-s3=0` default, 4 live D3cold findings open)**
- **Date**: 2026-12-17
- **Repos**: `Garnet` (`src/garnet/src/GarnetDriverPmS3.cpp`, `src/garnet/src/amd/smu_dal.cpp`, `src/garnet/src/amd/garnet_dma_mapper*.{h,cpp}`, `src/garnet/src/amd/gmc_v12_0.cpp`)
- **Context**: Runtime GFXOFF, direct-IOVA `VMID 0` GART / AppleVTD DMA, and ACPI S3 deep sleep (`D3cold` / BACO) each affect power draw, memory-transfer throughput, and system suspend/resume reliability on RDNA 4 desktop systems.
- **Decision & Measured Evidence**:
  1. **Runtime GFXOFF (`garnet-gfxoff=1`, opt-in / default OFF)**:
     - Remains opt-in (`opt-in-off` by default, toggleable via `Garnet.app` or `garnet-gfxoff=1`, explicit kill-switch `garnet-gfxoff=0`) while FAMS2 v2.1 provides `26–29 W` / `0 RPM` idle power by default (`0.2.7b1` Full SIP `0x00000000` verified `GfxOffFaultCount=0`, `GfxOffUnderflowCount=0`). When opted in (`garnet-gfxoff=1`), live-verified on RX 9060 XT under Full SIP `0x0000` + AMFI ON (`b3c44166`): `GfxOffActive=Yes`, `FaultCount=0`, `UnderflowCount=0`, `~28 W` dual-head idle power, and `coreml-check PASS`.
  2. **Direct-IOVA `VMID 0` GART & AppleVTD**:
     - Zero-bounce direct-IOVA verified on AMD AM5 (`Garnet,IommuStatus="off-no-iommu"`): `dmabench 12,288/12,288`, `p50=30.18 us`, `p95=32.18 us`, `bounceFallback=0`, `vmFault=0`; live `0.2.7b1` desktop soak completed `799/799` direct-IOVA readbacks with zero bounce fallbacks, zero VM faults, and `PatPA6="WC"` across all 12 cores.
     - Intel VT-d `DMAR` hardware remains explicitly **`UNTESTED`** and must be verified on a real VT-d system before claiming full IOMMU coverage.
  3. **ACPI S3 Deep Sleep (`garnet-s3=0`, opt-in)**:
     - Keep `garnet-s3` opt-in (`garnet-s3=0` default) until all four live D3cold findings are fixed and re-verified:
       1. `n1c_s3_evict_vram` uncached CPU readback took `109.5 s` (`10.6 MiB/s` for `1,159 MiB`, tripping `IOGraphicsFamily`'s 90 s watchdog timeout) — requires SDMA7 DMA eviction.
       2. Post-D3cold DP modeset failed (`status=1`, requiring cold-DCN bring-up rather than a live switch) and secondary HDMI stayed `inactive (s3-sleep)`.
       3. The first GFX submission after S3 resume hung (`Device hung latch: YES`).
       4. Latent `kIOMessageSystemWillNotSleep` unwind gap in `GarnetDriverPmS3.cpp` skips `performS3Resume()` when `s3Machine.state == Suspended`.
- **Consequences**: Production boots get verified GFXOFF power savings and zero-bounce `VMID 0` DMA on AM5 without exposing users to unfixed D3cold S3 resume hangs, while keeping all four S3 root causes documented for follow-up.
