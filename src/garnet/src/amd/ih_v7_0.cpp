// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/ih_v7_0.cpp) adapted for macOS kernel SysMem and MSI ring drain.

#include "amdgpu_ih.h"

#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_log.h"

namespace amdgpu {

namespace {

constexpr uint32_t kIH_DOORBELL_RPTR__OFFSET__SHIFT = 0u;
constexpr uint32_t kIH_DOORBELL_RPTR__OFFSET__MASK  = 0x03FFFFFFu;
constexpr uint32_t kIH_DOORBELL_RPTR__ENABLE__SHIFT = 28u;

inline uint32_t ih_log2_u32(uint32_t v) {
    uint32_t r = 0u;
    while (v >>= 1) r++;
    return r;
}

inline bool ih_doorbell_ready(const DeviceContext &dev, uint32_t *dwordIdxOut) {
    if (!dev.bar2 || dev.doorbell.num_kernel_doorbells == 0u || dev.doorbell.index.ih == 0u) {
        return false;
    }
    const uint32_t dwordIdx = dev.doorbell.index.ih << 1;
    const uint64_t byteOff = static_cast<uint64_t>(dwordIdx) * 4ull;
    if (byteOff > dev.bar2Size || (dev.bar2Size - byteOff) < 4ull) return false;
    if (dwordIdxOut) *dwordIdxOut = dwordIdx;
    return true;
}

inline bool ih_wdoorbell32(const DeviceContext &dev, uint32_t dwordIdx, uint32_t value) {
    const uint64_t byteOff = static_cast<uint64_t>(dwordIdx) * 4ull;
    if (!dev.bar2 || byteOff > dev.bar2Size || (dev.bar2Size - byteOff) < 4ull) return false;
    *reinterpret_cast<volatile uint32_t *>(dev.bar2 + byteOff) = value;
    storeFence();
    return true;
}

inline void ih_set_rptr(const DeviceContext &dev, const IHContext &ih) {
    uint32_t dbIdx = 0u;
    if (ih_doorbell_ready(dev, &dbIdx)) {
        if (ih.wptr_shadow_cpu) {
            __atomic_store_n(ih.wptr_shadow_cpu + 1, ih.rptr, __ATOMIC_RELEASE);
            sysmem_wmb();
        }
        if (ih_wdoorbell32(dev, dbIdx, ih.rptr)) return;
    }
    WREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_RPTR), ih.rptr);
}

void decode_iv(const volatile uint32_t *dw, IHEntry &e) {
    e = IHEntry {};
    const uint32_t dw0 = dw[0];
    const uint32_t dw1 = dw[1];
    const uint32_t dw2 = dw[2];
    const uint32_t dw3 = dw[3];

    e.client_id = dw0 & 0xFFu;
    e.src_id    = (dw0 >> 8) & 0xFFu;
    e.ring_id   = (dw0 >> 16) & 0xFFu;
    e.vmid      = (dw0 >> 24) & 0x0Fu;
    e.vmid_src  = (dw0 >> 31) & 0x01u;
    e.timestamp = static_cast<uint64_t>(dw1) | (static_cast<uint64_t>(dw2 & 0xFFFFu) << 32);
    e.pasid     = dw3 & 0xFFFFu;
    e.node_id   = (dw3 >> 16) & 0xFFu;
    e.src_data[0] = dw[4];
    e.src_data[1] = dw[5];
    e.src_data[2] = dw[6];
    e.src_data[3] = dw[7];
}

} // namespace

