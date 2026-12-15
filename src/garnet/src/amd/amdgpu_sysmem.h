// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Wired contiguous system-memory DMA allocator and EFI RAM-top ceiling
// accessor for x86_64 macOS kernel builds.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <IOKit/IOReturn.h>

#include "garnet_dma_mapper.h"

class IOBufferMemoryDescriptor;

namespace amdgpu {

struct SysMem {
    IOBufferMemoryDescriptor *md   { nullptr };
    GarnetDmaMapping          dma  {};
    void                     *cpu  { nullptr };
    uint64_t                  bus  { 0 };
    uint64_t                  size { 0 };

    bool valid() const { return cpu != nullptr && bus != 0ull && size != 0ull; }
};

kern_return_t sysmem_alloc(SysMem &out, uint64_t bytes, uint64_t alignment = 4096ull);
void          sysmem_free(SysMem &m);

// Evaluates the EFI memory map once at boot via ramtop_pure.h so DMA/host
// import guards know the exact upper DRAM ceiling and per-descriptor RAM bounds.
void     sysmem_ramtop_init();
uint64_t sysmem_ramtop_derived_or_zero();
bool     sysmem_ramtop_range_allowed(uint64_t phys, uint64_t len);

static inline void sysmem_wmb() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("sfence" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline void sysmem_rmb() {
#if defined(__x86_64__) || defined(__i386__)
    __asm__ __volatile__("lfence" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
}

} // namespace amdgpu
