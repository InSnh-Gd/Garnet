# SMCGarnetGPU.kext (`src/garnet-smc/`)

Optional VirtualSMC plugin (`org.garnet.smc`) that exposes multi-GPU RDNA 4 thermal, power, voltage, and conflict-free fan telemetry through standard Apple SMC keys for tools such as Stats, iStat Menus, and Macs Fan Control.

## Dependency Isolation & Deferred Registration

`SMCGarnetGPU.kext` depends only on `as.vit9696.Lilu`, `as.vit9696.VirtualSMC`, and `com.apple.kpi.*`. It never declares a link dependency on `org.garnet.*` so `Garnet.kext`, `GarnetHDAU.kext`, and `GarnetAccel.kext` stay completely free of Lilu. At runtime it discovers every `GarnetDriver` instance (`0..3`) via `IOService::addMatchingNotification`, obtains a prefix-compatible `GarnetSmcOpsV2` (or `V1`) function table through `callPlatformFunction("garnet.smc.ops")`, and defers `VirtualSMCAPI::registerHandler` until the first `GarnetDriver` matches so PCI enumeration and competing fan kexts have already settled (preventing ghost SMC keys when `GarnetDriver` is absent or parked).

## Layout

| Path | Role |
|---|---|
| `Info.plist` | Kext bundle metadata, `IOResources` personality, and Lilu/VirtualSMC minimum version pins matching `vendor/UPSTREAM.lock`. |
| `Makefile` | Kext build with `check-vendor` SHA256 verification and forbidden-symbol / kmod ABI checks. |
| `NOTICE` | Upstream BSD-3-Clause license notices for vendored headers. |
| `vendor/Lilu/Headers/` | Unmodified headers from pinned `acidanthera/Lilu` tag. |
| `vendor/VirtualSMCSDK/` | Unmodified headers from pinned `acidanthera/VirtualSMC` tag. |
| `vendor/UPSTREAM.lock` | Pinned upstream repo URLs, tags, commits, and per-file SHA256 digests. |
| `src/kmod_info.c` | Kext entry declaration wired to the Lilu-guarded start/stop symbols. |
| `src/smc_keys_pure.h` | Multi-GPU key table (`1..4` GPUs), pure-integer SMC encoders/decoders (`sp78`, IEEE-754 `flt ` including milli-units, `fpe2`, `{fds`), conflict-free fan policy (`smc_decide_fan_policy`), lock-free `GarnetSmcMultiBinding` (`V1`/`V2`), and per-GPU 100 ms fan write debounce logic. |
| `src/smc_garnet_gpu.cpp` | Lilu `PluginConfiguration`, `SMCGarnetGPU` `IOService`, dynamic PCI RDNA 4 GPU counting, competing fan-owner detection (`SMCSuperIO`, `SMCDellSensors`, `YogaSMC`, `AsusSMC`), deferred VirtualSMC registration (`qsort` by `VirtualSMCKeyValue::compare`), and per-GPU `GarnetDriver` publish/terminate tracking. |
| `src/smc_fan_bridge.cpp` | Non-blocking per-GPU fan SMC write callbacks (`F{i}Tg`, `F{i}Md`, `FS! `) backed by atomic staging and per-GPU 100 ms `thread_call_enter_delayed` flushes. |
| `tests/` | Host unit tests (`smc_keys_test.cpp`, `smc_bind_test.cpp`) run under Clang ASan + UBSan. |

## Exposed SMC Keys

- Default sensor keys (registered for every detected RDNA 4 GPU `i = 0..gpu_count-1`, up to 4 GPUs, unless `garnet=0` or `-garnet-smcoff`):
  - `TGDD` (`sp78`): Primary GPU edge temperature (legacy alias for GPU 0)
  - `PGTR` (`flt `): Aggregate GPU rail power in watts across all bound GPUs
  - `TG{i}D`, `TG{i}d` (`sp78`): GPU `i` hotspot/die temperature (uppercase + lowercase aliases)
  - `TG{i}P`, `TG{i}p` (`sp78`): GPU `i` proximity/edge temperature (uppercase + lowercase aliases)
  - `TG{i}M` (`sp78`): GPU `i` VRAM temperature (`TG1d` is additionally aliased to GPU 0 VRAM temperature only when `gpu_count == 1` for MacPro7,1 iStat Menus compatibility; on multi-GPU rigs `TG1d` is GPU 1 die/hotspot)
  - `TG{i}V` (`sp78`): GPU `i` VR temperature
  - `PG{i}R` (`flt `): GPU `i` total board power in watts (falls back to socket power when TBP is 0)
  - `PG{i}C` (`flt `): GPU `i` core/socket power in watts
  - `VG{i}C` (`flt `): GPU `i` SVI3 `VDD_GFX` core voltage in volts (decoded from SMU `AvgVoltage[VDD_GFX]` in mV via pure-integer IEEE-754 `flt `)
  - `IG{i}C` (`flt `, currently omitted): Plumbing exists behind `GARNET_TELEM3_GFX_CURRENT`, left fail-closed until `AvgCurrent[]` raw units are verified on live SMU 14.0.2/14.0.3 silicon.
- Conflict-free fan keys (auto-enabled when `SMCGarnetGPU` is the sole VirtualSMC fan owner; automatically deferred if `SMCSuperIO`, `SMCDellSensors`, `YogaSMC`, or `AsusSMC` is loaded because `VirtualSMCKeystore::loadPlugin` panics on a second `FNum` override; disable explicitly with `garnet-smc-fans=0`):
  - `FNum` (`ui8 ` = `gpu_count`), `FS! ` (`ui16`, R/W per-GPU bitmask), and per-GPU `F{i}ID` (`{fds`), `F{i}Ac`, `F{i}Mn`, `F{i}Mx`, `F{i}Sf` (`fpe2`), `F{i}Tg` (`fpe2`, R/W), `F{i}Md` (`ui8 `, R/W)

## Boot Arguments & IORegistry Status

- `garnet-smc-fans=0`: Explicitly disable SMC fan key registration (GPU fan RPM/% remains visible in `GarnetAccelerator::PerformanceStatistics`).
- `garnet-smc-gpus=<1..4>`: Override dynamically detected RDNA 4 GPU slot count.
- `-garnet-smcoff` / `garnet=0`: Disable `SMCGarnetGPU` key registration.
- IORegistry properties on `SMCGarnetGPU`: `Garnet,SMCBound`, `Garnet,SMCBoundMask`, `Garnet,SMCGpuCount`, `Garnet,SMCFansEnabled`, `Garnet,SMCFanMode` (`pending`/`disabled`/`parked`/`auto-enabled`/`requested-enabled`/`deferred-conflict`/`disabled-boot-arg`), and `Garnet,SMCFanConflictOwner` (when deferred).
