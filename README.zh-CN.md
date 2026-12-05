# Garnet

[English](README.md) | 简体中文

Garnet 是面向 x86_64 OpenCore macOS 26 的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡与显示驱动。它独立运行，不需要 `Lilu.kext` 或其他外部显示插件。

> [!WARNING]
> Garnet 会直接控制显卡硬件。系统版本不匹配、型号不受支持或构建异常，都可能导致死机、重启或黑屏花屏。请只在可随时恢复的机器上自担风险使用，详见 [LICENSE](LICENSE)。

## 核心亮点

- **完整 Metal 3 与 Metal 4 加速**：桌面与应用全面硬件加速，普通应用默认开启 Metal 4（`WindowServer` 保持稳妥的 Metal 3），支持硬件光线追踪（含动态模糊）与 RDNA 4 硬件矩阵计算（WMMA）。
- **内置 AMD FSR 3.1.6 超分与帧生成**：开箱自动接管 macOS MetalFX 空间缩放、时域超分与帧插值，也支持通过外部插件接入 FSR 4。
- **OpenGL 4.1 与 Vulkan 1.4 硬件加速**：同时提供硬件 OpenGL 与可选 RADV Vulkan 支持，已在 Minecraft 的 OpenGL、Vulkan、MoltenVK 三种渲染模式下实机验证。
- **全格式硬件视频编解码**：支持 H.264、HEVC、AV1、VP9 硬件解码与 H.264、HEVC、AV1 硬件编码，内置系统级 AV1/VP9 媒体扩展与 VideoToolbox 加速。
- **高分高刷、10 位色、HDR10 与双屏**：支持 10 位色彩与高分高刷 DSC 显示器，提供可选 DisplayPort HDR10、实验性 DP + HDMI 双屏、显卡温度/风扇读取及防休眠黑屏保护。
- **开箱即用与一键恢复**：基础安装无需 `Lilu.kext` 或额外启动参数，图形化 `Garnet.app` 引导安装并保留原有的 OpenCore `SecureBootModel`，提供每应用启动配置（`garnetctl app-profile`）与兼容沙盒的持久化着色器缓存，检测到 `Lilu.kext` 与 CA 签名载荷时默认通过 `AMFIAnchor` 保持 AMFI 开启，附带 `garnetctl verify` 一键自检、`garnetctl rebuild-aux`、自动启动看门狗与 OpenCore 菜单恢复工具 `GarnetRecover.efi`。

## 支持的显卡

| 显卡型号 | PCI 设备 ID | 当前状态 |
| --- | --- | --- |
| Radeon RX 9060 XT（16 GB） | `1002:7590` | 已在实机验证 |
| Radeon RX 9060 XT（8 GB） | `1002:7590` | 代码已就绪，待实机测试 |
| Radeon RX 9070 XT / RX 9070（16 GB）、RX 9070 GRE（12 GB） | `1002:7550` | 实验性支持，待实机测试 |
| Radeon AI PRO R9700（32 GB） | `1002:7551` | 暂不在安装器支持范围内 |

发行版安装包内置了 Navi 44 与 Navi 48 两套固件，开机时会自动匹配对应显卡。当前 macOS 26.x 验证基线为 `25G332`。

## 已知限制

- **部分显卡待实机验证**：RX 9060 XT 8 GB 以及 RX 9070 系列（`1002:7550`）尚未完成物理机测试。
- **实验性显示与音频功能**：DisplayPort/HDMI 音频（默认开启；`garnet-audio=0` 可关闭）、VRR/FreeSync（`garnet-vrr=1`）、2:1 ODM 合并（`garnet-odm=1`）、DP MST 菊花链（`garnet-mst=1`）和 HDMI 2.1 FRL 模式切换（`garnet-hdmi-frl=1`）尚待实机验证；三屏及以上输出仍处于实验阶段。
- **其他计算接口**：基于 Vulkan 1.4 的独立 OpenCL 3.0 ICD（`src/garnet-opencl`）尚待 macOS 实机验证；Apple Silicon 专属 Metal 特性族（`Apple1` 到 `Apple10`）不在支持范围内。

## 安装指南

> [!IMPORTANT]
> 仅支持运行 macOS 26.x 的 x86_64 物理机。RX 9060 XT（`1002:7590`）会自动通过显卡预检；RX 9070 系列（`1002:7550`）需要手动勾选实验性支持。虚拟机、Apple Silicon、混用多张显卡以及 `1002:7551` 会被预检拦截。配置 OpenCore 前请先手动挂载 EFI 分区。

