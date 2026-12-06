// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/gfx_v12_0.cpp) with Garnet Linux v6.17 GC 12.0.0/12.0.1 golden
// settings, NBIF 6.3.1 strap revision detection, and multi-SKU fallback geometry.

#include "amdgpu_gfx.h"

#include <string.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_asic.h"
#include "amdgpu_field_defs.h"
#include "amdgpu_log.h"

namespace amdgpu {

namespace {

inline uint32_t gfx_hweight32(uint32_t v) {
    uint32_t c = 0u;
    while (v != 0u) {
        c += v & 1u;
        v >>= 1;
    }
    return c;
}

inline uint32_t gfx_create_bitmask(uint32_t width) {
    if (width == 0u) return 0u;
    if (width >= 32u) return 0xFFFFFFFFu;
    return (1u << width) - 1u;
}

inline uint32_t gfx_log2_u32(uint32_t v) {
    uint32_t r = 0u;
    while (v >>= 1) r++;
    return r;
}

inline bool gfx_reg_in_bar5(const DeviceContext &dev, uint32_t regDword) {
    if (!dev.rmmio) return false;
    return static_cast<uint64_t>(regDword) * 4ull + 4ull <= dev.rmmioSize;
}

void gfx_select_se_sh(const DeviceContext &dev, uint32_t seNum,
                      uint32_t shNum, uint32_t instance) {
    uint32_t data = 0u;
    if (instance == 0xFFFFFFFFu) {
        data |= GRBM_GFX_INDEX__INSTANCE_BROADCAST_WRITES_MASK;
    } else {
        data |= (instance << GRBM_GFX_INDEX__INSTANCE_INDEX__SHIFT) &
                GRBM_GFX_INDEX__INSTANCE_INDEX_MASK;
    }
    if (seNum == 0xFFFFFFFFu) {
        data |= GRBM_GFX_INDEX__SE_BROADCAST_WRITES_MASK;
    } else {
        data |= (seNum << GRBM_GFX_INDEX__SE_INDEX__SHIFT) &
                GRBM_GFX_INDEX__SE_INDEX_MASK;
    }
    if (shNum == 0xFFFFFFFFu) {
        data |= GRBM_GFX_INDEX__SA_BROADCAST_WRITES_MASK;
    } else {
        data |= (shNum << GRBM_GFX_INDEX__SA_INDEX__SHIFT) &
                GRBM_GFX_INDEX__SA_INDEX_MASK;
    }
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_INDEX,
                                      GFXRegs::GRBM_GFX_INDEX), data);
}

void gfx_select_me_pipe_q(const DeviceContext &dev, uint32_t me,
                          uint32_t pipe, uint32_t queue, uint32_t vmid) {
    uint32_t v = 0u;
    v |= (pipe  << GRBM_GFX_CNTL__PIPEID__SHIFT)  & GRBM_GFX_CNTL__PIPEID_MASK;
    v |= (me    << GRBM_GFX_CNTL__MEID__SHIFT)    & GRBM_GFX_CNTL__MEID_MASK;
    v |= (vmid  << GRBM_GFX_CNTL__VMID__SHIFT)    & GRBM_GFX_CNTL__VMID_MASK;
    v |= (queue << GRBM_GFX_CNTL__QUEUEID__SHIFT) & GRBM_GFX_CNTL__QUEUEID_MASK;
    WREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_CNTL,
                                      GFXRegs::GRBM_GFX_CNTL), v);
}

uint32_t gfx_get_sa_active_bitmap(const DeviceContext &dev, const GFXConfig &cfg) {
    uint32_t data = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_CC_GC_SA_UNIT_DISABLE,
        GFXRegs::GRBM_CC_GC_SA_UNIT_DISABLE));
    data |= RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GC_USER_SA_UNIT_DISABLE,
        GFXRegs::GRBM_GC_USER_SA_UNIT_DISABLE));
    data = (data & GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE_MASK) >>
           GRBM_CC_GC_SA_UNIT_DISABLE__SA_DISABLE__SHIFT;
    return (~data) & gfx_create_bitmask(cfg.max_shader_engines * cfg.max_sh_per_se);
}

