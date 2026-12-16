# Garnet

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/Garnet)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/Garnet?include_prereleases&label=Download)](https://github.com/InSnh-Gd/Garnet/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

[English](README.md) | 简体中文

Garnet 是面向 x86_64 OpenCore macOS 26 的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡驱动栈，覆盖图形、显示、计算、音频与视频加速。它不依赖 `WhateverGreen.kext` 或外部显示插件，支持在 Full SIP（`0x00000000`）或解锁 SIP 下通过 BootKC 加载，并保留 AuxKC（`SIP 0x0003`）作为兼容模式。

## 功能

| 模块 | 核心能力 |
| --- | --- |
| 图形与计算 | Metal 2、3、4 硬件加速（含硬件光追与 WMMA）；原生 Vulkan 1.4；基于 Metal 的 OpenGL 4.1（可选 Zink OpenGL 4.6 与 OpenCL 3.0）；基于 FSR 3.1.6 的 MetalFX 超分与可选帧生成（AFMF、WMMA）；每会话用户态队列与 Full-BAR 显存驻留。 |
| 显示与音频 | 最高 4K@160Hz 的 DisplayPort/HDMI 输出、10 位 SDR 与 DisplayPort 原生 HDR10、HiDPI 缩放、硬件光标、系统设置与控制中心原生 DDC/CI 亮度调节，以及 DisplayPort/HDMI 显示音频。 |
| 硬件视频 | VCN 5.0 与 JPEG 5.0 硬件解码（H.264、10 位 HEVC、AV1、VP9、JPEG）及硬件编码（H.264、含 B 帧 HEVC、AV1），覆盖 AppleGVA、VideoToolbox 与系统媒体扩展。 |
| 内核、安装与恢复 | 从 OpenCore EFI 加载的 Full SIP BootKC（不改 `/Library/Extensions`）、AuxKC 兼容模式、`Garnet.app` 图形安装器与 `garnetctl` 命令行、单应用 Metal 排除与配置、两次失败自动停泊看门狗，以及 OpenCore 菜单恢复工具。 |

## 支持的显卡

| 显卡型号 | PCI 设备 ID | 核心 | 状态 |
| --- | --- | --- | --- |
| Radeon RX 9060 XT（16 GB） | `1002:7590` | Navi 44 | 已实机验证（BootKC 与 AuxKC） |
| Radeon RX 9060 XT（8 GB） | `1002:7590` | Navi 44 | 已支持 |
| Radeon RX 9070 XT（16 GB，rev `0xC0`） | `1002:7550` | Navi 48 | 已支持 |
| Radeon RX 9070 GRE（12 GB，rev `0xC2`） | `1002:7550` | Navi 48 | 已支持 |
| Radeon RX 9060（8 GB，rev `0xC7`） | `1002:7590` | Navi 44 | 实验性（未实机验证） |
| Radeon RX 9070（16 GB，rev `0xC3`） | `1002:7550` | Navi 48 | 实验性（未实机验证） |
| Radeon AI PRO R9700 / R9700S（32 GB，rev `0xC0`/`0xC1`） | `1002:7551` | Navi 48 | 实验性（未实机验证） |
| Radeon AI PRO R9600D kicker（rev `0xC8`） | `1002:7551` | Navi 48 kicker | 不支持 |

发行版 DMG 同时包含 Navi 44 与 Navi 48 微码，启动时按硬件自动选择。未实机验证的 Navi 48 型号需在 `Garnet.app` 中勾选实验性 Navi 48 支持，或在 `garnetctl install` 中传入 `--experimental-navi48`。

## 实机测量数据（RX 9060 XT 16 GB）

以下数据在单张 Radeon RX 9060 XT 16 GB、macOS 26.x、Full-BAR 开启与 `v0.2.5` 发行版环境下测得（完整微基准见 [CHANGES.md](CHANGES.md)）。其他 RDNA 4 型号会随计算单元规模、显存带宽与频率目标变化。

| 测试项 | 实测结果 |
| --- | --- |
| 4K@160Hz HDR10 桌面（`3008x1692@160Hz`，15 秒） | `159.9 FPS`（`p50 = 6.25 ms`，`p99 = 6.77 ms`） |
| Metal 4 WMMA 矩阵乘 | BF16 `58.06 TFLOPS`，FP16 `57.20 TFLOPS`，INT8 `106.61 TOPS`，UINT8 `105.22 TOPS` |
| VCN 5.0 4K10 HEVC 硬解 | 单路 `383.7 fps`，2 路各 `212-214 fps`，8 路并发各 `58-60 fps` |
| VCN 5.0 1080p 硬编 | H.264 `70.1 fps`，HEVC `312.4 fps` |
| Full-BAR 共享显存矩阵乘（`20x 2048^3`） | 比 GTT 快 `5.00x`（`47.25 ms` 对比 `236.07 ms`） |
| MES 用户态队列待机功耗 | 回落至 `31 MHz`、`2%` 占用、`26-27 W` |

## 已知限制

* RX 9060（`rev 0xC7`）、RX 9070（`rev 0xC3`）及 Radeon AI PRO R9700 / R9700S（`1002:7551`）尚未实机验证；R9600D（`rev 0xC8`）已被拦截。
* 单屏 DisplayPort HDR10 与 HiDPI 已在 RX 9060 XT 上验证至 4K@160Hz。物理多屏、FreeSync VRR、DP MST 集线器、2:1 ODM 显示器及 HDMI 10 位/HDR10 仍待多屏实机测试；HDMI 2.1 FRL 暂未开放。
* GFXOFF（`garnet-gfxoff=1`）、ACPI S3（`garnet-s3=1`）与运行时电源管理（`garnet-runpm=1`）目前默认关闭，需手动开启。
* 不支持虚拟机、同机多张 RDNA 4 显卡以及 Apple Silicon GPU 特性族。

## 安装

> [!WARNING]
> 安装任何 macOS 系统更新前，请先使用 `garnet=0` 禁用 Garnet 或卸载驱动。系统更新会重建内核集合，在对应适配版本发布前可能导致无法启动。

BootKC（推荐）直接从 `EFI/OC/Kexts/` 加载，Full SIP（`0x00000000`）或解锁 SIP 均可运行，不修改 `/Library/Extensions`；AuxKC（`SIP 0x0003`）安装到 `/Library/Extensions`，作为兼容模式保留。

### 1. 准备 BIOS 与 `Garnet.app`

在主板 BIOS 中开启 Above 4G Decoding 与 Re-Size BAR Support，关闭 CSM；同时开启核显时将 Primary Display 设为 PCIe / PEG。从 [GitHub Releases](https://github.com/InSnh-Gd/Garnet/releases) 下载最新 DMG，把 `Garnet.app` 拖入 `/Applications` 并清除隔离属性：

```sh
xattr -dr com.apple.quarantine /Applications/Garnet.app
```

### 2. 配置 OpenCore

挂载 EFI 分区，打开 `Garnet.app` -> OpenCore Assistant，选择 BootKC（推荐）或 AuxKC，点击 Configure OpenCore...。对应命令行：

```sh
/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
  --mode full --install-mode bootkc \
  --config /Volumes/EFI/EFI/OC/config.plist
```

### 3. 安装、重启并验证

在 Full SIP（`0x00000000`）机器上，先在 `Garnet.app` 中临时解锁文件系统保护（`0x0002`）并重启，使安装器能够写入 `/Library/GPUBundles`。随后在 `Garnet.app` -> Install / Uninstall 中安装（或执行命令行），重启后验证：

```sh
sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc
# 重启后验证：
/Applications/Garnet.app/Contents/Resources/garnetctl verify
```

如需保持 Full SIP，完成后在 `Garnet.app` 中锁回 `0x00000000` 即可。完整安装说明、核显共存、故障排障、OpenCore 恢复、完整卸载及全部 26 个 `garnetctl` 子命令见 [docs/INSTALL.zh-CN.md](docs/INSTALL.zh-CN.md)。

## 架构

```text
  Metal / OpenGL / Vulkan / OpenCL / 视频 / 音频应用
          │                  │                  │
          ▼                  ▼                  ▼
     GarnetMetal        Mesa RADV ICD     显示音频 HAL
  （Metal/GL/FX/VT）   （Vulkan/Zink/CL）       │
          │                  │                  │
          ▼                  ▼                  │
    GarnetAccel  ◄─────── 用户态/内核 ABI       │
          │                                     │
          ▼                                     ▼
       Garnet  （GPU、DCN 4.01 显示、VCN 5.0、HD 音频）
          ▲
          │  Full-BAR 64 位 PCI 空间辅助（按需）
  GarnetPCIBarCompat
```

完整模块归属、`'GRNT'` ABI `2.1`、`garnet-*` 启动参数与 `GARNET_*` 环境变量列表见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)。

## 开发与文档

* [从源码构建](BUILDING.md)
* [贡献指南](CONTRIBUTING.md)
* [工程决策记录](docs/decisions/README.md) 与 [不变量台账](docs/INVARIANTS.md)
* [更新日志](CHANGES.md) 与 [完整文档索引](docs/README.md)

## 相关项目与致谢

* [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）
* [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）
* [Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT；Garnet 分支位于 [InSnh-Gd/mesa](https://github.com/InSnh-Gd/mesa)）
* [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later；Garnet 分支位于 [InSnh-Gd/metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan)）

完整署名见 [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md)。

## 许可证

Garnet 采用 [MIT 许可证](LICENSE)发布。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（锁定在 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnetxlate.dylib`，本仓库不包含 LGPL 源码。发行 DMG 随附完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明。发行构建按目标芯片打包 AMD GPU 微码并附带 `LICENSE.amdgpu`，源码仓库不包含二进制固件。

AMD、Apple、Khronos 与 Mesa 均未赞助或背书 Garnet。
