// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// NBIF v6.3.1 bring-up logic derived from AMD's MIT-licensed Linux kernel
// implementation (drivers/gpu/drm/amd/amdgpu/nbif_v6_3_1.c, nbif_6_3_1_offset.h,
// nbif_6_3_1_sh_mask.h; Copyright Advanced Micro Devices, Inc.).

#include "nbif_v6_3_1.h"

namespace amdgpu {

namespace {

struct NbifRegDesc {
    const char *name;
    uint32_t    baseIdx;
    uint32_t    offset;
};

constexpr NbifRegDesc kRegDoorbellAperEn {
    "RCC_DOORBELL_APER_EN",
    regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN_BASE_IDX,
    regRCC_DEV0_EPF0_RCC_DOORBELL_APER_EN,
};
constexpr NbifRegDesc kRegSelfringBaseHigh {
    "SELFRING_GPA_BASE_HIGH",
    regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH_BASE_IDX,
    regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_HIGH,
};
constexpr NbifRegDesc kRegSelfringBaseLow {
    "SELFRING_GPA_BASE_LOW",
    regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW_BASE_IDX,
    regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_BASE_LOW,
};
constexpr NbifRegDesc kRegSelfringCntl {
    "SELFRING_GPA_CNTL",
    regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL_BASE_IDX,
    regBIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL,
};
constexpr NbifRegDesc kRegRemapHdpMem {
    "REMAP_HDP_MEM_FLUSH_CNTL",
    regBIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL_BASE_IDX,
    regBIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL,
};
constexpr NbifRegDesc kRegRemapHdpReg {
    "REMAP_HDP_REG_FLUSH_CNTL",
    regBIF_BX0_REMAP_HDP_REG_FLUSH_CNTL_BASE_IDX,
    regBIF_BX0_REMAP_HDP_REG_FLUSH_CNTL,
};
constexpr NbifRegDesc kRegStrap2 {
    "RCC_DEV0_EPF2_STRAP2",
    regRCC_DEV0_EPF2_STRAP2_BASE_IDX,
    regRCC_DEV0_EPF2_STRAP2,
};

constexpr NbifRegDesc kRegS2aEntry0 {
    "S2A_DOORBELL_ENTRY_0",
    regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_BASE_IDX,
    regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL,
};
constexpr NbifRegDesc kRegS2aEntry2 {
    "S2A_DOORBELL_ENTRY_2",
    regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_BASE_IDX,
    regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
};
constexpr NbifRegDesc kRegS2aEntry3 {
    "S2A_DOORBELL_ENTRY_3",
    regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_BASE_IDX,
    regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL,
};
constexpr NbifRegDesc kRegS2aEntry0Nbif410 {
    "S2A_DOORBELL_ENTRY_0_nbif_4_10",
    regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_nbif_4_10_BASE_IDX,
    regGDC_S2A0_S2A_DOORBELL_ENTRY_0_CTRL_nbif_4_10,
};
constexpr NbifRegDesc kRegS2aEntry2Nbif410 {
    "S2A_DOORBELL_ENTRY_2_nbif_4_10",
    regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_nbif_4_10_BASE_IDX,
    regGDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL_nbif_4_10,
};
constexpr NbifRegDesc kRegS2aEntry3Nbif410 {
    "S2A_DOORBELL_ENTRY_3_nbif_4_10",
    regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_nbif_4_10_BASE_IDX,
    regGDC_S2A0_S2A_DOORBELL_ENTRY_3_CTRL_nbif_4_10,
};

inline bool nbif_use_4_10_s2a(const DeviceContext &dev) {
    const auto &v = dev.ip.version[static_cast<int>(IPBlock::NBIO)];
    const uint32_t packed = (static_cast<uint32_t>(v.major) << 16) |
                            (static_cast<uint32_t>(v.minor) << 8) |
                            static_cast<uint32_t>(v.rev);
    return packed >= ((7u << 16) | (11u << 8) | 4u);
}

inline bool nbif_is_6_3_1(const DeviceContext &dev) {
    const auto &v = dev.ip.version[static_cast<int>(IPBlock::NBIO)];
    return v.major == 6 && v.minor == 3 && v.rev == 1;
}

inline bool nbif_resolve(const DeviceContext &dev, const NbifRegDesc &reg, uint32_t &absDword) {
    if (!dev.ip.isResolved(IPBlock::NBIO, reg.baseIdx)) {
        return false;
    }
    absDword = SOC15_REG_OFFSET_BIDX(dev, IPBlock::NBIO, reg.baseIdx, reg.offset);
    return true;
}

inline bool nbif_in_bar5(const DeviceContext &dev, uint32_t absDword) {
    return dev.rmmio != nullptr &&
           (static_cast<uint64_t>(absDword) * 4ull + 4ull) <= static_cast<uint64_t>(dev.rmmioSize);
}

inline uint32_t nbif_read_raw(const DeviceContext &dev, uint32_t absDword) {
    return nbif_in_bar5(dev, absDword) ? RREG32(dev, absDword) : SMN_RREG32(dev, absDword);
}

inline void nbif_write_raw(const DeviceContext &dev, uint32_t absDword, uint32_t value) {
    if (nbif_in_bar5(dev, absDword)) {
        WREG32(dev, absDword, value);
    } else {
        SMN_WREG32(dev, absDword, value);
    }
}

kern_return_t nbif_commit(const DeviceContext &dev, const NbifRegDesc &reg, uint32_t absDword,
                          uint32_t before, uint32_t written, uint32_t verifyMask,
                          uint32_t *afterOut = nullptr) {
    nbif_write_raw(dev, absDword, written);
    const uint32_t after = nbif_read_raw(dev, absDword);
    if (afterOut) {
        *afterOut = after;
    }
    if (((after ^ written) & verifyMask) != 0u) {
        NBIF_LOG("%s @ %#x verify mismatch: before=%#010x wrote=%#010x read=%#010x mask=%#010x",
                 reg.name, absDword, before, written, after, verifyMask);
        return kIOReturnIOError;
    }
    return kIOReturnSuccess;
}

} // namespace

// 1. Master BAR2 doorbell aperture decode enable
kern_return_t nbif_v6_3_1_enable_doorbell_aperture(DeviceContext &dev, bool enable) {
    uint32_t abs = 0;
    if (!nbif_resolve(dev, kRegDoorbellAperEn, abs)) {
        NBIF_LOG("enable_doorbell_aperture: NBIO BASE_IDX 2 unresolved");
        return kIOReturnNoDevice;
    }

    const uint32_t before = nbif_read_raw(dev, abs);
    if (before == 0xFFFFFFFFu) {
        NBIF_LOG("enable_doorbell_aperture: dead-bus pre-read 0xFFFFFFFF");
        return kIOReturnIOError;
    }

    const uint32_t val = REG_SET_FIELD(before, RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN,
                                       BIF_DOORBELL_APER_EN, enable ? 1u : 0u);
    uint32_t after = 0;
    const kern_return_t kr = nbif_commit(
        dev, kRegDoorbellAperEn, abs, before, val,
        RCC_DEV0_EPF0_RCC_DOORBELL_APER_EN__BIF_DOORBELL_APER_EN_MASK, &after);
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("doorbell aperture %s (before=%#010x after=%#010x)",
                 enable ? "enabled" : "disabled", before, after);
    }
    return kr;
}