uint32_t gfx_get_rb_active_bitmap(const DeviceContext &dev, const GFXConfig &cfg) {
    uint32_t data = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::CC_RB_BACKEND_DISABLE,
        GFXRegs::CC_RB_BACKEND_DISABLE));
    data |= RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GC_USER_RB_BACKEND_DISABLE,
        GFXRegs::GC_USER_RB_BACKEND_DISABLE));
    data = (data & CC_RB_BACKEND_DISABLE__BACKEND_DISABLE_MASK) >>
           CC_RB_BACKEND_DISABLE__BACKEND_DISABLE__SHIFT;
    return (~data) & gfx_create_bitmask(cfg.max_backends_per_se * cfg.max_shader_engines);
}

uint32_t gfx_get_wgp_active_bitmap_per_sh(const DeviceContext &dev, const GFXConfig &cfg) {
    uint32_t data = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::CC_GC_SHADER_ARRAY_CONFIG,
        GFXRegs::CC_GC_SHADER_ARRAY_CONFIG));
    data |= RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GC_USER_SHADER_ARRAY_CONFIG,
        GFXRegs::GC_USER_SHADER_ARRAY_CONFIG));
    data = (data & CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS_MASK) >>
           CC_GC_SHADER_ARRAY_CONFIG__INACTIVE_WGPS__SHIFT;
    return (~data) & gfx_create_bitmask(cfg.max_cu_per_sh >> 1);
}

uint32_t gfx_get_cu_active_bitmap_per_sh(const DeviceContext &dev, const GFXConfig &cfg) {
    const uint32_t wgpBitmap = gfx_get_wgp_active_bitmap_per_sh(dev, cfg);
    uint32_t cuBitmap = 0u;
    for (uint32_t w = 0u; w < 16u; ++w) {
        if ((wgpBitmap & (1u << w)) != 0u) {
            cuBitmap |= (3u << (2u * w));
        }
    }
    return cuBitmap;
}

struct GoldenReg {
    int      baseIdx;
    uint32_t offset;
    uint32_t mask;
    uint32_t value;
};

// Linux v6.17 gfx_v12_0.c golden_settings_gc_12_0 + golden_settings_gc_12_0_rev0.
constexpr GoldenReg kGoldenCommon[] = {
    { GFXRegBaseIdx::DB_MEM_CONFIG,   GFXRegs::DB_MEM_CONFIG,   0x00008000u, 0x00008000u },
};

constexpr GoldenReg kGoldenRev0[] = {
    { GFXRegBaseIdx::DB_MEM_CONFIG,   GFXRegs::DB_MEM_CONFIG,   0x0000000Fu, 0x0000000Fu },
    { GFXRegBaseIdx::CB_HW_CONTROL_1, GFXRegs::CB_HW_CONTROL_1, 0x03000000u, 0x03000000u },
    { GFXRegBaseIdx::GL2C_CTRL5,      GFXRegs::GL2C_CTRL5,      0x00000070u, 0x00000020u },
};

// NBIF 6.3.1 RCC_DEV0_EPF0_STRAP0 (NBIO BASE_IDX 2, dword offset 0x001C),
// STRAP_ATI_REV_ID_DEV0_F0 in bits [27:24].
constexpr uint32_t kNbifStrap0Offset = 0x001Cu;
constexpr uint32_t kStrapRevShift    = 24u;
constexpr uint32_t kStrapRevMask     = 0x0Fu;

