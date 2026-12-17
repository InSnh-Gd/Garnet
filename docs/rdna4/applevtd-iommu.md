# AppleVTD (`IOMapper`) DMA, 1 GiB `VMID 0` GART, and platform IOMMU behavior

> **Verification Status**:
> - **Offline verification**: Linux ASan+UBSan pure state-machine tests, `tools/emu/rdna4` virtual multi-domain IOMMU/DMAR trap tests, and unsigned MacKernelSDK `Garnet.kext` + `GarnetHDAU.kext` (`LATEBIND=0` and `1`) cross-builds pass.
> - **AMD AM5 live verification (zero-IOMMU physical passthrough)**: Live-verified on RX 9060 XT on AMD AM5 with `Garnet,IommuStatus = "off-no-iommu"` (`dmabench 12,288/12,288`, `p50 = 30.18 us`, `p95 = 32.18 us`, `bounceFallback = 0`, `vmFault = 0`; `0.2.7b1` desktop soak `799/799` zero-bounce readbacks with `0` bounce fallbacks and `0` VM faults). This verifies the `IODMACommand::kMapped` physical-passthrough path and the 1 GiB `VMID 0` GART, not hardware IOMMU address remapping.
> - **Intel VT-d (`DMAR`) live verification**: **`UNTESTED / RELEASE-BLOCKING`** for bare-metal Intel `AppleVTD` sign-off. Live Intel bare-metal A/B verification (AppleVTD OFF vs ON with `DisableIoMapper = false`, covering `dmabench`, dual-display, VCN 5.0, `GarnetHDAU` audio, and S3 sleep/wake) has not been run yet.

## 1. Platform IOMMU reality on macOS (Intel VT-d vs AMD-Vi)

macOS `AppleVTD` only drives Intel VT-d (ACPI `DMAR`). macOS has no native AMD-Vi (ACPI `IVRS`) IOMMU driver.

On AMD platforms (including AM5, even when BIOS IOMMU is enabled and OpenCore sets `DisableIoMapper = false`), `IOMapper::gSystem` and `IOMapper::copyMapperForDevice(pciDev)` remain `nullptr`. Garnet reports `Garnet,IommuActive = false` and `Garnet,IommuStatus = "off-no-iommu"`, and `IODMACommand::kMapped` returns raw host physical addresses (PA), not hardware-remapped IOVAs.

Garnet's unified `IODMACommand::kMapped` + 1 GiB `VMID 0` GART path serves two distinct runtime modes:

- **Intel hosts with `AppleVTD` active (`DisableIoMapper = false`)**: Real hardware IOVA compatibility through per-device `IOMapper` binding so `Garnet.kext` (PCI Function 0) and `GarnetHDAU.kext` (PCI Function 1) can coexist with VT-d-dependent NICs and peripherals without DMAR faults. Hardware VT-d adds two-level address translation overhead (GPUVM/GART translation plus DRHD I/O page walks and IOTLB misses). It exists for DMA isolation and peripheral compatibility, and does not increase GPU performance. Bare-metal Intel VT-d remains **`UNTESTED`**.
- **AMD hosts and VT-d-off Intel hosts (`Garnet,IommuStatus = "off-no-iommu"`)**: Zero-IOMMU physical passthrough (no VT-d translation overhead) paired with the expanded 1 GiB `VMID 0` GART (`32 x 16 MiB` concurrent paging slots, lazy generational TLB invalidation, 256-entry / 256 MiB persistent DMA mapping LRU cache, hang quarantine, and S3 teardown safety). This mode is live-verified on AMD AM5 (`0` CPU bounce fallbacks, `0` VM faults).

## 2. Device-level `IOMapper` binding (PCI Function 0 and Function 1)

Both `GarnetDriver` (PCI Function 0 GPU) and `GarnetHDAU` (PCI Function 1 `1002:ab40` HDMI/DP audio) independently bind their own per-device `IOMapper` so multi-DRHD Intel VT-d platforms incur zero cross-domain DMAR faults:

