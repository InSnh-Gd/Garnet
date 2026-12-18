# Documentation index

Documentation for the standalone Garnet RDNA 4 driver stack on x86_64 macOS. Canonical names and component boundaries live in [GLOSSARY.md](../GLOSSARY.md).

## 1. Overview, glossary, and build

| Document | Purpose |
| --- | --- |
| [README.md](../README.md) | Stack overview, supported GPUs, known limits, quick install, and credits |
| [README.zh-CN.md](../README.zh-CN.md) | Simplified Chinese project README |
| [INSTALL.md](INSTALL.md) | Step-by-step installation, BootKC vs AuxKC comparison, iGPU notes, troubleshooting, recovery, and `garnetctl` reference |
| [INSTALL.zh-CN.md](INSTALL.zh-CN.md) | Simplified Chinese installation, recovery, and troubleshooting guide |
| [ARCHITECTURE.md](ARCHITECTURE.md) | Stack architecture diagram, 16-module ownership table, ABI contracts, boot-args, env vars, and hot-path routing |
| [INVARIANTS.md](INVARIANTS.md) | Subsystem engineering invariants, lock rank hierarchy, historical failure modes, and regression tests |
| [GLOSSARY.md](../GLOSSARY.md) | Canonical names (`Garnet`, `RDNA4`, `Navi 44`, `Navi 48`), deployment modes, and stack terms |
| [CONTRIBUTING.md](../CONTRIBUTING.md) | Reading order, design philosophy, comment/commit rules, dependency policy, and verification gates |
| [BUILDING.md](../BUILDING.md) | Prerequisites, Full SIP BootKC and AuxKC builds, companion targets, firmware, and `build-all.sh` |
| [CHANGES.md](../CHANGES.md) | Release changelog and project version history |
| [ACKNOWLEDGMENTS.md](../ACKNOWLEDGMENTS.md) | Third-party licenses and upstream project attributions |

## 2. Architecture decisions and subsystem specifications

| Document | Purpose |
| --- | --- |
| [docs/decisions/README.md](decisions/README.md) | Functional-domain architecture decisions (`compute-and-compiler`, `display-and-scanout`, `metal-and-surfaces`, `video-and-media`) and superseded fallback retirement ledger (`legacy-retirement`) |
| [docs/adr/0001-defer-vcn5-native-decode.md](adr/0001-defer-vcn5-native-decode.md) | Historical ADR retiring userspace direct native VCN 5.0 decode in favor of Vulkan Video |
| [full-bar-aperture.md](rdna4/full-bar-aperture.md) | Pre-PCI Full-BAR compatibility (`GarnetPCIBarCompat.kext`), 8/16/32 GiB VRAM apertures, and SKU notes |
| [applevtd-iommu.md](rdna4/applevtd-iommu.md) | `IODMACommand::kMapped` DMA, 1 GiB `VMID 0` GART paging/LRU cache, Intel `AppleVTD` compatibility, AMD physical passthrough, and deferred out-of-tree AMD-Vi notes |
| [memory-reports.md](rdna4/memory-reports.md) | Native VRAM/GART reporting, large-memory budgets, `GARNET_SHARED_VRAM=auto`, and `Garnet,MemoryCaps` |
| [large-buffer-backing.md](rdna4/large-buffer-backing.md) | Multi-gigabyte buffers, composite backing, and 64-bit BDA addressing |
| [automatic-heaps.md](rdna4/automatic-heaps.md) | `MTLHeapTypeAutomatic` and `MTLHeapTypePlacement` backing and aliasing rules |
| [command-events.md](rdna4/command-events.md) | `MTLEvent`, `MTLSharedEvent`, and `MTLFence` command-buffer segmentation |
| [metal2-baseline.md](rdna4/metal2-baseline.md) | Metal 2 runtime baseline, capability contracts, and null-descriptor fallback |
| [metal2-matrix.md](rdna4/metal2-matrix.md) | Metal 2 (`Mac2` / MSL 2.0 to 2.1) feature, limit, pixel-format, and large-memory matrix |
| [metal3-matrix.md](rdna4/metal3-matrix.md) | Metal 3 (`AMD 6000-series` parity) feature, limit, sparse/PRT, mesh, and ray tracing matrix |
| [metal4-matrix.md](rdna4/metal4-matrix.md) | Metal 4 (`MTLGPUFamilyMetal4`, MSL 4.0) capability and acceptance matrix |
| [display-mall-and-power-research.md](rdna4/display-mall-and-power-research.md) | Archival research on GFXOFF, HDMI/multi-display DPMS, CRB/DET, `dcn_4_0_1_dmcub`, DML2.1, FAMS2, and Display MALL |
| [dml21-offline-prerequisites.md](rdna4/dml21-offline-prerequisites.md) | DCN 4.01 DML2.1 host solver comparison and x86_64 kernel FPU boundary |

