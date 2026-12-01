# Garnet

[English](README.md) | 简体中文

Garnet 是面向 x86_64 OpenCore macOS 的开源 AMD RDNA 4 显卡与显示驱动栈。它基于 [Cobalt64](https://github.com/Almosst-DEV/Cobalt64) 重构为独立的四层架构，无需 `Lilu.kext` 或外部显示插件。

> [!WARNING]
> `Garnet.kext` 会直接读写 PCIe BAR、PSP、SMU、RLC、SDMA、CP、MES 与 DCN 显示引擎寄存器。版本、显卡或系统构建不匹配都可能导致死机、重启或显示异常。请仅在可恢复的专用测试机上自担风险运行，详见 [LICENSE](LICENSE)。

## 支持的硬件

| 核心代号 | 对应型号 | PCI 设备 ID | LLVM / IP 版本 | 当前状态 |
| --- | --- | --- | --- | --- |
| Navi 44 | Radeon RX 9060 XT **16GB** | `1002:7590` | `gfx1200`、`GC 12.0.0`、`MP0 14.0.2`、`SDMA 7.0.0` | 主要开发与实机已验证目标 |
| Navi 44 | Radeon RX 9060 XT **8GB** | `1002:7590` | `gfx1200`、`GC 12.0.0`、`MP0 14.0.2`、`SDMA 7.0.0` | 代码已就绪，待物理机实机验证 |
| Navi 48 | Radeon RX 9070 XT / RX 9070（16 GB）、RX 9070 GRE（12 GB） | `1002:7550` | `gfx1201`、`GC 12.0.1`、`MP0 14.0.3`、`SDMA 7.0.1` | 实验性支持，尚未完成实机验证 |
| Navi 48 | Radeon AI PRO R9700 (32GB) | `1002:7551` | `gfx1201`、`GC 12.0.1`、`MP0 14.0.3`、`SDMA 7.0.1` | 暂不在发行版安装器范围内（未覆盖 32GB BAR/显存验证） |

驱动包名、启动参数和命令行工具使用 `Garnet`（`garnet-*`）命名，跨芯片共享的代码使用 `RDNA4`。`GarnetAccel.kext` 通过布局指纹匹配 x86_64 macOS 26.x 内核集合，验证基线为 `25G332`。`Garnet-<version>-RDNA4-macOS26.dmg` 包含两套固件，`Garnet.kext` 启动时按芯片选择。

## v0.2.0 发布内容

### v0.2.0 主要更新

- **直挂 PCI 的 `GarnetAccelerator`、零启动参数默认与 `garnetctl verify`**：将 `GarnetAccelerator` 直接挂载至 `IOPCIDevice`（`Garnet,AccelLink`、`GarnetMetalOps` ABI 4、`GarnetAGDC` 以及 `Garnet,BootState` / `BootReason` / `BootTimings` 遥测），布局匹配升级至 14 类指纹（`variants/index.json` `garnet-accel-variants-v2`），核心开关默认启用并保留 `=0` 关闭参数，桌面应用默认允许使用 Metal（可选 `garnet-apps-allowlist=1` 严格白名单），移除旧版引导激活脚本，新增 `mtlprobe-direct selfcheck` 与 `garnetctl verify [--vm-load-only]`。
- **Metal 3/4、纯 Rust ABI v4 翻译器、WMMA 与光线追踪**：`GarnetMetal` 与 `WindowServer` 切至纯 Rust ABI v4 翻译库（`libgarnetxlate.dylib`），在除 `WindowServer` 外的全部进程默认启用 Metal 4（`MTLGPUFamilyMetal4`，`WindowServer` 保持 Metal 3，提供 `GARNET_METAL4=0` 关闭开关），补齐 `MTL4CommandQueue`、`MTL4CommandBuffer`、`MTL4CommandAllocator`、统一参数表、placement-sparse 队列映射、跨命令缓冲 Suspending/Resuming 渲染通道、张量拷贝、GPU 侧间接计算派发、`MTL4Compiler` 链接/拼接/特化及 `GRBA` v2 `MTL4Archive` / 管线集序列化；接入 GFX12 硬件 WMMA `matmul2d`（`FP16`、`BF16`、`INT8`、`UINT8`）及可选 MPS Conv2D WMMA（`GARNET_MPS_WMMA=1`），新增多层光追加速结构（RT-MLAS）并默认开启图元动态模糊，在 GFX12 POPS 上启用光栅顺序组（`FragmentShaderPixelInterlock`），为剥离反射信息的 `.metallib` 补齐基于 ABI v4 元数据的合成反射回退。
- **MetalFX 超分辨率、FidelityFX FSR 3.1.4 与清洁室 FSR 4.1 ABI v2**：内置 1,485 个 AMD FidelityFX FSR 3.1.4 计算着色器实现 `MTLFXSpatialScaler`、`MTLFXTemporalScaler`、`MTLFXFrameInterpolator` 与 `MTL4FX` 缩放器，支持自动路由、原生空间缩放回退与清洁室 FSR 4.1 提供方 ABI v2（含 v2→v1 回退）。
- **VCN 5.0 硬件编解码与 VideoToolbox**：支持 Vulkan Video 解码（8 位 H.264、8/10 位 HEVC、8/10/12 位 AV1、8/10 位 VP9）与编码（H.264、HEVC I/P 帧 `B=0`、AV1，含 EFC RGB 转换、H.264/AV1 B 帧重排及 fail-closed 内核 VCN 5.0 IDR/B-slice IB 校验），为 `libgarnetvt` 隔离独立 `VkDevice`，在 VCN 活动期间配置 SMU Data Fabric C-state 与 `DCLK0` 下限，默认开启内核 VT 路由（`garnet-vt=0` 可关闭），随包提供 `libgarnetvt.dylib`（`garnetctl vt-run`）与内嵌于 `Garnet.app` 的 `GarnetVideoDecoder.appex` MediaExtension（AV1/VP9），并新增默认关闭的可选 `GarnetVADriver.bundle`（`garnet-gva=1`）供传统 AppleGVA H.264/HEVC 客户端使用。
- **OpenGL 4.1 加速与校准 GPU 时间戳**：在 `GarnetAccelerator` 上发布 `IOGLBundleName = "AppleMetalOpenGLRenderer"` 并配合 `GarnetGLDrawable`、新增 `GLCoreIR`/`GLESIR` → LLVM AIR 着色器桥接与 sRGB `ShaderWrite` UNORM 孪生视图，在 `WindowServer` 以外提供硬件 OpenGL-on-Metal（已在 Minecraft `26.3` 经典 OpenGL 4.1、直连 RADV Vulkan 1.4 与 MoltenVK 三渲染器全实机验证）；新增内核 `RLC_REFCLK` 时间戳查询与 RADV `AMDGPU_INFO_TIMESTAMP` / `VK_EXT_calibrated_timestamps` 支持。
- **显示、HDR10、双屏与电源管理**：新增 10 位 SDR（`ARGB2101010`）、10/12 位 DSC 1.2a RC 参数表、可选 DP 1.4 HDR10 信号（`garnet-hdradv=1`、`garnet-hdr10=1`）与 Compute-PQ 扫描输出并修复 DCN 4.01 VPG 寄存器时序；新增一键实验性 DP + HDMI 自动双屏（`garnet-dual-display=1`）；在默认 `garnet-s3=0` 下阻止 macOS 26 空闲休眠黑屏；新增可选 ACPI S3 深度睡眠（`garnet-s3=1`）、可选运行时电源管理 BAMACO/BACO（`garnet-runpm=1`）、可选 IA32_PAT `PA6=WC`（`garnet-pat-wc=1`）、直接 THM 温控/风扇遥测，并将单会话 BO/VA 映射上限提升至 16,384。
- **安装器加固、`< 20 MiB` `ULMO` 发行包与 LGPL-3.0 合规**：OpenCore 助手默认保留用户原有 `SecureBootModel`（不再强制改为 `Disabled`），修复 `GarnetCore` 子进程 `stdout`/`stderr` 并发读取死锁，修复 `garnetctl verify` 对布尔型 `Garnet,DisplayActive` 的解析，同步 OpenCore 启动参数校验与开关列表，在 `Garnet.app`、`garnetctl` 与镜像快速指引中加入 macOS 系统更新警告，兼容沙盒进程（如 `WebKit.GPU`）持久化 `T2` 管线缓存时对 `fsync(2)` 拒绝的容错，发行 DMG 切至 LZMA（`ULMO`，含全部 1,485 个 FSR 3.1.4 着色器与内嵌 `GarnetVideoDecoder.appex` 总计 `< 20 MiB`），并随仓库和发行 DMG 附带完整 `LICENSE-LGPL-3.0`、`LICENSE-GPL-3.0` 及 `libgarnetxlate.dylib` 的 LGPL-3.0 第 4 条对应源码声明。`v0.1.2` 及更早版本记录见 [CHANGES.md](CHANGES.md)。

### 已知限制与后续工作

- **其余 RDNA 4 型号**：RX 9060 XT 8 GB 以及 RX 9070 / Navi 48 显卡（`1002:7550`）仍待物理机实机验证。
- **显示与音频特性**：DisplayPort/HDMI 音频、VRR/FreeSync、通用四路 SST / DP MST、HDMI 刷新率切换与 2:1 ODM 合并留待后续版本推进。
- **Metal 与计算扩展**：可选 `MTLGPUFamilyApple6` 与独立 OpenCL ICD 留作后续独立事项。

## 架构概览

```text
  Metal / OpenGL / Vulkan / VideoToolbox 应用
        │                     │
        ▼                     ▼
  GarnetMetal.bundle      libvulkan_radeon.dylib（Mesa RADV Darwin + VK_EXT_metal_surface）
  （org.garnet.metal，      ▲
   libgarnetxlate.dylib，   │
   libgarnetvt.dylib）      │ IOConnectCallMethod（'GRNT' ABI 1.16）
        │                  │
        ▼                  │
  GarnetAccel.kext（org.garnet.accel，系统盘 /Library/Extensions AuxKC）
        │  直接挂载在 IOPCIDevice 上（通过 Garnet,AccelLink 关联 Garnet.kext）
        ▼
  Garnet.kext（org.garnet.driver，系统盘 /Library/Extensions AuxKC）
        ▲
        │  早期 PCI 64 位 Full-BAR（8/16 GiB）分配支持（仅 Full-BAR 模式）
  GarnetPCIBarCompat.kext（org.garnet.pcibarcompat，OpenCore EFI/OC/Kexts/）
```

- `GarnetPCIBarCompat.kext`（`src/garnet-pci-compat/`）：面向 Full-BAR（8GB 卡 8 GiB / 16GB 卡 16 GiB）模式的可选早期 OpenCore 驱动。在跨 `26.x` 对 `com.apple.iokit.IOPCIFamily` 完成 `exact-uuid`（`25G332`）或结构校验后开启大内存 BAR。
- `GarnetRecover.efi`（`src/garnet-recover-efi/`）：独立 OpenCore 启动菜单恢复工具（`EFI/OC/Tools/GarnetRecover.efi`）。`[1]` 仅修改 NVRAM，不写任何 ESP 文件；`[2]` 只在自身启动的 ESP 上恢复已校验的 `config.plist.garnet-pre-garnet`，恢复前先把当前文件保存为 `config.plist.garnet-before-recover`，随后交给自包含的 `com.garnet.recovery` 卸载系统盘文件；若无有效基线则完全不改 ESP。
- 可选 `AMFIAnchor` 信任锚路径（`GarnetAnchorInjector.kext`）：构建时提供 `GARNET_SIGN_CA_DIR` 会使用专用代码签名 CA 签发用户态 Mach-O 并生成无代码 Schema-1 注入 kext（`org.garnet.code-signing`），配合上游 BSD-3-Clause 的 `b00t0x/AMFIAnchor`（加载顺序 `Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext`）即可去掉 `amfi=0x80` 保持 AMFI 开启；`Garnet.kext` 与 `GarnetAccel.kext` 仍保持零 `Lilu.kext` 依赖。
- `Garnet.kext`（`src/garnet/`）：负责 PCIe BAR 映射、片上 IP 发现、固件加载、VMID 与稀疏页表管理、VCN 5.0 队列、`RLC_REFCLK` 时间戳与 SMU DPM / `GFXOFF` / S3 / 运行时电源管理、DP DDC/AUX 与 HPD 热插拔恢复、`AMDGarnetPrimaryFramebuffer` 模式设置、HDR10、双屏与 128x128 硬件光标，以及 `'GRNT'` ABI `1.16` 用户客户端（`IOAccelGarnetNativeClient`）。
- `GarnetAccel.kext`（`src/garnet-accel/`）：在 Auxiliary Kernel Collection 中对接 `IOAcceleratorFamily2`，通过版本化 14 类布局指纹匹配虚表偏移与实例大小（`tools/ioaccel-layout/`）。
- Mesa RADV Darwin 构建使用 ACO 和 `'GRNT'` 传输的 `libvulkan_radeon.dylib`，支持 `VK_EXT_metal_surface`、校准时间戳与 Vulkan Video 编解码，可通过 `tools/rdna4/radv-app.sh` 启动应用。
- `GarnetMetal.bundle`（`src/garnet-metal/`）基于 RADV 派生 `MTLIOAccelDevice`，动态加载 `libgarnetxlate.dylib` 将 Metal AIR 转为 SPIR-V，集成 MetalFX / FSR 3.1.4（`src/garnet-fx/`），并在 `WindowServer` 以外为 OpenGL 进程提供 `GarnetGLDrawable` 表面桥接。
- VideoToolbox 与媒体扩展（`src/garnet-vt/`、`src/garnet-media-ext/`、`src/garnet-va-gva/`）：`libgarnetvt.dylib` 提供进程内 VCN 5.0 VideoToolbox 编解码（`garnetctl vt-run`），`GarnetVideoDecoder.appex` 内嵌于 `Garnet.app` 提供系统级 AV1/VP9 MediaExtension 解码，可选 `GarnetVADriver.bundle`（`garnet-gva=1`）桥接传统 AppleGVA H.264/HEVC 客户端。
- `Garnet.app` 与 `garnetctl`（`src/garnet-app/`）：SwiftUI 安装管理应用与命令行工具，包含预检、OpenCore 自动配置与校验、应用黑名单、`verify` 自检及脱敏诊断导出。

## 安装指南（RDNA 4）

> [!IMPORTANT]
> 安装器要求运行 macOS 26.x 的 x86_64 物理机。RX 9060 XT（`1002:7590`）自动通过显卡预检，16 GB 版已通过实机验证，8 GB 版待验证。RX 9070 XT、RX 9070 和 RX 9070 GRE（`1002:7550`）在[实机验证](docs/rdna4/full-bar-aperture.md)完成前需手动启用实验性支持。预检会拦截虚拟机、Apple Silicon、混用显卡及不受支持的显卡，包括 `1002:7551`（AI PRO R9700）。配置 OpenCore 前请手动挂载 EFI 分区。

> [!WARNING]
> 安装任何 macOS 系统更新（包括小版本更新）前，请先使用启动参数 `garnet=0` 禁用 Garnet 或先卸载驱动。系统更新会重建 Kernel Collection，可能导致 `GarnetAccel.kext` 的 14 类布局指纹与 `IOPCIFamily` UUID 失效，需等待匹配变体验证后再启用。

### 第一步：BIOS 设置与启动应用

1. 在主板 BIOS 中开启 `Above 4G Decoding` 和 `Re-Size BAR Support`，关闭 `CSM`。
2. 从 Releases 下载 `Garnet-<version>-RDNA4-macOS26.dmg`，把 `Garnet.app` 拖入 `/Applications`。
3. 清除隔离属性（或右键选择 **打开**）后启动 `Garnet.app`：

   ```sh
   xattr -dr com.apple.quarantine /Applications/Garnet.app
   ```

### 第二步：自动配置 OpenCore

1. 手动挂载你的 EFI 分区。
2. 打开 **Garnet.app -> OpenCore Assistant**，按主界面建议选择 BAR 模式（`Full-BAR (8/16 GiB)` 或 `256 MiB Small-BAR`）与 AMFI 模式（载荷含 `GARNET_SIGN_CA_DIR` 签名且 `EFI/OC/Kexts/` 已有 `Lilu.kext` 与 `AMFIAnchor.kext` 时可选 `AMFIAnchor (AMFI Enabled)`，否则使用 `Legacy (amfi=0x80)`）。点击 **Configure OpenCore…** 并选中已挂载的 `EFI` 目录或 `EFI/OC/config.plist`（命令行等价操作：`/Applications/Garnet.app/Contents/Resources/garnetctl configure-oc --mode full --amfi legacy --config /Volumes/EFI/EFI/OC/config.plist`，启用信任锚时改用 `--amfi anchor`）。程序会保存时间戳备份及一次性安装前基线 `config.plist.garnet-pre-garnet`，写入 `GarnetPCIBarCompat.kext`（Full-BAR）与 `EFI/OC/Tools/GarnetRecover.efi`，在 `anchor` 模式下自动按 `Lilu.kext -> AMFIAnchor.kext -> GarnetAnchorInjector.kext`（并位于 `AMFIPass.kext` 之前）排序且移除 `amfi=0x80`，完成后立即校验。
3. 若预检显示 `SIP SETUP NEEDED`，先重启一次让新的 `csr-active-config` 生效。

### 第三步：安装并重启

1. 在 **Garnet.app -> Install / Uninstall** 确认状态为 `READY`，然后点击 **Install / Upgrade Driver…**。使用 `1002:7550` 时，先勾选 **Enable experimental Navi 48 support**。命令行安装可执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl install`，使用 `1002:7550` 时追加 `--experimental-navi48`。需要 Vulkan 时，勾选 Vulkan ICD 或加 `--with-vulkan`。从 `v0.1.0` 升级会把 `app-denylist.txt` 迁移到 `/Library/Application Support/Garnet/native`，并清理旧版运行时目录。
2. 重启进入桌面。运行 `/Applications/Garnet.app/Contents/Resources/garnetctl verify` 可一次验证驱动状态、显示挂载与 Metal 自检。若 `Garnet.app` 内嵌了 `GarnetVideoDecoder.appex`，启动一次 `/Applications/Garnet.app` 后可在 **系统设置 -> 通用 -> 登录项与扩展 -> 媒体扩展** 中启用系统级 AV1/VP9 硬件解码。

### 日常管理与应急恢复

- **应用 Metal 黑名单**：将 `.app` 拖入 **Garnet.app -> Status & Denylist**，或执行 `sudo /Applications/Garnet.app/Contents/Resources/garnetctl denylist add-app /Applications/ProblemApp.app`。
- **导出脱敏诊断**：在 **Status & Denylist** 导出，或执行 `garnetctl export-diag --out ~/Desktop/garnet-diag.tar.gz`。
- **自动启动看门狗**：连续两次启动未完成时，第三次启动会自动停用 Garnet 的 PCI/MMIO/GPU 初始化，让 macOS 进入安全回退显示桌面。桌面守护进程只有在 `Garnet.kext`、`GarnetAccel.kext` 与 `WindowServer` 稳定健康 15 秒后才清除计数。跨重启计数持久保存依赖支持持久写入的硬件 UEFI NVRAM（若主板使用纯内存易失 NVRAM 如 `OpenVariableRuntimeDxe.efi`，请使用 OpenCore 启动菜单中的 `GarnetRecover.efi`）。若已自动停用，**Status & Denylist** 会显示警告与 **Reset Watchdog & Re-enable** 按钮，也可执行 `sudo garnetctl watchdog reset`，完成后重启一次。开发调试可用 `garnet-watchdog=0` 完全绕过看门狗。
- **OpenCore 启动菜单一键恢复（`GarnetRecover.efi`）**：在 OpenCore 引导菜单选择 **Garnet: Safe Boot & Recovery**：
  - `[1] Safe Boot Once`：向 UEFI NVRAM 写入 `garnet=0 garnet-aux=0`（保留 Full-BAR 机器所需的 `GarnetPCIBarCompat.kext`），清除待处理恢复标记，保留看门狗计数，且不写任何 ESP 文件；
  - `[2] Safe Boot & Uninstall Garnet`：写入安全启动参数并清除看门狗，在自身启动的 ESP 上先把当前配置保存为 `config.plist.garnet-before-recover`，再恢复并逐字节校验 `config.plist.garnet-pre-garnet`。随后选入 macOS 后由 `com.garnet.recovery` 清除标记、执行 `garnetctl uninstall`、写入 `/Library/Logs/Garnet/recovery-complete.txt`，并停留在安全桌面（不自动重启）。无有效基线时 ESP 保持原样，日志标记 `esp_modified=no`。
- **一键恢复 OpenCore 配置（`restore-oc`）**：正常卸载或自动恢复卸载后，手动挂载 EFI 分区，在 **Garnet.app -> OpenCore Assistant** 点击 **Restore OpenCore…**，或执行 `/Applications/Garnet.app/Contents/Resources/garnetctl restore-oc --config /Volumes/EFI/EFI/OC/config.plist`（无基线备份时可加 `--strip-only`）。该操作会恢复 `config.plist.garnet-pre-garnet`、删除已校验的 Garnet EFI 文件，且绝不删除 `Lilu.kext` 或 `AMFIAnchor.kext`。
- **手动完整卸载**：在 **Garnet.app -> Install / Uninstall** 点击 **Uninstall Garnet…**（或执行 `sudo garnetctl uninstall`），再挂载 EFI 执行 `restore-oc` 后重启。
- **应急启动参数**（正常启动无需任何 `garnet-*` 参数，需要排障时可在 OpenCore 启动菜单临时追加）：`garnet=0` 禁用 `Garnet.kext`，`garnet-aux=0` 禁用 `GarnetAccel.kext`，`garnet-rebar-compat=0` 禁用 Full-BAR 补丁，`garnet-watchdog=0` 绕过启动失败自动停用，`garnet-apps-allowlist=1` 将桌面应用 Metal 准入切换为严格白名单，`garnet-apps=0` 仅允许 `WindowServer` 使用 Metal 加速，`garnet-vcn=0` 禁用 VCN 硬件视频，`garnet-vt=0` 关闭内核 VideoToolbox 路由；可选开关 `garnet-gva=1`、`garnet-s3=1` 和 `garnet-dual-display=1` 分别启用 AppleGVA、ACPI S3 睡眠和实验性 DP + HDMI 双屏。

## 目录结构

| 路径 | 内容说明 |
| --- | --- |
| `src/garnet` | 主驱动 `Garnet.kext`、DCN 4.01 模式设置/HDR10/光标代码、VCN 5.0、VM/休眠纯逻辑模块、着色器及宿主测试 |
| `src/garnet-accel` | 辅助内核集合驱动 `GarnetAccel.kext` 与布局守卫测试 |
| `src/garnet-pci-compat` | OpenCore 早期 Full-BAR 扩展 `GarnetPCIBarCompat.kext` 与 `IOPCIFamily` 校验测试 |
| `src/garnet-recover-efi` | 独立 x86_64 UEFI OpenCore 引导恢复工具 `GarnetRecover.efi` 与纯 C 宿主测试 |
| `src/garnet-metal` | `GarnetMetal.bundle`、Metal 3/4 与光追运行时、纯 C 不变量模块、`spvcache` 元数据与兼容测试 |
| `src/garnet-vt` | 基于 Vulkan Video 与 VCN 5.0.0 的用户态 VideoToolbox 桥接库（`libgarnetvt.dylib`） |
| `src/garnet-media-ext` | 基于 `garnet-vt` 的系统级 AV1/VP9 MediaExtension 解码扩展（`GarnetVideoDecoder.appex`） |
| `src/garnet-va-gva` | 可选默认关闭的 AppleGVA H.264/HEVC 桥接包（`GarnetVADriver.bundle`，`garnet-gva=1`） |
| `src/garnet-fx` | 原生 MetalFX 提供方 ABI、FidelityFX FSR 3.1.4 宿主桥接与 WMMA 测试 |
| `src/garnet-app` | Swift `Garnet.app`、`garnetctl` CLI、KC/OpenCore 校验与配置器及 `GarnetCoreTests` |
| `src/dcn41` | DCN 4.01 寄存器定义与生成的写入白名单 |
| `deps/deps.lock` | Mesa RADV Darwin 与 metal2vulkan 的固定提交 |
| `tests/radv` | Mesa RADV Darwin 宿主测试与集成测试 |
| `tools/rdna4` | 载荷构建脚本（`build-all.sh`）、`.dmg` 打包器（`build-release-dmg.sh`）、安装与恢复脚本及 `radv-app.sh` |
| `tools/native` | 用户态翻译辅助工具与诊断探针 |
| `tools/dcn41` | DCN 4.01 白名单和寄存器代码生成器及变异测试脚本 |
| `tools/ioaccel-layout` | macOS 内核集合解包、虚表偏移校验与布局指纹导出工具 |
| `tools/fetch-firmware.sh` | 从本地 `linux-firmware` 仓库复制 RDNA 4 微码文件 |
| `docs` | [文档索引](docs/README.md)与各子系统技术规格 |

## 依赖准备与构建

仓库不包含第三方二进制组件与上游源码树，从源码构建前需在本地准备以下依赖：

| 依赖项 | 固定版本 / 来源 | 用途 |
| --- | --- | --- |
| `MacKernelSDK` | Acidanthera `MacKernelSDK` `05094e5e88cec7caedbfb35e8449ed0db94bf95b` | 编译 `Garnet.kext` 与 `GarnetAccel.kext` 时通过 `MKSDK` 指定 |
| `linux-firmware` | 上游 Linux 内核固件仓库 | 提供 Navi 44 / Navi 48 微码，复制至 `src/garnet/firmware/` |
| [Mesa RADV Darwin](https://github.com/InSnh-Gd/mesa) | `garnet-radv-darwin-vcn5` 分支（`deps/deps.lock` 固定提交） | `build-radv.sh`（需 `glslangValidator` >= 12.2、`meson`、`ninja`） |
| [metal2vulkan](https://github.com/InSnh-Gd/metal2vulkan) | `garnet-v02` 分支（`deps/deps.lock` 固定提交） | `build-xlate.sh`（需 Rust >= 1.87） |
| 目标 macOS KC 转储 | `BootKernelExtensions.kc` / `SystemKernelExtensions.kc`（macOS 26.x） | 供 `tools/ioaccel-layout/` 生成 `GarnetAccel` 布局头文件（`GARNET_KC_WORK` / `GARNET_LAYOUT_OUT`） |

运行 [`tools/rdna4/fetch-deps.sh`](tools/rdna4/fetch-deps.sh) 获取 [`deps/deps.lock`](deps/deps.lock) 指定的两个提交，再将检出路径分别设为 `GARNET_MESA_SRC` 和 `GARNET_M2V_SRC`。详见 [BUILDING.md](BUILDING.md)。

获取 Navi 44（或实验性 Navi 48）固件并编译 `Garnet.kext`（在 macOS 上编译，或在 Linux 上配合 `clang` 与支持 `-kext` 的 cctools `ld64` 交叉编译内核态目标）：

```sh
CHIPS=navi44 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi44 MKSDK=/path/to/MacKernelSDK all
# 实验性 Navi 48：
CHIPS=navi48 bash tools/fetch-firmware.sh /path/to/linux-firmware
make -C src/garnet CHIPS=navi48 MKSDK=/path/to/MacKernelSDK all
```

如需在 macOS 上生成完整的匹配签名载荷，按 [BUILDING.md](BUILDING.md) 和 [tools/rdna4/README.md](tools/rdna4/README.md) 准备好环境变量后运行 `tools/rdna4/build-all.sh OUT_DIR`。如需启用 `AMFIAnchor` 信任锚签名（免 `amfi=0x80`），先在仓库外通过 `bash tools/rdna4/make-signing-ca.sh ~/garnet-signing-ca` 生成本地代码签名 CA，并在运行 `tools/rdna4/build-all.sh` 时传入 `GARNET_SIGN_CA_DIR=~/garnet-signing-ca`（以及可选的 `GARNET_AMFIANCHOR_KEXT=/path/to/AMFIAnchor.kext`，需要 `rcodesign`）；未设置 `GARNET_SIGN_CA_DIR` 时保持默认 ad-hoc 签名（`amfi=0x80`）。

构建统一安装包时，先用 `CHIPS="navi48 navi44"` 获取固件，再运行 `RDNA4_RELEASE=1 CHIPS="navi48 navi44" tools/rdna4/build-all.sh OUT_DIR`。发行构建（`RDNA4_RELEASE=1`）在具备 Vulkan 头文件时会自动从 `src/garnet-vt` 编译并打包 `libgarnetvt.dylib`，也可通过 `GARNET_VT_LIB` 传入预编译库或设 `GARNET_BUILD_VT=0` 跳过。将生成的载荷目录传给 `tools/rdna4/build-release-dmg.sh` 即可生成 DMG。单芯片构建仍可使用 `CHIPS=navi44` 或 `CHIPS=navi48`。

## 文档索引

- [BUILDING.md](BUILDING.md)：构建环境、Linux 交叉编译、固件抽取与成套载荷打包说明
- [docs/README.md](docs/README.md)：子系统技术规格与 Metal 能力矩阵索引
- [GLOSSARY.md](GLOSSARY.md)：核心组件命名、芯片命名规则与术语表
- [CHANGES.md](CHANGES.md)：自 Cobalt64 上游基线至独立 Garnet 架构的演进记录
- [tools/rdna4/README.md](tools/rdna4/README.md)：载荷构建、一致性校验与安装/卸载脚本说明

## 致谢与许可证

Garnet 代码采用 [MIT 许可证](LICENSE)。`GarnetMetal.bundle` 动态加载由外部 LGPL-3.0-or-later [metal2vulkan 分支](https://github.com/InSnh-Gd/metal2vulkan)（`garnet-v02`，提交记录于 [deps/deps.lock](deps/deps.lock)）构建的 `libgarnetxlate.dylib`，本仓库不包含 LGPL 源码。完整的 [third-party/LICENSE-LGPL-3.0](third-party/LICENSE-LGPL-3.0)、[third-party/LICENSE-GPL-3.0](third-party/LICENSE-GPL-3.0) 以及 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt) 中的 LGPL-3.0 第 4 条对应源码声明均随发行 DMG 一同分发。`src/dcn41/` 下的寄存器头文件沿用 AMD MIT 开源寄存器头许可。发行载荷（`RDNA4_RELEASE=1`）和 DMG 安装镜像按构建目标打包 AMD 固件，随附 `LICENSE.amdgpu`。源码仓库不包含 AMD 二进制固件。

本项目基于以下开源工作完成并致谢：

- [Cobalt64](https://github.com/Almosst-DEV/Cobalt64)（MIT）：核心 RDNA 4 启动栈、`'GRNT'` 用户客户端、Mesa RADV Darwin 后端基础、`GarnetMetal` bundle 设计与 `GarnetAccel` 布局工具。
- [RDNA4FB](https://github.com/somestupidgirl/RDNA4FB)（BSD 3-Clause，Copyright (c) 2026 Sunneva N. Mariu）：片上 IP 发现（`src/garnet/src/ipdiscovery.*`）、BAR5 映射与间接显存访问实现参考。
- [mac-amdgpu](https://github.com/lemonade-sdk/mac-amdgpu)（MIT，Copyright (c) 2026 Geramy Loveless）：RDNA 4 IP 模块初始化顺序参考。
- [AMFIAnchor](https://github.com/b00t0x/AMFIAnchor)（BSD 3-Clause，Copyright (c) 2026 b00t0x）：可选 OpenCore 信任锚内核扩展接口（`SchemaVersion = 1` 无代码注入契约），用于在无需 `amfi=0x80` 的前提下保持 macOS AMFI 启用。
- [Mesa](https://gitlab.freedesktop.org/mesa/mesa)（MIT）与 [metal2vulkan](https://github.com/steelbrain/metal2vulkan)（LGPL-3.0-or-later）是两个锁定分支的上游项目。

第三方许可全文和来源见 [third-party/THIRD-PARTY-LICENSES.txt](third-party/THIRD-PARTY-LICENSES.txt)。Garnet 是独立项目，未获 AMD、Apple 或 Cobalt64 的赞助或背书。