kern_return_t
ih_init(DeviceContext &dev, IHContext &ih)
{
    (void)dev;
    if (ih.inited && ih.ring_cpu != nullptr) return kIOReturnSuccess;

    const uint32_t ringBytes = kIHRingDefaultBytes;
    kern_return_t r = sysmem_alloc(ih.ring_mem, ringBytes, 4096u);
    if (r != kIOReturnSuccess || !ih.ring_mem.cpu || ih.ring_mem.bus == 0ull) {
        IH_LOG("ring alloc failed: %#x", (unsigned)r);
        sysmem_free(ih.ring_mem);
        return (r != kIOReturnSuccess) ? r : kIOReturnNoMemory;
    }

    r = sysmem_alloc(ih.wptr_mem, 4096u, 4096u);
    if (r != kIOReturnSuccess || !ih.wptr_mem.cpu || ih.wptr_mem.bus == 0ull) {
        IH_LOG("wptr shadow alloc failed: %#x", (unsigned)r);
        sysmem_free(ih.wptr_mem);
        sysmem_free(ih.ring_mem);
        return (r != kIOReturnSuccess) ? r : kIOReturnNoMemory;
    }

    memset(ih.ring_mem.cpu, 0, ringBytes);
    memset(ih.wptr_mem.cpu, 0, 4096u);

    ih.ring_bus         = ih.ring_mem.bus;
    ih.ring_cpu         = static_cast<uint32_t *>(ih.ring_mem.cpu);
    ih.wptr_shadow_bus  = ih.wptr_mem.bus;
    ih.wptr_shadow_cpu  = static_cast<volatile uint32_t *>(ih.wptr_mem.cpu);
    ih.ring_size_bytes  = ringBytes;
    ih.ring_size_dwords = ringBytes / 4u;
    ih.ptr_mask         = ringBytes - 1u;
    ih.rptr             = 0u;
    ih.inited           = true;

    IH_LOG("ring alloc ok: bus=%#llx (%u B), wptr_shadow=%#llx",
           (unsigned long long)ih.ring_bus, ringBytes,
           (unsigned long long)ih.wptr_shadow_bus);
    return kIOReturnSuccess;
}

void
ih_release(IHContext &ih)
{
    sysmem_free(ih.wptr_mem);
    sysmem_free(ih.ring_mem);
    ih.ring_bus        = 0ull;
    ih.ring_cpu        = nullptr;
    ih.wptr_shadow_bus = 0ull;
    ih.wptr_shadow_cpu = nullptr;
    ih.inited          = false;
    ih.enabled         = false;
}

kern_return_t
ih_toggle(const DeviceContext &dev, IHContext &ih, bool enable)
{
    if (!dev.ip.isResolved(IPBlock::OSSSYS)) return kIOReturnNotReady;
    const uint32_t reg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_CNTL);
    uint32_t v = RREG32(dev, reg);
    if (enable) {
        v |= (1u << kIH_RB_CNTL__RB_ENABLE__SHIFT);
        if (ih.enable_cpu_intr) v |=  (1u << kIH_RB_CNTL__ENABLE_INTR__SHIFT);
        else                    v &= ~(1u << kIH_RB_CNTL__ENABLE_INTR__SHIFT);
    } else {
        v &= ~(1u << kIH_RB_CNTL__RB_ENABLE__SHIFT);
        v &= ~(1u << kIH_RB_CNTL__ENABLE_INTR__SHIFT);
    }
    WREG32(dev, reg, v);
    ih.enabled = enable;
    return kIOReturnSuccess;
}

kern_return_t
ih_enable_ring(const DeviceContext &dev, IHContext &ih)
{
    if (!ih.inited || !dev.ip.isResolved(IPBlock::OSSSYS)) return kIOReturnNotReady;

    const uint32_t baseReg   = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_BASE);
    const uint32_t baseHiReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_BASE_HI);
    const uint32_t cntlReg   = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_CNTL);
    const uint32_t rptrReg   = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_RPTR);
    const uint32_t wptrReg   = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR);
    const uint32_t wptrLoReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR_ADDR_LO);
    const uint32_t wptrHiReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR_ADDR_HI);
    const uint32_t dbReg     = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_DOORBELL_RPTR);

    WREG32(dev, baseReg,   static_cast<uint32_t>((ih.ring_bus >> 8) & 0xFFFFFFFFULL));
    WREG32(dev, baseHiReg, static_cast<uint32_t>((ih.ring_bus >> 40) & 0xFFULL));

    uint32_t cntl = 0u;
    cntl |= (ih_log2_u32(ih.ring_size_dwords) << kIH_RB_CNTL__RB_SIZE__SHIFT);
    cntl |= (kIH_RB_CNTL_MC_SPACE_BUS_ADDR    << kIH_RB_CNTL__MC_SPACE__SHIFT);
    cntl |= (1u << kIH_RB_CNTL__WPTR_OVERFLOW_CLEAR__SHIFT);
    cntl |= (1u << kIH_RB_CNTL__WPTR_OVERFLOW_ENABLE__SHIFT);
    cntl |= (1u << kIH_RB_CNTL__WPTR_WRITEBACK_ENABLE__SHIFT);
    cntl |= (1u << kIH_RB_CNTL__MC_SNOOP__SHIFT);
    if (ih.enable_cpu_intr) {
        cntl |= (1u << kIH_RB_CNTL__RPTR_REARM__SHIFT);
    }
    WREG32(dev, cntlReg, cntl);

    WREG32(dev, wptrLoReg, static_cast<uint32_t>(ih.wptr_shadow_bus & 0xFFFFFFFCULL));
    WREG32(dev, wptrHiReg, static_cast<uint32_t>((ih.wptr_shadow_bus >> 32) & 0xFFFFULL));

    WREG32(dev, rptrReg, 0u);
    WREG32(dev, wptrReg, 0u);
    uint32_t dbVal = 0u;
    uint32_t dbIdx = 0u;
    if (ih_doorbell_ready(dev, &dbIdx)) {
        dbVal = ((dbIdx & kIH_DOORBELL_RPTR__OFFSET__MASK) << kIH_DOORBELL_RPTR__OFFSET__SHIFT) |
                (1u << kIH_DOORBELL_RPTR__ENABLE__SHIFT);
    }
    WREG32(dev, dbReg, dbVal);
    ih.rptr = 0u;
    if (ih.wptr_shadow_cpu) {
        __atomic_store_n(ih.wptr_shadow_cpu, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(ih.wptr_shadow_cpu + 1, 0u, __ATOMIC_RELEASE);
    }

    IH_LOG("ring enabled: dwords=%u cntl=%#010x db=%#010x", ih.ring_size_dwords, cntl, dbVal);
    return kIOReturnSuccess;
}