> [!WARNING]
> 安装任何 macOS 系统更新（哪怕是小版本更新）之前，请先用 `garnet=0` 禁用驱动或先卸载 Garnet。系统更新会重建内核缓存，在对应适配版本发布前可能导致无法正常加载。

### 第一步：BIOS 设置与打开应用

1. 在主板 BIOS 中开启 **Above 4G Decoding** 和 **Re-Size BAR Support**，关闭 **CSM**。
2. 从 Releases 下载 `Garnet-<version>-RDNA4-macOS26.dmg`，把 `Garnet.app` 拖进 `/Applications`。
3. 清除系统隔离属性（或右键选择 **打开**）并启动 `Garnet.app`：

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### 第二步：自动配置 OpenCore

1. 手动挂载你的 EFI 分区。
2. 打开 **Garnet.app -> OpenCore Assistant**，按主界面建议选择 BAR 模式（`Full-BAR (8/16 GiB)` 或 `256 MiB Small-BAR`），并确认 AMFI 模式：
   - 使用 CA 签名载荷且 `EFI/OC/Kexts/` 中存在 `Lilu.kext`（同时 `AMFIAnchor.kext` 位于 `EFI/OC/Kexts/` 或载荷内）时，默认选中 **AMFIAnchor (AMFI Enabled)**；
   - 其他情况默认选择 **Legacy (`amfi=0x80`)**。
3. 点击 **Configure OpenCore…**，选中已挂载的 `EFI` 目录或 `EFI/OC/config.plist`（命令行可用：`/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc --mode full --config /Volumes/EFI/EFI/OC/config.plist`；省略 `--amfi` 时会在检测到 `Lilu.kext` 与 CA 签名载荷时自动选择 `anchor`，也可显式传入 `--amfi anchor` 或 `--amfi legacy`）。程序会自动留存时间戳备份和首次安装前的原始基线 `config.plist.garnet-pre-garnet`，复制所需辅助文件并校验配置。
4. 如果预检提示 `SIP SETUP NEEDED`，先重启一次让新的 `csr-active-config` 生效。

### 第三步：安装并重启

1. 打开 **Garnet.app -> Install / Uninstall**，等待状态变为 `READY` 后点击 **Install / Upgrade Driver…**（使用 `1002:7550` 时先勾选 **Enable experimental Navi 48 support**）。如果需要 Vulkan，勾选 Vulkan ICD 选项。命令行可执行：`sudo /Applications/Garnet.app/Contents/Resources/garnetctl install --with-vulkan`（`1002:7550` 追加 `--experimental-navi48`）。
2. 重启进入桌面后，执行 `/Applications/Garnet.app/Contents/Resources/garnetctl verify` 确认驱动工作正常。
3. 如需开启系统级 AV1 / VP9 硬解，先打开一次 `/Applications/Garnet.app`，再到 **系统设置 -> 通用 -> 登录项与扩展 -> 媒体扩展** 中启用 Garnet。

### 排障、卸载与应急恢复

- **把单个应用排除出 Metal 加速**：把 `.app` 拖进 **Garnet.app -> Status & Denylist**，或执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`。
- **导出脱敏诊断包**：在 **Status & Denylist** 点击导出，或执行 `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`。
- **重建 AuxKC**：修复 `/Library/Extensions` 或核对内核布局兼容性后，可执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl rebuild-aux`（可加 `--dry-run` 预览），以事务方式重建辅助内核集合并在失败时回滚。
- **自动启动看门狗**：连续两次未能正常进入桌面时，第三次开机会自动暂停 Garnet，让系统回到基础显示桌面。正常开机稳定 15 秒后计数会自动清零。跨重启保存计数依赖硬件 UEFI NVRAM（使用内存模拟 NVRAM 的主板请使用下面的 `GarnetRecover.efi`）。被暂停后，可在 **Status & Denylist** 点击 **Reset Watchdog & Re-enable**（或执行 `sudo garnetctl watchdog reset`）再重启恢复。
- **OpenCore 引导菜单一键恢复（`GarnetRecover.efi`）**：在 OpenCore 启动菜单选择 **Garnet: Safe Boot & Recovery**：
  - `[1] Safe Boot Once`：仅通过 NVRAM 临时禁用本次启动的 Garnet，不改动 EFI 分区任何文件；
  - `[2] Safe Boot & Uninstall Garnet`：先把当前配置备份为 `config.plist.garnet-before-recover`，再把原始 `config.plist.garnet-pre-garnet` 还原到当前启动的 EFI 分区，并在下次进入安全桌面后自动卸载 Garnet（日志见 `/Library/Logs/Garnet/recovery-complete.txt`）。如果找不到有效备份，EFI 分区不会被改动。
