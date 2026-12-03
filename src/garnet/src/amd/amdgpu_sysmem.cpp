// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Kernel contiguous system-memory DMA allocator and EFI RAM-top derivation.

#include "amdgpu_sysmem.h"
#include "amdgpu_log.h"
#include "ramtop_pure.h"

#ifdef KERNEL
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <pexpert/pexpert.h>
#include <pexpert/i386/boot.h>
#endif

#define SYSMEM_LOG(fmt, ...) AMDGPU_LOG("sysmem", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

constexpr uint64_t kGpuDmaCeiling = (1ull << 44); // 44-bit GFX12 DMA address mask

uint32_t     gRamTopDone    = 0u;
uint64_t     gRamTopDerived = 0ull;
rdna4_rt_res gRamTopRes     {};

} // namespace

void sysmem_ramtop_init() {
    if (gRamTopDone != 0u) {
        return;
    }

    gRamTopRes = rdna4_rt_res {};
    gRamTopRes.reason = RDNA4_RT_NO_MAP;
    gRamTopRes.value = RDNA4_RT_LEGACY_TOP;
    gRamTopDerived = 0ull;

#ifdef KERNEL
    const boot_args *ba = static_cast<const boot_args *>(PE_state.bootArgs);
    if (!ba || ba->MemoryMap == 0u || ba->MemoryMapSize == 0u || ba->MemoryMapDescriptorSize == 0u) {
        gRamTopDone = 1u;
        SYSMEM_LOG("ramtop: bootArgs memory map unavailable, using floor %#llx",
                   static_cast<unsigned long long>(gRamTopRes.value));
        return;
    }

    const uint64_t mapPhys = static_cast<uint64_t>(ba->MemoryMap);
    const uint64_t mapBytes = static_cast<uint64_t>(ba->MemoryMapSize);
    if (!rdna4_rt_map_addr_ok(mapPhys, mapBytes)) {
        gRamTopRes.reason = RDNA4_RT_BAD_HEADER;
        gRamTopDone = 1u;
        SYSMEM_LOG("ramtop: EFI memory map phys=%#llx bytes=%#llx rejected",
                   static_cast<unsigned long long>(mapPhys),
                   static_cast<unsigned long long>(mapBytes));
        return;
    }

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(mapPhys),
        static_cast<IOByteCount>(mapBytes),
        kIODirectionIn);
    if (!md) {
        gRamTopDone = 1u;
        return;
    }
    IOMemoryMap *map = md->map();
    if (!map) {
        md->release();
        gRamTopDone = 1u;
        return;
    }

    rdna4_rt_map input {};
    input.desc = reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
    input.bytes = mapBytes;
    input.desc_size = ba->MemoryMapDescriptorSize;
    input.phys_mem = static_cast<uint64_t>(ba->PhysicalMemorySize);
    input.floor = RDNA4_RT_LEGACY_TOP;

    const uint32_t reason = rdna4_rt_eval(&input, &gRamTopRes);
    map->release();
    md->release();

    if (reason == RDNA4_RT_OK) {
        gRamTopDerived = gRamTopRes.value;
    }
    SYSMEM_LOG("ramtop: %s (value=%#llx derived=%#llx descs=%u ram=%u dev=%u ranges=%u)",
               rdna4_rt_reason_name(reason),
               static_cast<unsigned long long>(gRamTopRes.value),
               static_cast<unsigned long long>(gRamTopDerived),
               gRamTopRes.descs, gRamTopRes.ram_descs, gRamTopRes.dev_descs,
               gRamTopRes.ram_range_count);
#endif
    __atomic_store_n(&gRamTopDone, 1u, __ATOMIC_RELEASE);
}

uint64_t sysmem_ramtop_derived_or_zero() {
    return (__atomic_load_n(&gRamTopDone, __ATOMIC_ACQUIRE) != 0u &&
            gRamTopRes.reason == RDNA4_RT_OK)
               ? gRamTopDerived
               : 0ull;
}

