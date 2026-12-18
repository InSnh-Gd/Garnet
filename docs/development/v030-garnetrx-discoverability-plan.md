# `v0.3.0` GarnetRX repository rename and discoverability plan

Status: active for the `v0.3.0b1` cutover on `main` (local repository docs, URLs, brand assets, Social Preview, and 3D `AppIcon.icns` staged; bilingual GitHub Pages under `site/` remain deferred on branch `docs/v030-discoverability-pages`; live GitHub repository rename, metadata edits, and pushes remain gated on maintainer approval). Release freeze, offline `AMFIAnchor` signing, and three-branch protection (`stable` / `main` / `cutting-edge`) are governed by [github-governance.md](github-governance.md).

## 1. Timing and execution boundary

All repository-facing discoverability work lands together at the `v0.3.0` release cutover:

- Keep `InSnh-Gd/Garnet` untouched throughout `v0.2.x` so pre-`v0.3.0` beta docs, badges, and issue templates stay stable.
- Execute the rename, GitHub metadata updates, in-repo URL rewrites, README copy updates, GitHub Pages deployment, and Social Preview upload in one coordinated cutover aligned with the `release/v0.3` promotion to `main` and subsequent back-merge to `cutting-edge`.
- Leave companion dependency repositories (`InSnh-Gd/mesa` and `InSnh-Gd/metal2vulkan`) on their current slugs. `deps/deps.lock` and `tools/rdna4/dep-common.sh` do not change.

## 2. Naming boundary (zero user breakage)

Only the GitHub repository slug changes: `InSnh-Gd/Garnet` becomes `InSnh-Gd/GarnetRX`.

Why `InSnh-Gd/GarnetRX`:

- Zero existing naming collisions on GitHub.
- Short and memorable while leaving room for future AMD Radeon RX generations beyond RDNA 4 without another repository rename.
- GitHub preserves stars, watchers, issues, discussions, releases, download counts, and permanent HTTP and Git 301 redirects from `InSnh-Gd/Garnet` to `InSnh-Gd/GarnetRX`, provided no new repository named `Garnet` is ever created under `InSnh-Gd`.

Operational rule: never create a replacement repository named `InSnh-Gd/Garnet` after the rename. Creating a repo at the old slug immediately breaks GitHub's 301 redirects for existing bookmarks, blog links, and clone URLs.

Every internal stack identifier remains unchanged so `v0.2.x` users upgrading to `v0.3.0` do not need to rename files, OpenCore `config.plist` entries, boot arguments, or scripts:

| Surface | Unchanged canonical identifiers |
| --- | --- |
| Kernel extensions | `Garnet.kext`, `GarnetAccel.kext`, `GarnetHDAU.kext`, `GarnetPCIBarCompat.kext`, `SMCGarnetGPU.kext`, `GarnetAnchorInjector.kext` |
| Userspace bundles, drivers, and tools | `GarnetMetal.bundle`, `Garnet.app`, `garnetctl`, `GarnetDisplayAudio.driver`, `GarnetVADriver.bundle`, `GarnetVideoDecoder.appex`, `libgarnet_m2vrt.dylib` (`0.3.0` `main`, replacing retired `libgarnetxlate.dylib`), `libgarnetvt.dylib`, `libgarnetopencl.dylib` |
| Boot, recovery, and OpenCore | `GarnetRecover.efi`, all `garnet-*` boot arguments (`garnet=0`, `garnet-hdmi-frl=0`, `garnet-dcc=0`, `garnet-gfxoff=0`, `garnet-s3=0`, etc.), all `GARNET_*` env vars, all OpenCore `config.plist` entries |
| Bundle, daemon, and IORegistry IDs | `org.garnet.*` bundle IDs (`org.garnet.driver`, `org.garnet.accel`, `org.garnet.metal`, `org.garnet.app`, etc.), `com.garnet.*` LaunchDaemon/recovery IDs (`com.garnet.recovery`), user-client type `'GRNT'`, `Garnet,*` and `RDNA4` IORegistry keys |
| Release archive prefixes | `Garnet-<version>-RDNA4-macOS26.dmg`, `Garnet-<version>-RDNA4-macOS26.zip`, `MANIFEST.txt` (`GARNET_VERSION`) |

## 3. Keyword positioning matrix

Search queries for RDNA 4 on macOS cluster around GPU model names, silicon codenames, macOS 26 Tahoe, OpenCore, and Hackintosh terms. Each public surface carries these terms directly in plain prose:

