# Garnet

[English](README.md) | 简体中文

Garnet 是面向 x86_64 OpenCore macOS 26 的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡、显示、计算与视频驱动。它独立运行，不依赖 `Lilu.kext` 或其他外部显示插件。

> [!WARNING]
> Garnet 直接控制显卡硬件。系统版本不匹配、显卡型号不受支持或构建异常，都可能导致死机、重启，或输出黑屏、花屏。请只在可随时恢复的独立测试机上使用并自担风险，详见 [LICENSE](LICENSE)。

## 支持的显卡

| 显卡型号 | PCI 设备 ID | 架构 | 当前状态 |
| --- | --- | --- | --- |
| Radeon RX 9060 XT（16 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已在实机验证 |
| Radeon RX 9060 XT（8 GB） | `1002:7590` | Navi 44（`gfx1200`） | 已在实机验证 |
| Radeon RX 9070 XT（16 GB，rev `0xC0`） | `1002:7550` | Navi 48（`gfx1201`） | 已在实机验证 |
| Radeon RX 9070 GRE（12 GB，rev `0xC2`，192-bit / 48 MiB MALL） | `1002:7550` | Navi 48（`gfx1201`） | 已在实机验证 |
| Radeon RX 9060（8 GB，rev `0xC7`） | `1002:7590` | Navi 44（`gfx1200`） | 实验性支持，尚未实机验证 |
| Radeon RX 9070（16 GB，rev `0xC3`） | `1002:7550` | Navi 48（`gfx1201`） | 实验性支持，尚未实机验证 |
| Radeon AI PRO R9700 / R9700S（32 GB，rev `0xC0`/`0xC1`） | `1002:7551` | Navi 48（`gfx1201`） | 实验性支持，尚未实机验证 |
| Radeon AI PRO R9600D kicker（rev `0xC8`） | `1002:7551` | Navi 48 kicker | 预检拦截，不支持 |

发行版 DMG 同时包含 Navi 44 与 Navi 48 两套微码，启动时按设备自动加载。Full SIP BootKC 模式把通过 SHA-256 校验的固件外置在 `/Library/Application Support/Garnet/firmware/`；AuxKC 模式则将其内嵌在 `Garnet.kext` 中。当前 macOS 26.x 验证基线为 `25G332`。RX 9060 XT 8 GB / 16 GB（`1002:7590`）、RX 9070 XT（`1002:7550 rev 0xC0`）与 RX 9070 GRE（`1002:7550 rev 0xC2`）会自动通过预检；未实机验证的 Navi 48 型号（`1002:7550` 其余步进或非 kicker 版 `1002:7551`）需在 `Garnet.app` 勾选 **Enable experimental Navi 48 support**，或在 `garnetctl install` 中传入 `--experimental-navi48`。

## 核心功能

`v0.2.5` 默认安装后直接启用以下能力，正常开机不需要额外启动参数。

