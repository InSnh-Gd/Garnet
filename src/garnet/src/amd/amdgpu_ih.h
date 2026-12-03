// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_ih.h) adapted for macOS kernel SysMem and MSI ring drain.

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"

namespace amdgpu {

constexpr uint32_t kIHRingDefaultBytes = 256u * 1024u;
constexpr uint32_t kIHEntryDwords      = 8u;
constexpr uint32_t kIHEntryBytes       = kIHEntryDwords * 4u;

// OSSSYS v7.0.0 register dword offsets (osssys_7_0_0_offset.h, BASE_IDX 0).
namespace IHRegs {
    constexpr uint32_t IH_RB_CNTL                 = 0x0080u;
    constexpr uint32_t IH_RB_RPTR                 = 0x0081u;
    constexpr uint32_t IH_RB_WPTR                 = 0x0082u;
    constexpr uint32_t IH_RB_BASE                 = 0x0083u;
    constexpr uint32_t IH_RB_BASE_HI              = 0x0084u;
    constexpr uint32_t IH_RB_WPTR_ADDR_HI         = 0x0085u;
    constexpr uint32_t IH_RB_WPTR_ADDR_LO         = 0x0086u;
    constexpr uint32_t IH_DOORBELL_RPTR           = 0x0087u;
    constexpr uint32_t IH_STORM_CLIENT_LIST_CNTL  = 0x00AAu;
    constexpr uint32_t IH_INT_FLOOD_CNTL          = 0x00D5u;
    constexpr uint32_t IH_MSI_STORM_CTRL          = 0x00F1u;
}

// OSSSYS v7.0.0 field shifts (osssys_7_0_0_sh_mask.h).
constexpr uint32_t kIH_RB_CNTL__RB_ENABLE__SHIFT            = 0u;
constexpr uint32_t kIH_RB_CNTL__RB_SIZE__SHIFT              = 1u;
constexpr uint32_t kIH_RB_CNTL__WPTR_WRITEBACK_ENABLE__SHIFT = 8u;
constexpr uint32_t kIH_RB_CNTL__WPTR_OVERFLOW_ENABLE__SHIFT = 16u;
constexpr uint32_t kIH_RB_CNTL__ENABLE_INTR__SHIFT          = 17u;
constexpr uint32_t kIH_RB_CNTL__MC_SNOOP__SHIFT             = 20u;
constexpr uint32_t kIH_RB_CNTL__RPTR_REARM__SHIFT           = 21u;
constexpr uint32_t kIH_RB_CNTL__MC_SPACE__SHIFT             = 28u;
constexpr uint32_t kIH_RB_CNTL__WPTR_OVERFLOW_CLEAR__SHIFT  = 31u;
constexpr uint32_t kIH_RB_CNTL_MC_SPACE_BUS_ADDR            = 2u;

constexpr uint32_t kIH_RB_WPTR__RB_OVERFLOW__SHIFT          = 0u;
constexpr uint32_t kIH_STORM_CLIENT_LIST_CNTL__CLIENT18_IS_STORM_CLIENT__SHIFT = 18u;
constexpr uint32_t kIH_INT_FLOOD_CNTL__FLOOD_CNTL_ENABLE__SHIFT                = 3u;
constexpr uint32_t kIH_MSI_STORM_CTRL__DELAY__SHIFT                            = 0u;

struct IHEntry {
    uint32_t client_id    = 0;
    uint32_t src_id       = 0;
    uint32_t ring_id      = 0;
    uint32_t vmid         = 0;
    uint32_t vmid_src     = 0;
    uint64_t timestamp    = 0;
    uint32_t pasid        = 0;
    uint32_t node_id      = 0;
    uint32_t src_data[4]  = {};
};

using IHDispatchFn = void (*)(const IHEntry &entry, void *user);

struct IHContext {
    bool     inited          = false;
    bool     enabled         = false;
    bool     enable_cpu_intr = false;
    SysMem   ring_mem {};
    SysMem   wptr_mem {};
    uint64_t ring_bus        = 0;
    uint32_t *ring_cpu       = nullptr;
    uint64_t wptr_shadow_bus = 0;
    volatile uint32_t *wptr_shadow_cpu = nullptr;
    uint32_t ring_size_bytes  = 0;
    uint32_t ring_size_dwords = 0;
    uint32_t ptr_mask         = 0;
    uint32_t rptr             = 0;
    uint64_t entries_seen     = 0;
    uint64_t overflows_seen   = 0;
};

kern_return_t ih_init(DeviceContext &dev, IHContext &ih);
void          ih_release(IHContext &ih);
kern_return_t ih_toggle(const DeviceContext &dev, IHContext &ih, bool enable);
kern_return_t ih_enable_ring(const DeviceContext &dev, IHContext &ih);
kern_return_t ih_program_msi_storm(const DeviceContext &dev, const IHContext &ih);
kern_return_t ih_init_full(DeviceContext &dev, IHContext &ih);
void          ih_fini(const DeviceContext &dev, IHContext &ih);
uint32_t      ih_drain(const DeviceContext &dev, IHContext &ih,
                       IHDispatchFn dispatch, void *user);
uint32_t      ih_poll(const DeviceContext &dev, IHContext &ih,
                      IHEntry *outEntries, uint32_t maxEntries,
                      uint32_t timeoutMs = 0);

} // namespace amdgpu