| Target terms | Primary placement |
| --- | --- |
| `AMD RDNA 4`, `RX 9000`, `RX 9070 XT`, `RX 9060 XT`, `Navi 44`, `Navi 48`, `macOS 26 Tahoe`, `OpenCore`, `Hackintosh` | GitHub Description, GitHub Topics, `README.md` H1/opening/FAQ, Release titles, GitHub Pages `<title>` / `<meta>` / JSON-LD |
| `RX 9070`, `RX 9070 GRE` | `README.md` and `README.zh-CN.md` opening/GPU table/FAQ, GitHub Topics (`rx-9070`), GitHub Pages GPU table and `<meta name="description">` |
| `黑苹果`, `显卡驱动`, `macOS 26 Tahoe`, `OpenCore`, `RX 9070 XT`, `RX 9060 XT`, `RX 9070`, `RX 9070 GRE`, `Navi 44`, `Navi 48` | `README.zh-CN.md` H1/opening/FAQ, `site/zh-CN/index.html` `<title>` / `<meta>` / FAQ / JSON-LD |
| `Metal 4`, `Vulkan`, `MLX`, `VCN 5`, `Full SIP`, `BootKC`, `WhateverGreen` | GitHub Description, GitHub Topics (`metal`, `vulkan`, `mlx`, `dcn`, `kext`, `amdgpu`), README FAQ, GitHub Pages feature list and FAQ |

## 4. GitHub metadata, README copy, URL rewrites, and release titles

### GitHub Description (157 characters, limit 160)

Google builds GitHub repository `<title>` tags as `InSnh-Gd/GarnetRX: <Description>`, so the highest-intent hardware and OS terms sit at the start:

```text
Open-source AMD Radeon RX 9000 (RDNA 4) GPU driver for macOS 26 Tahoe Hackintosh (OpenCore): RX 9070 XT, RX 9060 XT, Navi 44/48, Metal 4, Vulkan, MLX, VCN 5.
```

### GitHub Topics (exact 20-topic set)

GitHub enforces a hard ceiling of 20 topics per repository. Replace the topic set atomically at cutover with these exact 20 entries:

```text
hackintosh
opencore
macos
macos-tahoe
amd
radeon
rdna4
rx-9070-xt
rx-9060-xt
rx-9070
rx-9000
navi44
navi48
metal
vulkan
gpu-driver
kext
amdgpu
dcn
mlx
```

### Draft `README.md` H1, opening, and FAQ

Replace the top H1 and opening paragraph of `README.md` at `v0.3.0`:

```markdown
# GarnetRX (Garnet): AMD RDNA 4 (RX 9000) Driver for macOS 26 Tahoe

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/GarnetRX)
[![GPU: AMD RDNA 4](https://img.shields.io/badge/GPU-AMD%20RDNA%204-ED1C24)](#supported-gpus)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/GarnetRX?include_prereleases&label=Download)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![Downloads](https://img.shields.io/github/downloads/InSnh-Gd/GarnetRX/total?color=2563EB)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

English | [简体中文](README.zh-CN.md)

Garnet (hosted at `InSnh-Gd/GarnetRX`) is an open-source macOS 26 Tahoe Hackintosh graphics, display, compute, audio, and video driver stack for AMD Radeon RX 9000 series (RDNA 4) GPUs on bare-metal x86_64 OpenCore PCs. It supports Navi 48 (`RX 9070 XT`, `RX 9070`, `RX 9070 GRE`) and Navi 44 (`RX 9060 XT`) cards without `WhateverGreen.kext` or external display plug-ins.

Garnet loads through BootKC under Full SIP (`0x00000000`) or unlocked SIP without modifying `/Library/Extensions`, and keeps AuxKC (`SIP 0x0003`) as a fallback. All kexts, bundles, `Garnet.app`, `garnetctl`, and `garnet-*` boot arguments keep their `Garnet` names.
```

Add a concise `## FAQ` section near the end of `README.md` (before `## Development`):