| 模块 | 默认启用内容 |
| --- | --- |
| 安装与安全 | 主推 Full SIP（`0x00000000`）BootKC 模式，不在 `/Library/Extensions` 写入任何 kext，GPU 扩展包放在 `/Library/GPUBundles`，固件外置并校验 SHA-256；同时保留 AuxKC（`SIP 0x0003`）兼容回退模式。保留 OpenCore 原有 `SecureBootModel`，检测到 `Lilu.kext` 与 CA 签名载荷时自动选择 `AMFIAnchor`，并附带自动启动看门狗与 `GarnetRecover.efi`（支持 macOS 安全模式 `-x` 自动绕过）。 |
| Metal 2/3/4 与 OpenGL 4.1 | `GarnetMetal.bundle` 采用纯 C11 核心与 RADV Vulkan 后端（另有按需实验性的 `GARNET_NATIVE_PM4` 直发快路径），应用默认启用 Metal 4（`WindowServer` 保持 Metal 3），Full-BAR 下默认启用 `GARNET_SHARED_VRAM=auto`，内部回读暂存缓冲使用主机缓存内存以加快 IOSurface GPU 到 CPU 回读，补全 `AppleMetalOpenGLRenderer` 管线反射与间接 stage-in SPI 选择子以支持基于 Metal 的 OpenGL 4.1 应用，同时提供硬件光线追踪（含动态模糊）与 GFX12 WMMA 矩阵计算。 |
| 显示与硬件光标 | DCN 4.01 默认启用 DAL DMCUB 固件交接（`garnet-dmcub-fw=0` 保留 VBIOS DMUB），搭配 DML 2.1 时钟规划与 DSC，按显示器 EDID 能力默认开启 10 位 SDR、DP/HDMI HDR10（DisplayPort 原生 HDR10 已在实机验证至 4K@120Hz）、VRR/FreeSync（`garnet-vrr=0`）、DP MST（`garnet-mst=0`）以及支持单双屏动态 DET0/UCLK 交接的自动 DP+HDMI 双屏（`garnet-dual-display=0`）；默认开启 CoreDisplay HiDPI 缩放合成（`garnet-scaler=0`），支持通过 DDC/CI 在“系统设置”与控制中心调节亮度（`garnet-ddc-edm`），并启用 128 KiB 双缓冲 128x128 硬件光标。 |
| 显示音频 | `GarnetDisplayAudio.driver` CoreAudio HAL 插件配合内核 `GarnetHDAU`（`1002:ab40`）提供 DP/HDMI 音频输出，默认开启，且已与 `garnet-ddc=0`、`garnet-i2c=0` 解耦。 |
| Vulkan 1.4 WSI | 默认安装 RADV Vulkan ICD（`libvulkan_radeon.dylib`，可在 `Garnet.app` 取消勾选或传 `--without-vulkan` 跳过），支持 `VK_EXT_metal_surface`，Full-BAR 下默认启用 `vram-shadow` 零拷贝呈现（`GARNET_WSI_PRESENT_MODE=vram-shadow`；设置 `GARNET_WSI_ZERO_COPY=0` 可回退到 Metal blit）。 |
| 硬件视频 | VCN 5.0 VideoToolbox 加速（`libgarnetvt.dylib`）支持 H.264、HEVC、AV1、VP9 解码及 H.264、HEVC（I/P/B 帧）、AV1 编码，默认启用 VCN/JPEG 5.0 硬件解码（`garnet-jpeg=0`）；`GarnetVideoDecoder.appex` 提供系统级 AV1/VP9 媒体扩展；`GarnetVADriver.bundle` 默认开启（`garnet-gva=0` 可关闭），供传统 AppleGVA H.264/HEVC 应用使用。 |
| 显存、PCIe 与队列 | 默认启用全核 `IA32_PAT` PA6=WC 写合并（`garnet-pat-wc=0`）、校验链路后的 PCIe AtomicOps 请求端启用（`garnet-pcie-atomic=0`）以及每会话 MES 12.1 用户态图形队列（`garnet-mes-umq=0` 回退传统 KCQ）。 |
| MetalFX 超分与插帧 | 内置 1,485 个 AMD FidelityFX FSR 3.1.6 着色器，驱动 `MTLFXSpatialScaler`、`MTLFXTemporalScaler`、`MTLFXFrameInterpolator` 与 `MTL4FX`，并通过公开 C11 插件 SDK（`sdk/`）支持外部 FSR 4 与帧生成插件。 |
| 应用与命令行管理 | `Garnet.app`（包含 Install / Uninstall、OpenCore Assistant、Status & Denylist、Apps & Tuning、Vulkan & OpenGL、MetalFX & Plugins 六个标签页）与 `garnetctl` 26 个子命令，覆盖 `sip`、`verify`、`rebuild-aux`、`app-profile`、`vulkan`、`opengl`、`cache`、`plugin`、`fx` 及 `trace`（Perfetto protobuf 实时抓取）。 |

## 可选与实验性功能

以下组件与开关默认关闭或仍处实验阶段，按需启用。