// 2. Doorbell self-ring GPA aperture
kern_return_t nbif_v6_3_1_enable_doorbell_selfring_aperture(DeviceContext &dev,
                                                            bool enable,
                                                            uint64_t bar2Phys) {
    if (enable && bar2Phys == 0ull) {
        NBIF_LOG("enable_doorbell_selfring_aperture: refusing enable with bar2Phys=0");
        return kIOReturnBadArgument;
    }

    uint32_t aLow = 0, aHigh = 0, aCntl = 0;
    if (!nbif_resolve(dev, kRegSelfringBaseLow, aLow) ||
        !nbif_resolve(dev, kRegSelfringBaseHigh, aHigh) ||
        !nbif_resolve(dev, kRegSelfringCntl, aCntl)) {
        NBIF_LOG("enable_doorbell_selfring_aperture: NBIO BASE_IDX 2 unresolved");
        return kIOReturnNoDevice;
    }

    kern_return_t kr = kIOReturnSuccess;
    if (enable) {
        const uint32_t low = static_cast<uint32_t>(bar2Phys & 0xFFFFFFFFull);
        const uint32_t high = static_cast<uint32_t>(bar2Phys >> 32);

        const uint32_t beforeLow = nbif_read_raw(dev, aLow);
        NBIF_LOG("selfring: writing BASE_LOW %#010x (was %#010x)", low, beforeLow);
        kern_return_t k = nbif_commit(dev, kRegSelfringBaseLow, aLow, beforeLow, low, 0xFFFFFFFFu);
        if (k != kIOReturnSuccess) kr = k;

        const uint32_t beforeHigh = nbif_read_raw(dev, aHigh);
        NBIF_LOG("selfring: writing BASE_HIGH %#010x (was %#010x)", high, beforeHigh);
        k = nbif_commit(dev, kRegSelfringBaseHigh, aHigh, beforeHigh, high, 0xFFFFFFFFu);
        if (k != kIOReturnSuccess) kr = k;
    }

    const uint32_t beforeCntl = nbif_read_raw(dev, aCntl);
    uint32_t tmp = 0u;
    const bool selfringOn = enable && kr == kIOReturnSuccess;
    if (selfringOn) {
        tmp = REG_SET_FIELD(tmp, BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL,
                            DOORBELL_SELFRING_GPA_APER_EN, 1u);
        tmp = REG_SET_FIELD(tmp, BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL,
                            DOORBELL_SELFRING_GPA_APER_MODE, 1u);
        tmp = REG_SET_FIELD(tmp, BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL,
                            DOORBELL_SELFRING_GPA_APER_SIZE, 0u);
    } else if (enable) {
        NBIF_LOG("selfring: base readback failed (%#x), NOT enabling the self-ring aperture (CNTL = 0)",
                 static_cast<unsigned>(kr));
    }

    constexpr uint32_t kCntlVerifyMask =
        BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_EN_MASK |
        BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_MODE_MASK |
        BIF_BX_PF0_DOORBELL_SELFRING_GPA_APER_CNTL__DOORBELL_SELFRING_GPA_APER_SIZE_MASK;
    uint32_t afterCntl = 0;
    const kern_return_t cntlKr = nbif_commit(dev, kRegSelfringCntl, aCntl, beforeCntl, tmp,
                                             kCntlVerifyMask, &afterCntl);
    if (kr == kIOReturnSuccess) {
        kr = cntlKr;
    }
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("selfring aperture %s (bar2=%#llx cntl=%#010x)",
                 enable ? "enabled" : "disabled",
                 static_cast<unsigned long long>(bar2Phys), afterCntl);
    }
    return kr;
}