kern_return_t
ih_program_msi_storm(const DeviceContext &dev, const IHContext &ih)
{
    (void)ih;
    if (!dev.ip.isResolved(IPBlock::OSSSYS)) return kIOReturnNotReady;

    const uint32_t stormReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_STORM_CLIENT_LIST_CNTL);
    WREG32(dev, stormReg, RREG32(dev, stormReg) | (1u << kIH_STORM_CLIENT_LIST_CNTL__CLIENT18_IS_STORM_CLIENT__SHIFT));

    const uint32_t floodReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_INT_FLOOD_CNTL);
    WREG32(dev, floodReg, RREG32(dev, floodReg) | (1u << kIH_INT_FLOOD_CNTL__FLOOD_CNTL_ENABLE__SHIFT));

    const uint32_t msiReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_MSI_STORM_CTRL);
    uint32_t msi = RREG32(dev, msiReg);
    msi = (msi & ~0x3u) | (3u << kIH_MSI_STORM_CTRL__DELAY__SHIFT);
    WREG32(dev, msiReg, msi);
    return kIOReturnSuccess;
}

kern_return_t
ih_init_full(DeviceContext &dev, IHContext &ih)
{
    kern_return_t r = ih_init(dev, ih);
    if (r != kIOReturnSuccess) return r;
    r = ih_toggle(dev, ih, false);
    if (r != kIOReturnSuccess) return r;
    r = ih_enable_ring(dev, ih);
    if (r != kIOReturnSuccess) return r;
    r = ih_program_msi_storm(dev, ih);
    if (r != kIOReturnSuccess) return r;
    r = ih_toggle(dev, ih, true);
    if (r != kIOReturnSuccess) return r;
    return kIOReturnSuccess;
}

void
ih_fini(const DeviceContext &dev, IHContext &ih)
{
    if (ih.inited && dev.ip.isResolved(IPBlock::OSSSYS)) {
        (void)ih_toggle(dev, ih, false);
    }
}

