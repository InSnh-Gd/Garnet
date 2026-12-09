# Garnet

[![Platform: macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000?style=flat-square)](https://github.com/InSnh-Gd/Garnet)
[![Architecture: AMD RDNA 4 / GFX12](https://img.shields.io/badge/GPU-AMD%20RDNA%204%20(GFX12)-ED1C24?style=flat-square)](#支持的显卡)
[![Release: v0.2.5](https://img.shields.io/badge/release-v0.2.5-2563EB?style=flat-square)](CHANGES.md)
[![License: MIT](https://img.shields.io/badge/license-MIT-16A34A?style=flat-square)](LICENSE)

[English](README.md) | 简体中文

Garnet 是面向 x86_64 OpenCore macOS 26 的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡、显示、计算、音频与视频驱动栈。它不依赖 `WhateverGreen.kext` 或其他外部显示插件，支持 Full SIP（`0x00000000`）与关闭 SIP 下的 BootKC 加载，同时也暂时保留传统 AuxKC 安装模式。

## 亮点体验

| 体验维度 | macOS 26 实际可用能力 |
| --- | --- |
| 高刷桌面与原生 HDR10 | 4K@160Hz 桌面合成、DisplayPort 原生 30 位 HDR10、CoreDisplay HiDPI 缩放、系统设置与控制中心 DDC/CI 原生亮度滑块、硬件光标与 DP/HDMI 显示音频。 |
| 不改 `/Library/Extensions` 的 BootKC | 直接从 `EFI/OC/Kexts/` 注入，在 Full SIP（`0x00000000`）或关闭 SIP 下均可运行；自带自动启动看门狗与 OpenCore 菜单恢复工具 `GarnetRecover.efi`。 |
| 多 API 图形与计算加速 | Metal 2/3/4（含 GFX12 WMMA 与硬件光追）、原生 RADV Vulkan 1.4 ICD、OpenGL 4.1（及可选 Zink OpenGL 4.6、OpenCL 3.0）、每会话 MES 12.1 用户态队列、Full-BAR Shared 显存驻留（矩阵乘提速 `5.00x`）与 `0.69 ms` IOSurface 回读。 |
| 超分与帧生成 | 1,485 个 AMD FidelityFX FSR 3.1.6 着色器驱动 MetalFX、WMMA 机器学习帧生成、Vulkan AFMF 隐式层（`GARNET_AFMF=1`）以及公开 v1 插件 SDK。 |
| 硬件视频编解码 | VCN 5.0 与 JPEG 5.0 硬件加速，覆盖 H.264、10 位 HEVC（含 B 帧编码）、AV1 与 VP9；RX 9060 XT 实测可并发 8 路 4K10 HEVC 解码，每路接近 60 fps。 |
| 图形安装器与命令行工具 | `Garnet.app` 与 `garnetctl`（26 个子命令）覆盖硬件预检、OpenCore 自动配置、升级前后一键文件系统 SIP 切换、应用级配置与排除名单、着色器缓存清理与 Perfetto GPU 轨迹抓取。 |

## 目录

- [亮点体验](#亮点体验)
- [支持的显卡](#支持的显卡)
- [功能总览](#功能总览)
- [实机测量数据（RX 9060 XT 16 GB）](#实机测量数据rx-9060-xt-16-gb)
- [已知限制](#已知限制)
- [安装指南](#安装指南)
- [架构与运行时开关](#架构与运行时开关)
- [从源码构建](#从源码构建)
- [致谢与许可证](#致谢与许可证)

## 支持的显卡

| 显卡型号 | PCI 设备 ID | 核心架构 | 当前状态 |
| --- | --- | --- | --- |
| Radeon RX 9060 XT（16 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已在实机验证（AuxKC 与 Full SIP BootKC） |
| Radeon RX 9060 XT（8 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已支持（自动通过预检） |
| Radeon RX 9070 XT（16 GB，rev `0xC0`） | `1002:7550` | Navi 48（`gfx1201`） | 已支持（自动通过预检） |
| Radeon RX 9070 GRE（12 GB，rev `0xC2`，192-bit / 48 MiB MALL） | `1002:7550` | Navi 48（`gfx1201`） | 已支持（自动通过预检） |
| Radeon RX 9060（8 GB，rev `0xC7`） | `1002:7590` | Navi 44（`gfx1200`） | 实验性支持，尚未实机验证 |
| Radeon RX 9070（16 GB，rev `0xC3`） | `1002:7550` | Navi 48（`gfx1201`） | 实验性支持，尚未实机验证 |
| Radeon AI PRO R9700 / R9700S（32 GB，rev `0xC0`/`0xC1`） | `1002:7551` | Navi 48（`gfx1201`） | 实验性支持，尚未实机验证 |
| Radeon AI PRO R9600D kicker（rev `0xC8`） | `1002:7551` | Navi 48 kicker | 预检拦截，不支持 |

发行版 DMG 同时打包 Navi 44 与 Navi 48 两套微码，启动时按硬件自动选择。BootKC 模式从 `/Library/Application Support/Garnet/firmware/` 加载通过 SHA-256 校验的外置固件；AuxKC 模式将固件内嵌在 `Garnet.kext` 内。未实机验证的 Navi 48 型号（除 `0xC0`/`0xC2` 外的 `1002:7550`，或非 kicker 版 `1002:7551`）需在 `Garnet.app` 勾选 **Enable experimental Navi 48 support**，或在 `garnetctl install` 中传入 `--experimental-navi48`。

## 功能总览

正常安装后无需添加任何 `garnet-*` 启动参数；每项默认功能均保留对应的 `=0` 关闭开关用于排障。

### 图形与计算 API

| API / 模块 | 默认状态 | 功能说明 |
| --- | --- | --- |
| Metal 2 / 3 / 4（`GarnetMetal.bundle`） | 默认开启 | 基于 Mesa RADV Darwin 与进程内 Rust 着色器翻译器（`libgarnetxlate.dylib`），采用模块化 `core/` 与 `pm4/` 运行时，并以 `x86-64-v3`、ThinLTO、Apple Clang direct/ARC/unfair-lock 路径及 PGO 构建。应用默认启用 Metal 4（`GARNET_METAL4=0` 关闭）；`WindowServer` 保持 Metal 3。 |
| Metal 4 机器学习、张量与日志 | 默认开启 | 支持 `MTL4CommandQueue`/`Buffer`/`Allocator`、统一参数表、稀疏队列映射、`Int4`/`UInt4` `MTLTensor`、`MTL4MachineLearning*` MPSGraph 桥接、`MTLLogState`，以及 GFX12 WMMA（`FP16`、`BF16`、`INT8`、`UINT8`，另提供按需 `GARNET_MPS_WMMA=1`）。 |
| 硬件光线追踪 | 默认开启 | 支持多级加速结构（RT-MLAS）、`intersection_query`、`@air.intersect`、图元与实例动态模糊、曲线几何（`GARNET_RT_CURVES=0`）、IFT ABI v2 以及 GFX12 POPS 光栅顺序组（ROG）。 |
| Vulkan 1.4 ICD（`libvulkan_radeon.dylib`） | 默认安装 | Mesa RADV Darwin（ACO 编译器），支持 `VK_EXT_metal_surface`、`RLC_REFCLK` 校准时间戳，以及 Full-BAR 下默认开启的 Tier 2 `vram-shadow` 零拷贝呈现（`GARNET_WSI_ZERO_COPY=0` 回退 Metal blit）。非 `WindowServer` 进程默认启用 `VK_KHR_dynamic_rendering`（含 `local_read`）、`VK_EXT_host_image_copy`（Full-BAR）、`VK_EXT_descriptor_buffer`、`VK_EXT_shader_object` + `EDS3`、`VK_EXT_device_generated_commands`、`GARNET_SDMA_BLIT`、`MTLStorageModeMemoryless`、原生 `A8Unorm` 渲染目标与异步时间线回收显存清零。`VK_KHR_unified_image_layouts` 保持按需开启（`GARNET_UNIFIED_LAYOUT=1`）。 |
| Shared 显存驻留与高速回读 | Full-BAR 自动 | `GARNET_SHARED_VRAM=auto` 将非 `WindowServer` 进程中 `>= 1.5 MiB` 的 Shared 缓冲与堆放入 BAR0 显存（90% 预算上限，支持 GTT/VRAM 双向溢出；`=0` 强制走 GTT）。主机缓存 GTT（`RDNA4_OPT_HOST_CACHED`）大幅缩短 IOSurface GPU 到 CPU 回读延迟。 |
| OpenGL 4.1（基于 Metal） | 默认开启 | 暴露 `AppleMetalOpenGLRenderer`，补全管线反射与间接 stage-in SPI 选择子，支持 `GLCoreIR`/`GLESIR` 到 LLVM AIR 桥接与 LLVM AIRR `0.4.0` 合成器。 |
| OpenGL 4.6（Zink on Vulkan） | 按需开启 | `src/garnet-gl` 与 `garnetctl opengl` 为原生 macOS 应用（附 GLFW 3.4 EGL 辅助）及 Wine/CrossOver WGL 负载提供基于 Vulkan 的 OpenGL 4.6 路由。 |
| OpenCL 3.0 ICD | 按需开启 | 基于 Vulkan 1.4 的独立 OpenCL 3.0 ICD（`src/garnet-opencl`），已在 macOS 实机完成冒烟验证。 |

### 超分、帧生成与外部插件 SDK

- MetalFX（`src/garnet-fx`）内置 1,485 个 AMD FidelityFX FSR 3.1.6 计算着色器，支持 `MTLFXSpatialScaler`、`MTLFXTemporalScaler`、`MTLFXFrameInterpolator` 与 `MTL4FX` 时域降噪缩放器（`GARNET_METALFX_BACKEND=apple` 可切回苹果原版 MetalFX）。
- WMMA 机器学习帧生成内置在 `src/garnet-fx` 中，配合外部权重与 `GARNET_MLFG_ENABLE=1` 启用。
- Vulkan AFMF（`src/garnet-afmf`）默认构建并安装为 Vulkan 1.4 隐式光流帧生成层（`VK_LAYER_GARNET_afmf`），按应用通过 `GARNET_AFMF=1` 开启。
- 公开插件 SDK（`sdk/garnet_plugin_v1.h` 与 `sdk/garnet_framegen_v1.h`）提供稳定 v1 ABI 供外部 FSR 4 与帧生成插件接入，并附带 `dgf-mesh`、`ntbc`、`gi-nrc`、`fx-plugin-template` 四个独立示例工程（`examples/`）。

### 显示输出、HDR10、HiDPI、硬件光标与显示音频

- DCN 4.01（`src/dcn41`）使用 DML 2.1 时钟带宽规划器（`garnet-dalsmc` 默认提升至 `4`）、DSC 1.2a 10/12 位 RC 表，以及默认启用的 DAL DMCUB 固件交接（`garnet-dmcub-fw=0` 保留 VBIOS DMUB）。
- 10 位 SDR（`garnet-fb30`）与原生 HDR10（`garnet-hdradv`、`garnet-hdr10`）在显示器 EDID 声明 10 位色与 CTA-861 HDR10 能力时自动启用，采用单 Pass GPU `BGRA -> l10r` 与 Compute-PQ 扫描输出。DisplayPort HDR10 与缩放 HiDPI 已在实机验证至 4K@160Hz（`3008x1692@160Hz`）。
- `garnet-scaler` 发布 `kIOFBScalerInfoKey`（最多 512 组 HiDPI 缩放模式，Small-BAR 自动限额）。128x128 硬件光标采用 128 KiB 乒乓双缓冲、HiDPI 坐标与双线性缩放以及远端边缘指针钳位。
- `garnet-ddc-edm` 通过延迟绑定的 `GarnetDisplayParameterHandler` 发布 12 字节 `OSData` `"(model(EDM))"`，可直接在“系统设置”与控制中心通过 DDC/CI 调节外接显示器亮度。
- `garnet-dual-display`（冷启动副屏 DP/HDMI、动态 DET0/UCLK 交接与回滚、引脚过滤 HPD 与 DPCD `IRQ_HPD`、串行异步拆解）、`garnet-vrr`（FreeSync）与 `garnet-mst` 默认开启（均可用 `=0` 关闭）；模式需要时自动启用 2:1 ODM 合并（`garnet-odm=1` 强制、`=0` 关闭）。1 至 4 头拓扑切换、热插拔循环、ODM 降级、MST VCPI 压缩与副屏故障隔离已通过端到端 DML 2.1 + DCN 4.01 仿真验证；HDMI 2.1 FRL 在 PHY 训练实现前保持关闭拦截。
- `GarnetHDAU`（`1002:ab40`）与 `GarnetDisplayAudio.driver` 默认构建并安装（`garnet-audio=0` 或 `GARNET_DISPLAY_AUDIO=0` 关闭），支持 DP/HDMI PCM 播放（DisplayPort 48 kHz 双声道已实机验证）、接入 PCI PM 电源树，并通过 DDC/CI 桥接 CoreAudio 音量与静音，同时与 `garnet-ddc=0`/`garnet-i2c=0` 解耦。

### 硬件视频编解码（VCN 5.0 与 JPEG 5.0）

VCN 5.0 硬件解码支持 H.264（8 位）、HEVC（8/10 位）、AV1（8/10/12 位）、VP9（8/10 位）与基线 JPEG 5.0（`garnet-jpeg=0` 关闭）；硬件编码支持 H.264、HEVC（I/P/B 帧）与 AV1（含 EFC RGB 转换）。

- `GarnetVADriver.bundle` / AppleGVA（`garnet-gva` 默认开启）负责系统 H.264 与 HEVC 客户端（`VTDecoderXPCService`、QuickTime、Safari、动态壁纸等），经 `garnet_vt_engine.c` 默认直连 Direct Native VCN 5.0（`'GRNT'`）后端（`GARNET_VCN_NATIVE=0` 回退至 RADV Vulkan Video）。解码 DPB（17 槽，每路 4K10 约 403 MiB）与编码重建缓冲位于 `VRAM + NO_CPU_ACCESS`（显存不足时回退 GTT），并对短暂 `kIOReturnBusy` 执行有界退避重试，避免并发 4K10 耗尽全局 GTT。
- VideoToolbox SPI（`libgarnetvt.dylib`）与 `GarnetVideoDecoder.appex`（默认构建并完成 CA + App Sandbox 签名，经 `lsregister`/`pluginkit` 自动注册的系统级 AV1/VP9 媒体扩展）通过 RADV Vulkan Video 经由内核 VCN0/VCN1 调度器执行。

### 内核引擎、队列、电源、追踪与安全

- BootKC 通过 `LC_SYMTAB` 内核集合符号查找与运行时 vtable 代理，直接从 `EFI/OC/Kexts/` 加载延迟绑定的 `Garnet.kext` 与 `GarnetAccel.kext`，不改动 `/Library/Extensions` 或 `AuxiliaryKernelExtensions.kc`。它在 Full SIP（`0x00000000`，日常推荐）以及部分或完全关闭 SIP 的系统上都可直接运行。传统 AuxKC（`SIP 0x0003`）作为兼容模式暂时保留，提供 15 类 `IOAcceleratorFamily2` 布局指纹校验与事务式 `garnetctl rebuild-aux`。
- 每会话 MES 12.1 多队列 UMQ 为非 `WindowServer` 客户端默认开启（`garnet-mes-umq=0` 回退传统 KCQ），GFX 与 Compute 门铃按独立 4 KiB BAR2 页隔离，强制校验环与 EOP 缓冲的 `EXEC` PTE 权限，将 MES VMID `1..7` UTCL2 缺页精确隔离到故障会话（`MES_RESET_QUEUE`），并在 `SIGKILL` 强杀时干净排空队列。
- `'GRNT'` ABI `2.1`（59 个 selector）支持 2 MiB 大页、GFX12 `PTE.DCC`、NBIF 6.3.1 / HDP 7.0 CPU 完成路径无效化（`HdpInvTracker`）、默认开启全核 `IA32_PAT` PA6=WC（`garnet-pat-wc=0`）与 PCIe AtomicOps（`garnet-pcie-atomic=0`）、用户态 SDMA v7.0 传输环，以及支持跨会话导出/导入的内核 64 位时间线同步对象。
- `GarnetMetalOps` ABI `7` 提供 80 字节扩展传感器遥测与“活动监视器”每进程 GPU 时间记账。内核电源与恢复机制涵盖无抖动 SMU 轮询、跨 GPU/显示/`GarnetHDAU` 的幂等 S5 `systemWillShutdown()` 关机静默、带 SMUIO Golden TSC 时间戳的 `garnet_trace_ring`（供 `garnetctl trace` 导出 Perfetto 轨迹）、连续两次启动失败自动停泊的 NVRAM 看门狗、启动卡死自动重启（`garnet-boot-hang-reboot`），以及支持 macOS 安全模式（`-x`）自动绕过的独立 UEFI 恢复工具 `GarnetRecover.efi`。按需电源实验开关包括 `garnet-s3=1`（ACPI S3）、`garnet-gfxoff=1`（GFXOFF）、`garnet-runpm=1`（BAMACO/BACO）与 `garnet-subvp=1`。

### 管理应用与命令行工具（`Garnet.app` 与 `garnetctl`）

`Garnet.app` 包含六个标签页，覆盖 Install / Uninstall、OpenCore Assistant（含一键临时解锁文件系统 SIP `0x0002` 与锁回 Full SIP `0x00000000`）、Status & Denylist（单应用 Metal 排除、看门狗重置、脱敏诊断包导出）、Apps & Tuning（应用级性能配置与零 TCC 24 小时着色器缓存清理）、Vulkan & OpenGL 以及 MetalFX & Plugins（含 MediaExtension 系统设置注册引导）。

`garnetctl` 提供 26 个子命令，涵盖预检、OpenCore 配置与还原、SIP 切换、安装、健康校验、Perfetto 抓取、应用配置、缓存清理与诊断导出。

<details>
<summary>查看全部 26 个 <code>garnetctl</code> 子命令</summary>

| 分组 | 子命令列表 |
| --- | --- |
| 预检与 OpenCore | `preflight`、`validate-oc`、`configure-oc`、`restore-oc`、`dual-display`、`sip` |
| 安装、健康检查与恢复 | `install`、`rebuild-aux`、`uninstall`、`status`、`verify`、`watchdog` |
| 运行时、API 与性能分析 | `vt-run`、`app-profile`、`launch`、`denylist`、`vulkan`、`opengl`、`cache`、`plugin`、`fx`、`trace` |
| 组件导出与诊断 | `export-pcibarcompat`、`export-recovery-tool`、`export-anchor-injector`、`export-diag` |

</details>

## 实机测量数据（RX 9060 XT 16 GB）

以下数据在单张 Radeon RX 9060 XT 16 GB（`1002:7590`，Navi 44）、macOS 26.x、Full-BAR 与 `v0.2.5` PGO 发行包环境下实机采集，仅作单卡参考；其他 RDNA 4 型号会随计算单元规模、显存带宽与频率目标变化。

| 测试项 | 实测结果 | 验证方式 |
| --- | --- | --- |
| 160 Hz 桌面 UI 与 30 位 HDR10（`3008x1692@160Hz`，15 秒） | `159.9 FPS`（`2,559` 帧，`p50 = 6.25 ms`，`p99 = 6.77 ms`） | RX 9060 XT 实机 |
| Metal PGO 微基准（`submit` / `compute` / `blit` / `cb300` / `draw`） | `submit_p50 = 3.78-3.98 us`，`compute = 501.6-503.6 GB/s`，`blit = 323.9-327.6 GB/s`，`cb300 = 4.10-4.46 us/CB`，`draw_encode = 10.82 ms` | RX 9060 XT 实机 |
| SMU / PMFW 1 ms 遥测轮询（`2,000` 次采样） | `max = 1.351 ms` | RX 9060 XT 实机 |
| MES 12.1 UMQ 待机与 `SIGKILL` 恢复 | 待机回落至 `31 MHz / 2% / 26-27 W` | RX 9060 XT 实机 |
| VCN 5.0 4K10 HEVC 硬件解码（VRAM DPB，每路 240 帧） | `N=1`：`383.7 fps`，`N=2`：`214.2 / 212.2 fps`，`N=8`：`58.2-60.1 fps/路`（210 秒连续动态壁纸播放） | RX 9060 XT 实机 |
| VCN 5.0 1080p 硬件编码（VRAM recon，30 帧） | H.264 `70.1 fps`，HEVC `312.4 fps` | RX 9060 XT 实机 |
| `GARNET_SHARED_VRAM=auto` 矩阵乘（`20x 2048^3`） | 提速 `5.00x`（`47.25 ms` / `7.27 TFLOP/s` 对比关闭时 `236.07 ms`） | RX 9060 XT 实机（Full SIP BootKC） |
| 主机缓存 IOSurface GPU 到 CPU 回读（`1910x1048 BGRA`，7,820 KiB） | 从 `160-260 ms` 降至中位数 `0.69 ms` | RX 9060 XT 实机（Full SIP BootKC） |
| Metal 4 WMMA GEMM（`test-metal4-gemm`） | BF16 `58.06 TFLOPS`，FP16 `57.20 TFLOPS`，INT8 `106.61 TOPS`，UINT8 `105.22 TOPS` | RX 9060 XT 实机 |
| 计算管线 BVH 光追微基准（`uint[32]` 栈，24 CB x 524K 光线） | `1,205.1 MRays/s`（`10.44 ms`） | RX 9060 XT 实机 |
| Private 显存异步回收清零（`500 x 1 MiB`） | 提速 `13.86x`（`0.388 ms/CB` 降至 `0.028 ms/CB`） | RX 9060 XT 实机 |

## 已知限制

RX 9060（`1002:7590 rev 0xC7`）、RX 9070（`1002:7550 rev 0xC3`）与非 kicker 版 Radeon AI PRO R9700 / R9700S（`1002:7551`）尚未完成实机测试；Radeon AI PRO R9600D（`1002:7551 rev 0xC8`）会被预检拦截。

DisplayPort 原生 10 位/HDR10 与缩放 HiDPI 已在单台 RX 9060 XT 显示器上实机验证至 4K@160Hz。1 至 4 屏拓扑、DP+HDMI 热插拔、2:1 ODM、DP 1.4/2.1 MST 与副屏故障回滚已通过 DML 2.1 + DCN 4.01 端到端仿真测试（`230/230`），但物理多显示器、FreeSync VRR 实屏、DP MST 集线器、2:1 ODM 显示器与主 HDMI 10 位/HDR10 仍待多屏物理环境验证。HDMI 2.1 FRL 在 PHY 训练实现前保持关闭。

默认开启 `garnet-gfxoff` 安排在 `v0.2.5` 之后（当前仍需手动传 `garnet-gfxoff=1`）。Apple Silicon 专属 Metal GPU 特性族（`Apple1` 至 `Apple10`）不在支持范围内。

## 安装指南

> [!IMPORTANT]
> 仅支持运行 macOS 26.x 的 x86_64 物理机。虚拟机、Apple Silicon、同机多张 RDNA 4 显卡及 kicker 版 `1002:7551 rev 0xC8`（R9600D）会被预检拦截。配置 OpenCore 前请先挂载 EFI 分区。

> [!NOTE]
> 单张 RDNA 4 独显搭配无头 Intel 或 AMD 核显：预检允许单张 RDNA 4 独显与一张核显共存。请在 BIOS 中将 **Primary Display / Initial Display Output** 设为 **PCIe / PEG**，让 RDNA 4 接管显示输出。Intel 平台需在 OpenCore 开启 `Kernel -> Quirks -> DisableIoMapper = true`（或传 `dart=0`）以防 VT-d DMA 异常；`iMac19,1`、`iMac20,1` 或 `iMac20,2` 机型需保留 `WhateverGreen.kext` 与 `agdpmod=pikera`（BootKC 下与 `WhateverGreen.kext` 共存尚未实机验证；Ryzen 无驱动核显在 `MacPro7,1` 下可直接使用）。若保留 Intel 核显供 Quick Sync 使用，请加 `garnet-gva=0`（如需 Quick Sync 同时接管 VideoToolbox H.264/HEVC，再加 `garnet-vt=0`）。

> [!WARNING]
> 安装任何 macOS 系统更新（包括小版本更新）之前，请先用 `garnet=0` 禁用 Garnet 或卸载驱动。系统更新会重建内核集合，在对应适配版本发布前可能导致无法启动。

### 安装模式对比

| 模式 | SIP 要求 | 文件位置 | 说明 |
| --- | --- | --- | --- |
| **BootKC（推荐）** | **Full SIP（`0x00000000`）或部分/完全关闭 SIP（如 `0x0002`、`0x0003`）均可运行**；仅在写入或删除 `/Library/GPUBundles` 时需要临时解锁文件系统保护（`0x0002` 或 `0x0003`）。 | 延迟绑定的 `Garnet.kext` 与 `GarnetAccel.kext` 放在 `EFI/OC/Kexts/`，用户态扩展包在 `/Library/GPUBundles`，SHA-256 校验固件在 `/Library/Application Support/Garnet/firmware/`。 | 日常首选方式，不改动 `/Library/Extensions` 与 AuxKC。需在 `EFI/OC/Kexts/` 配合 `AMFIAnchor` 与 `Lilu.kext`。 |
| **AuxKC（暂时保留的兼容模式）** | `0x0003`（SSV 保持密封） | `Garnet.kext` 与 `GarnetAccel.kext` 安装在 `/Library/Extensions` 与辅助内核集合，用户态扩展包在 `/Library/GPUBundles`。 | 传统兼容回退方式（支持 `garnetctl rebuild-aux`），可选 `AMFIAnchor` 或无 `Lilu.kext` 的 `amfi=0x80`。为兼容旧脚本，`garnetctl` 省略 `--mode` 时仍默认 `auxkc`。 |

### 1. 准备 BIOS 与 Garnet.app

1. 在主板 BIOS 中开启 **Above 4G Decoding** 与 **Re-Size BAR Support**，关闭 **CSM**；开启核显时将 **Primary Display** 设为 **PCIe / PEG**。
2. 从 Releases 下载 `Garnet-<version>-RDNA4-macOS26.dmg`，把 `Garnet.app` 拖入 `/Applications`。
3. 清除系统隔离属性（或右键选择 **打开**）并启动 `Garnet.app`：

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### 2. 配置 OpenCore

1. 挂载 EFI 分区。
2. 在 **Garnet.app -> OpenCore Assistant** 中按主界面建议选择 BAR 模式（`Full-BAR (8/16/32 GiB)` 或 `256 MiB Small-BAR`），在 **Install Mode** 中选择 **BootKC**（或兼容模式 **AuxKC**），并核对 **AMFI Mode**（BootKC 使用 `AMFIAnchor` + `EFI/OC/Kexts/Lilu.kext`；AuxKC 检测到 `Lilu.kext` 与 CA 签名包时自动选用 `AMFIAnchor`，否则回退 `amfi=0x80`）。
3. 点击 **Configure OpenCore...** 并选择挂载的 `EFI` 目录或 `EFI/OC/config.plist`。程序会保存时间戳备份与原始基线 `config.plist.garnet-pre-garnet`，复制所需驱动和 `GarnetRecover.efi`，并校验配置。

   ```sh
   # BootKC（推荐；开启 Full SIP 0x00000000 或关闭 SIP 均可用）
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode bootkc \
     --config /Volumes/EFI/EFI/OC/config.plist

   # AuxKC（兼容模式）
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode auxkc \
     --config /Volumes/EFI/EFI/OC/config.plist
   ```

4. 若预检提示 `SIP SETUP NEEDED`，先以关闭文件系统保护的配置（`0x0002` 或 `0x0003`）重启一次，以便安装器写入 `/Library/GPUBundles`。

### 3. 安装并重启

在 Full SIP（`0x00000000`）下，macOS 会通过 `SF_RESTRICTED` 阻止即使 `root` 也无法修改 `/Library/GPUBundles`。在 Full SIP 系统上安装、升级或卸载前，可在 `Garnet.app` 点击 **Temporarily Unlock Filesystem Protection (0x0002)**（或执行 `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist`）并重启；操作完成后，点击 **Re-lock Full SIP (0x00000000) in OpenCore**（或执行 `garnetctl sip lock`）重启锁回 Full SIP，如果本身不需要开 Full SIP 也可以保持解锁状态直接使用 BootKC。

如果从 `v0.2.0` 的 AuxKC 安装迁移至 BootKC，请先在 `SIP 0x0003` 下卸载旧的 `/Library/Extensions/Garnet*.kext`（`sudo /Applications/Garnet.app/Contents/Resources/garnetctl uninstall`），再安装 BootKC，最后按需锁回 `0x00000000`。

1. 打开 **Garnet.app -> Install / Uninstall**，选择 **BootKC**（或 **AuxKC**），等待 `READY` 后点击 **Install / Upgrade Driver...**。RADV Vulkan ICD 默认勾选。未实机验证的 Navi 48 型号需先勾选 **Enable experimental Navi 48 support**。

   ```sh
   # BootKC（推荐；跳过 Vulkan ICD 可加 --without-vulkan，未验证型号加 --experimental-navi48）
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc

   # AuxKC（兼容模式）
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode auxkc
   ```

2. 重启进入 macOS，检查驱动状态：

   ```sh
   /Applications/Garnet.app/Contents/Resources/garnetctl verify
   ```

3. 需要系统级 AV1 与 VP9 硬解时，打开一次 `/Applications/Garnet.app`，再到 **系统设置 -> 通用 -> 登录项与扩展 -> 媒体扩展** 中勾选 Garnet。

### 排障、卸载与恢复

| 场景 | 图形界面或命令行操作 |
| --- | --- |
| 将单个应用排除出 Metal 加速 | 将 `.app` 拖入 **Garnet.app -> Status & Denylist**，或执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`。 |
| 导出脱敏诊断包 | 在 **Status & Denylist** 点击导出，或执行 `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`。 |
| 重建 AuxKC（兼容模式） | 执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux`（加 `--dry-run` 预览），支持失败自动回滚。 |
| 重置自动启动看门狗 | 连续两次未能进入桌面时，第三次开机会自动停泊 Garnet 以便安全进入桌面（稳定进入桌面 15 秒后计数清零；跨重启需要硬件 UEFI NVRAM）。在 **Status & Denylist** 重置，或执行 `sudo garnetctl watchdog reset` 后重启。 |
| 通过 OpenCore 启动菜单恢复 | 选择 **Garnet: Safe Boot & Recovery**（`GarnetRecover.efi`）：`[1] Safe Boot Once` 仅通过 NVRAM 临时禁用本次启动，不改 EFI 文件；`[2] Safe Boot & Uninstall Garnet` 备份当前配置为 `config.plist.garnet-before-recover`，还原 `config.plist.garnet-pre-garnet`，并在下次进入桌面时自动卸载（日志在 `/Library/Logs/Garnet/recovery-complete.txt`）。macOS 安全模式（`-x`）也会自动绕过 Garnet。 |
| 手动卸载 | 确保文件系统 SIP 已解锁（`0x0002` 或 `0x0003`）以便删除 `/Library/GPUBundles`，点击 **Install / Uninstall -> Uninstall Garnet...**（或 `sudo garnetctl uninstall`），再挂载 EFI 分区并点击 **OpenCore Assistant -> Restore OpenCore...**（或 `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`，缺少基线备份时加 `--strip-only`）。`restore-oc` 不会删除 `Lilu.kext` 或 `AMFIAnchor.kext`。 |

## 架构与运行时开关

```text
  Metal / OpenGL / Vulkan / OpenCL / VideoToolbox / CoreAudio 应用
         │                         │                          │
         ▼                         ▼                          ▼
  /Library/GPUBundles/        libvulkan_radeon.dylib    GarnetDisplayAudio.driver
  GarnetMetal.bundle          （Mesa RADV Darwin +      （/Library/Audio/Plug-Ins/HAL）
  （libgarnetxlate.dylib，     VK_EXT_metal_surface，         │
   libgarnetvt.dylib，         可选 AFMF / Zink / OpenCL）    │
   GarnetVADriver.bundle）         ▲                          │ GarnetHDAUUserClient
         │                         │ IOConnectCallMethod      │
         ▼                         │ （'GRNT' ABI 2.1）       │
  GarnetAccel.kext（BootKC 位于 EFI/OC/Kexts/，或 AuxKC 位于 /Library/Extensions）
         │  GarnetAccelerator 直接挂载在 IOPCIDevice 上
         ▼
  Garnet.kext（BootKC + /Library/Application Support/Garnet/firmware/，或 AuxKC）
         ▲
         │  早期 64 位 Full-BAR（8/16/32 GiB）枚举（仅 Full-BAR 模式）
  GarnetPCIBarCompat.kext（OpenCore EFI/OC/Kexts/）
```

`Garnet.kext` 负责 PCIe BAR 初始化、片上 IP 发现、外置 SHA-256 或内嵌微码加载、VMID、2 MiB 大页、稀疏页表、NBIF 6.3.1 / HDP 7.0 一致性刷新、GFX12 DCC、MES 12.1 用户态队列、异步计算与 SDMA 环、64 位时间线同步对象、VCN 5.0 队列、`RLC_REFCLK` 时间戳、SMUIO Golden TSC `garnet_trace_ring`、`GarnetHDAU` HD 音频 DMA（`1002:ab40`），以及带 DDC/CI EDM 亮度和双缓冲硬件光标的 DCN 4.01 模式设置。`GarnetAccel.kext` 在 BootKC（`LC_SYMTAB` 动态延迟绑定）和 AuxKC（15 类 `IOAcceleratorFamily2` 布局指纹）两种模式下均直接挂载在 `IOPCIDevice` 上。

代码涵盖的芯片目标包括 Navi 44（`1002:7590`，`gfx1200`、`GC 12.0.0`、`MP0 14.0.2`、`SDMA 7.0.0`）与 Navi 48（`1002:7550` 及非 kicker 版 `1002:7551`，`gfx1201`、`GC 12.0.1`、`MP0 14.0.3`、`SDMA 7.0.1`；kicker 版 `1002:7551 rev 0xC8` 被拦截）。

<details>
<summary>启动参数与用户态环境变量速查表</summary>

| 分类 | 参数与环境变量 |
| --- | --- |
| 应急与功能关闭开关（`=0`） | `garnet=0`（`Garnet.kext`）、`garnet-aux=0`（`GarnetAccel.kext`）、`garnet-rebar-compat=0`（Full-BAR 辅助）、`garnet-watchdog=0`（看门狗）、`garnet-apps=0`（仅 `WindowServer` 启用 Metal）、`garnet-mes-umq=0`（MES 12.1 用户态队列，回退 KCQ）、`garnet-pat-wc=0`（`IA32_PAT` PA6=WC）、`garnet-pcie-atomic=0`（PCIe AtomicOps）、`garnet-vcn=0`（VCN 5.0）、`garnet-vt=0`（VideoToolbox 路由）、`garnet-jpeg=0`（JPEG 5.0 硬件解码）、`garnet-gva=0`（AppleGVA `GarnetVADriver.bundle`）、`garnet-dmcub-fw=0`（DAL DMCUB 固件，保留 VBIOS DMUB）、`garnet-dual-display=0`（自动 DP+HDMI 双屏）、`garnet-dmubcmd=0`（DMUB 命令提交）、`garnet-vrr=0`（VRR/FreeSync）、`garnet-mst=0`（DP MST）、`garnet-fb30=0`（强制 8 位 SDR）、`garnet-hdradv=0` / `garnet-hdr10=0`（关闭 HDR10）、`garnet-scaler=0`（CoreDisplay HiDPI 缩放）、`garnet-audio=0`（DP/HDMI 音频）、`garnet-ddc=0` / `garnet-i2c=0`（仅关 DDC/CI，保留 PCM 音频）、`garnet-ddc-edm=0`（“系统设置”亮度能力标记）、`garnet-disp=0`（BootKC 应急显示总关） |
| 按需实验与覆盖启动参数 | `garnet-apps-allowlist=1`（严格应用白名单）、`garnet-odm=1` / `=0`（2:1 ODM 合并，按需自动启用）、`garnet-hdmi-frl=1`（HDMI 2.1 FRL，当前默认拦截）、`garnet-s3=1`（ACPI S3 睡眠）、`garnet-gfxoff=1`（GFXOFF 空闲门控）、`garnet-subvp=1` / `garnet-subvp-stage=4`（SubVP，已弃用 / 按需）、`garnet-runpm=1`（BAMACO/BACO 运行时电源管理）、`garnet-boot-hang-reboot=1` / `garnet-boot-timeout=<sec>`（启动卡死自动重启） |
| 用户态环境变量 | `GARNET_SHARED_VRAM=auto`（Full-BAR 默认；`=0` 强制 GTT，`=1` 强制 BAR0 显存）、`GARNET_WSI_PRESENT_MODE=vram-shadow`（可用 `iosurface` 或 `metal` 覆盖）、`GARNET_WSI_ZERO_COPY=0`（回退 Metal blit）、`GARNET_METAL4=0`（关闭 Metal 4）、`GARNET_DYNAMIC_RENDERING=0`、`GARNET_HIC=0` / `GARNET_NO_HIC=1`、`GARNET_DESC_BUFFER=0`、`GARNET_SHADER_OBJECT=0`、`GARNET_SDMA_BLIT=0`、`GARNET_RT_CURVES=0`、`GARNET_NO_DGC=1`、`GARNET_UNIFIED_LAYOUT=1`（按需）、`GARNET_NATIVE_PM4=1`（按需）、`GARNET_VCN_NATIVE=0`（关闭 AppleGVA / `garnet_vt_engine.c` 的 Direct Native VCN 5.0 直连并回退 RADV Vulkan Video）、`GARNET_METALFX_BACKEND=apple`（切回苹果原版 MetalFX）、`GARNET_MLFG_ENABLE=1`（WMMA MLFG）、`GARNET_DISPLAY_AUDIO=0`（禁用 HAL 音频插件）、`GARNET_AFMF=1`（开启 Vulkan AFMF 层）、`GARNET_GL_ZINK=1`（Zink OpenGL 4.6） |

</details>

更多文档：[BUILDING.md](BUILDING.md)、[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)、[docs/INVARIANTS.md](docs/INVARIANTS.md)、[docs/README.md](docs/README.md)、[GLOSSARY.md](GLOSSARY.md)、[CHANGES.md](CHANGES.md)、[tools/rdna4/README.md](tools/rdna4/README.md)、[ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md)。

## 从源码构建

本仓库不保存二进制固件与上游分支源码，编译前需准备以下依赖：

| 依赖项 | 来源 / 版本 | 用途 |
| --- | --- | --- |
| `MacKernelSDK` | Acidanthera `05094e5e88cec7caedbfb35e8449ed0db94bf95b` | 编译 `Garnet.kext` 与 `GarnetAccel.kext` 时通过 `MKSDK` 指定 |
| `linux-firmware` | 上游 Linux 固件仓库 | 提供 Navi 44 与 Navi 48 微码，复制至 `src/garnet/firmware/` |
| [Mesa RADV Darwin](https://github.com/InSnh-Gd/mesa) | [deps/deps.lock](deps/deps.lock) 锁定提交 | `build-radv.sh`（需要 `glslangValidator` >= 12.2、`meson`、`ninja`） |
| [metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan) | [deps/deps.lock](deps/deps.lock) 锁定提交 | `build-xlate.sh`（需要 Rust >= 1.87） |
| Khronos `Vulkan-Loader` 与 `GLFW` | [deps/deps.lock](deps/deps.lock) 锁定提交 | 原生 Vulkan 加载器（`build-vulkan-loader.sh`）与 Zink OpenGL 辅助库（`build-zink-gl.sh`） |
| 目标 macOS 26.x 内核集合 | `BootKernelExtensions.kc` / `SystemKernelExtensions.kc` | 供 `tools/ioaccel-layout/` 生成布局头文件（`GARNET_KC_WORK` / `GARNET_LAYOUT_OUT`） |

使用 [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh) 拉取锁定依赖，再将 `GARNET_MESA_SRC` 与 `GARNET_M2V_SRC` 指向对应目录。完整说明见 [BUILDING.md](BUILDING.md) 与 [tools/rdna4/README.md](tools/rdna4/README.md)。

快速编译内核驱动（支持 macOS 本机编译，或在 Linux 上使用 `clang` 与 cctools `ld64` 交叉编译）：

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi44 MKSDK=/path/to/MacKernelSDK all
```

在 macOS 上构建包含 Navi 44 与 Navi 48 的完整安装包与 `.dmg`：

```sh
CHIPS="navi48 navi44" bash tools/fetch-firmware.sh /path/to/linux-firmware
RDNA4_RELEASE=1 CHIPS="navi48 navi44" tools/rdna4/build-all.sh OUT_DIR
tools/rdna4/build-release-dmg.sh OUT_DIR/payload OUT_DIR/dmg
```

如需构建 `AMFIAnchor` 信任锚签名包（免 `amfi=0x80`），先在仓库外运行 `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` 创建本地签名 CA，再向 `build-all.sh` 传入 `GARNET_SIGN_CA_DIR=~/garnet-signing-ca`（以及可选的 `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`，需要 `rcodesign`）。

<details>
<summary>仓库目录结构</summary>

| 路径 | 说明 |
| --- | --- |
| `src/garnet` | 主显卡、显示与 HD 音频内核驱动（`Garnet.kext`） |
| `src/garnet-accel` | macOS `IOAcceleratorFamily2` 对接驱动（`GarnetAccel.kext`） |
| `src/garnet-pci-compat` | OpenCore 早期 Full-BAR 辅助扩展（`GarnetPCIBarCompat.kext`） |
| `src/garnet-recover-efi` | 独立 UEFI OpenCore 启动菜单恢复工具（`GarnetRecover.efi`） |
| `src/garnet-metal` | `GarnetMetal.bundle`（模块化 `core/` 与 `pm4/` 运行时、RADV 后端、Metal 2/3/4、光追与 OpenGL 桥接） |
| `src/garnet-display-audio` | DP/HDMI 显示音频 CoreAudio HAL 插件（`GarnetDisplayAudio.driver`） |
| `src/garnet-gl` | 可选 Zink OpenGL 4.6 运行时、GLFW 3.4 EGL 辅助与 Wine WGL 支持 |
| `src/garnet-vt` | 进程内 VideoToolbox 与 VCN 5.0 / JPEG 5.0 编解码引擎（`libgarnetvt.dylib`） |
| `src/garnet-media-ext` | 系统级 CA 签名 AV1/VP9 媒体解码扩展（`GarnetVideoDecoder.appex`） |
| `src/garnet-va-gva` | AppleGVA H.264/HEVC 桥接包（`GarnetVADriver.bundle`） |
| `src/garnet-fx` | MetalFX 超分与帧生成桥接（FSR 3.1.6、WMMA MLFG 与外部 v1 插件接口） |
| `src/garnet-afmf` | Vulkan 1.4 光流帧生成隐式层（`VK_LAYER_GARNET_afmf`） |
| `src/garnet-opencl` | 基于 Vulkan 1.4 的独立 OpenCL 3.0 ICD 运行时 |
| `src/garnet-tet-cages` | 四面体笼插值库与 Metal 着色器 |
| `src/garnet-app` | `Garnet.app` 图形安装器、`garnetctl` 命令行（26 个子命令）与单元测试 |
| `src/dcn41` | DCN 4.01 显示寄存器定义与写入白名单 |
| `sdk/` | 面向外部 MetalFX 与 AFMF 插件的公开 ABI 头文件（`v1`） |
| `examples/` | 独立 Vulkan 1.4、Metal 3/4 与 FX 插件示例（`dgf-mesh`、`ntbc`、`gi-nrc`、`fx-plugin-template`） |
| `deps/deps.lock` | Mesa RADV Darwin、`metal2vulkan`、Vulkan-Loader 与 GLFW 锁定提交 |
| `tools/` | 载荷构建、DMG 打包、布局校验、固件抓取与测试脚本 |
| `docs/` | [文档索引](docs/README.md)、架构图、不变量台账与 ADR |

</details>

## 致谢与许可证

Garnet 采用 [MIT 许可证](LICENSE)发布。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（锁定在 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnetxlate.dylib`，本仓库不包含 LGPL 源码。发行 DMG 随附完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明。发行构建按目标芯片打包 AMD GPU 微码并附带 `LICENSE.amdgpu`，源码仓库不包含二进制固件。

本项目基于以下开源项目完成：[mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）、[AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT）以及 [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later）。完整署名与第三方许可全文见 [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) 与 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt)。AMD、Apple、Khronos 与 Mesa 均未赞助或背书 Garnet。