| 类别 | 入口或开关 | 说明 |
| --- | --- | --- |
| Zink OpenGL 4.6 | `src/garnet-gl`、`garnetctl opengl` | 面向 macOS 与 Wine/CrossOver 应用的 OpenGL-on-Vulkan 路由。 |
| OpenCL 3.0 | `src/garnet-opencl` | 基于 Vulkan 1.4 的独立 OpenCL 3.0 ICD，尚未完成 macOS 实机测试。 |
| Vulkan AFMF | `src/garnet-afmf`、`GARNET_AFMF=1` | 按需开启的 Vulkan 1.4 光流帧生成隐式层（`VK_LAYER_GARNET_afmf`）。 |
| 显示开关 | `garnet-odm=1`（`=0` 关闭；模式需要 2:1 ODM 时自动启用）、`garnet-hdmi-frl=1` | 2:1 ODM 合并（模式需要时自动启用，`=1` 强制开启，`=0` 关闭）与 HDMI 2.1 FRL（PHY 训练未实现前默认关闭拦截）。 |
| 电源实验开关 | `garnet-s3=1`、`garnet-gfxoff=1`、`garnet-subvp=1`、`garnet-runpm=1` | 按需开启的 ACPI S3 睡眠、GFXOFF 空闲门控、已弃用的 SubVP 高刷显存节能，以及面向无头/副卡的 BAMACO/BACO 运行时电源管理。 |
| 未验证型号与核显共存 | `--experimental-navi48`、BIOS `Primary Display = PCIe / PEG` | 上表所列未实机验证的 Navi 44/48 型号，以及安装章节说明的单 RDNA 4 独显加无头核显配置。 |

## 已知限制

RX 9060（`1002:7590 rev 0xC7`）、RX 9070（`1002:7550 rev 0xC3`）与非 kicker 版 Radeon AI PRO R9700 / R9700S（`1002:7551`）尚未完成实机测试；Radeon AI PRO R9600D（`1002:7551 rev 0xC8`）会被拦截。

DisplayPort 原生 HDR10 已在实机验证至 4K@120Hz。DisplayID/CVT-RB2 4K@144Hz 与 4K@160Hz 的配对 HDR10 模式、主 HDMI 10 位色与 HDR10、VRR、ODM、MST 以及三屏及以上输出仍为实验状态或待实机复核。HDMI 2.1 FRL 在 PHY 训练完成前保持关闭。

独立 OpenCL 3.0 ICD（`src/garnet-opencl`）尚待 macOS 实机验证。Apple Silicon 专属 Metal 特性族（`Apple1` 到 `Apple10`）不在支持范围内。

## 安装指南

> [!IMPORTANT]
> 仅支持运行 macOS 26.x 的 x86_64 物理机。预检会自动放行单张 RX 9060 XT 8 GB / 16 GB（`1002:7590`）、RX 9070 XT（`1002:7550 rev 0xC0`）或 RX 9070 GRE（`1002:7550 rev 0xC2`）；勾选 Navi 48 实验支持或传入 `--experimental-navi48` 后放行未实机验证的 Navi 48 型号（`1002:7550` 其余步进及非 kicker 版 `1002:7551`）。虚拟机、Apple Silicon、同机插入多张 RDNA 4 显卡以及 kicker 版 `1002:7551 rev 0xC8`（R9600D）会被预检拦截。配置 OpenCore 前请先手动挂载 EFI 分区。

> [!NOTE]
> 单张 RDNA 4 独显搭配无头 Intel 或 AMD 核显：预检允许单张 RDNA 4 显卡与一张核显共存。请在 BIOS 中将 **Primary Display / Initial Display Output** 设为 **PCIe / PEG**，让 RDNA 4 独显接管显示输出。Intel 平台需在 OpenCore 中启用 `Kernel -> Quirks -> DisableIoMapper = true`（或传 `dart=0`）以防 VT-d DMA 异常；使用 `iMac19,1`、`iMac20,1` 或 `iMac20,2` 机型时，保留 `WhateverGreen.kext` 与 `agdpmod=pikera`（BootKC 模式下与 `WhateverGreen.kext` 共存尚待实机验证；Ryzen 无驱动核显在 `MacPro7,1` 下可直接使用）。若保留 Intel 核显供 Quick Sync 使用，请添加 `garnet-gva=0` 避免 `GarnetVADriver.bundle` 接管传统 AppleGVA；另外 `libgarnetvt.dylib` 默认在 VideoToolbox 中优先处理 H.264/HEVC，除非同时设置 `garnet-vt=0`。

