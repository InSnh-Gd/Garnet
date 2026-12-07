// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// BAR2 doorbell aperture initialization and RDNA4 (soc24) doorbell index map
// (matching Linux drivers/gpu/drm/amd/amdgpu/soc24.c + amdgpu_doorbell.h).

#include "amdgpu_doorbell.h"
#include "amdgpu_log.h"
#include "mes_umq_pure.h"

namespace amdgpu {

kern_return_t doorbell_init(DeviceContext &dev, DoorbellState &db) {
    if (!dev.bar2 || dev.bar2Size == 0) {
        DOORBELL_LOG("BAR2 doorbell aperture not mapped");
        return kIOReturnNotReady;
    }

    const bool legacy = db.index.legacy_map;

    db.base = dev.bar2Phys;
    db.size = dev.bar2Size;

    DoorbellIndex idx {};
    idx.legacy_map = legacy;
    if (legacy) {
        idx.kiq                 = 0x000u;
        idx.mec_ring0           = 0x008u;
        for (uint32_t i = 0; i < 8u; ++i) idx.mec_ring[i] = 0x008u + i;
        idx.gfx_ring0           = 0x000u;
        idx.gfx_ring1           = 0x001u;
        idx.sdma_engine[0]      = 0x002u;
        idx.sdma_engine[1]      = 0x003u;
        idx.sdma_engine[2]      = 0x004u;
        idx.sdma_engine[3]      = 0x005u;
        idx.sdma_doorbell_range = 8u;
        idx.ih                  = 0x006u;
        idx.mes_ring0           = 0x007u;
        idx.mes_ring1           = 0x009u;
        idx.compute             = 0x008u;
        idx.userqueue_end       = 0x08Au;
        idx.gfx_userqueue_start = 0x08Du;
        idx.gfx_userqueue_end   = 0x0FFu;
        idx.vcn_ring0_1         = 0x188u;
        idx.max_assignment      = 0x190u << 1;
    } else {
        // soc24_init_doorbell_index (AMDGPU_NAVI10_DOORBELL_ASSIGNMENT):
        // 64-bit QWORD slot indices; hardware dword index = slot << 1.
        idx.kiq                 = 0x000u;
        idx.mec_ring0           = 0x003u;
        for (uint32_t i = 0; i < 8u; ++i) idx.mec_ring[i] = 0x003u + i;
        idx.mes_ring0           = 0x00Bu;
        idx.mes_ring1           = 0x00Cu;
        idx.compute             = 0x00Du;
        idx.userqueue_end       = 0x08Au;
        idx.gfx_ring0           = 0x08Bu;
        idx.gfx_ring1           = 0x08Cu;
        idx.gfx_userqueue_start = 0x08Du;
        idx.gfx_userqueue_end   = 0x0FFu;
        idx.sdma_engine[0]      = 0x100u;
        idx.sdma_engine[1]      = 0x10Au;
        idx.sdma_engine[2]      = 0x114u;
        idx.sdma_engine[3]      = 0x11Eu;
        idx.sdma_doorbell_range = 20u;
        idx.mes_aggregated[0]   = 0x140u;
        idx.mes_aggregated[1]   = 0x142u;
        idx.mes_aggregated[2]   = 0x144u;
        idx.mes_aggregated[3]   = 0x146u;
        idx.mes_aggregated[4]   = 0x148u;
        idx.ih                  = 0x178u;
        idx.vcn_ring0_1         = 0x188u;
        idx.max_assignment      = 0x190u << 1;
    }

    const uint64_t requiredBytes = (static_cast<uint64_t>(idx.max_assignment) + 2ull) * 4ull;
    if (dev.bar2Size < requiredBytes) {
        DOORBELL_LOG("BAR2 size %#llx too small (need %#llx)",
                     static_cast<unsigned long long>(dev.bar2Size),
                     static_cast<unsigned long long>(requiredBytes));
        return kIOReturnNoSpace;
    }

    // Extend userqueue upper bounds across BAR2 pages 1..maxUmqPages (clamped to bar2Size
    // and the GFX12 CP doorbell register mask) while keeping kernel doorbells inside Page 0.
    idx.userqueue_end     = garnet_umq_cp_doorbell_upper_qword(dev.bar2Size, idx.userqueue_end);
    idx.gfx_userqueue_end = garnet_umq_cp_doorbell_upper_qword(dev.bar2Size, idx.gfx_userqueue_end);

    db.index = idx;
    const uint64_t maxBar2Dwords = dev.bar2Size / 4ull;
    uint32_t kernelCount = idx.max_assignment + 1u;
    if (static_cast<uint64_t>(kernelCount) > maxBar2Dwords) {
        kernelCount = static_cast<uint32_t>(maxBar2Dwords);
    }
    db.num_kernel_doorbells = kernelCount;
    dev.doorbell = db;

    DOORBELL_LOG("ready: bar2Phys=%#llx size=%#llx kernel_doorbells=%u (%s)",
                 static_cast<unsigned long long>(db.base),
                 static_cast<unsigned long long>(db.size),
                 db.num_kernel_doorbells,
                 legacy ? "legacy" : "soc24");
    return kIOReturnSuccess;
}

} // namespace amdgpu