// 3. GC doorbell routing (S2A entries 0 and 3)
kern_return_t nbif_v6_3_1_gc_doorbell_init(DeviceContext &dev) {
    const bool use410 = nbif_use_4_10_s2a(dev);
    const NbifRegDesc &r0 = use410 ? kRegS2aEntry0Nbif410 : kRegS2aEntry0;
    const NbifRegDesc &r3 = use410 ? kRegS2aEntry3Nbif410 : kRegS2aEntry3;

    uint32_t a0 = 0, a3 = 0;
    if (!nbif_resolve(dev, r0, a0) || !nbif_resolve(dev, r3, a3)) {
        NBIF_LOG("gc_doorbell_init: NBIO BASE_IDX %u unresolved", r0.baseIdx);
        return kIOReturnNoDevice;
    }

    const uint32_t before0 = nbif_read_raw(dev, a0);
    uint32_t after0 = 0;
    kern_return_t kr = nbif_commit(dev, r0, a0, before0, NBIF_V6_3_1_GC_DOORBELL_ENTRY_0_VALUE,
                                   0xFFFFFFFFu, &after0);
    if (kr != kIOReturnSuccess) {
        return kr;
    }

    const uint32_t before3 = nbif_read_raw(dev, a3);
    uint32_t after3 = 0;
    kr = nbif_commit(dev, r3, a3, before3, NBIF_V6_3_1_GC_DOORBELL_ENTRY_3_VALUE,
                     0xFFFFFFFFu, &after3);
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("gc doorbell init (%s): entry0=%#010x entry3=%#010x",
                 use410 ? "nbif_4_10" : "nbif_6_3_1", after0, after3);
    }
    return kr;
}

