# v0.3.0 Hardware Performance & CPU Overhead Baseline

## Purpose

This document locks the measured Radeon RX 9060 XT (Navi 44, GFX1200) performance and host CPU overhead baseline on the `0.3.0` (`main`) runtime so the `cutting-edge` pure-native AIR -> NIR -> ACO runtime (`NativeMetal-AMD`, zero Vulkan / zero `metal2vulkan` / zero runtime SPIR-V / zero `libLLVM`) can be evaluated 1:1 on both GPU throughput and host CPU / memory cost.

## Test Configuration

- **GPU**: AMD Radeon RX 9060 XT (Navi 44, GFX1200, 16 GiB GDDR6, 32 MiB MALL, Resizable BAR active, PCIe Gen 4 x16, MES 12.1 UMQ enabled).
- **Host CPU / Memory**: AMD Ryzen 5 7600X (6C/12T), 16 GiB system RAM (`hw.memsize = 16 GiB`, dynamic `RAM/3` global GTT cap = `6144 MiB`).
- **OS / Security**: macOS 26.x (`x86_64`), AMFI enabled, FS-SIP unlocked (`0x0003`) for iterative testing; Full SIP (`0x0000`) release sign-off remains **`UNTESTED / RELEASE-BLOCKING`**.
- **Kernel & Metal Runtime**: Garnet `0.3.0` (`Garnet.kext` ABI 2.2, `GarnetMetal.bundle` with pinned RADV + `m2vrt` + FidelityFX SDK / FSR 3.1.6).
- **Methodology**: Steady-state medians/averages over warmup + 7 measured rounds unless noted otherwise; zero GPU page faults (`Garnet,IRQFaults = 0`, `Garnet,IRQCPErrors = 0`, `Garnet,BootState = "ARMED"`) verified after every suite.

## v0.3.0 Hardening Verification Summary

All four v0.3.0 hardening items were verified live on Radeon RX 9060 XT with `Garnet,IRQFaults = 0`:

1. **Dynamic `RAM/3` Global GTT Cap**: `16 GiB` host RAM reports `GTT cap 6144 MiB` (`gart_size = 6144 MB`, up from the prior hardcoded `3584 MiB`).
2. **Per-Session Read-Only Shared Timeline Counter Page (`0x80000004`)**: Mapped `4096 B` with header magic `0x4752544C` (`'GRTL'`), version `1`, `252` slots; hardware write protection confirmed (`SIGBUS`/`SIGSEGV` fault on userspace write); BAR2 Page 0 doorbell deny handle (`0x80000002`) strictly refused (`kIOReturnBadArgument`). Live `MTLSharedEvent` 10,000-read loop completed in **`0.036 ms`** (`0.004 us/read`, `0.001 ms` kernel sys time — zero-syscall read path).
3. **BootKC Deferred VFS `IOBSD` Notifier**: Live IORegistry telemetry confirmed `Garnet,IobsdVfsReady = Yes`, `Garnet,BootKCLateBind = "armed"`, `Garnet,WebKitMmapStatus = "installed"`, and `Garnet,BootState = "ARMED"`.
4. **Unified `gm_bytes_ring` BAR0 Flush**: All compute, blit, 3D, MPS, MetalFX, and GEMM suites passed with zero page faults or CP errors.

## Dedicated Host CPU Overhead & Memory Footprint Comparison

Cold shader compilation runs with Garnet shader cache disabled (`GARNET_SHADER_CACHE=0`) and Mesa disk shader cache disabled (`MESA_SHADER_CACHE_DISABLE=true`). The pure-native `cutting-edge` probes link directly against `NativeMetal-AMD` + Mesa NIR/ACO static archives (`IOKit`, `CoreFoundation`, `libz`, `libc++`, `libSystem` only — zero `Metal.framework`, zero Vulkan, zero `metal2vulkan`, zero SPIR-V, zero `libLLVM`, confirmed via `otool -L`, linker map `0` hits, and binary SPIR-V magic scan `0`/`0`).