kern_return_t gfx_apply_golden_settings(const DeviceContext &dev) {
    const IPVersion gcVer = dev.ip.getVersion(IPBlock::GC);
    const bool isRdna4Gc = (gcVer.major == 12u && gcVer.minor == 0u &&
                            (gcVer.rev == 0u || gcVer.rev == 1u));
    if (!isRdna4Gc) {
        return kIOReturnSuccess;
    }

    // Preflight all mappings, IP bases, NBIO version, strap read, and live GC probe
    // before issuing a single register write.
    if (!dev.rmmio) return kIOReturnNotReady;
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (!dev.ip.isResolved(IPBlock::NBIO, 2)) {
        return kIOReturnNotReady;
    }

    const IPVersion nbioVer = dev.ip.getVersion(IPBlock::NBIO);
    if (nbioVer.major != 6u || nbioVer.minor != 3u || nbioVer.rev != 1u) {
        return kIOReturnUnsupported;
    }

    for (const GoldenReg &g : kGoldenCommon) {
        const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, g.baseIdx, g.offset);
        if (!gfx_reg_in_bar5(dev, reg)) return kIOReturnNotReady;
    }
    for (const GoldenReg &g : kGoldenRev0) {
        const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, g.baseIdx, g.offset);
        if (!gfx_reg_in_bar5(dev, reg)) return kIOReturnNotReady;
    }

    const uint32_t probeReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_INDEX, GFXRegs::GRBM_GFX_INDEX);
    if (!gfx_reg_in_bar5(dev, probeReg)) return kIOReturnNotReady;
    if (RREG32(dev, probeReg) == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }

    const uint32_t nbioSeg2 = dev.ip.getBase(IPBlock::NBIO, 2);
    const uint32_t strapReg = nbioSeg2 + kNbifStrap0Offset;
    const uint32_t strap = gfx_reg_in_bar5(dev, strapReg)
        ? RREG32(dev, strapReg)
        : SMN_RREG32(dev, strapReg);
    if (strap == 0xFFFFFFFFu) {
        return kIOReturnNoDevice;
    }

    const uint32_t revId = (strap >> kStrapRevShift) & kStrapRevMask;
    auto writeSeq = [&](const GoldenReg *seq, size_t count) {
        for (size_t i = 0u; i < count; ++i) {
            const uint32_t reg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, seq[i].baseIdx, seq[i].offset);
            const uint32_t cur = RREG32(dev, reg);
            const uint32_t nxt = (cur & ~seq[i].mask) | (seq[i].value & seq[i].mask);
            WREG32(dev, reg, nxt);
        }
    };

    writeSeq(kGoldenCommon, sizeof(kGoldenCommon) / sizeof(kGoldenCommon[0]));
    if (revId == 0u) {
        writeSeq(kGoldenRev0, sizeof(kGoldenRev0) / sizeof(kGoldenRev0[0]));
    }
    return kIOReturnSuccess;
}

} // namespace

kern_return_t
gfx_gpu_early_init(const DeviceContext &dev, GFXConfig &cfg)
{
    GcGeometry geo {};
    if (dev.gc.valid && dev.gc.max_shader_engines > 0u && dev.gc.max_sh_per_se > 0u) {
        geo = dev.gc;
    } else if (const AsicInfo *asic = asic_current()) {
        geo = asic->fallbackGeometry;
    }

    if (!geo.valid || geo.max_shader_engines == 0u || geo.max_sh_per_se == 0u ||
        geo.max_backends_per_se == 0u || geo.max_cu_per_sh == 0u) {
        cfg = GFXConfig {};
        return kIOReturnNotReady;
    }

    cfg.max_shader_engines       = geo.max_shader_engines;
    cfg.max_sh_per_se            = geo.max_sh_per_se;
    cfg.max_backends_per_se      = geo.max_backends_per_se;
    cfg.max_cu_per_sh            = geo.max_cu_per_sh;
    cfg.max_hw_contexts          = 8u;
    cfg.wave_front_size          = 32u;
    cfg.max_waves_per_simd       = 16u;
    cfg.max_scratch_slots_per_cu = 32u;
    cfg.max_scratch_waves_per_cu = 64u;
    cfg.lds_size_bytes           = 65536u;
    return kIOReturnSuccess;
}

