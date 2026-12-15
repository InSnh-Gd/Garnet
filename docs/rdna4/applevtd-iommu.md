# Native AppleVTD (`IOMapper`) DMA & GPUVM Architecture

> **Verification Status**: Linux offline ASan+UBSan pure state-machine tests, `tools/emu/rdna4` virtual multi-domain IOMMU/DMAR trap tests, and unsigned MacKernelSDK `Garnet.kext` + `GarnetHDAU.kext` (`LATEBIND=0` & `1`) cross-builds are verified. Live bare-metal RX 9060 XT AppleVTD OFF vs ON (`DisableIoMapper=false`) A/B verification (12,288-iteration 4K readback, dual-display, VCN5, HDAU audio, S3 sleep/wake) is **`UNTESTED / RELEASE-BLOCKING`**.

## 1. Device-Level `IOMapper` Binding (PCI Function 0 & Function 1)

Both `GarnetDriver` (PCI Function 0 GPU) and `GarnetHDAU` (PCI Function 1 `1002:ab40` HDMI/DP audio) independently bind their own per-device `IOMapper` so multi-DRHD platforms incur zero cross-domain DMAR faults:

1. Call `IOMapper::checkForSystemMapper()` to resolve the XNU early-boot sentinel before inspecting `IOMapper::gSystem` or `IOMapper::copyMapperForDevice(pciDev)`.
2. Immediately call `release()` on any retained `IOMapper*` returned by `IOMapper::copyMapperForDevice()` as soon as `IODMACommand::withSpecification(..., IODMACommand::kMapped, ..., mapper, nullptr)` retains its own reference (zero retain leaks).
3. **Default-ON + Strict Fail-Closed**:
   - When macOS activates AppleVTD (`IOMapper::gSystem != nullptr` or `copyMapperForDevice(pciDev) != nullptr`), native IOVA DMA is enabled by default (`garnet-iommu=1`).
   - Passing `garnet-iommu=0` while AppleVTD is active **fails closed** (refuses driver load with `kIOReturnNotPermitted` rather than falling back to raw physical DMA addresses).
   - When AppleVTD is active, `GarnetDmaMapping` enforces the 44-bit GFX12 DMA mask and skips physical-DRAM-only EFI `ramtop` / PCI-BAR address rejections (IOVAs are DRHD virtual addresses). When AppleVTD is inactive, the exact same `IODMACommand::kMapped` path retains the EFI `ramtop` and PCI-BAR physical exclusion guard.
4. Both services publish IORegistry telemetry: `Garnet,IommuActive`, `Garnet,IommuDomainBound`, `Garnet,IommuMapperName`, and `Garnet,IommuStatus`.

## 2. Persistent `IODMACommand::kMapped` Lifecycle & Lock Order

- **Persistent lifetime**: Every DMA allocation (`amdgpu::SysMem` rings/WB/IH/MES/CP/SDMA/Timeline/dummy page, `GarnetAccelLink` stamp page, `GarnetHDAU` CORB/RIRB/PCM/BDL, client `kBoGtt` / `kBoHost` `b.hpages`, S3 VRAM eviction/restore staging, and `GarnetSharedVramBo` paging) keeps its `IODMACommand::kMapped` persistently `prepared` until hardware DMA has quiesced.
- **Strict lock order**: `IODMACommand::prepare()` and `IODMACommand::complete()` never run in interrupt context, on a CommandGate, or while holding Ranks 0–4 (`ScopedGfxOffGuard`, `Session::lock`, `gSessionTableLock`, `gVramPoolLock`, `gVmidLock`, ring locks, or leaf locks).
- **Hang quarantine**: On GPU `HUNG` or failed TLB invalidation (`kRelLeak`), `GarnetDmaMapping::release(/*quarantine=*/true)` retains the active IOVA mapping in quarantine instead of calling `complete()`, preventing post-unmap DMAR UAF.

## 3. Expanded 1 GiB VMID 0 Multi-Slot GART + Bounded LRU IOVA Cache + S3 Eviction

- `gmc_v12_0.cpp` expands VMID 0 GART from 256 MiB (`512 KiB` PT) to **1 GiB** (`2 MiB` PT at `vramBase + 0x00700000`, `scratch` at `+0x00900000`, `PDB0` at `+0x00901000`, leaving 5 MiB clearance before `kSMUDriverTableVRAMOffset = 0x00E00000`).
- `garnet_ioaccel_res.cpp` replaces the single serialized 16 MiB `gIoAccelStageLock` window with:
  - **`GartSlotAllocator`**: up to `32 × 16 MiB = 512 MiB` concurrent VMID 0 paging slots (preserving `>= 64 MiB` headroom for static rings, 256-session fence windows, UMQ GART, and S3 staging) with generational lazy TLB invalidation (0 TLB flushes on unmap; warm slot hits skip both PTE writes and TLB flushes).
  - **`LruIovaCache`**: globally bounded (`256` entries / `256 MiB` cap) persistent `GarnetDmaMapping` cache for hot `GarnetSharedVramBo` IOSurfaces, with in-flight pin counts and lock-free victim eviction.
  - **S3 suspend eviction**: `ioaccel_res::s3_evict_iova_cache()` bumps the monotonic `s3Epoch`, rewrites dummy PTEs and flushes VMID 0, resets all GART slots, and completes/releases every cached IOVA strictly outside locks before VRAM eviction so zero stale IOVAs survive S3.
  - Emergency `bar0_fallback_transfer` guardrail remains permanently intact.

## 4. A/B Telemetry & Bare-Metal Acceptance Commands

```bash
# Inspect live AppleVTD status, persistent mapping counts, LRU hit rate, and readback latencies
sudo garnettest accel dmastat
sudo garnettest accel dmastat reset

# Execute 12,288-iteration 4 KiB VRAM->sysmem readback A/B benchmark (AppleVTD OFF vs ON)
sudo garnettest accel dmabench --iters 12288 --size 4k
```

Target bare-metal acceptance criteria under AppleVTD ON (`DisableIoMapper=false`):
- `Garnet,IommuActive = Yes` on both `GarnetDriver` (Func 0) and `GarnetHDAU` (Func 1)
- `0` DMAR faults, `0` GPU VM faults (`vmFault=0`), `0` `IRQFaults`
- `dmabench --iters 12288 --size 4k`: `failed == 0`, `bounceFallback == 0`, `CPU Bounce Latency total == 0.000 ms`