// 4. SDMA doorbell routing (S2A entry 2 covers all SDMA instances on NBIF 6.3.1)
kern_return_t nbif_v6_3_1_sdma_doorbell_range(DeviceContext &dev, int instance,
                                              bool useDoorbell, int doorbellIndex,
                                              int doorbellSize) {
    if (instance != 0) {
        return kIOReturnSuccess;
    }

    const bool use410 = nbif_use_4_10_s2a(dev);
    const NbifRegDesc &r2 = use410 ? kRegS2aEntry2Nbif410 : kRegS2aEntry2;
    uint32_t a2 = 0;
    if (!nbif_resolve(dev, r2, a2)) {
        NBIF_LOG("sdma_doorbell_range: NBIO BASE_IDX %u unresolved", r2.baseIdx);
        return kIOReturnNoDevice;
    }

    const uint32_t before = nbif_read_raw(dev, a2);
    if (before == 0xFFFFFFFFu) {
        NBIF_LOG("sdma_doorbell_range: dead-bus pre-read 0xFFFFFFFF");
        return kIOReturnIOError;
    }

    uint32_t val = before;
    if (useDoorbell) {
        val = REG_SET_FIELD(val, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                            S2A_DOORBELL_PORT2_ENABLE, 1u);
        val = REG_SET_FIELD(val, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                            S2A_DOORBELL_PORT2_AWID, NBIF_V6_3_1_SDMA0_AWID);
        val = REG_SET_FIELD(val, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                            S2A_DOORBELL_PORT2_RANGE_OFFSET,
                            static_cast<uint32_t>(doorbellIndex));
        val = REG_SET_FIELD(val, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                            S2A_DOORBELL_PORT2_RANGE_SIZE,
                            static_cast<uint32_t>(doorbellSize));
        val = REG_SET_FIELD(val, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                            S2A_DOORBELL_PORT2_AWADDR_31_28_VALUE,
                            NBIF_V6_3_1_SDMA0_AWADDR_31_28);
    } else {
        val = REG_SET_FIELD(val, GDC_S2A0_S2A_DOORBELL_ENTRY_2_CTRL,
                            S2A_DOORBELL_PORT2_RANGE_SIZE, 0u);
    }

    uint32_t after = 0;
    const kern_return_t kr = nbif_commit(dev, r2, a2, before, val, 0xFFFFFFFFu, &after);
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("sdma doorbell range %s (off=%d size=%d entry2=%#010x)",
                 useDoorbell ? "enabled" : "disabled", doorbellIndex, doorbellSize, after);
    }
    return kr;
}

// 5. VCN 5.0 doorbell routing (S2A entries 4 and 5 on NBIF 6.3.1)
kern_return_t nbif_v6_3_1_vcn_doorbell_range(DeviceContext &dev, uint32_t instance,
                                             bool useDoorbell) {
    if (instance > 1u) {
        return kIOReturnBadArgument;
    }
    if (!nbif_is_6_3_1(dev)) {
        return kIOReturnUnsupported;
    }

    const NbifRegDesc reg {
        instance == 0u ? "S2A_DOORBELL_ENTRY_4" : "S2A_DOORBELL_ENTRY_5",
        2u,
        regGDC_S2A0_S2A_DOORBELL_ENTRY_4_CTRL + instance,
    };
    uint32_t abs = 0;
    if (!nbif_resolve(dev, reg, abs)) {
        NBIF_LOG("vcn_doorbell_range: NBIO BASE_IDX 2 unresolved");
        return kIOReturnNoDevice;
    }

    const uint32_t before = nbif_read_raw(dev, abs);
    if (before == 0xFFFFFFFFu) {
        NBIF_LOG("vcn_doorbell_range: dead-bus pre-read 0xFFFFFFFF");
        return kIOReturnIOError;
    }

    constexpr uint32_t kVcnEnableMask  = 0xF1FFFFBFu;
    constexpr uint32_t kVcnDisableMask = 0x01FE0000u;

    uint32_t val = before;
    uint32_t verifyMask = kVcnDisableMask;
    if (useDoorbell) {
        const uint32_t routeId = (instance == 0u) ? 4u : 7u;
        const uint32_t winStart = nbif_vcn_doorbell(instance) - 2u;
        constexpr uint32_t kWinSize = 8u;
        const uint32_t encoded =
            1u |
            ((routeId & 0x1Fu) << 1) |
            ((winStart & 0x3FFu) << 7) |
            ((kWinSize & 0xFFu) << 17) |
            ((routeId & 0xFu) << 28);
        val = (before & ~kVcnEnableMask) | (encoded & kVcnEnableMask);
        verifyMask = kVcnEnableMask;
    } else {
        val = before & ~kVcnDisableMask;
    }

    uint32_t after = 0;
    const kern_return_t kr = nbif_commit(dev, reg, abs, before, val, verifyMask, &after);
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("vcn%u doorbell range %s (entry%u=%#010x)",
                 instance, useDoorbell ? "enabled" : "disabled", 4u + instance, after);
    }
    return kr;
}