| Metric | `0.3.0` Default (`m2v + RADV`) | `0.3.0` (`GARNET_NATIVE_PM4=1`) | `cutting-edge` Pure-Native (AIR -> NIR -> ACO) | Delta (`cutting-edge` vs `0.3.0` Default) |
|---|---|---|---|---|
| **Device Init Wall Time** | `354.82 ms` | `358.43 ms` | **`1.08 ms`** (compute) / **`1.65 ms`** (3D GFX, `0.13 ms` user + `1.52 ms` sys) | **`215x`–`328.5x` faster** |
| **Process RSS After Device Init** | `44.4 MB` (`+42.4 MB` delta) | `44.5 MB` (`+42.6 MB` delta) | **`3.1 MB`** (compute) / **`3.4 MB`** (3D GFX, `+0.3 MB` delta) | **`13.1x`–`14.3x` lower (`-41.0 MB`)** |
| **Cold Shader Compile Wall** | `3.12 ms` (3 CS + 1 GFX, warm env) / `14.31 ms` (first-boot cold) | `3.12 ms` | **`1.68 ms`** (3 CS) / **`3.31 ms`** (2 GFX VS+FS pairs, zero cache) | **`1.86x`–`8.5x` faster cold wall** |
| **Cold Shader Compile CPU (`getrusage`)** | `6.10 ms` (`1.75 ms` user + `4.36 ms` sys; first-boot `13.52 ms`) | `6.18 ms` (`1.78 ms` user + `4.40 ms` sys) | **`1.68 ms`** (3 CS) / **`3.31 ms`** (`2.73 ms` user + `0.58 ms` sys, 2 GFX pairs) | **`1.84x`–`3.63x` less CPU (`7.5x`–`10.4x` less kernel sys)** |
| **`compute_100x4MiB` CPU (`getrusage` / round)** | `0.861 ms` (`79.7–88.7 us` encode+commit) | `0.805 ms` (`68.7–68.9 us` encode+commit) | **`0.092 ms`** | **`9.36x` less CPU time** |
| **`blit_50x4MiB` CPU (`getrusage` / round)** | `0.089 ms` (`45.5 us` encode+commit) | `0.088 ms` (`42.0 us` encode+commit) | **`0.086 ms`** | **`1.03x` lower CPU** |
| **`blit_50x16MiB` CPU (`getrusage` / round)** | `0.093 ms` (`43.6 us` encode+commit) | `0.075 ms` (`39.5 us` encode+commit) | `0.132 ms` | `+0.039 ms` (synchronous UMQ poll) |
| **`gfx_1000draws` CPU (`getrusage` / round)** | `0.849 ms` (`811.1 us` encode+commit = `0.81 us/draw`) | `0.861 ms` (`825.8 us` = `0.83 us/draw`) | **`0.092 ms`** (`0.077 ms` user + `0.015 ms` sys = **`0.092 us/draw`**; `15.6 us` PM4 encode, `1998` register elisions) | **`9.23x` less CPU time (`8.8x` lower per-draw CPU)** |
| **`MTLSharedEvent` 10,000 Reads** | `0.036 ms` (`0.004 us/read`, `0.001 ms` sys) | `0.036 ms` (`0.004 us/read`, `0.001 ms` sys) | Shared `'GRTL'` RO page ABI | Parity |
| **Peak Process RSS** | `54.9 MB` (first-boot `61.1 MB`) | `54.9 MB` | **`5.9 MB`** (compute) / **`8.6 MB`** (3D GFX) | **`6.4x`–`9.3x` lower (`-46.3` to `-49.0 MB`)** |

### Key CPU Overhead Takeaway

Removing Vulkan loader initialization, RADV instance/device creation, `metal2vulkan` runtime setup, and Objective-C/Vulkan translation layers reduces per-process startup latency by **215x–328.5x** (`354.82 ms` -> `1.08–1.65 ms`), cuts per-process steady-state RSS by **6.4x–9.3x** (`54.9 MB` -> `5.9–8.6 MB`), cuts cold shader compilation kernel time by **7.5x–10.4x**, cuts 100-dispatch compute submission CPU overhead by **9.36x** (`0.861 ms` -> `0.092 ms`), and cuts 1,000-draw 3D render-pass CPU overhead by **9.23x** (`0.849 ms` -> `0.092 ms`, `0.092 us/draw`).

## GPU Throughput & Workload Baseline (`0.3.0` vs `cutting-edge`)

### Core Compute, Blit & 3D Graphics Microbenchmarks

| Workload | `0.3.0` Default (`m2v + RADV`) | `0.3.0` (`GARNET_NATIVE_PM4=1`) | `cutting-edge` Pure-Native | Ratio (`cutting-edge` / `0.3.0` Default) |
|---|---|---|---|---|
| `compute_100x4MiB` | `564.77 GB/s` (`0.743 ms`) | `582.78 GB/s` (`0.720 ms`) | **`623.06 GB/s`** (`0.673 ms`) | **`1.103x`** (`+10.3%`) |
| `blit_50x4MiB` (MALL-hot) | `383.56 GB/s` (`0.547 ms`) | `387.11 GB/s` (`0.542 ms`) | **`380.99 GB/s`** (`0.550 ms`) | **`0.993x`** |
| `blit_50x16MiB` (MALL-hot) | `373.83 GB/s` (`2.244 ms`) | `372.65 GB/s` (`2.251 ms`) | `350.54 GB/s` (`2.393 ms`) | `0.938x` |
| `SDMA v7.0 COPY_LINEAR` | — | — | `82.9–88.5 GB/s` (live verified) | Zero-CU async DMA path |
| `gfx_solid_256` RGBA parity | Reference `(64,128,191,255)` | Reference | **`max_diff = 0`, `mismatches = 0`** (`umq=1`, `enc=24.3 us`, `sub_wait=374.4 us`) | Bit-exact parity |
| `gfx_tri_256` interpolated RGB parity | Reference `(63,65,127,255)` | Reference | **`max_diff = 0`, `mismatches = 0`** (`umq=1`, `enc=12.2 us`, `sub_wait=119.4 us`) | Bit-exact parity |
| `gfx_1000draws` (wall) | `1.100 ms` | `1.130 ms` | **`0.470 ms`** (`enc=15.6 us`, `sub_wait=454.3 us`, `3565` IB dw / `2` chunks) | **`2.34x` faster wall (`-57.3%`)** |

