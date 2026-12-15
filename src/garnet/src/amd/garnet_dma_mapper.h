// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// garnet_dma_mapper.h: Kernel AppleVTD (IOMapper) binding, persistent
// IODMACommand::kMapped mapping lifecycle, hang-quarantine accounting,
// and A/B DMA/readback telemetry interface.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <IOKit/IOReturn.h>

#include "garnet_dma_mapper_pure.h"
#include "native_hostimport_pure.h"

class IODMACommand;
class IOMapper;
class IOMemoryDescriptor;
class IOPCIDevice;

namespace amdgpu {

// Initialize global GPU PCI Function 0 DMA mapper context once during
// GarnetDriver::start() (before any sysmem_alloc / ring / BO allocation).
// Calls IOMapper::checkForSystemMapper() and IOMapper::copyMapperForDevice(pciDev).
// Fails closed (kIOReturnNotPermitted) if garnet-iommu=0 while AppleVTD is active.
kern_return_t dma_mapper_init(IOPCIDevice *pciDev);

// Release global mapper reference during GarnetDriver::stop() / failure unwind
// (only when teardown is not quarantined).
void dma_mapper_teardown();

// Query active AppleVTD/IOMapper status for IORegistry publishing and guards.
bool                      dma_mapper_is_active();
bool                      dma_mapper_is_domain_bound();
bool                      dma_mapper_use_ramtop();
garnet_dma::DmaMapperMode dma_mapper_mode();
const char               *dma_mapper_name();
uint64_t                  dma_mapper_s3_epoch();
uint64_t                  dma_mapper_bump_s3_epoch();

// Persistent DMA mapping holding a prepared IODMACommand::kMapped across the
// full hardware lifetime of a DMA buffer. Never calls complete() early after
// gen64IOVMSegments(); never runs prepare()/complete() under Ranks 0..4 or
// interrupt/CommandGate contexts.
struct GarnetDmaMapping {
    IODMACommand *cmd            { nullptr };
    uint64_t     *pages          { nullptr };
    uint32_t      pageCount      { 0u };
    uint32_t      pageAllocCap   { 0u };
    uint64_t      contiguousIova { 0ull };
    uint64_t      mappedBytes    { 0ull };
    uint64_t      s3Epoch        { 0ull };
    bool          iommuMapped    { false };
    bool          prepared       { false };

    bool valid() const {
        return prepared && mappedBytes != 0ull && (contiguousIova != 0ull || (pages != nullptr && pageCount != 0u));
    }

    // Map a physically/IOVA-contiguous DMA buffer persistently.
    // Enforces addressBits ceiling and alignment; enforces EFI ramtop when
    // AppleVTD is inactive; fails closed with zero physical bypass when active.
    kern_return_t mapContiguous(IOMemoryDescriptor *md,
                                uint64_t bytes,
                                uint64_t alignment = garnet_dma::kGpuPageSize,
                                uint8_t addressBits = garnet_dma::kGpuDmaAddressBits);

    // Map an arbitrary (possibly non-contiguous) descriptor slice [offsetBytes, offsetBytes+bytes)
    // persistently and populate pages[0..pageCount-1] with 4 KiB-aligned IOVAs
    // (or validated physical page addresses when AppleVTD is inactive).
    kern_return_t mapScatterGather(IOMemoryDescriptor *md,
                                   uint64_t offsetBytes,
                                   uint64_t bytes,
                                   uint8_t addressBits = garnet_dma::kGpuDmaAddressBits,
                                   bool checkPciBars = false,
                                   const rdna4native::s1c::PciBar *pciBars = nullptr,
                                   uint32_t pciBarCount = 0u,
                                   uint64_t dramTop = 0ull);

    // Complete and release the persistent IODMACommand + page array.
    // When quarantine == true (GPU HUNG / failed TLB flush), retains the IOVA
    // mapping in quarantine to prevent post-unmap DMAR UAF.
    void release(bool quarantine = false);
};

// ---- A/B Readback & Paging Telemetry Recorders ----
void dma_telemetry_reset();
void dma_telemetry_note_readback(bool ok, bool usedBounce);
void dma_telemetry_note_sdma_copy_ns(uint64_t ns);
void dma_telemetry_note_cpu_copy_ns(uint64_t ns);
void dma_telemetry_note_tlb_flush();
void dma_telemetry_note_tlb_flush_skipped();
void dma_telemetry_note_vm_fault();
void dma_telemetry_update_cache_stats(uint64_t lruHits, uint64_t lruMisses,
                                      uint64_t lruEvictions, uint64_t lruCachedBytes,
                                      uint32_t lruCachedEntries,
                                      uint32_t gartSlotsTotal, uint32_t gartSlotsInUse);
void dma_telemetry_snapshot(garnet_dma::DmaTelemetrySnapshot *out);

} // namespace amdgpu