kern_return_t
gfx_get_gb_addr_config(const DeviceContext &dev, GFXConfig &cfg)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0)) return kIOReturnNotReady;

    const uint32_t gb = RREG32(dev, SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GB_ADDR_CONFIG, GFXRegs::GB_ADDR_CONFIG));
    if (gb == 0u || gb == 0xFFFFFFFFu) {
        GFX_LOG("get_gb_addr_config: GB_ADDR_CONFIG=%#x", gb);
        return kIOReturnNotReady;
    }

    cfg.gb_addr_config_raw   = gb;
    cfg.num_pipes            = 1u << ((gb & GB_ADDR_CONFIG__NUM_PIPES_MASK) >>
                                      GB_ADDR_CONFIG__NUM_PIPES__SHIFT);
    cfg.num_shader_engines   = 1u << ((gb & GB_ADDR_CONFIG__NUM_SHADER_ENGINES_MASK) >>
                                      GB_ADDR_CONFIG__NUM_SHADER_ENGINES__SHIFT);
    cfg.num_rb_per_se        = 1u << ((gb & GB_ADDR_CONFIG__NUM_RB_PER_SE_MASK) >>
                                      GB_ADDR_CONFIG__NUM_RB_PER_SE__SHIFT);
    cfg.num_pkrs             = 1u << ((gb & GB_ADDR_CONFIG__NUM_PKRS_MASK) >>
                                      GB_ADDR_CONFIG__NUM_PKRS__SHIFT);
    cfg.pipe_interleave_size = 1u << (8u + ((gb & GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE_MASK) >>
                                            GB_ADDR_CONFIG__PIPE_INTERLEAVE_SIZE__SHIFT));
    cfg.max_compressed_frags = 1u << ((gb & GB_ADDR_CONFIG__MAX_COMPRESSED_FRAGS_MASK) >>
                                      GB_ADDR_CONFIG__MAX_COMPRESSED_FRAGS__SHIFT);

    GFX_LOG("gb_addr_config=%#010x pipes=%u se_enc=%u rb_per_se=%u pkrs=%u interleave=%u",
            gb, cfg.num_pipes, cfg.num_shader_engines,
            cfg.num_rb_per_se, cfg.num_pkrs, cfg.pipe_interleave_size);
    return kIOReturnSuccess;
}

kern_return_t
gfx_setup_rb(const DeviceContext &dev, GFXConfig &cfg)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }
    if (cfg.max_shader_engines == 0u || cfg.max_sh_per_se == 0u || cfg.max_backends_per_se == 0u) {
        return kIOReturnNotReady;
    }

    gfx_select_se_sh(dev, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    const uint32_t activeSa       = gfx_get_sa_active_bitmap(dev, cfg);
    const uint32_t globalActiveRb = gfx_get_rb_active_bitmap(dev, cfg);

    const uint32_t maxSa          = cfg.max_shader_engines * cfg.max_sh_per_se;
    const uint32_t rbWidthPerSa   = cfg.max_backends_per_se / cfg.max_sh_per_se;
    const uint32_t rbMaskPerSa    = gfx_create_bitmask(rbWidthPerSa);

    uint32_t activeRb = 0u;
    for (uint32_t i = 0u; i < maxSa; ++i) {
        if ((activeSa & (1u << i)) != 0u) {
            activeRb |= (rbMaskPerSa << (i * rbWidthPerSa));
        }
    }
    activeRb &= globalActiveRb;

    cfg.active_rb_bitmap = activeRb;
    cfg.num_rbs          = gfx_hweight32(activeRb);
    return kIOReturnSuccess;
}

kern_return_t
gfx_get_cu_info(const DeviceContext &dev, GFXConfig &cfg)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    cfg.num_active_cus = 0u;
    memset(cfg.active_cu_bitmap, 0, sizeof(cfg.active_cu_bitmap));

    const uint32_t activeSa = gfx_get_sa_active_bitmap(dev, cfg);
    for (uint32_t se = 0u; se < cfg.max_shader_engines; ++se) {
        for (uint32_t sh = 0u; sh < cfg.max_sh_per_se; ++sh) {
            const uint32_t saIdx = se * cfg.max_sh_per_se + sh;
            if (((activeSa >> saIdx) & 1u) == 0u) continue;

            gfx_select_se_sh(dev, se, sh, 0xFFFFFFFFu);
            const uint32_t bitmap = gfx_get_cu_active_bitmap_per_sh(dev, cfg);
            if (se < 4u && sh < 2u) {
                cfg.active_cu_bitmap[se][sh] = bitmap;
            }
            for (uint32_t k = 0u; k < cfg.max_cu_per_sh; ++k) {
                if ((bitmap & (1u << k)) != 0u) cfg.num_active_cus++;
            }
        }
    }

    gfx_select_se_sh(dev, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
    return kIOReturnSuccess;
}

