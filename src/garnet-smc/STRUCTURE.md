# SMCGarnetGPU.kext (`src/garnet-smc/`)

Optional VirtualSMC plugin (`org.garnet.smc`) that exposes RDNA 4 GPU thermal, power, and opt-in fan telemetry through standard Apple SMC keys for tools such as Stats, iStat Menus, and Macs Fan Control.

## Dependency Isolation

`SMCGarnetGPU.kext` depends only on `as.vit9696.Lilu`, `as.vit9696.VirtualSMC`, and `com.apple.kpi.*`. It never declares a link dependency on `org.garnet.*` so `Garnet.kext`, `GarnetHDAU.kext`, and `GarnetAccel.kext` stay completely free of Lilu. At runtime it discovers `GarnetDriver` via `IOService::addMatchingNotification` and obtains a narrow `GarnetSmcOpsV1` function table through `callPlatformFunction("garnet.smc.ops")`.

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
| `src/smc_keys_pure.h` | Pure key table, SMC format encoders/decoders (`sp78`, `flt`, `fpe2`, `{fds`), lock-free binding epoch state, and 100 ms fan write debounce logic. |
| `src/smc_garnet_gpu.cpp` | Lilu `PluginConfiguration`, `SMCGarnetGPU` `IOService`, VirtualSMC key registration (`qsort` by `VirtualSMCKeyValue::compare`), and `GarnetDriver` publish/terminate tracking. |
| `src/smc_fan_bridge.cpp` | Non-blocking fan SMC write callbacks (`F0Tg`, `F0Md`, `FS! `) backed by atomic staging and a 100 ms `thread_call_enter_delayed` flush. |
| `tests/` | Host unit tests (`smc_keys_test.cpp`, `smc_bind_test.cpp`) run under Clang ASan + UBSan. |

## Exposed SMC Keys

- Default keys (always registered unless `garnet=0`):
  - `TGDD` (`sp78`): GPU edge temperature
  - `TG0D` (`sp78`): GPU hotspot temperature
  - `PG0R` (`flt `): Total board power in watts (falls back to socket power when TBP is 0)
  - `TG0M` (`sp78`): GPU VRAM temperature
  - `TG0V` (`sp78`): GPU VR temperature
- Opt-in fan keys (registered only when `garnet-smc-fans=1`):
  - `FNum` (`ui8 ` = 1), `F0ID` (`{fds`), `F0Ac`, `F0Mn`, `F0Mx`, `F0Sf` (`fpe2`), `F0Tg` (`fpe2`, R/W), `F0Md` (`ui8 `, R/W), `FS! ` (`ui16`, R/W)