```markdown
## FAQ

### Which AMD Radeon RX 9000 (RDNA 4) GPUs work on macOS 26 Tahoe Hackintosh?

Garnet supports bare-metal x86_64 OpenCore machines with Navi 44 (`RX 9060 XT` 16 GB and 8 GB) and Navi 48 (`RX 9070 XT`, `RX 9070`, `RX 9070 GRE`) GPUs. `RX 9060` (`rev 0xC7`) and `Radeon AI PRO R9700 / R9700S` (`1002:7551`) remain experimental; `R9600D` (`rev 0xC8`), virtual machines, multi-RDNA 4 setups, and Apple Silicon Macs are unsupported.

### How is Garnet different from WhateverGreen, and does it require disabling SIP?

`WhateverGreen.kext` patches Apple's built-in AMD graphics drivers, which do not include RDNA 4 support. Garnet is a standalone kernel and userspace driver stack with native DCN 4.01 display output, Metal 2/3/4, Vulkan 1.4, and VCN 5.0 video. In BootKC mode with `AMFIAnchor`, it runs under Full SIP (`0x00000000`) and a sealed System Volume with AMFI enabled. AuxKC (`SIP 0x0003`) stays available as a fallback.

### Are Metal 4, Apple MLX, Vulkan, and VCN 5 hardware video accelerated?

Yes. `GarnetMetal.bundle` runs Metal 2, 3, and 4 (including hardware ray tracing, Inline DCC VRAM compression, and WMMA matrix operations), Apple MLX FP16/BF16 matrix acceleration, and OpenGL 4.1 on Metal (plus optional Zink OpenGL 4.6 and OpenCL 3.0). Mesa RADV provides native Vulkan 1.4, and VCN 5.0 / JPEG 5.0 drive hardware decode (H.264, 10-bit HEVC/HEIC, AV1, VP9, JPEG) and encode (H.264, HEVC, AV1) across VideoToolbox, MediaExtension, and AppleGVA.

### Why is the repository named `GarnetRX` when kexts and `Garnet.app` are still named `Garnet`?

Only the GitHub repository slug changed so the driver is easier to find in Radeon RX searches. Keeping `Garnet.kext`, `GarnetAccel.kext`, `GarnetMetal.bundle`, `Garnet.app`, `garnetctl`, `garnet-*` boot-args, and OpenCore `config.plist` entries unchanged avoids breaking existing installations and upgrade scripts.
```

### Draft `README.zh-CN.md` H1, opening, and FAQ

Mirror the English copy in `README.zh-CN.md` at `v0.3.0`:

```markdown
# GarnetRX（Garnet）：macOS 26 Tahoe 黑苹果 AMD RDNA 4（RX 9000）显卡驱动

[![macOS 26 x86_64](https://img.shields.io/badge/macOS-26.x%20x86__64-000000)](https://github.com/InSnh-Gd/GarnetRX)
[![GPU: AMD RDNA 4](https://img.shields.io/badge/GPU-AMD%20RDNA%204-ED1C24)](#支持的显卡)
[![Releases](https://img.shields.io/github/v/release/InSnh-Gd/GarnetRX?include_prereleases&label=Download)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![Downloads](https://img.shields.io/github/downloads/InSnh-Gd/GarnetRX/total?color=2563EB)](https://github.com/InSnh-Gd/GarnetRX/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-16A34A)](LICENSE)

[English](README.md) | 简体中文

Garnet（仓库地址 `InSnh-Gd/GarnetRX`）是面向裸机 x86_64 OpenCore macOS 26 Tahoe 黑苹果的开源 AMD Radeon RX 9000 系列（RDNA 4）显卡驱动栈，覆盖图形、显示、计算、音频与视频加速，支持 Navi 48（`RX 9070 XT`、`RX 9070`、`RX 9070 GRE`）与 Navi 44（`RX 9060 XT`）。

驱动不依赖 `WhateverGreen.kext` 或外部显示插件，可在 Full SIP（`0x00000000`）或解锁 SIP 下通过 BootKC 加载而不修改 `/Library/Extensions`，并保留 AuxKC（`SIP 0x0003`）作为兼容模式。所有 kext、bundle、`Garnet.app`、`garnetctl` 与 `garnet-*` 启动参数均保持原有 `Garnet` 命名不变。
```

Add `## 常见问题（FAQ）` near the end of `README.zh-CN.md` (before `## 开发与文档`):