- **手动卸载**：在 **Garnet.app -> Install / Uninstall** 点击 **Uninstall Garnet…**（或执行 `sudo garnetctl uninstall`），随后挂载 EFI 分区，在 **OpenCore Assistant** 点击 **Restore OpenCore…**（或执行 `garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`，没有原始备份时可加 `--strip-only`）。`restore-oc` 不会删除 `Lilu.kext` 或 `AMFIAnchor.kext`。

## 从源码构建

仓库不保存第三方固件和上游源码树，自行编译前需在本地准备好以下依赖：

| 依赖项 | 来源 / 版本 | 用途 |
| --- | --- | --- |
| `MacKernelSDK` | Acidanthera `05094e5e88cec7caedbfb35e8449ed0db94bf95b` | 编译 `Garnet.kext` 与 `GarnetAccel.kext` 时通过 `MKSDK` 指定 |
| `linux-firmware` | 上游 Linux 内核固件仓库 | 提供 Navi 44 / Navi 48 微码，复制至 `src/garnet/firmware/` |
| [Mesa RADV Darwin](https://github.com/InSnh-Gd/mesa) | `deps/deps.lock` 固定提交 | `build-radv.sh`（需 `glslangValidator` >= 12.2、`meson`、`ninja`） |
| [metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan) | `deps/deps.lock` 固定提交 | `build-xlate.sh`（需 Rust >= 1.87） |
| 目标 macOS 26.x 内核集合 | `BootKernelExtensions.kc` / `SystemKernelExtensions.kc` | 供 `tools/ioaccel-layout/` 生成布局头文件（`GARNET_KC_WORK` / `GARNET_LAYOUT_OUT`） |

执行 [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh) 拉取 [`deps/deps.lock`](deps/deps.lock) 指定的两个仓库提交，并将路径分别设为 `GARNET_MESA_SRC` 和 `GARNET_M2V_SRC`。详细编译步骤见 [BUILDING.md](BUILDING.md) 和 [tools/rdna4/README.md](tools/rdna4/README.md)。

快速编译内核驱动（可在 macOS 编译，或在 Linux 上配合 `clang` 与 cctools `ld64` 交叉编译）：

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi44 MKSDK=/path/to/MacKernelSDK all
```

在 macOS 上构建包含 Navi 44 与 Navi 48 的完整安装包：

```sh
CHIPS="navi48 navi44" bash tools/fetch-firmware.sh /path/to/linux-firmware
RDNA4_RELEASE=1 CHIPS="navi48 navi44" tools/rdna4/build-all.sh OUT_DIR
tools/rdna4/build-release-dmg.sh OUT_DIR
```

如需构建 `AMFIAnchor` 信任锚签名包（免 `amfi=0x80`），先在仓库外运行 `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` 生成本地签名 CA，再在调用 `build-all.sh` 时传入 `GARNET_SIGN_CA_DIR=~/garnet-signing-ca`（以及可选的 `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`，需要 `rcodesign`）。

### 目录结构

| 路径 | 说明 |
| --- | --- |
| `src/garnet` | 主显卡与显示驱动（`Garnet.kext`） |
| `src/garnet-accel` | macOS `IOAcceleratorFamily2` 对接驱动（`GarnetAccel.kext`） |
| `src/garnet-pci-compat` | OpenCore 早期 Full-BAR 辅助扩展（`GarnetPCIBarCompat.kext`） |
| `src/garnet-recover-efi` | 独立 UEFI OpenCore 启动菜单恢复工具（`GarnetRecover.efi`） |
| `src/garnet-metal` | `GarnetMetal.bundle`（Metal 3/4、光追与 OpenGL 桥接） |
| `src/garnet-vt` | 进程内 VideoToolbox Vulkan Video 桥接库（`libgarnetvt.dylib`） |
| `src/garnet-media-ext` | 系统级 AV1/VP9 媒体解码扩展（`GarnetVideoDecoder.appex`） |
| `src/garnet-va-gva` | 可选传统 AppleGVA H.264/HEVC 桥接包（`GarnetVADriver.bundle`） |
| `src/garnet-fx` | MetalFX 超分/帧生成桥接与外置提供方接口 |
| `src/garnet-afmf` | 实验性按需开启的 Vulkan 1.4 光流帧生成隐式层（`VK_LAYER_GARNET_afmf`） |
| `src/garnet-opencl` | 基于 Vulkan 1.4 的独立 OpenCL 3.0 ICD 运行时 |
| `src/garnet-app` | `Garnet.app` 图形安装器、`garnetctl` 命令行与单元测试 |
| `src/dcn41` | DCN 4.01 显示寄存器定义与写入白名单 |
| `examples/` | 独立 Vulkan 1.4 与 Metal 3/4 图形及神经渲染示例（`dgf-mesh`、`ntbc-decode`、`gi-nrc-shootout`） |
| `deps/deps.lock` | Mesa RADV Darwin 与 `metal2vulkan` 锁定提交 |
| `tools/` | 载荷构建、DMG 打包、布局校验、固件抽取及测试脚本 |
| `docs/` | [文档索引](docs/README.md)与各子系统技术规格 |

## 架构与详细特性

### 驱动架构

```text
  Metal / OpenGL / Vulkan / VideoToolbox 应用
        │                     │
        ▼                     ▼
  GarnetMetal.bundle      libvulkan_radeon.dylib（Mesa RADV Darwin + VK_EXT_metal_surface）
  （libgarnetxlate.dylib， ▲
   libgarnetvt.dylib）     │ IOConnectCallMethod（'GRNT' 用户客户端）
        │                  │
        ▼                  │
  GarnetAccel.kext（系统盘 /Library/Extensions AuxKC）
        │  GarnetAccelerator 直接挂载在 IOPCIDevice 上
        ▼
  Garnet.kext（系统盘 /Library/Extensions AuxKC）
        ▲
        │  早期 64 位 Full-BAR（8/16 GiB）枚举（仅 Full-BAR 模式）
  GarnetPCIBarCompat.kext（OpenCore EFI/OC/Kexts/）
```

- **内核层**：`Garnet.kext` 负责 PCIe BAR 初始化、片上 IP 发现、固件加载、VMID、2 MiB 大页、稀疏页表（含写合并批量页表更新与锁外主机导入解固定）、GFX12 DCC、独立异步计算队列、VCN 5.0 队列、`RLC_REFCLK` GPU 时间戳、异步提交路径 SMU 电源提示与温控/风扇遥测，以及 DCN 4.01 模式设置、HDR10 与 128x128 硬件光标。`GarnetAccel.kext` 直接挂在 `IOPCIDevice` 上，并在 macOS 26.x 上通过布局指纹校验 `IOAcceleratorFamily2` 接口。
- **用户态图形层**：Mesa RADV Darwin 使用 ACO 后端构建 `libvulkan_radeon.dylib`，提供 `VK_EXT_metal_surface`、校准时间戳（`VK_EXT_calibrated_timestamps`）和 Vulkan Video 编解码。`GarnetMetal.bundle` 基于 RADV 实现 `MTLIOAccelDevice`，将应用渲染目标 `IOSurface` 路由到池化 `OPTIMAL` 显存并异步回收过期导入，动态加载 Rust 编写的 `libgarnetxlate.dylib`（`metal2vulkan`）将 Metal AIR 翻译为 SPIR-V。
- **Metal 3/4 与光线追踪**：支持 `MTL4CommandQueue`、`MTL4CommandBuffer`、`MTL4CommandAllocator`、统一参数表、placement-sparse 队列映射、跨命令缓冲 Suspending/Resuming 渲染通道、张量拷贝、GPU 侧间接计算派发、`MTL4Compiler` 链接/拼接/特化以及本地二进制归档与管线集序列化；接入 GFX12 硬件 WMMA `matmul2d`（`FP16`、`BF16`、`INT8`、`UINT8`）与可选 MPS Conv2D WMMA（`GARNET_MPS_WMMA=1`），支持多层光追加速结构与默认图元动态模糊、光栅顺序组，以及无反射元数据 `.metallib` 的合成反射回退。
- **MetalFX 超分与帧生成**：内置 1,485 个 AMD FidelityFX FSR 3.1.6 计算着色器，自动支持 `MTLFXSpatialScaler`、`MTLFXTemporalScaler`、`MTLFXFrameInterpolator` 与 `MTL4FX` 缩放器（设置 `GARNET_METALFX_BACKEND=apple` 可切回苹果原版），并通过 `GARNET_FSR4_PROVIDER_PATH` 暴露外置原生 FSR 4 插件接口。
- **OpenGL 与硬件视频**：通过 `AppleMetalOpenGLRenderer`、`GLCoreIR`/`GLESIR` → LLVM AIR 桥接、缺失反射数据时基于 AIR 元数据的合成反射回退及 sRGB `ShaderWrite` 视图，为 `WindowServer` 之外的应用提供硬件 OpenGL 4.1 加速。Vulkan Video 支持 8 位 H.264、8/10 位 HEVC、8/10/12 位 AV1 与 8/10 位 VP9 解码，以及 H.264、HEVC（I/P/B 帧）与 AV1 编码（含 EFC RGB 转换与 B 帧重排）。`libgarnetvt.dylib` 运行在独立 `VkDevice` 上（`garnetctl vt-run`），`GarnetVideoDecoder.appex` 提供系统级 AV1/VP9 媒体扩展解码，可选 `GarnetVADriver.bundle`（`garnet-gva=1`）支持传统 AppleGVA H.264/HEVC 客户端。
- **芯片目标参考**：Navi 44（`1002:7590`，`gfx1200`、`GC 12.0.0`、`MP0 14.0.2`、`SDMA 7.0.0`）；Navi 48（`1002:7550`，`gfx1201`、`GC 12.0.1`、`MP0 14.0.3`、`SDMA 7.0.1`）。
- **可选与应急启动参数**（正常开机无需填写）：
  - 关闭开关：`garnet=0`（`Garnet.kext`）、`garnet-aux=0`（`GarnetAccel.kext`）、`garnet-rebar-compat=0`（Full-BAR 辅助）、`garnet-watchdog=0`（看门狗）、`garnet-apps=0`（仅 `WindowServer` 启用 Metal）、`garnet-vcn=0`（硬件视频）、`garnet-vt=0`（VideoToolbox 路由）。
  - 可选实验开关：`garnet-apps-allowlist=1`（严格应用白名单）、`garnet-hdradv=1` + `garnet-hdr10=1`（DP 1.4 HDR10）、`garnet-dual-display=1`（实验性 DP + HDMI 双屏）、`garnet-audio=0`（关闭默认开启的 DP/HDMI 音频）、`garnet-vrr=1`（实验性 VRR/FreeSync）、`garnet-odm=1`（实验性 2:1 ODM 合并）、`garnet-mst=1`（实验性 DP MST）、`garnet-hdmi-frl=1`（实验性 HDMI 2.1 FRL 模式切换）、`garnet-gva=1`（传统 AppleGVA）、`garnet-s3=1`（ACPI S3 睡眠，默认 `garnet-s3=0` 阻止 macOS 26 空闲休眠黑屏）、`garnet-runpm=1`（运行时电源管理 BAMACO/BACO）、`garnet-pat-wc=1`（IA32_PAT 写合并）。
  - 用户态环境变量：`GARNET_METAL4=0` 关闭 Metal 4；`GARNET_METALFX_BACKEND=apple` 回退苹果原版 MetalFX。
- **更多文档**：[BUILDING.md](BUILDING.md) · [docs/README.md](docs/README.md) · [GLOSSARY.md](GLOSSARY.md) · [CHANGES.md](CHANGES.md) · [tools/rdna4/README.md](tools/rdna4/README.md)。

## 致谢与许可证

Garnet 采用 [MIT 许可证](LICENSE)发布。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（固定于 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnetxlate.dylib`，本仓库不包含 LGPL 源码。发行 DMG 随附完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明。发行构建按目标显卡打包 AMD 固件并随附 `LICENSE.amdgpu`，源码仓库不包含 AMD 二进制固件。

本项目基于以下开源项目完成并致谢：

- [Cobalt64](https://github.com/Almosst-DEV/Cobalt64)（MIT）：RDNA 4 启动内核、`'GRNT'` 用户客户端、Mesa RADV Darwin 后端基础、`GarnetMetal` bundle 设计与 `GarnetAccel` 布局工具。
- [RDNA4FB](https://github.com/somestupidgirl/RDNA4FB)（BSD 3-Clause，Copyright (c) 2026 Sunneva N. Mariu）：片上 IP 发现（`src/garnet/src/ipdiscovery.*`）、BAR5 映射与间接显存访问实现参考。
- [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）：RDNA 4 IP 模块初始化顺序参考。
- [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）：可选 OpenCore 信任锚内核扩展接口，用于在无需 `amfi=0x80` 的前提下保持 macOS AMFI 开启。
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT）与 [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later），上述锁定分支的上游项目。

完整第三方许可全文与署名见 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt)。Garnet 为独立开源项目，未获 AMD、Apple 或 Cobalt64 的赞助或背书。