// 6. HDP flush register remapping into architectural MMIO hole
kern_return_t nbif_v6_3_1_remap_hdp_registers(DeviceContext &dev) {
    uint32_t aMem = 0, aReg = 0;
    if (!nbif_resolve(dev, kRegRemapHdpMem, aMem) ||
        !nbif_resolve(dev, kRegRemapHdpReg, aReg)) {
        NBIF_LOG("remap_hdp_registers: NBIO BASE_IDX 2 unresolved");
        return kIOReturnNoDevice;
    }

    const uint32_t memVal = NBIF_V6_3_1_MMIO_REG_HOLE_OFFSET + KFD_MMIO_REMAP_HDP_MEM_FLUSH_CNTL;
    const uint32_t regVal = NBIF_V6_3_1_MMIO_REG_HOLE_OFFSET + KFD_MMIO_REMAP_HDP_REG_FLUSH_CNTL;

    const uint32_t beforeMem = nbif_read_raw(dev, aMem);
    uint32_t afterMem = 0;
    kern_return_t kr = nbif_commit(dev, kRegRemapHdpMem, aMem, beforeMem, memVal,
                                   BIF_BX0_REMAP_HDP_MEM_FLUSH_CNTL__ADDRESS_MASK, &afterMem);
    amdgpu_hdp_flush_invalidate_cache(dev);
    if (kr != kIOReturnSuccess) {
        return kr;
    }

    const uint32_t beforeReg = nbif_read_raw(dev, aReg);
    uint32_t afterReg = 0;
    kr = nbif_commit(dev, kRegRemapHdpReg, aReg, beforeReg, regVal,
                     BIF_BX0_REMAP_HDP_REG_FLUSH_CNTL__ADDRESS_MASK, &afterReg);
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("hdp remap configured (mem=%#010x reg=%#010x)", afterMem, afterReg);
    }
    return kr;
}

uint32_t nbif_v6_3_1_read_hdp_remap(DeviceContext &dev) {
    uint32_t aMem = 0;
    if (!nbif_resolve(dev, kRegRemapHdpMem, aMem)) {
        return 0xFFFFFFFFu;
    }
    const uint32_t val = nbif_read_raw(dev, aMem);
    static volatile uint32_t sLogged = 0;
    if (__atomic_exchange_n(&sLogged, 1u, __ATOMIC_ACQ_REL) == 0u) {
        NBIF_LOG("hdp mem flush remap=%#010x", val);
    }
    return val;
}

// 7. Clear STRAP_NO_SOFT_RESET_DEV0_F2 via SMN
kern_return_t nbif_v6_3_1_init_registers(DeviceContext &dev) {
    uint32_t aStrap = 0;
    if (!nbif_resolve(dev, kRegStrap2, aStrap)) {
        NBIF_LOG("init_registers: NBIO BASE_IDX 5 unresolved");
        return kIOReturnNoDevice;
    }

    const uint32_t before = nbif_read_raw(dev, aStrap);
    if (before == 0xFFFFFFFFu) {
        NBIF_LOG("init_registers: dead-bus STRAP2 pre-read 0xFFFFFFFF");
        return kIOReturnIOError;
    }

    const uint32_t val = REG_SET_FIELD(before, RCC_DEV0_EPF2_STRAP2,
                                       STRAP_NO_SOFT_RESET_DEV0_F2, 0u);
    uint32_t after = 0;
    const kern_return_t kr = nbif_commit(dev, kRegStrap2, aStrap, before, val,
                                         RCC_DEV0_EPF2_STRAP2__STRAP_NO_SOFT_RESET_DEV0_F2_MASK,
                                         &after);
    if (kr == kIOReturnSuccess) {
        NBIF_LOG("strap2 soft-reset cleared (before=%#010x after=%#010x)", before, after);
    }
    return kr;
}

// 8. Ordered NBIF bring-up sequence before engine doorbells
kern_return_t nbif_v6_3_1_doorbell_path_init(DeviceContext &dev, uint64_t bar2Phys) {
    kern_return_t kr = nbif_v6_3_1_init_registers(dev);
    if (kr != kIOReturnSuccess) {
        NBIF_LOG("doorbell_path_init: init_registers non-fatal error %#x",
                 static_cast<unsigned>(kr));
    }

    kr = nbif_v6_3_1_remap_hdp_registers(dev);
    if (kr != kIOReturnSuccess) {
        NBIF_LOG("doorbell_path_init: remap_hdp_registers non-fatal error %#x",
                 static_cast<unsigned>(kr));
    }

    kr = nbif_v6_3_1_enable_doorbell_aperture(dev, true);
    if (kr != kIOReturnSuccess) {
        return kr;
    }

    kr = nbif_v6_3_1_enable_doorbell_selfring_aperture(dev, true, bar2Phys);
    if (kr != kIOReturnSuccess) {
        return kr;
    }

    return nbif_v6_3_1_gc_doorbell_init(dev);
}

} // namespace amdgpu