> [!WARNING]
> 安装任何 macOS 系统更新（包括小版本更新）之前，请先用 `garnet=0` 禁用 Garnet 或卸载驱动。系统更新会重建内核集合，在对应适配版本发布前可能导致无法加载。

### 安装模式对比

| 模式 | SIP 状态 | 文件位置 | 适用场景 |
| --- | --- | --- | --- |
| Full SIP BootKC（推荐） | 日常运行 `0x00000000`（安装/升级/卸载 `/Library/GPUBundles` 时临时使用 `0x0002` 或 `0x0003`） | 延迟绑定的 `Garnet.kext` 与 `GarnetAccel.kext` 放在 `EFI/OC/Kexts/`，用户态扩展包在 `/Library/GPUBundles`，SHA-256 校验固件在 `/Library/Application Support/Garnet/firmware/` | macOS 26.x 日常安装首选，不改动 `/Library/Extensions` |
| AuxKC（兼容回退） | `0x0003`（SSV 保持密封） | `Garnet.kext` 与 `GarnetAccel.kext` 安装在 `/Library/Extensions` 并加入辅助内核集合，用户态扩展包在 `/Library/GPUBundles` | 需要沿用传统 AuxKC 加载方式时的兼容选项（支持 `garnetctl rebuild-aux`） |

### 1. 准备 BIOS 与 Garnet.app

1. 在主板 BIOS 中开启 **Above 4G Decoding** 与 **Re-Size BAR Support**，关闭 **CSM**；如果同时开启了核显，将 **Primary Display** 设为 **PCIe / PEG**。
2. 从 Releases 下载 `Garnet-<version>-RDNA4-macOS26.dmg`，将 `Garnet.app` 拖入 `/Applications`。
3. 清除系统隔离属性（或右键选择 **打开**）并启动 `Garnet.app`：

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### 2. 配置 OpenCore

1. 手动挂载你的 EFI 分区。
2. 打开 **Garnet.app -> OpenCore Assistant**，按主界面建议选择 BAR 模式（`Full-BAR (8/16/32 GiB)` 或 `256 MiB Small-BAR`），在 **Install Mode** 中选择 **Full SIP BootKC (0x00000000)**（回退模式则选 **AuxKC (SSV-Sealed, SIP 0x0003)**），并确认 **AMFI Mode**（检测到 CA 签名载荷与 `EFI/OC/Kexts/Lilu.kext` 时默认选用 `AMFIAnchor`，否则使用传统 `amfi=0x80`）。
3. 点击 **Configure OpenCore...**，选择已挂载的 `EFI` 目录或 `EFI/OC/config.plist`。程序会保存时间戳备份与首次安装前的原始基线 `config.plist.garnet-pre-garnet`，复制所需驱动和 `GarnetRecover.efi`，并校验最终配置。

   对应命令行：

   ```sh
   # Full SIP BootKC（推荐）
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode bootkc \
     --config /Volumes/EFI/EFI/OC/config.plist

   # AuxKC 兼容回退
   /Applications/Garnet.app/Contents/Resources/garnetctl configure-oc \
     --mode full --install-mode auxkc \
     --config /Volumes/EFI/EFI/OC/config.plist
   ```

   省略 `--amfi` 时，检测到 `Lilu.kext` 与 CA 签名载荷会自动选择 `anchor`，也可显式传入 `--amfi anchor` 或 `--amfi legacy`。

4. 若预检提示 `SIP SETUP NEEDED`，先以关闭文件系统保护的配置重启一次（BootKC 写入 `/Library/GPUBundles` 需 `0x0002` 或 `0x0003`，AuxKC 需 `0x0003`）。