## 3. Component, tooling, SDK, and example docs

| Document | Purpose |
| --- | --- |
| [tools/rdna4/README.md](../tools/rdna4/README.md) | Payload build, verification, Full SIP BootKC and AuxKC installation, and recovery scripts |
| [tools/ioaccel-layout/README.md](../tools/ioaccel-layout/README.md) | Kernel-collection vtable extraction, header generation, and layout verification |
| [src/garnet-accel/INSTALL.md](../src/garnet-accel/INSTALL.md) | `GarnetAccel.kext` installation and safety rules for Full SIP BootKC and AuxKC |
| [src/garnet-metal/STRUCTURE.md](../src/garnet-metal/STRUCTURE.md) | Module layout of `src/garnet-metal/` (`core/`, `pm4/`, and ObjC shell) |
| [src/garnet-metal/tests/TESTING.md](../src/garnet-metal/tests/TESTING.md) | Host regression suites, offline gates, and live verification modes for `GarnetMetal` |
| [src/garnet-metal/argument-summary/README.md](../src/garnet-metal/argument-summary/README.md) | Compute-assisted argument-buffer pointer summary shader and bridge API |
| [src/garnet-metal/tests/fixtures/stitch-reflection/README.md](../src/garnet-metal/tests/fixtures/stitch-reflection/README.md) | Stitching reflection regression corpus and offline byte-equivalence check |
| [src/garnet-display-audio/README.md](../src/garnet-display-audio/README.md) | DP/HDMI CoreAudio HAL plug-in (`GarnetDisplayAudio.driver`) and kernel `GarnetHDAU` |
| [src/garnet-media-ext/README.md](../src/garnet-media-ext/README.md) | System-wide AV1/VP9 MediaExtension decoder (`GarnetVideoDecoder.appex`) |
| [src/garnet-va-gva/README.md](../src/garnet-va-gva/README.md) | Legacy AppleGVA H.264/HEVC bridge (`GarnetVADriver.bundle`) |
| [src/garnet-fx/README.md](../src/garnet-fx/README.md) | Native MetalFX provider ABI, FSR 3.1.6/FSR 4 routing, and WMMA tests |
| [src/garnet-afmf/README.md](../src/garnet-afmf/README.md) | Opt-in Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`) |
| [src/garnet-tet-cages/README.md](../src/garnet-tet-cages/README.md) | Tetrahedral cage ray-tracing test fixture and geometry helpers |
| [src/garnet/tests/dml21-oracle/README.md](../src/garnet/tests/dml21-oracle/README.md) | Offline DML 2.1 display-mode solver oracle tests |
| [sdk/README.md](../sdk/README.md) | Public C ABI (`v1`) and `.garnetfx` bundle contract for external FX plugins |
| [examples/README.md](../examples/README.md) | Sample Metal 4, mesh, neural texture, ray-tracing, and FX plugin template projects |
| [third-party/fidelityfx-fsr3/README.md](../third-party/fidelityfx-fsr3/README.md) | Pinned FidelityFX FSR 3.1.6 shader and host-library build instructions |
| [deps/deps.lock](../deps/deps.lock) | Pinned Mesa RADV Darwin, `metal2vulkan`, Khronos `Vulkan-Loader`, and `GLFW` revisions |
| [tests/radv/](../tests/radv/) | RADV host ABI, runtime, and selector tests against the pinned Mesa checkout |
| [docs/development/v030-garnetrx-discoverability-plan.md](development/v030-garnetrx-discoverability-plan.md) | `v0.3.0` `InSnh-Gd/GarnetRX` repository rename, SEO metadata, bilingual GitHub Pages, and cutover plan |
| [docs/assets/brand/](assets/brand/) | Light/dark `GarnetRX` brand lockups, marks, `Garnet.app` icon, and `1280x640` Social Preview generator |