kern_return_t
gfx_init_compute_vmid(const DeviceContext &dev)
{
    if (!dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    // RDNA 4 default per-VMID apertures (SHARED=0x1, PRIVATE=0x2) so FLAT_*
    // addresses in low GPU VA space [0x0000_xxxx_xxxx] do not alias LDS/scratch.
    constexpr uint32_t kDefaultSHMemBases =
        (0x1u << SH_MEM_BASES__SHARED_BASE__SHIFT) |
        (0x2u << SH_MEM_BASES__PRIVATE_BASE__SHIFT);

    const uint32_t shCfgReg  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_CONFIG, GFXRegs::SH_MEM_CONFIG);
    const uint32_t shBaseReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_BASES,  GFXRegs::SH_MEM_BASES);
    const uint32_t spiReg    = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SPI_GDBG_PER_VMID_CNTL, GFXRegs::SPI_GDBG_PER_VMID_CNTL);

    for (uint32_t vmid = 8u; vmid < 16u; ++vmid) {
        gfx_select_me_pipe_q(dev, 0u, 0u, 0u, vmid);
        WREG32(dev, shCfgReg,  kDefaultSHMemConfig);
        WREG32(dev, shBaseReg, kDefaultSHMemBases);
        WREG32(dev, spiReg,    SPI_GDBG_PER_VMID_CNTL__TRAP_EN_MASK);
    }
    gfx_select_me_pipe_q(dev, 0u, 0u, 0u, 0u);
    GFX_LOG("init_compute_vmid: VMIDs 8..15 SH_MEM_CONFIG@%#x=%#010x SH_MEM_BASES@%#x=%#010x",
            shCfgReg, kDefaultSHMemConfig, shBaseReg, kDefaultSHMemBases);
    return kIOReturnSuccess;
}

