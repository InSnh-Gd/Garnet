# Documentation index

Documentation for the standalone Garnet RDNA 4 driver stack on x86_64 macOS. Canonical names and component boundaries are defined in [GLOSSARY.md](../GLOSSARY.md).

## 1. Overview, glossary, and build

| Document | Purpose |
| --- | --- |
| [README.md](../README.md) | Stack overview, supported hardware, installation, prerequisites, and credits |
| [README.zh-CN.md](../README.zh-CN.md) | Simplified Chinese project README |
| [GLOSSARY.md](../GLOSSARY.md) | Canonical names (`Garnet`, `RDNA4`, `Navi 44`, `Navi 48`) and stack terms |
| [BUILDING.md](../BUILDING.md) | Prerequisites, macOS/Linux builds, firmware handling, and `build-all.sh` |
| [CHANGES.md](../CHANGES.md) | Release changelog and project version history |

## 2. Subsystem specifications and tooling docs

| Document | Purpose |
| --- | --- |
| [tools/rdna4/README.md](../tools/rdna4/README.md) | Payload build, verification, installation, activation, and removal scripts |
| [tools/ioaccel-layout/README.md](../tools/ioaccel-layout/README.md) | Kernel-collection vtable extraction, header generation, and layout verification |
| [full-bar-aperture.md](rdna4/full-bar-aperture.md) | Pre-PCI Full-BAR compatibility (`GarnetPCIBarCompat.kext`), VRAM ownership, and 8 GB checklist |
| [memory-reports.md](rdna4/memory-reports.md) | Native VRAM/GART reporting, large-memory budgets, and `Garnet,MemoryCaps` |
| [large-buffer-backing.md](rdna4/large-buffer-backing.md) | Multi-gigabyte buffers, composite backing, and 64-bit BDA addressing |
| [automatic-heaps.md](rdna4/automatic-heaps.md) | `MTLHeapTypeAutomatic` and `MTLHeapTypePlacement` backing and aliasing rules |
| [command-events.md](rdna4/command-events.md) | `MTLEvent`, `MTLSharedEvent`, and `MTLFence` command-buffer segmentation |
| [metal2-baseline.md](rdna4/metal2-baseline.md) | Metal 2 runtime baseline, capability contracts, and null-descriptor fallback |
| [metal2-matrix.md](rdna4/metal2-matrix.md) | Metal 2 (`Mac2` / MSL 2.0 to 2.1) feature, limit, pixel-format, and large-memory matrix |
| [metal3-matrix.md](rdna4/metal3-matrix.md) | Metal 3 (`AMD 6000-series` parity) feature, limit, sparse/PRT, mesh, and ray tracing matrix |
| [metal4-matrix.md](rdna4/metal4-matrix.md) | Metal 4 (`MTLGPUFamilyMetal4`, MSL 4.0) capability and acceptance matrix |
| [display-mall-and-power-research.md](rdna4/display-mall-and-power-research.md) | Primary-source research on GFXOFF, HDMI/multi-display DPMS, CRB/DET, `dcn_4_0_1_dmcub`, DML2.1, FAMS2, and Display MALL |
| [dml21-offline-prerequisites.md](rdna4/dml21-offline-prerequisites.md) | DCN 4.01 DML2.1 host solver comparison and x86_64 kernel FPU boundary |
| [STRUCTURE.md](../src/garnet-metal/STRUCTURE.md) | Module layout of `src/garnet-metal/` |
| [TESTING.md](../src/garnet-metal/tests/TESTING.md) | Host regression suites, offline gates, and live verification modes for `GarnetMetal` |
| [argument-summary/README.md](../src/garnet-metal/argument-summary/README.md) | Compute-assisted argument-buffer pointer summary shader and bridge API |
| [src/garnet-display-audio/README.md](../src/garnet-display-audio/README.md) | DP/HDMI CoreAudio HAL plug-in (`GarnetDisplayAudio.driver`) and kernel `GarnetHDAU` |
| [src/garnet-media-ext/README.md](../src/garnet-media-ext/README.md) | System-wide AV1/VP9 MediaExtension decoder (`GarnetVideoDecoder.appex`) |
| [src/garnet-va-gva/README.md](../src/garnet-va-gva/README.md) | Legacy AppleGVA H.264/HEVC bridge (`GarnetVADriver.bundle`) |
| [src/garnet-fx/README.md](../src/garnet-fx/README.md) | Native MetalFX provider ABI, FSR 3.1/FSR 4 routing, and WMMA tests |
| [src/garnet-afmf/README.md](../src/garnet-afmf/README.md) | Opt-in Vulkan 1.4 optical-flow frame-generation layer (`VK_LAYER_GARNET_afmf`) |
| [sdk/README.md](../sdk/README.md) | Public C11 ABI (`v1`) and `.garnetfx` bundle contract for external FX plugins |
| [docs/adr/0001-defer-vcn5-native-decode.md](adr/0001-defer-vcn5-native-decode.md) | Architecture decision record on deferring native VCN 5.0 decode in favor of Vulkan Video |
| [third-party/fidelityfx-fsr3/README.md](../third-party/fidelityfx-fsr3/README.md) | Pinned FidelityFX FSR 3.1 shader and host-library build instructions |
| [deps/deps.lock](../deps/deps.lock) | Pinned Mesa RADV Darwin and metal2vulkan forks; see [BUILDING.md](../BUILDING.md) for setup |
| [tests/radv/](../tests/radv/) | RADV host ABI, runtime, and selector tests against the pinned Mesa checkout |