### `garnet_perf_bench --run-bench` (`0.3.0`)

| Metric | `0.3.0` Default (`m2v + RADV`) | `0.3.0` (`GARNET_NATIVE_PM4=1`) |
|---|---|---|
| Submit latency p50 / p95 / p99 (`500` submits) | `4.59 us` / `7.92 us` / `13.45 us` | `4.13 us` / `6.86 us` / `11.56 us` |
| Submit CPU total (`500` submits) | `6.42 ms` (`2.42 ms` wall) | `6.10 ms` (`2.29 ms` wall) |
| Pipeline compile cold / warm | `8.57 ms` / `0.36 ms` | `3.58 ms` / `0.38 ms` |
| `10,000` draw calls (encode / wall / CPU) | `9.20 ms` / `9.45 ms` / `17.42 ms` | `9.32 ms` / `9.59 ms` / `19.58 ms` |
| Compute throughput (`garnet_perf_bench`) | `348.64 GB/s` (`1.20 ms`) | `356.48 GB/s` (`1.18 ms`) |
| Blit throughput (`garnet_perf_bench`) | `172.32 GB/s` (`4.87 ms`) | **`325.79 GB/s`** (`2.57 ms`, **`1.89x`**) |

### Compute Matrix, MPS, MetalFX & OpenGL Workloads (`0.3.0`)

| Suite / Workload | Result on Radeon RX 9060 XT (`0.3.0`) |
|---|---|
| `test-metal4-gemm --system` (`128x128_8`, `2048^3`) | `f16_f16` **`57.03 TFLOPS`**, `bf16_bf16` **`57.52 TFLOPS`**, `u8` **`110.09 TOPS`** (`100% exact=PASS`) |
| GFX12 Native FP8 WMMA (`VK_EXT_shader_float8`) | `garnet_fp8_gemm_e4m3_nn` & `e5m2_nn`: `128^3 max_abs_err = 0` (`PASS`) |
| `mps_bench` (`MPSMatrixMultiplication` FP32 `20x 2048^3`) | `49.04 ms` (**`7.01 TFLOPS`**, `max_err = 0.000000`, `PASS`) |
| `mps_bench` (`MPSMatrixMultiplication` FP16 `20x 2048^3`) | `35.24 ms` (**`9.75 TFLOPS`**, `max_err = 0.000060`, `PASS`) |
| `mps_bench` (`MPSCNNConvolution` FP32 `30x 128x128 64->64 3x3`) | `3.28 ms` (**`11.05 TFLOPS`**, `max_err = 0.000043`, `PASS`) |
| `test-metalfx-pathtracer` (FSR 3.1.6 `1280x720 -> 2560x1440`) | `PATHTRACER_FX_PASS` |
| Zink OpenGL 4.6 (`GarnetZinkGLDriver.bundle`) | Live EGL 1.5 + OpenGL 4.6 Core (`GLSL 4.60`), FBO exact readback `PASS`; Apple GL-on-Metal `11/11 PASS` |
| `GarnetCoreTests` | `870/870 PASS` |

## Explicit Untested / Release-Blocking Items

- **Navi 48 (`RX 9070` / `RX 9070 XT` / `GFX1201`) live hardware**: **`UNTESTED / RELEASE-BLOCKING`** (verified via Linux offline emulator and compiler suites only).
- **Physical HDCP / FairPlay sink encryption**: **`UNTESTED / RELEASE-BLOCKING`** (PSP 14.0.2 ASD + DTM/HDCP TAs loaded, no live FairPlay playback session verified).
- **Full SIP (`0x0000`) DMG install & cold-boot sign-off**: **`UNTESTED / RELEASE-BLOCKING`**.
- **WindowServer opt-in gate (`GARNET_AIR_ACO_WS=1`) 72-hour soak & expanded 3D corpus (depth/stencil, MSAA, MRT, indirect, dual-source blend)**: **`UNTESTED / RELEASE-BLOCKING`** (core pure-native GFX12 3D solid/triangle bit-exact RGBA parity, `gfx_1000draws`, and IOSurface import/export verified live on RX 9060 XT; full WindowServer opt-in soak and Metal 4/WMMA/FSR integration remain next).