bool sysmem_ramtop_range_allowed(uint64_t phys, uint64_t len) {
    if (__atomic_load_n(&gRamTopDone, __ATOMIC_ACQUIRE) == 0u ||
        gRamTopRes.reason != RDNA4_RT_OK) {
        return true; // Caller falls back to gHostDramTop + PCI BAR guard when EFI map absent
    }
    return rdna4_rt_range_in_ram(&gRamTopRes, phys, len) != 0;
}

kern_return_t sysmem_alloc(SysMem &out, uint64_t bytes, uint64_t alignment) {
    out = SysMem {};
    if (bytes == 0ull) {
        return kIOReturnBadArgument;
    }
    if (alignment < 4096ull) {
        alignment = 4096ull;
    }
    if ((alignment & (alignment - 1ull)) != 0ull) {
        return kIOReturnBadArgument;
    }
    if (bytes > UINT64_MAX - (alignment - 1ull)) {
        return kIOReturnBadArgument;
    }
    const uint64_t rounded = (bytes + alignment - 1ull) & ~(alignment - 1ull);

#ifdef KERNEL
    const uint64_t alignMask = ~(alignment - 1ull);
    const uint64_t physMask = alignMask & (kGpuDmaCeiling - 1ull);

    IOBufferMemoryDescriptor *md = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous | kIOMemoryMapperNone,
        static_cast<mach_vm_size_t>(rounded),
        static_cast<mach_vm_address_t>(physMask));
    if (!md) {
        return kIOReturnNoMemory;
    }

    const kern_return_t prep = md->prepare(kIODirectionInOut);
    if (prep != kIOReturnSuccess) {
        md->release();
        return prep;
    }

    void *cpu = md->getBytesNoCopy();
    if (!cpu) {
        md->complete(kIODirectionInOut);
        md->release();
        return kIOReturnNoMemory;
    }

    IODMACommand *dma = IODMACommand::withSpecification(
        kIODMACommandOutputHost64,
        44,
        0,
        IODMACommand::kMapped,
        0,
        static_cast<UInt32>(alignment));
    if (!dma) {
        md->complete(kIODirectionInOut);
        md->release();
        return kIOReturnNoMemory;
    }

    kern_return_t kr = dma->setMemoryDescriptor(md, false);
    if (kr != kIOReturnSuccess) {
        dma->release();
        md->complete(kIODirectionInOut);
        md->release();
        return kr;
    }

    kr = dma->prepare(0, rounded);
    if (kr != kIOReturnSuccess) {
        dma->clearMemoryDescriptor(false);
        dma->release();
        md->complete(kIODirectionInOut);
        md->release();
        return kr;
    }

    UInt64 offset = 0;
    IODMACommand::Segment64 seg {};
    UInt32 numSegs = 1;
    kr = dma->gen64IOVMSegments(&offset, &seg, &numSegs);
    dma->complete();
    dma->clearMemoryDescriptor(false);
    dma->release();

    if (kr != kIOReturnSuccess || numSegs != 1 || seg.fLength < rounded ||
        seg.fIOVMAddr == 0ull || (seg.fIOVMAddr & (alignment - 1ull)) != 0ull ||
        seg.fIOVMAddr >= kGpuDmaCeiling || rounded > (kGpuDmaCeiling - seg.fIOVMAddr)) {
        md->complete(kIODirectionInOut);
        md->release();
        return (kr != kIOReturnSuccess) ? kr : kIOReturnNotAligned;
    }

    // Clamp against EFI-derived per-descriptor RAM bounds when available to refuse non-DRAM ranges.
    if (!sysmem_ramtop_range_allowed(seg.fIOVMAddr, rounded)) {
        md->complete(kIODirectionInOut);
        md->release();
        return kIOReturnNotAligned;
    }

    bzero(cpu, static_cast<size_t>(rounded));
    out.md = md;
    out.cpu = cpu;
    out.bus = seg.fIOVMAddr;
    out.size = rounded;
    return kIOReturnSuccess;
#else
    (void)rounded;
    return kIOReturnUnsupported;
#endif
}

void sysmem_free(SysMem &m) {
#ifdef KERNEL
    if (m.md) {
        m.md->complete(kIODirectionInOut);
        m.md->release();
    }
#endif
    m = SysMem {};
}

} // namespace amdgpu