```markdown
## 常见问题（FAQ）

### RX 9070 XT、RX 9070、RX 9070 GRE 或 RX 9060 XT 能不能装 macOS 26 Tahoe 黑苹果？

可以。Garnet 支持裸机 x86_64 OpenCore 平台上的 Navi 44（`RX 9060 XT` 16 GB / 8 GB）与 Navi 48（`RX 9070 XT`、`RX 9070`、`RX 9070 GRE`）显卡。`RX 9060`（`rev 0xC7`）与 `Radeon AI PRO R9700 / R9700S`（`1002:7551`）仍为实验性支持；`R9600D`（`rev 0xC8`）、虚拟机、同机多张 RDNA 4 显卡以及 Apple Silicon 机型不支持。

### Garnet 与 WhateverGreen 有什么区别？必须关闭 SIP 吗？

`WhateverGreen.kext` 用于修补 macOS 自带的 AMD 驱动，而苹果原生系统不包含 RDNA 4 驱动。Garnet 是完整的独立内核与用户态驱动栈，直接提供 DCN 4.01 显示、Metal 2/3/4、Vulkan 1.4 与 VCN 5.0 硬件视频加速。使用 BootKC 模式配合 `AMFIAnchor` 时，无需关闭 SIP，可在 Full SIP（`0x00000000`）、封存系统卷与 AMFI 开启状态下运行；AuxKC（`SIP 0x0003`）保留作兼容回退。

### Metal 4、Apple MLX、Vulkan 与 VCN 5 硬件编解码是否可用？

均已支持。`GarnetMetal.bundle` 提供 Metal 2/3/4（含硬件光线追踪、Inline DCC 显存压缩与 WMMA 矩阵加速）、Apple MLX 的 FP16/BF16 矩阵运算以及基于 Metal 的 OpenGL 4.1（另附可选 Zink OpenGL 4.6 与 OpenCL 3.0）。Mesa RADV 提供原生 Vulkan 1.4；VCN 5.0 与 JPEG 5.0 覆盖 VideoToolbox、MediaExtension 和 AppleGVA 的硬解（H.264、10 位 HEVC/HEIC、AV1、VP9、JPEG）与硬编（H.264、HEVC、AV1）。

### 为什么 GitHub 仓库改名 `GarnetRX`，驱动文件和应用还叫 `Garnet`？

仅调整 GitHub 仓库名称以便搜索 Radeon RX 系列驱动。保留 `Garnet.kext`、`GarnetAccel.kext`、`GarnetMetal.bundle`、`Garnet.app`、`garnetctl`、`garnet-*` 启动参数及 OpenCore `config.plist` 条目不变，避免影响已安装用户和升级脚本。
```

### Complete in-repo URL rewrite checklist (`InSnh-Gd/Garnet` -> `InSnh-Gd/GarnetRX`)

Verified occurrences across `main` and `cutting-edge` as of this plan (re-scan both branches at cutover to catch additions made before `v0.3.0`):

| File | Current lines / locations | Required change |
| --- | --- | --- |
| `README.md` | Lines 3, 5, 6 (`github.com` link and `img.shields.io` release/download badges), line 115 (GitHub Releases link) | Rewrite `InSnh-Gd/Garnet` -> `InSnh-Gd/GarnetRX` and update version DMG filename for `v0.3.0` |
| `README.zh-CN.md` | Lines 3, 5, 6 (`github.com` link and `img.shields.io` release/download badges), line 115 (GitHub Releases link) | Rewrite `InSnh-Gd/Garnet` -> `InSnh-Gd/GarnetRX` and update version DMG filename for `v0.3.0` |
| `docs/INSTALL.md` | Line 24 (GitHub Releases link) | Rewrite `InSnh-Gd/Garnet/releases` -> `InSnh-Gd/GarnetRX/releases` |
| `docs/INSTALL.zh-CN.md` | Line 24 (GitHub Releases link) | Rewrite `InSnh-Gd/Garnet/releases` -> `InSnh-Gd/GarnetRX/releases` |
| `SECURITY.md` | Line 7 (Private Vulnerability Reporting link) | Rewrite `InSnh-Gd/Garnet/security/advisories/new` -> `InSnh-Gd/GarnetRX/security/advisories/new` |
| `.github/ISSUE_TEMPLATE/config.yml` | Lines 4, 7 on `main`; lines 4, 7, 10, 13, 16 on `cutting-edge` (Discussions, docs, troubleshooting, security, contributing links) | Rewrite every `InSnh-Gd/Garnet/` link on both branches -> `InSnh-Gd/GarnetRX/` |
| `.github/workflows/release-stable.yml` | Lines 125 (`RELEASE-NOTES.md` heading), 188, 228 (`--title`) | Update release title template to `GarnetRX ${TAG} — AMD RDNA 4 (RX 9070 XT / RX 9060 XT) macOS 26 Driver` |
| `.github/workflows/release-cutting-edge.yml` | Line 212 (`--title`) | Update pre-release title template to `GarnetRX ${DISP} (Cutting Edge) — AMD RDNA 4 macOS 26 Preview` |
| Local clones / CI remotes | `origin` remote URL | Run `git remote set-url origin https://github.com/InSnh-Gd/GarnetRX.git` (or SSH equivalent) |

URLs that must not change:

- `https://github.com/InSnh-Gd/mesa` (`deps/deps.lock`, `README*.md`, `BUILDING.md`, `CONTRIBUTING.md`, `tools/rdna4/dep-common.sh`, `third-party/THIRD-PARTY-LICENSES.txt`, `docs/development/github-governance.md`)
- `https://github.com/InSnh-Gd/metal2vulkan` (same files plus `tools/rdna4/build-release-dmg.sh`)

### Release title convention (`v0.3.0+`)

