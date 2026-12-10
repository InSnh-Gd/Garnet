# Garnet

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/Garnet)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/Garnet?include_prereleases&label=Download)](https://github.com/InSnh-Gd/Garnet/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

[English](README.md) | 简体中文

Garnet 是面向 x86_64 OpenCore macOS 26 物理机的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡、显示、计算、音频与视频驱动栈。它不依赖 `WhateverGreen.kext` 或其他外部显示插件。推荐的 BootKC 模式直接从 `EFI/OC/Kexts/` 加载，在 Full SIP（`0x00000000`）和解锁 SIP 环境下都能运行；AuxKC（`SIP 0x0003`）作为兼容模式保留。

## 功能

* 基于 DCN 4.01 的显示输出，支持最高 4K@160Hz、10 位 SDR、DisplayPort 原生 HDR10、CoreDisplay HiDPI 缩放、双缓冲 128x128 硬件光标、系统设置与控制中心 DDC/CI 原生亮度滑块，以及 DP/HDMI 显示音频（`GarnetHDAU` + CoreAudio HAL）
* 基于 Mesa RADV Darwin 与 `libgarnetxlate.dylib` 的 Metal 2 / 3 / 4 运行时（`GarnetMetal.bundle`），支持 GFX12 WMMA（`FP16`、`BF16`、`INT8`、`UINT8`）、硬件光追（RT-MLAS、曲线几何、动态模糊）、Full-BAR 显存驻留和每会话 MES 12.1 用户态队列
* 原生 RADV Vulkan 1.4 ICD（`libvulkan_radeon.dylib`，Full-BAR 下默认 Direct IOSurface 呈现）、基于 Metal 的 OpenGL 4.1（`AppleMetalOpenGLRenderer`），以及按需启用的 Zink OpenGL 4.6（`src/garnet-gl`）与 OpenCL 3.0（`src/garnet-opencl`）
* 内置 AMD FidelityFX FSR 3.1.6 着色器的 MetalFX 超分、按需开启的 WMMA 机器学习帧生成（`GARNET_MLFG_ENABLE=1`）、Vulkan AFMF 隐式层（`GARNET_AFMF=1`）以及公开 v1 插件 SDK（`sdk/`）
* VCN 5.0 与 JPEG 5.0 硬件视频解码（H.264、8/10 位 HEVC、8/10/12 位 AV1、8/10 位 VP9、基线 JPEG）和编码（H.264、含 B 帧 HEVC、AV1），覆盖 AppleGVA、VideoToolbox 与系统级 `GarnetVideoDecoder.appex` 媒体扩展
* `Garnet.app` 图形安装器与 `garnetctl` 命令行工具（26 个子命令），覆盖硬件预检、OpenCore 配置、文件系统 SIP 切换、单应用配置与排除名单、Perfetto GPU 轨迹抓取、两次失败自动停泊看门狗以及 OpenCore 启动菜单恢复工具 `GarnetRecover.efi`

正常安装后无需手动添加任何 `garnet-*` 启动参数。每项默认开启的功能均保留对应的 `=0` 排障关闭开关，完整列表见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

## 支持的显卡

| 显卡型号 | PCI 设备 ID | 核心架构 | 状态 |
| --- | --- | --- | --- |
| Radeon RX 9060 XT（16 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已在实机验证（AuxKC 与 Full SIP BootKC） |
| Radeon RX 9060 XT（8 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已支持（自动通过预检） |
| Radeon RX 9070 XT（16 GB，rev `0xC0`） | `1002:7550` | Navi 48（`gfx1201`） | 已支持（自动通过预检） |
| Radeon RX 9070 GRE（12 GB，rev `0xC2`，192-bit / 48 MiB MALL） | `1002:7550` | Navi 48（`gfx1201`） | 已支持（自动通过预检） |
| Radeon RX 9060（8 GB，rev `0xC7`） | `1002:7590` | Navi 44（`gfx1200`） | 实验性支持，尚未实机验证 |
| Radeon RX 9070（16 GB，rev `0xC3`） | `1002:7550` | Navi 48（`gfx1201`） | 实验性支持，尚未实机验证 |
| Radeon AI PRO R9700 / R9700S（32 GB，rev `0xC0`/`0xC1`） | `1002:7551` | Navi 48（`gfx1201`） | 实验性支持，尚未实机验证 |
| Radeon AI PRO R9600D kicker（rev `0xC8`） | `1002:7551` | Navi 48 kicker | 预检拦截，不支持 |

发行版 DMG 同时包含 Navi 44 与 Navi 48 微码，启动时按硬件自动加载。未实机验证的 Navi 48 型号需在 `Garnet.app` 中勾选实验性 Navi 48 选项，或在 `garnetctl install` 中传入 `--experimental-navi48`。

## 已知限制

* RX 9060（`rev 0xC7`）、RX 9070（`rev 0xC3`）及非 kicker 版 Radeon AI PRO R9700 / R9700S（`1002:7551`）尚未实机验证；R9600D（`rev 0xC8`）会被预检拦截。
* DisplayPort 10 位/HDR10 与缩放 HiDPI 已在单台 RX 9060 XT 显示器上验证至 4K@160Hz。1 至 4 屏拓扑、DP+HDMI 热插拔、2:1 ODM、DP 1.4/2.1 MST 及故障回滚已通过 DML 2.1 + DCN 4.01 离线仿真，但物理多显示器、FreeSync VRR 实屏、DP MST 集线器、2:1 ODM 显示器与主 HDMI 10 位/HDR10 仍待多屏实机测试。HDMI 2.1 FRL 在 PHY 训练实现前保持关闭。
* `garnet-gfxoff=1`（GFXOFF）、`garnet-s3=1` 和 `garnet-runpm=1` 目前仍需手动开启。
* 不支持虚拟机、同机多张 RDNA 4 显卡以及 Apple Silicon 专属 Metal GPU 特性族（`Apple1` 至 `Apple10`）。

## 安装

> [!WARNING]
> 安装任何 macOS 系统更新前，请先使用 `garnet=0` 禁用 Garnet 或卸载驱动。系统更新会重建内核集合，在对应适配版本发布前可能导致无法启动。

1. 在 BIOS 中开启 Above 4G Decoding 与 Re-Size BAR Support，关闭 CSM；同时启用核显时将 Primary Display 设为 PCIe / PEG。
2. 从 [GitHub Releases](https://github.com/InSnh-Gd/Garnet/releases) 下载最新 DMG，将 `Garnet.app` 拖入 `/Applications`，并运行 `xattr -dr com.apple.quarantine /Applications/Garnet.app`。
3. 挂载 EFI 分区，打开 `Garnet.app` -> OpenCore Assistant，选择 BootKC（推荐）或 AuxKC 并配置 OpenCore。Full SIP（`0x00000000`）机器需先在 `Garnet.app` 中临时解锁文件系统保护（`0x0002`）并重启，再写入 `/Library/GPUBundles`。
4. 在 `Garnet.app` -> Install / Uninstall 中完成安装并重启，运行 `/Applications/Garnet.app/Contents/Resources/garnetctl verify` 确认健康状态（之后可按需锁回 Full SIP `0x00000000`）。

完整的安装步骤、核显共存说明、`garnetctl` 子命令表、恢复与卸载方式见 [docs/INSTALL.zh-CN.md](docs/INSTALL.zh-CN.md)。

## 开发与文档

* [从源码构建](BUILDING.md)（依赖准备、微码导入、Full SIP BootKC 与 AuxKC 构建、Linux 内核交叉编译及 DMG 打包）
* [贡献指南](CONTRIBUTING.md)（文档阅读顺序、设计原则、依赖分支策略与验证要求）
* [架构与运行时开关](docs/ARCHITECTURE.md)（驱动栈架构图、模块归属、`'GRNT'` ABI `2.1`、`garnet-*` 启动参数与 `GARNET_*` 环境变量）
* [工程决策记录](docs/decisions/README.md) 与 [不变量台账](docs/INVARIANTS.md)
* [更新日志与 RX 9060 XT 实测数据](CHANGES.md)
* [完整文档索引](docs/README.md)

## 相关项目与致谢

Garnet 基于以下开源项目构建：

* [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）
* [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）
* [Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT；Garnet 分支位于 [InSnh-Gd/mesa](https://github.com/InSnh-Gd/mesa)）
* [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later；Garnet 分支位于 [InSnh-Gd/metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan)）

完整署名见 [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md)。

## 许可证

Garnet 采用 [MIT 许可证](LICENSE)发布。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（锁定在 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnetxlate.dylib`，本仓库不包含 LGPL 源码。发行 DMG 随附完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明。发行构建按目标芯片打包 AMD GPU 微码并附带 `LICENSE.amdgpu`，源码仓库不包含二进制固件。

AMD、Apple、Khronos 与 Mesa 均未赞助或背书 Garnet。