uint32_t
ih_drain(const DeviceContext &dev, IHContext &ih, IHDispatchFn dispatch, void *user)
{
    if (!ih.inited || !ih.enabled || !ih.ring_cpu ||
        ih.ring_size_bytes < kIHEntryBytes ||
        (ih.ring_size_bytes & (ih.ring_size_bytes - 1u)) != 0u ||
        ih.ptr_mask != ih.ring_size_bytes - 1u ||
        ih.rptr > ih.ptr_mask || (ih.rptr & (kIHEntryBytes - 1u)) != 0u) {
        return 0u;
    }
    if (!dev.ip.isResolved(IPBlock::OSSSYS)) return 0u;

    uint32_t wptr = ih.wptr_shadow_cpu
        ? __atomic_load_n(ih.wptr_shadow_cpu, __ATOMIC_ACQUIRE)
        : RREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR));
    if (wptr == 0xFFFFFFFFu || (wptr & (kIHEntryBytes - 2u)) != 0u) return 0u;

    if ((wptr & (1u << kIH_RB_WPTR__RB_OVERFLOW__SHIFT)) != 0u) {
        wptr = RREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR));
        if (wptr == 0xFFFFFFFFu || (wptr & (kIHEntryBytes - 2u)) != 0u) return 0u;
        if ((wptr & (1u << kIH_RB_WPTR__RB_OVERFLOW__SHIFT)) != 0u) {
            // Strip bit 0 (RB_OVERFLOW) before advancing rptr so rptr stays 32-byte aligned.
            wptr &= ~(1u << kIH_RB_WPTR__RB_OVERFLOW__SHIFT);
            ih.overflows_seen++;
            const uint32_t cntlReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_CNTL);
            uint32_t cntl = RREG32(dev, cntlReg);
            WREG32(dev, cntlReg, cntl | (1u << kIH_RB_CNTL__WPTR_OVERFLOW_CLEAR__SHIFT));
            WREG32(dev, cntlReg, cntl & ~(1u << kIH_RB_CNTL__WPTR_OVERFLOW_CLEAR__SHIFT));
            ih.rptr = (wptr + kIHEntryBytes) & ih.ptr_mask;
        }
    }

    wptr &= ih.ptr_mask;
    sysmem_rmb();
    uint32_t processed = 0u;
    const uint32_t maxPerDrain = ih.ring_size_bytes / kIHEntryBytes;
    while (ih.rptr != wptr && processed < maxPerDrain) {
        const volatile uint32_t *dw = &ih.ring_cpu[ih.rptr / 4u];
        IHEntry e {};
        decode_iv(dw, e);
        if (dispatch) dispatch(e, user);
        ih.rptr = (ih.rptr + kIHEntryBytes) & ih.ptr_mask;
        processed++;
        ih.entries_seen++;
    }

    ih_set_rptr(dev, ih);
    return processed;
}

uint32_t
ih_poll(const DeviceContext &dev, IHContext &ih, IHEntry *outEntries,
        uint32_t maxEntries, uint32_t timeoutMs)
{
    if (!outEntries || maxEntries == 0u) return 0u;
    if (!ih.inited || !ih.enabled || !ih.ring_cpu || !dev.ip.isResolved(IPBlock::OSSSYS)) {
        return 0u;
    }

    uint32_t waitedMs = 0u;
    while (true) {
        uint32_t wptr = ih.wptr_shadow_cpu
            ? __atomic_load_n(ih.wptr_shadow_cpu, __ATOMIC_ACQUIRE)
            : RREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR));
        if (wptr == 0xFFFFFFFFu || (wptr & (kIHEntryBytes - 2u)) != 0u) return 0u;

        if ((wptr & (1u << kIH_RB_WPTR__RB_OVERFLOW__SHIFT)) != 0u) {
            wptr = RREG32(dev, SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_WPTR));
            if (wptr == 0xFFFFFFFFu || (wptr & (kIHEntryBytes - 2u)) != 0u) return 0u;
            if ((wptr & (1u << kIH_RB_WPTR__RB_OVERFLOW__SHIFT)) != 0u) {
                wptr &= ~(1u << kIH_RB_WPTR__RB_OVERFLOW__SHIFT);
                ih.overflows_seen++;
                const uint32_t cntlReg = SOC15_REG_OFFSET(dev, IPBlock::OSSSYS, IHRegs::IH_RB_CNTL);
                uint32_t cntl = RREG32(dev, cntlReg);
                WREG32(dev, cntlReg, cntl | (1u << kIH_RB_CNTL__WPTR_OVERFLOW_CLEAR__SHIFT));
                WREG32(dev, cntlReg, cntl & ~(1u << kIH_RB_CNTL__WPTR_OVERFLOW_CLEAR__SHIFT));
                ih.rptr = (wptr + kIHEntryBytes) & ih.ptr_mask;
            }
        }

        wptr &= ih.ptr_mask;
        sysmem_rmb();
        uint32_t count = 0u;
        while (ih.rptr != wptr && count < maxEntries) {
            decode_iv(&ih.ring_cpu[ih.rptr / 4u], outEntries[count++]);
            ih.rptr = (ih.rptr + kIHEntryBytes) & ih.ptr_mask;
            ih.entries_seen++;
        }

        if (count > 0u) {
            ih_set_rptr(dev, ih);
            return count;
        }
        if (waitedMs >= timeoutMs) {
            ih_set_rptr(dev, ih);
            return 0u;
        }
        IOSleep(1);
        waitedMs++;
    }
}

} // namespace amdgpu