kern_return_t
gfx_constants_init(const DeviceContext &dev, GFXConfig &cfg)
{
    kern_return_t r = gfx_gpu_early_init(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    r = gfx_apply_golden_settings(dev);
    if (r != kIOReturnSuccess) return r;

    const uint32_t grbmCntlReg = SOC15_REG_OFFSET_BIDX(
        dev, IPBlock::GC, GFXRegBaseIdx::GRBM_CNTL, GFXRegs::GRBM_CNTL);
    uint32_t grbm = RREG32(dev, grbmCntlReg);
    grbm = (grbm & ~kGRBM_CNTL_READ_TIMEOUT_MASK) | kGRBM_CNTL_READ_TIMEOUT_VALUE;
    WREG32(dev, grbmCntlReg, grbm);

    r = gfx_get_gb_addr_config(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    r = gfx_setup_rb(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    r = gfx_get_cu_info(dev, cfg);
    if (r != kIOReturnSuccess) return r;

    constexpr uint32_t kDefaultSHMemBases =
        (0x1u << SH_MEM_BASES__SHARED_BASE__SHIFT) |
        (0x2u << SH_MEM_BASES__PRIVATE_BASE__SHIFT);
    const uint32_t shCfgReg  = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_CONFIG, GFXRegs::SH_MEM_CONFIG);
    const uint32_t shBaseReg = SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_BASES,  GFXRegs::SH_MEM_BASES);
    for (uint32_t vmid = 0u; vmid < 8u; ++vmid) {
        gfx_select_me_pipe_q(dev, 0u, 0u, 0u, vmid);
        WREG32(dev, shCfgReg, kDefaultSHMemConfig);
        if (vmid != 0u) {
            WREG32(dev, shBaseReg, kDefaultSHMemBases);
        }
    }
    gfx_select_me_pipe_q(dev, 0u, 0u, 0u, 0u);
    GFX_LOG("constants_init: VMIDs 0..7 SH_MEM_CONFIG@%#x=%#010x, VMIDs 1..7 SH_MEM_BASES@%#x=%#010x",
            shCfgReg, kDefaultSHMemConfig, shBaseReg, kDefaultSHMemBases);

    r = gfx_init_compute_vmid(dev);
    if (r != kIOReturnSuccess) return r;

    cfg.inited = true;
    return kIOReturnSuccess;
}

kern_return_t
gfx_constants_init(const DeviceContext &dev)
{
    static GFXConfig sCfg {};
    return gfx_constants_init(dev, sCfg);
}

kern_return_t
gfx_get_spec(const DeviceContext &dev, const GFXConfig &cfg, GFXSpecSnapshot &out)
{
    out = GFXSpecSnapshot {};
    if (!cfg.inited || !dev.ip.isResolved(IPBlock::GC, 0) || !dev.ip.isResolved(IPBlock::GC, 1)) {
        return kIOReturnNotReady;
    }

    out.header                   = 1u;
    out.max_shader_engines       = cfg.max_shader_engines;
    out.max_sh_per_se            = cfg.max_sh_per_se;
    out.max_backends_per_se      = cfg.max_backends_per_se;
    out.max_cu_per_sh            = cfg.max_cu_per_sh;
    out.wave_front_size          = cfg.wave_front_size;
    out.max_waves_per_simd       = cfg.max_waves_per_simd;
    out.max_scratch_slots_per_cu = cfg.max_scratch_slots_per_cu;
    out.lds_size_bytes           = cfg.lds_size_bytes;
    out.num_active_cus           = cfg.num_active_cus;
    for (uint32_t se = 0u; se < 4u; ++se) {
        for (uint32_t sh = 0u; sh < 2u; ++sh) {
            out.active_cu_bitmap[se * 2u + sh] = cfg.active_cu_bitmap[se][sh];
        }
    }
    out.sa_disable_cc  = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_CC_GC_SA_UNIT_DISABLE, GFXRegs::GRBM_CC_GC_SA_UNIT_DISABLE));
    out.sa_disable_user = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GC_USER_SA_UNIT_DISABLE, GFXRegs::GRBM_GC_USER_SA_UNIT_DISABLE));
    out.sa_active_bitmap = gfx_get_sa_active_bitmap(dev, cfg);
    out.rb_active_bitmap = cfg.active_rb_bitmap;
    out.num_rbs          = cfg.num_rbs;
    out.sh_mem_config    = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_CONFIG, GFXRegs::SH_MEM_CONFIG));
    out.sh_mem_bases     = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::SH_MEM_BASES,  GFXRegs::SH_MEM_BASES));
    out.cc_shader_array_config      = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::CC_GC_SHADER_ARRAY_CONFIG, GFXRegs::CC_GC_SHADER_ARRAY_CONFIG));
    out.gc_user_shader_array_config = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GC_USER_SHADER_ARRAY_CONFIG, GFXRegs::GC_USER_SHADER_ARRAY_CONFIG));
    out.grbm_gfx_cntl    = RREG32(dev, SOC15_REG_OFFSET_BIDX(dev, IPBlock::GC, GFXRegBaseIdx::GRBM_GFX_CNTL, GFXRegs::GRBM_GFX_CNTL));
    return kIOReturnSuccess;
}

void
gfx_read_sq_busy(const DeviceContext &dev, uint64_t &busy, uint64_t &total)
{
    (void)dev;
    busy  = 0ull;
    total = 0ull;
}