### 3. 安装并重启

Full SIP（`0x00000000`）用于 BootKC 日常运行，但 macOS 会对 `/Library/GPUBundles` 启用 `SF_RESTRICTED` 保护（即使 `root` 也无法直接修改）。在 Full SIP 系统上安装、升级或卸载 `GarnetMetal.bundle` 前，可在 `Garnet.app` 一键点击 **Temporarily Unlock Filesystem Protection (0x0002)**（或执行 `garnetctl sip unlock-fs --config /Volumes/EFI/EFI/OC/config.plist`）并重启，完成后再一键点击 **Re-lock Full SIP (0x00000000) in OpenCore**（或执行 `garnetctl sip lock --config /Volumes/EFI/EFI/OC/config.plist`）并重启锁回 Full SIP。

如果从 `v0.2.0` 的 AuxKC 安装迁移到 Full SIP BootKC，请先在 `SIP 0x0003` 仍然生效时卸载旧的 `/Library/Extensions/Garnet*.kext`（执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl uninstall`），安装 BootKC 后再把 OpenCore 切回 Full SIP（`0x00000000`）。

1. 打开 **Garnet.app -> Install / Uninstall**，选择 **Full SIP BootKC (0x00000000)**（或回退模式下的 **AuxKC**），等待状态变为 `READY` 后点击 **Install / Upgrade Driver...**。RADV Vulkan ICD 默认勾选安装（无需时可取消勾选）。使用未实机验证的 Navi 48 型号（除 RX 9070 XT `rev 0xC0` 与 RX 9070 GRE `rev 0xC2` 外的 `1002:7550`，或非 kicker 版 `1002:7551`）时，先勾选 **Enable experimental Navi 48 support**。

   对应命令行（默认安装 Vulkan ICD，可传 `--without-vulkan` 跳过；未实机验证的 `1002:7550` 或非 kicker 版 `1002:7551` 追加 `--experimental-navi48`）：

   ```sh
   # Full SIP BootKC（推荐）
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode bootkc

   # AuxKC 兼容回退
   sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --mode auxkc
   ```

2. 重启进入 macOS 后，运行 `/Applications/Garnet.app/Contents/Resources/garnetctl verify` 检查驱动状态。
3. 需要系统级 AV1 与 VP9 硬解时，先打开一次 `/Applications/Garnet.app`，再到 **系统设置 -> 通用 -> 登录项与扩展 -> 媒体扩展** 中开启 Garnet。

### 排障、卸载与恢复

| 场景 | 图形界面或命令行操作 |
| --- | --- |
| 将单个应用排除出 Metal 加速 | 将 `.app` 拖入 **Garnet.app -> Status & Denylist**，或执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`。 |
| 导出脱敏诊断包 | 在 **Status & Denylist** 点击导出，或执行 `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`。 |
| 重建 AuxKC（回退模式） | 执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux`（可加 `--dry-run` 预览），以事务方式重建并在失败时回滚。 |
| 重置自动启动看门狗 | 连续两次未能进入桌面时，第三次开机会自动暂停 Garnet 以便回到基础显示桌面（稳定进入桌面 15 秒后计数清零；跨重启记录需要硬件 UEFI NVRAM）。可在 **Status & Denylist** 重置，或执行 `sudo garnetctl watchdog reset` 后重启。 |
| 通过 OpenCore 菜单恢复 | 在 OpenCore 启动菜单选择 **Garnet: Safe Boot & Recovery**（`GarnetRecover.efi`）：`[1] Safe Boot Once` 仅通过 NVRAM 临时禁用本次启动，不改 EFI 文件；`[2] Safe Boot & Uninstall Garnet` 会先把当前配置备份为 `config.plist.garnet-before-recover`，再还原 `config.plist.garnet-pre-garnet`，并在下次进入安全桌面时自动卸载（日志见 `/Library/Logs/Garnet/recovery-complete.txt`）。以 macOS 安全模式（`-x`）启动也会自动绕过 Garnet。 |
| 手动卸载 | 在 Full SIP 系统上先临时关闭文件系统保护（`0x0002` 或 `0x0003`，或进入恢复模式）以便移除 `/Library/GPUBundles`，然后点击 **Install / Uninstall -> Uninstall Garnet...**（或执行 `sudo garnetctl uninstall`），再挂载 EFI 分区并点击 **OpenCore Assistant -> Restore OpenCore...**（或执行 `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`，缺少基线备份时追加 `--strip-only`）。`restore-oc` 不会删除 `Lilu.kext` 或 `AMFIAnchor.kext`。 |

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

### 目录结构

| 路径 | 说明 |
| --- | --- |
| `src/garnet` | 主显卡、显示与 HD 音频内核驱动（`Garnet.kext`） |
| `src/garnet-accel` | macOS `IOAcceleratorFamily2` 对接驱动（`GarnetAccel.kext`） |
| `src/garnet-pci-compat` | OpenCore 早期 Full-BAR 辅助扩展（`GarnetPCIBarCompat.kext`） |
| `src/garnet-recover-efi` | 独立 UEFI OpenCore 启动菜单恢复工具（`GarnetRecover.efi`） |
| `src/garnet-metal` | `GarnetMetal.bundle`（纯 C11 核心、RADV Vulkan 后端、可选 PM4 快路径、Metal 2/3/4、光追与 OpenGL 桥接） |
| `src/garnet-display-audio` | DP/HDMI 显示音频 CoreAudio HAL 插件（`GarnetDisplayAudio.driver`） |
| `src/garnet-gl` | 可选 Zink OpenGL 4.6 路由库与测试 |
| `src/garnet-vt` | 进程内 VideoToolbox Vulkan Video 桥接库（`libgarnetvt.dylib`） |
| `src/garnet-media-ext` | 系统级 AV1/VP9 媒体解码扩展（`GarnetVideoDecoder.appex`） |
| `src/garnet-va-gva` | 传统 AppleGVA H.264/HEVC 桥接包（`GarnetVADriver.bundle`） |
| `src/garnet-fx` | MetalFX 超分与帧生成桥接（FSR 3.1.6 与外部插件接口） |
| `src/garnet-afmf` | 按需开启的 Vulkan 1.4 光流帧生成隐式层（`VK_LAYER_GARNET_afmf`） |
| `src/garnet-opencl` | 基于 Vulkan 1.4 的独立 OpenCL 3.0 ICD 运行时 |
| `src/garnet-tet-cages` | 四面体笼插值库与 Metal 着色器 |
| `src/garnet-app` | `Garnet.app` 图形安装器、`garnetctl` 命令行（26 个子命令）与单元测试 |
| `src/dcn41` | DCN 4.01 显示寄存器定义与写入白名单 |
| `sdk/` | 面向外部 MetalFX 与 AFMF 插件的公开 C11 ABI 头文件（`v1`） |
| `examples/` | 独立 Vulkan 1.4、Metal 3/4 与 FX 插件示例（`dgf-mesh`、`ntbc-decode`、`gi-nrc-shootout`、`fx-plugin-template`） |
| `deps/deps.lock` | Mesa RADV Darwin、`metal2vulkan`、Vulkan-Loader 与 GLFW 锁定提交 |
| `tools/` | 载荷构建、DMG 打包、布局校验、固件抓取与测试脚本 |
| `docs/` | [文档索引](docs/README.md)与各子系统技术规格 |

## 架构与运行时开关

```text
  Metal / OpenGL / Vulkan / VideoToolbox / CoreAudio 应用
         │                     │                       │
         ▼                     ▼                       ▼
  /Library/GPUBundles/    libvulkan_radeon.dylib   GarnetDisplayAudio.driver
  GarnetMetal.bundle      （Mesa RADV Darwin +     （/Library/Audio/Plug-Ins/HAL）
  （libgarnetxlate.dylib， VK_EXT_metal_surface）      │
   libgarnetvt.dylib）     ▲                           │
         │                 │ IOConnectCallMethod       │ GarnetHDAUUserClient
         ▼                 │ （'GRNT' ABI 2.1）        │
  GarnetAccel.kext（Full SIP BootKC 位于 EFI/OC/Kexts/，或 AuxKC 位于 /Library/Extensions）
         │  GarnetAccelerator 直接挂载在 IOPCIDevice 上
         ▼
  Garnet.kext（Full SIP BootKC + /Library/Application Support/Garnet/firmware/，或 AuxKC）
         ▲
         │  早期 64 位 Full-BAR（8/16/32 GiB）枚举（仅 Full-BAR 模式）
  GarnetPCIBarCompat.kext（OpenCore EFI/OC/Kexts/）