- Stable releases (`.github/workflows/release-stable.yml`):
  ```text
  GarnetRX v0.3.0 — AMD RDNA 4 (RX 9070 XT / RX 9060 XT) macOS 26 Driver
  ```
- Cutting-edge pre-releases (`.github/workflows/release-cutting-edge.yml`):
  ```text
  GarnetRX 0.3.0-ce.YYYYMMDD (Cutting Edge) — AMD RDNA 4 macOS 26 Preview
  ```
- Keep release asset filenames on the `Garnet-${VER}-RDNA4-macOS26.dmg` / `.zip` convention so `release-stable.yml` manifest verification (`GARNET_VERSION`) and user download commands stay consistent.

## 5. Bilingual GitHub Pages landing site and Social Preview

### Minimal zero-framework bilingual GitHub Pages

Host a static bilingual landing site with no static-site generator, no Node toolchain, and no duplicated engineering manuals. The site links directly to GitHub Releases and `docs/INSTALL*.md` for full setup instructions.

- Public URL: `https://InSnh-Gd.github.io/GarnetRX/` (DNS hostnames are case-insensitive; GitHub Pages serves the canonical project URL under the repository owner's `.github.io/GarnetRX/` origin, which also becomes the repository `homepageUrl`).
- Deployment mechanism: store static source under `site/` and deploy with `.github/workflows/pages.yml` using `actions/configure-pages@v5`, `actions/upload-pages-artifact@v3`, and `actions/deploy-pages@v4`.
- Origin substitution at deploy time: keep `__BASE_URL__` placeholders in `site/` templates and replace them in `.github/workflows/pages.yml` with `${{ steps.pages.outputs.base_url }}` (the exact canonical lowercase origin returned by GitHub Pages). That produces RFC-canonical URLs in deployed `<link rel="canonical">`, `hreflang`, `og:url`, `sitemap.xml`, and `robots.txt` without hardcoding host strings across tracked source files.

File layout under `site/`:

| File | Purpose |
| --- | --- |
| `site/index.html` | English landing page (`lang="en"`): hero summary, language switch, supported-GPU table, capability summary, short FAQ, direct Releases and `docs/INSTALL.md` links |
| `site/zh-CN/index.html` | Simplified Chinese landing page (`lang="zh-CN"`): matching layout and FAQ targeting Chinese Hackintosh queries, linking to `docs/INSTALL.zh-CN.md` |
| `site/styles.css` | Single lightweight stylesheet with dark/light `prefers-color-scheme` support and system font stack |
| `site/assets/social-preview.svg` | Vector master for the 1280x640 Social Preview and OpenGraph card |
| `site/assets/social-preview.png` | Rendered 1280x640 PNG shared by GitHub Social Preview and Pages `og:image` / `twitter:image` |
| `site/sitemap.xml` | XML sitemap listing `/` and `/zh-CN/` with `xhtml:link` `hreflang` alternates |
| `site/robots.txt` | Crawl policy allowing `/` and pointing crawlers to `__BASE_URL__/sitemap.xml` |

Required `<head>` metadata for `site/index.html` (English):

```html
<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>GarnetRX: AMD RDNA 4 (RX 9070 XT / RX 9060 XT) Driver for macOS 26</title>
  <meta name="description" content="Open-source AMD RDNA 4 GPU driver for macOS 26 Tahoe Hackintosh (OpenCore). Supports RX 9070 XT, RX 9070, RX 9060 XT with Metal 4, MLX, Vulkan, and VCN 5.">
  <link rel="canonical" href="__BASE_URL__/">
  <link rel="alternate" hreflang="en" href="__BASE_URL__/">
  <link rel="alternate" hreflang="zh-CN" href="__BASE_URL__/zh-CN/">
  <link rel="alternate" hreflang="x-default" href="__BASE_URL__/">
  <meta property="og:type" content="website">
  <meta property="og:locale" content="en_US">
  <meta property="og:locale:alternate" content="zh_CN">
  <meta property="og:title" content="GarnetRX: AMD RDNA 4 Driver for macOS 26 Tahoe (OpenCore)">
  <meta property="og:description" content="Open-source macOS 26 Hackintosh GPU driver for AMD Radeon RX 9070 XT, RX 9070, RX 9070 GRE, and RX 9060 XT with Metal 4, Apple MLX, Vulkan 1.4, and VCN 5.">
  <meta property="og:url" content="__BASE_URL__/">
  <meta property="og:image" content="__BASE_URL__/assets/social-preview.png">
  <meta property="og:image:width" content="1280">
  <meta property="og:image:height" content="640">
  <meta name="twitter:card" content="summary_large_image">
  <meta name="twitter:title" content="GarnetRX: AMD RDNA 4 Driver for macOS 26 Tahoe">
  <meta name="twitter:description" content="Open-source AMD RX 9070 XT / RX 9060 XT GPU driver for x86_64 macOS 26 OpenCore with Full SIP BootKC, Metal 4, MLX, and VCN 5.">
  <meta name="twitter:image" content="__BASE_URL__/assets/social-preview.png">
  <link rel="stylesheet" href="styles.css">
  <script type="application/ld+json">
  {
    "@context": "https://schema.org",
    "@type": "SoftwareApplication",
    "name": "GarnetRX (Garnet)",
    "applicationCategory": "SystemApplication",
    "applicationSubCategory": "GPU Driver",
    "operatingSystem": "macOS 26 Tahoe (x86_64, OpenCore)",
    "softwareVersion": "0.3.0",
    "inLanguage": ["en", "zh-CN"],
    "isAccessibleForFree": true,
    "license": "https://opensource.org/licenses/MIT",
    "url": "__BASE_URL__/",
    "codeRepository": "https://github.com/InSnh-Gd/GarnetRX",
    "downloadUrl": "https://github.com/InSnh-Gd/GarnetRX/releases",
    "description": "Open-source AMD RDNA 4 (Radeon RX 9070 XT, RX 9070, RX 9070 GRE, RX 9060 XT) graphics, display, Metal 4, Apple MLX, Vulkan 1.4, and VCN 5.0 driver stack for bare-metal x86_64 macOS 26 OpenCore.",
    "offers": {
      "@type": "Offer",
      "price": "0",
      "priceCurrency": "USD"
    }
  }
  </script>
</head>
```

Required `<head>` metadata for `site/zh-CN/index.html` (Simplified Chinese):

```html
<!doctype html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>GarnetRX（Garnet）：macOS 26 Tahoe 黑苹果 AMD RDNA 4（RX 9070 XT / RX 9060 XT）显卡驱动</title>
  <meta name="description" content="macOS 26 Tahoe OpenCore 黑苹果开源 AMD RDNA 4 显卡驱动，支持 RX 9070 XT、RX 9070、RX 9070 GRE 与 RX 9060 XT，提供 Metal 4、MLX、Vulkan 与 VCN 5 加速。">
  <link rel="canonical" href="__BASE_URL__/zh-CN/">
  <link rel="alternate" hreflang="en" href="__BASE_URL__/">
  <link rel="alternate" hreflang="zh-CN" href="__BASE_URL__/zh-CN/">
  <link rel="alternate" hreflang="x-default" href="__BASE_URL__/">
  <meta property="og:type" content="website">
  <meta property="og:locale" content="zh_CN">
  <meta property="og:locale:alternate" content="en_US">
  <meta property="og:title" content="GarnetRX（Garnet）：macOS 26 Tahoe 黑苹果 AMD RDNA 4 显卡驱动">
  <meta property="og:description" content="开源裸机 x86_64 OpenCore macOS 26 显卡驱动，支持 RX 9070 XT / RX 9070 / RX 9060 XT、Full SIP BootKC、Metal 4、Apple MLX 与 VCN 5 硬件编解码。">
  <meta property="og:url" content="__BASE_URL__/zh-CN/">
  <meta property="og:image" content="__BASE_URL__/assets/social-preview.png">
  <meta property="og:image:width" content="1280">
  <meta property="og:image:height" content="640">
  <meta name="twitter:card" content="summary_large_image">
  <meta name="twitter:title" content="GarnetRX（Garnet）：macOS 26 黑苹果 AMD RDNA 4 显卡驱动">
  <meta name="twitter:description" content="支持 RX 9070 XT / RX 9060 XT、Full SIP BootKC、Metal 4、MLX 与 VCN 5 硬件编解码。">
  <meta name="twitter:image" content="__BASE_URL__/assets/social-preview.png">
  <link rel="stylesheet" href="../styles.css">
  <script type="application/ld+json">
  {
    "@context": "https://schema.org",
    "@type": "SoftwareApplication",
    "name": "GarnetRX (Garnet)",
    "applicationCategory": "SystemApplication",
    "applicationSubCategory": "GPU Driver",
    "operatingSystem": "macOS 26 Tahoe (x86_64, OpenCore)",
    "softwareVersion": "0.3.0",
    "inLanguage": ["zh-CN", "en"],
    "isAccessibleForFree": true,
    "license": "https://opensource.org/licenses/MIT",
    "url": "__BASE_URL__/zh-CN/",
    "codeRepository": "https://github.com/InSnh-Gd/GarnetRX",
    "downloadUrl": "https://github.com/InSnh-Gd/GarnetRX/releases",
    "description": "面向裸机 x86_64 OpenCore macOS 26 Tahoe 黑苹果的开源 AMD RDNA 4（RX 9070 XT、RX 9070、RX 9070 GRE、RX 9060 XT）显卡驱动栈，支持 Metal 4、Apple MLX、Vulkan 1.4 与 VCN 5.0 硬件编解码。",
    "offers": {
      "@type": "Offer",
      "price": "0",
      "priceCurrency": "USD"
    }
  }
  </script>
</head>
```

`site/sitemap.xml` template:

```xml
<?xml version="1.0" encoding="UTF-8"?>
<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9"
        xmlns:xhtml="http://www.w3.org/1999/xhtml">
  <url>
    <loc>__BASE_URL__/</loc>
    <xhtml:link rel="alternate" hreflang="en" href="__BASE_URL__/"/>
    <xhtml:link rel="alternate" hreflang="zh-CN" href="__BASE_URL__/zh-CN/"/>
    <xhtml:link rel="alternate" hreflang="x-default" href="__BASE_URL__/"/>
  </url>
  <url>
    <loc>__BASE_URL__/zh-CN/</loc>
    <xhtml:link rel="alternate" hreflang="en" href="__BASE_URL__/"/>
    <xhtml:link rel="alternate" hreflang="zh-CN" href="__BASE_URL__/zh-CN/"/>
    <xhtml:link rel="alternate" hreflang="x-default" href="__BASE_URL__/"/>
  </url>
</urlset>
```

`site/robots.txt` template:

```text
User-agent: *
Allow: /

Sitemap: __BASE_URL__/sitemap.xml
```

### GitHub Social Preview image specification (1280x640)

Render `site/assets/social-preview.png` from a vector master `site/assets/social-preview.svg` so future GPU or version updates only require editing one SVG file:

- Dimensions and format: `1280x640` px PNG (exact 2:1 aspect ratio, under 1 MB), minimum 64 px outer safe margin so social-feed cropping never clips typography.
- Palette: high-contrast dark slate background (`#0B0F17` to `#131A29` radial gradient), garnet crimson accent (`#ED1C24` / `#D92D3A`), crisp white primary text (`#F8FAFC`), muted slate secondary copy (`#CBD5E1`).
- Hierarchy (top to bottom, left-aligned with clean spacing):
  1. Primary mark: geometric garnet facet icon next to bold `GarnetRX` wordmark (plus muted `Garnet Driver Stack` label).
  2. Primary headline line: `AMD RDNA 4 • RX 9070 XT / RX 9060 XT • macOS 26 OpenCore`
  3. Secondary hardware line: `Navi 44 & Navi 48 • Bare-Metal x86_64 • Full SIP BootKC`
  4. Bottom pill row (5 high-contrast badges legible at 320 px mobile preview width): `Metal 4`, `Vulkan 1.4`, `Apple MLX`, `DCN 4.01 HDR10`, `VCN 5.0`.
- Upload manually in GitHub under **Settings -> General -> Social preview** (GitHub provides no CLI or REST endpoint for Social Preview upload), and reuse the same PNG in `site/assets/social-preview.png` for OpenGraph and Twitter Cards.

### Search console and crawler verification checklist

After GitHub Pages goes live at `v0.3.0`:

1. Confirm HTTP `200` on `/`, `/zh-CN/`, `/sitemap.xml`, `/robots.txt`, and `/assets/social-preview.png`.
2. Validate JSON-LD `SoftwareApplication` markup in Google Rich Results Test and confirm `hreflang` bidirectional tags between `/` and `/zh-CN/`.
3. Verify OpenGraph / Twitter Card preview renders the `1280x640` `social-preview.png` cleanly.
4. Register the GitHub Pages URL-prefix property in Google Search Console (using an HTML verification tag in `site/index.html` or a verification file in `site/`), submit `sitemap.xml`, and request indexing for `/` and `/zh-CN/`.
5. Register the same property in Bing Webmaster Tools (or import from Google Search Console) and submit `sitemap.xml` so Bing, DuckDuckGo, and Ecosia pick up both locales.

## 6. Ordered `v0.3.0` cutover and verification runbook

Execute these steps in order during the `v0.3.0` release window, after `release/v0.3` has passed bare-metal hardware sign-off per [github-governance.md](github-governance.md):

1. **Pre-rename audit and offline gates**
   - Scan both `main` and `cutting-edge` for every `InSnh-Gd/Garnet` reference so no newly added link is missed:
     ```sh
     rg -n --hidden "InSnh-Gd/Garnet([^R]|$)" . --glob '!.git/**'
     git grep -nE "InSnh-Gd/Garnet([^R]|$)" cutting-edge || true
     ```
   - Confirm offline hygiene and CI checks pass before touching GitHub:
     ```sh
     bash .agents/skills/garnet-repo-hygiene/scripts/check-hygiene.sh .
     python3 tools/ci/check-all.py --ci-fast
     ```

2. **Rename the GitHub repository slug**
   ```sh
   gh repo rename GarnetRX -R InSnh-Gd/Garnet --yes
   ```
   Do not create any new repository named `InSnh-Gd/Garnet` afterward.

3. **Update local Git remotes**
   ```sh
   git remote set-url origin https://github.com/InSnh-Gd/GarnetRX.git
   git ls-remote origin HEAD
   ```
   (Use `git@github.com:InSnh-Gd/GarnetRX.git` if cloning over SSH.)

4. **Set GitHub Description, Homepage URL, and exact 20 Topics**
   ```sh
   PAGES_URL="$(gh api repos/InSnh-Gd/GarnetRX/pages --jq '.html_url' 2>/dev/null || echo 'https://InSnh-Gd.github.io/GarnetRX/')"

   gh repo edit InSnh-Gd/GarnetRX \
     --description "Open-source AMD Radeon RX 9000 (RDNA 4) GPU driver for macOS 26 Tahoe Hackintosh (OpenCore): RX 9070 XT, RX 9060 XT, Navi 44/48, Metal 4, Vulkan, MLX, VCN 5." \
     --homepage "$PAGES_URL"

   gh api -X PUT repos/InSnh-Gd/GarnetRX/topics \
     -H "Accept: application/vnd.github+json" \
     --input - <<'JSON'
   {
     "names": [
       "hackintosh", "opencore", "macos", "macos-tahoe", "amd",
       "radeon", "rdna4", "rx-9070-xt", "rx-9060-xt", "rx-9070",
       "rx-9000", "navi44", "navi48", "metal", "vulkan",
       "gpu-driver", "kext", "amdgpu", "dcn", "mlx"
     ]
   }
   JSON

   gh repo view InSnh-Gd/GarnetRX --json nameWithOwner,description,homepageUrl,repositoryTopics
   ```

5. **Land the `v0.3.0` README, link rewrite, workflow title, and GitHub Pages commit**
   - Apply the README copy and FAQ updates, rewrite all `InSnh-Gd/Garnet` URLs in `README.md`, `README.zh-CN.md`, `docs/INSTALL.md`, `docs/INSTALL.zh-CN.md`, `SECURITY.md`, `.github/ISSUE_TEMPLATE/config.yml`, and any extra hits from step 1.
   - Update release `--title` templates in `.github/workflows/release-stable.yml` and `.github/workflows/release-cutting-edge.yml`.
   - Add `site/` and `.github/workflows/pages.yml`, then enable GitHub Pages in **Settings -> Pages -> Build and deployment -> Source: GitHub Actions**.
   - Merge through the `release/v0.3` PR into `main`, then back-merge `main` into `cutting-edge` once `v0.3.0` is published so `cutting-edge` has no stale links left behind.
   - Re-sync `--homepage` with the live `repos/InSnh-Gd/GarnetRX/pages` `html_url` once the first Pages deployment succeeds.

6. **Upload the Social Preview image**
   - In GitHub **Settings -> General -> Social preview**, upload `site/assets/social-preview.png` (`1280x640`).

7. **Publish `v0.3.0` and verify live redirects, Pages, and repo gates**
   - Complete the offline CA signing handoff and publish tag `v0.3.0` per [github-governance.md](github-governance.md).
   - Verify HTTP `301` redirects from the legacy slug:
     ```sh
     curl -sI https://github.com/InSnh-Gd/Garnet | grep -iE '^(HTTP/|location:)'
     curl -sI https://github.com/InSnh-Gd/Garnet/releases | grep -iE '^(HTTP/|location:)'
     ```
     Confirm `location:` targets `https://github.com/InSnh-Gd/GarnetRX` and `https://github.com/InSnh-Gd/GarnetRX/releases`.
   - Verify Shields.io badges on the rendered `README.md` and `README.zh-CN.md` show the `v0.3.0` release tag and cumulative download count.
   - Verify GitHub Pages endpoints (`/`, `/zh-CN/`, `/sitemap.xml`, `/robots.txt`, `/assets/social-preview.png`) return HTTP `200`, validate JSON-LD and `hreflang`, and submit `sitemap.xml` in Google Search Console and Bing Webmaster Tools.
   - Run final repository gates on the landed `main` commit:
     ```sh
     bash .agents/skills/garnet-repo-hygiene/scripts/check-hygiene.sh .
     python3 tools/ci/check-all.py --ci-fast
     ```