kern_return_t
gfx_build_compute_mqd(uint32_t *mqd_cpu, const GFXMqdProps &p)
{
    if (!mqd_cpu || p.queue_size_bytes < 4096u ||
        (p.queue_size_bytes & (p.queue_size_bytes - 1u)) != 0u) {
        return kIOReturnBadArgument;
    }

    memset(mqd_cpu, 0, kGFX_MQDPageBytes);
    mqd_cpu[ComputeMqdOff::header]                         = 0xC0310800u;
    mqd_cpu[ComputeMqdOff::compute_pipelinestat_enable]    = 1u;
    mqd_cpu[ComputeMqdOff::compute_static_thread_mgmt_se0] = 0xFFFFFFFFu;
    mqd_cpu[ComputeMqdOff::compute_static_thread_mgmt_se1] = 0xFFFFFFFFu;
    mqd_cpu[ComputeMqdOff::compute_static_thread_mgmt_se2] = 0xFFFFFFFFu;
    mqd_cpu[ComputeMqdOff::compute_static_thread_mgmt_se3] = 0xFFFFFFFFu;
    mqd_cpu[ComputeMqdOff::compute_misc_reserved]          = 0x00000007u;

    mqd_cpu[ComputeMqdOff::cp_mqd_base_addr_lo] = static_cast<uint32_t>(p.mqd_gpu_addr & 0xFFFFFFFFULL);
    mqd_cpu[ComputeMqdOff::cp_mqd_base_addr_hi] = static_cast<uint32_t>(p.mqd_gpu_addr >> 32);

    uint32_t mqdCtl = 0u;
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_MQD_CONTROL, VMID, 0);
    mqd_cpu[ComputeMqdOff::cp_mqd_control] = mqdCtl;

    const uint64_t hqdBase = p.hqd_base_gpu_addr >> 8;
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_base_lo] = static_cast<uint32_t>(hqdBase & 0xFFFFFFFFULL);
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_base_hi] = static_cast<uint32_t>(hqdBase >> 32);

    uint32_t pqCtl = 0u;
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, QUEUE_SIZE, gfx_log2_u32(p.queue_size_bytes / 4u) - 1u);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, RPTR_BLOCK_SIZE, 5u);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, UNORD_DISPATCH, 0u);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, TUNNEL_DISPATCH, 0u);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, PRIV_STATE, p.kernel_queue ? 1u : 0u);
    pqCtl = REG_SET_FIELD(pqCtl, CP_HQD_PQ_CONTROL, KMD_QUEUE,  p.kernel_queue ? 1u : 0u);
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_control] = pqCtl;

    mqd_cpu[ComputeMqdOff::cp_hqd_pq_rptr_report_addr_lo] = static_cast<uint32_t>(p.rptr_gpu_addr & 0xFFFFFFFCULL);
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_rptr_report_addr_hi] = static_cast<uint32_t>(p.rptr_gpu_addr >> 32);
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_wptr_poll_addr_lo]   = static_cast<uint32_t>(p.wptr_gpu_addr & 0xFFFFFFFCULL);
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_wptr_poll_addr_hi]   = static_cast<uint32_t>(p.wptr_gpu_addr >> 32);

    uint32_t dbCtl = kRegCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT;
    if (p.use_doorbell) {
        dbCtl = REG_SET_FIELD(dbCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, p.doorbell_index);
        dbCtl = REG_SET_FIELD(dbCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1u);
        dbCtl = REG_SET_FIELD(dbCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_SOURCE, 0u);
        dbCtl = REG_SET_FIELD(dbCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_HIT, 0u);
    }
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_doorbell_control] = dbCtl;

    if (p.eop_gpu_addr != 0ull && p.eop_size_bytes >= 1024u) {
        const uint64_t eopBase = p.eop_gpu_addr >> 8;
        mqd_cpu[ComputeMqdOff::cp_hqd_eop_base_addr_lo] = static_cast<uint32_t>(eopBase & 0xFFFFFFFFULL);
        mqd_cpu[ComputeMqdOff::cp_hqd_eop_base_addr_hi] = static_cast<uint32_t>(eopBase >> 32);
        uint32_t eopCtl = 0u;
        eopCtl = REG_SET_FIELD(eopCtl, CP_HQD_EOP_CONTROL, EOP_SIZE, gfx_log2_u32(p.eop_size_bytes / 4u) - 1u);
        mqd_cpu[ComputeMqdOff::cp_hqd_eop_control] = eopCtl;
    }

    uint32_t ibCtl = kRegCP_HQD_IB_CONTROL_DEFAULT;
    ibCtl = REG_SET_FIELD(ibCtl, CP_HQD_IB_CONTROL, MIN_IB_AVAIL_SIZE, 3u);
    mqd_cpu[ComputeMqdOff::cp_hqd_ib_control] = ibCtl;

    uint32_t persist = 0u;
    persist = REG_SET_FIELD(persist, CP_HQD_PERSISTENT_STATE, PRELOAD_SIZE, 0x55u);
    mqd_cpu[ComputeMqdOff::cp_hqd_persistent_state] = persist;
    mqd_cpu[ComputeMqdOff::cp_hqd_vmid]             = 0u;
    mqd_cpu[ComputeMqdOff::cp_hqd_pq_rptr]          = kRegCP_HQD_PQ_RPTR_DEFAULT;
    mqd_cpu[ComputeMqdOff::cp_hqd_active]           = 1u;
    return kIOReturnSuccess;
}