```

`Garnet.kext` 负责 PCIe BAR 初始化、片上 IP 发现、外置 SHA-256 或内嵌固件加载、VMID、2 MiB 大页、稀疏页表、NBIF 6.3.1 / HDP 7.0 一致性刷新、GFX12 DCC、异步计算与 SDMA 队列、时间线同步对象、VCN 5.0 队列、`RLC_REFCLK` 时间戳、基于 SMUIO Golden TSC 的 `garnet_trace_ring` 跟踪环、`GarnetHDAU` HD 音频 DMA（`1002:ab40`），以及带 DDC/CI EDM 亮度和 128 KiB 双缓冲硬件光标的 DCN 4.01 显示模式设置。`GarnetAccel.kext` 直接挂在 `IOPCIDevice` 上，在 Full SIP BootKC 模式下通过 `LC_SYMTAB` 动态延迟绑定系统内核符号，在 AuxKC 模式下通过 15 类 `IOAcceleratorFamily2` 布局指纹校验兼容性。

用户态方面，Mesa RADV Darwin 基于 `'GRNT'` ABI `2.1` 使用 ACO 编译 `libvulkan_radeon.dylib`，提供 `VK_EXT_metal_surface`、校准时间戳与 Vulkan Video。位于 `/Library/GPUBundles/` 的 `GarnetMetal.bundle` 在 RADV 之上以纯 C11 核心与进程内 Rust 翻译器 `libgarnetxlate.dylib` 实现 `MTLIOAccelDevice`，把应用渲染目标 `IOSurface` 放入池化 `OPTIMAL` 显存，在 Full-BAR 下默认启用 `GARNET_SHARED_VRAM=auto` 将较大的非 `WindowServer` Shared 缓冲驻留至 BAR0 显存，把内部回读暂存缓冲保持在主机缓存内存，通过完整的管线反射与间接 stage-in SPI 支持 `AppleMetalOpenGLRenderer`，并用 1,485 个 FSR 3.1.6 着色器驱动 MetalFX。`GarnetDisplayAudio.driver` 从 `GarnetHDAU` 传输 PCM 音频，并将 CoreAudio 音量与静音桥接到 DDC/CI。

代码涵盖的芯片目标包括 Navi 44（`1002:7590`，`gfx1200`、`GC 12.0.0`、`MP0 14.0.2`、`SDMA 7.0.0`）与 Navi 48（`1002:7550` 及非 kicker 版 `1002:7551`，`gfx1201`、`GC 12.0.1`、`MP0 14.0.3`、`SDMA 7.0.1`；`1002:7551 rev 0xC8` kicker 版被拦截）。

### 启动参数与环境变量

正常使用无需添加任何 `garnet-*` 启动参数，下表仅用于排障或开启实验路径。

| 分类 | 参数与环境变量 |
| --- | --- |
| 应急与功能关闭开关 | `garnet=0`（`Garnet.kext`）、`garnet-aux=0`（`GarnetAccel.kext`）、`garnet-rebar-compat=0`（Full-BAR 辅助）、`garnet-watchdog=0`（看门狗）、`garnet-apps=0`（仅 `WindowServer` 启用 Metal）、`garnet-mes-umq=0`（MES 12.1 用户态图形队列；回退传统 KCQ）、`garnet-pat-wc=0`（`IA32_PAT` PA6=WC 写合并）、`garnet-pcie-atomic=0`（PCIe AtomicOps）、`garnet-vcn=0`（VCN 5.0）、`garnet-vt=0`（VideoToolbox 路由）、`garnet-jpeg=0`（VCN 5.0 硬件 JPEG 解码）、`garnet-gva=0`（AppleGVA `GarnetVADriver.bundle`）、`garnet-dmcub-fw=0`（DAL DMCUB 显示固件；保留 VBIOS DMUB）、`garnet-dual-display=0`（自动 DP+HDMI 双屏）、`garnet-dmubcmd=0`（独立关闭 DMUB 显示命令提交）、`garnet-vrr=0`（VRR/FreeSync）、`garnet-mst=0`（DP MST）、`garnet-fb30=0`（强制 8 位 SDR）、`garnet-hdradv=0` / `garnet-hdr10=0`（关闭 HDR10）、`garnet-scaler=0`（关闭 CoreDisplay HiDPI 缩放合成）、`garnet-audio=0`（DP/HDMI 音频）、`garnet-ddc=0` / `garnet-i2c=0`（仅关闭 DDC/CI 显示器控制，PCM 音频不受影响）、`garnet-ddc-edm=0`（关闭“系统设置”亮度能力标记） |
| 按需实验与覆盖启动参数 | `garnet-apps-allowlist=1`（严格应用白名单）、`garnet-odm=1` / `=0`（2:1 ODM 合并；模式需要时自动启用）、`garnet-hdmi-frl=1`（HDMI 2.1 FRL，当前默认拦截）、`garnet-s3=1`（ACPI S3 睡眠）、`garnet-gfxoff=1`（GFXOFF 空闲门控）、`garnet-subvp=1` / `garnet-subvp-stage=4`（SubVP 显存节能，已弃用 / 按需开启）、`garnet-runpm=1`（BAMACO/BACO 运行时电源管理） |
| 用户态环境变量 | `GARNET_SHARED_VRAM=auto`（Full-BAR 默认值；`=0` 强制主机 GTT，`=1` 强制 BAR0 显存）、`GARNET_WSI_PRESENT_MODE=vram-shadow`（Full-BAR 默认值；可用 `iosurface` 或 `metal` 覆盖）、`GARNET_WSI_ZERO_COPY=0`（关闭零拷贝与 `vram-shadow` 回退 Metal blit）、`GARNET_METAL4=0`（关闭 Metal 4）、`GARNET_NO_DGC=1`（关闭 Vulkan 设备生成命令）、`GARNET_METALFX_BACKEND=apple`（回退苹果原版 MetalFX）、`GARNET_DISPLAY_AUDIO=0`（禁用 HAL 音频插件）、`GARNET_AFMF=1`（开启 Vulkan AFMF 隐式层） |

更多文档：[BUILDING.md](BUILDING.md)、[docs/README.md](docs/README.md)、[GLOSSARY.md](GLOSSARY.md)、[CHANGES.md](CHANGES.md)、[tools/rdna4/README.md](tools/rdna4/README.md)、[ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md)。

## 致谢与许可证

Garnet 采用 [MIT 许可证](LICENSE)发布。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（锁定在 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnetxlate.dylib`，本仓库不包含 LGPL 源码。发行 DMG 随附完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明。发行构建按目标芯片打包 AMD GPU 微码并附带 `LICENSE.amdgpu`，源码仓库不包含二进制固件。

本项目基于以下开源项目完成：[Cobalt64](https://github.com/Almosst-DEV/Cobalt64)（MIT）、[RDNA4FB](https://github.com/somestupidgirl/RDNA4FB)（BSD 3-Clause，Copyright (c) 2026 Sunneva N. Mariu）、[mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）、[AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT）以及 [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later）。完整署名与第三方许可全文见 [ACKNOWLEDGMENTS.md](ACKNOWLEDGMENTS.md) 与 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt)。AMD、Apple、Khronos、Mesa 与 Cobalt64 均未赞助或背书 Garnet。