1. Call `IOMapper::checkForSystemMapper()` to resolve the XNU early-boot sentinel before inspecting `IOMapper::gSystem` or `IOMapper::copyMapperForDevice(pciDev)`.
2. Retain the bound mapper across the full lifetime of `IODMACommand` allocations (releasing `copyMapperForDevice()` references cleanly on teardown with zero retain leaks).
3. **Default-ON + Strict Fail-Closed**:
   - When macOS activates an `IOMapper` (`IOMapper::gSystem != nullptr` or `copyMapperForDevice(pciDev) != nullptr`), hardware IOVA DMA is enabled by default (`garnet-iommu=1`).
   - Passing `garnet-iommu=0` while an `IOMapper` is active **fails closed** (refuses driver load with `kIOReturnNotPermitted` instead of falling back to raw physical DMA addresses).
   - When an `IOMapper` is active, `GarnetDmaMapping` enforces the 44-bit GFX12 DMA mask and skips physical-DRAM-only EFI `ramtop` / PCI-BAR address rejections (returned addresses are IOMMU IOVAs, such as Intel DRHD virtual addresses). When no `IOMapper` is present (all AMD hosts and VT-d-off Intel hosts), the same `IODMACommand::kMapped` path retains the EFI `ramtop` and PCI-BAR physical exclusion guard.
4. Both services publish IORegistry telemetry: `Garnet,IommuActive`, `Garnet,IommuDomainBound`, `Garnet,IommuMapperName`, and `Garnet,IommuStatus` (`"off-no-iommu"`, `"active-system"`, `"active-device"`, or `"refused-killswitch"`).

## 3. Persistent `IODMACommand::kMapped` lifecycle and lock order

- **Persistent lifetime**: Every DMA allocation (`amdgpu::SysMem` rings/WB/IH/MES/CP/SDMA/Timeline/dummy page, `GarnetAccelLink` stamp page, `GarnetHDAU` CORB/RIRB/PCM/BDL, client `kBoGtt` / `kBoHost` `b.hpages`, S3 VRAM eviction/restore staging, and `GarnetSharedVramBo` paging) keeps its `IODMACommand::kMapped` persistently `prepared` until hardware DMA has quiesced.
- **Strict lock order**: `IODMACommand::prepare()` and `IODMACommand::complete()` never run in interrupt context, on a CommandGate, or while holding Ranks 0 to 4 (`ScopedGfxOffGuard`, `Session::lock`, `gSessionTableLock`, `gVramPoolLock`, `gVmidLock`, ring locks, or leaf locks).
- **Hang quarantine**: On GPU `HUNG` or failed TLB invalidation (`kRelLeak`), `GarnetDmaMapping::release(/*quarantine=*/true)` retains the active mapping in quarantine instead of calling `complete()`, preventing post-unmap DMA / DMAR use-after-free.

## 4. Expanded 1 GiB `VMID 0` multi-slot GART, bounded LRU cache, and S3 eviction

- `gmc_v12_0.cpp` expands `VMID 0` GART from 256 MiB (`512 KiB` PT) to **1 GiB** (`2 MiB` PT at `vramBase + 0x00700000`, `scratch` at `+0x00900000`, `PDB0` at `+0x00901000`, leaving 5 MiB clearance before `kSMUDriverTableVRAMOffset = 0x00E00000`).
- `garnet_ioaccel_res.cpp` replaces the single serialized 16 MiB `gIoAccelStageLock` window with:
  - **`GartSlotAllocator`**: up to `32 x 16 MiB = 512 MiB` concurrent `VMID 0` paging slots (preserving `>= 64 MiB` headroom for static rings, 256-session fence windows, UMQ GART, and S3 staging) with generational lazy TLB invalidation (0 TLB flushes on unmap; warm slot hits skip both PTE writes and TLB flushes).
  - **`LruIovaCache`**: globally bounded (`256` entries / `256 MiB` cap) persistent `GarnetDmaMapping` cache for hot `GarnetSharedVramBo` IOSurfaces, with in-flight pin counts and lock-free victim eviction. On `off-no-iommu` hosts this caches validated host physical page lists; on active-`IOMapper` hosts it caches hardware IOVA page lists.
  - **S3 suspend eviction**: `ioaccel_res::s3_evict_iova_cache()` bumps the monotonic `s3Epoch`, rewrites dummy PTEs and flushes `VMID 0`, resets all GART slots, and completes/releases every cached mapping strictly outside locks before VRAM eviction so zero stale mappings survive S3.
  - Emergency `bar0_fallback_transfer` guardrail remains permanently intact.