kern_return_t
gfx_build_gfx_mqd(uint32_t *mqd_cpu, const GFXMqdProps &p)
{
    if (!mqd_cpu || p.queue_size_bytes < 4096u ||
        (p.queue_size_bytes & (p.queue_size_bytes - 1u)) != 0u) {
        return kIOReturnBadArgument;
    }

    memset(mqd_cpu, 0, kGFX_MQDPageBytes);

    uint32_t hqdCtl = kRegCP_GFX_HQD_CNTL_DEFAULT;
    hqdCtl = REG_SET_FIELD(hqdCtl, CP_GFX_HQD_CNTL, RB_BUFSZ, gfx_log2_u32(p.queue_size_bytes / 4u) - 1u);
    hqdCtl = REG_SET_FIELD(hqdCtl, CP_GFX_HQD_CNTL, RB_BLKSZ, 5u);
    hqdCtl = REG_SET_FIELD(hqdCtl, CP_GFX_HQD_CNTL, TMZ_MATCH, 0u);
    hqdCtl = REG_SET_FIELD(hqdCtl, CP_GFX_HQD_CNTL, RB_NON_PRIV, p.kernel_queue ? 0u : 1u);
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_cntl] = hqdCtl;

    const uint64_t rbBase = p.hqd_base_gpu_addr >> 8;
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_base]    = static_cast<uint32_t>(rbBase & 0xFFFFFFFFULL);
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_base_hi] = static_cast<uint32_t>(rbBase >> 32);

    mqd_cpu[GfxMqdOff::cp_gfx_hqd_rptr_addr]    = static_cast<uint32_t>(p.rptr_gpu_addr & 0xFFFFFFFCULL);
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_rptr_addr_hi] = static_cast<uint32_t>(p.rptr_gpu_addr >> 32);
    mqd_cpu[GfxMqdOff::cp_rb_wptr_poll_addr_lo] = static_cast<uint32_t>(p.wptr_gpu_addr & 0xFFFFFFFCULL);
    mqd_cpu[GfxMqdOff::cp_rb_wptr_poll_addr_hi] = static_cast<uint32_t>(p.wptr_gpu_addr >> 32);

    mqd_cpu[GfxMqdOff::cp_mqd_base_addr]    = static_cast<uint32_t>(p.mqd_gpu_addr & 0xFFFFFFFFULL);
    mqd_cpu[GfxMqdOff::cp_mqd_base_addr_hi] = static_cast<uint32_t>(p.mqd_gpu_addr >> 32);

    uint32_t mqdCtl = kRegCP_GFX_MQD_CONTROL_DEFAULT;
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_GFX_MQD_CONTROL, VMID, 0u);
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_GFX_MQD_CONTROL, PRIV_STATE, p.kernel_queue ? 1u : 0u);
    mqdCtl = REG_SET_FIELD(mqdCtl, CP_GFX_MQD_CONTROL, CACHE_POLICY, 0u);
    mqd_cpu[GfxMqdOff::cp_gfx_mqd_control] = mqdCtl;

    mqd_cpu[GfxMqdOff::cp_gfx_hqd_vmid]           = kRegCP_GFX_HQD_VMID_DEFAULT;
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_queue_priority] = kRegCP_GFX_HQD_QUEUE_PRIORITY_DEFAULT;
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_quantum]        = kRegCP_GFX_HQD_QUANTUM_DEFAULT;

    uint32_t dbCtl = kRegCP_HQD_PQ_DOORBELL_CONTROL_DEFAULT;
    if (p.use_doorbell) {
        dbCtl = REG_SET_FIELD(dbCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_OFFSET, p.doorbell_index);
        dbCtl = REG_SET_FIELD(dbCtl, CP_HQD_PQ_DOORBELL_CONTROL, DOORBELL_EN, 1u);
    }
    mqd_cpu[GfxMqdOff::cp_rb_doorbell_control] = dbCtl;
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_rptr]        = kRegCP_GFX_HQD_RPTR_DEFAULT;
    mqd_cpu[GfxMqdOff::cp_gfx_hqd_active]      = 1u;
    return kIOReturnSuccess;
}

} // namespace amdgpu
