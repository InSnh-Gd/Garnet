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
- **Consequences**: Hosts without `SMCSuperIO` get GPU fan SMC keys and fan control automatically across 1–4 GPUs; desktop hosts with `SMCSuperIO` boot safely without kernel panics while keeping all GPU thermal, power, and voltage SMC keys plus `PerformanceStatistics` fan telemetry.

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