## 5. Telemetry and bare-metal acceptance commands

```bash
# Inspect live IOMMU status, persistent mapping counts, LRU hit rate, and readback latencies
sudo garnettest accel dmastat
sudo garnettest accel dmastat reset

# Execute 12,288-iteration 4 KiB VRAM->sysmem readback benchmark
sudo garnettest accel dmabench --iters 12288 --size 4k
```

Expected live results by platform:

- **AMD hosts and VT-d-off Intel hosts (live-verified on AMD AM5)**:
  - `Garnet,IommuActive = No`, `Garnet,IommuStatus = "off-no-iommu"`
  - `dmabench --iters 12288 --size 4k`: `failed == 0`, `bounceFallback == 0`, `vmFault == 0`, `CPU Bounce Latency total == 0.000 ms`
- **Intel VT-d hosts with `DisableIoMapper = false` (target acceptance criteria; currently `UNTESTED`)**:
  - `Garnet,IommuActive = Yes` (`Garnet,IommuStatus = "active-device"` or `"active-system"`) on both `GarnetDriver` (Func 0) and `GarnetHDAU` (Func 1)
  - `0` DMAR faults, `0` GPU VM faults (`vmFault = 0`), `0` `IRQFaults`
  - `dmabench --iters 12288 --size 4k`: `failed == 0`, `bounceFallback == 0`, `CPU Bounce Latency total == 0.000 ms`

## 6. Deferred future direction: standalone out-of-tree AMD-Vi (`IVRS`) `IOMapper` kext

True hardware IOMMU on AMD platforms is outside `Garnet.kext` and is deferred. Enabling hardware IOMMU on AMD macOS hosts would require a separate, standalone `IOMapper` kext (for example, an independent `AMDViMapper.kext`) that parses ACPI `IVRS` tables and registers an XNU `IOMapper` provider. Because `Garnet.kext` and `GarnetHDAU.kext` already bind through XNU's `IOMapper` API and `IODMACommand::kMapped`, a conforming out-of-tree AMD-Vi kext would work without changing Garnet's DMA layer.

If an out-of-tree AMD-Vi `IOMapper` kext is ever pursued later, minimize translation overhead with four techniques:

1. **Per-BDF DTE pass-through (`TV=0`)**: leave unrelated PCIe devices in Device Table Entry pass-through (`TV=0`) so only devices that need remapping incur translation overhead.
2. **2 MiB and 1 GiB AMD-Vi huge I/O pages**: map contiguous ranges and large DMA pools with 2 MiB and 1 GiB I/O page table entries to cut page-walk depth and IOTLB pressure.
3. **PCIe ATS and GPU ATC**: enable PCIe Address Translation Services (ATS) and GPU Address Translation Cache (ATC) where supported by the platform and GPU to cache translated mappings at the endpoint.
4. **Persistent pooled mappings with a deferred, batched IOTLB flush queue** (or **1 GiB identity mapping** when the only goal is satisfying `IOMapper`-dependent peripheral drivers): avoid synchronous per-unmap IOTLB invalidation stalls on hot DMA paths.

Even with these optimizations, macOS XNU lacks user-process `pmap` / HMM Page Request Interface (PRI) hooks for GPU shared virtual memory. An AMD-Vi `IOMapper` cannot beat IOMMU-off GPU performance; the only reasons to build one are hardware DMA isolation or compatibility with peripheral drivers that require an active `IOMapper`.
