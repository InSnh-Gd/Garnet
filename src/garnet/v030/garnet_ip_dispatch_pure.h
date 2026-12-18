// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Multi-GPU GarnetEngineInstance registry (up to 8 independent GPUs, no global
// singletons), complete RDNA 4 SKU table (Navi 48 RX 9070 series, unlocked
// AI PRO R9700 32 GB, and Navi 44 RX 9060 series), and table-driven IP
// Discovery (major, minor, rev) ops dispatch with extensible GFX 13.x slots.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace garnet::v030 {

constexpr uint16_t kVendorAmd         = 0x1002u;
constexpr uint32_t kMaxGpuInstances   = 8u;
constexpr uint32_t kInvalidInstanceId = 0xFFFFFFFFu;
constexpr uint8_t  kIpAny             = 0xFFu;
constexpr uint32_t kMaxExtensibleOps  = 8u;

enum class AsicFamily : uint8_t {
    kUnknown = 0,
    kNavi48  = 1,
    kNavi44  = 2,
    kRdna5   = 3,
};

enum class IpBlockKind : uint8_t {
    kGfx  = 0,
    kGmc  = 1,
    kMes  = 2,
    kSdma = 3,
    kVcn  = 4,
    kDcn  = 5,
    kCount,
};

struct IpVersion {
    uint8_t major { 0u };
    uint8_t minor { 0u };
    uint8_t rev   { 0u };

    constexpr bool isAbsent() const {
        return major == 0u && minor == 0u && rev == 0u;
    }

    constexpr bool operator==(const IpVersion &o) const {
        return major == o.major && minor == o.minor && rev == o.rev;
    }

    constexpr bool operator!=(const IpVersion &o) const {
        return !(*this == o);
    }
};

struct IpVersionPattern {
    uint8_t major { 0u };
    uint8_t minor { kIpAny };
    uint8_t rev   { kIpAny };

    constexpr bool matches(IpVersion v) const {
        if (v.isAbsent()) return false;
        if (major != kIpAny && major != v.major) return false;
        if (minor != kIpAny && minor != v.minor) return false;
        if (rev != kIpAny && rev != v.rev) return false;
        return true;
    }

    // Higher score wins: exact (maj,min,rev) > (maj,min,*) > (maj,*,*).
    constexpr uint8_t specificity() const {
        uint8_t s = 0u;
        if (major != kIpAny) ++s;
        if (minor != kIpAny) ++s;
        if (rev != kIpAny) ++s;
        return s;
    }
};

struct PciBdf {
    uint16_t domain   { 0u };
    uint8_t  bus      { 0u };
    uint8_t  device   { 0u };
    uint8_t  function { 0u };

    constexpr bool isValid() const {
        return device < 32u && function < 8u;
    }

    constexpr bool isZero() const {
        return domain == 0u && bus == 0u && device == 0u && function == 0u;
    }

    constexpr bool operator==(const PciBdf &o) const {
        return domain == o.domain && bus == o.bus &&
               device == o.device && function == o.function;
    }
};

struct DieGeometry {
    uint32_t shaderEngines    { 0u };
    uint32_t shPerSe          { 0u };
    uint32_t rbPerSe          { 0u };
    uint32_t maxCuPerSh       { 0u };
    uint32_t activeCus        { 0u };
    uint32_t gl2cChannels     { 0u };
    uint16_t vramBusWidthBits { 0u };
    uint8_t  mallSizeMiB      { 0u };
    uint8_t  displayMallChans { 0u };
};

namespace GpuCap {
constexpr uint64_t kNone             = 0ull;
constexpr uint64_t kMesUmq           = 1ull << 0;
constexpr uint64_t kGfx12Csa         = 1ull << 1;
constexpr uint64_t kTimeline64       = 1ull << 2;
constexpr uint64_t kComputePm4       = 1ull << 3;
constexpr uint64_t kDcn4Mpo          = 1ull << 4;
constexpr uint64_t kVcn5             = 1ull << 5;
constexpr uint64_t kWorkstation32G   = 1ull << 6;
constexpr uint64_t kKickerFirmware   = 1ull << 7;
constexpr uint64_t kRebarFull        = 1ull << 8;
constexpr uint64_t kRunPmBamaco      = 1ull << 9;
constexpr uint64_t kRdna5Extensible  = 1ull << 10;
} // namespace GpuCap

struct SkuInfo {
    AsicFamily  family;
    uint16_t    pciDeviceId;
    uint8_t     pciRev;            // kIpAny matches family-level fallback when exact stepping is unseen
    bool        unlocked;
    bool        isKicker;
    const char *familyName;
    const char *marketingName;
    IpVersion   expectedGfx;
    IpVersion   expectedGmc;
    IpVersion   expectedMes;
    IpVersion   expectedSdma;
    IpVersion   expectedVcn;
    IpVersion   expectedDcn;
    IpVersion   expectedMp0;
    uint32_t    pspFwReservMinSos;
    uint8_t     minVramGiB;
    uint8_t     maxVramGiB;
    DieGeometry geometry;
    uint64_t    baseCaps;
};

namespace detail {

constexpr uint64_t kBaseRdna4Caps =
    GpuCap::kMesUmq | GpuCap::kGfx12Csa | GpuCap::kTimeline64 |
    GpuCap::kComputePm4 | GpuCap::kDcn4Mpo | GpuCap::kVcn5 | GpuCap::kRunPmBamaco;

// Exact RDNA 4 silicon facts aligned with src/garnet/src/amd/amdgpu_asic.cpp.
constexpr SkuInfo kRdna4Skus[] = {
    // Navi 48 consumer (1002:7550)
    {
        AsicFamily::kNavi48, 0x7550u, 0xC0u, true, false,
        "Navi 48", "Radeon RX 9070 XT",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 16u, 16u,
        { 4u, 2u, 4u, 8u, 64u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps,
    },
    {
        AsicFamily::kNavi48, 0x7550u, 0xC3u, true, false,
        "Navi 48", "Radeon RX 9070",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 16u, 16u,
        { 4u, 2u, 4u, 8u, 56u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps,
    },
    {
        AsicFamily::kNavi48, 0x7550u, 0xC2u, true, false,
        "Navi 48", "Radeon RX 9070 GRE",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 12u, 12u,
        { 4u, 2u, 4u, 8u, 48u, 24u, 192u, 48u, 8u },
        kBaseRdna4Caps,
    },
    {
        AsicFamily::kNavi48, 0x7550u, kIpAny, true, false,
        "Navi 48", "Radeon RX 9070/XT",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 12u, 16u,
        { 4u, 2u, 4u, 8u, 64u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps,
    },

    // Navi 48 workstation / AI PRO (1002:7551) — unlocked with 32 GB VRAM support
    {
        AsicFamily::kNavi48, 0x7551u, 0xC0u, true, false,
        "Navi 48", "Radeon AI PRO R9700",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 32u, 32u,
        { 4u, 2u, 4u, 8u, 64u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps | GpuCap::kWorkstation32G,
    },
    {
        AsicFamily::kNavi48, 0x7551u, 0xC1u, true, false,
        "Navi 48", "Radeon AI PRO R9700S",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 32u, 32u,
        { 4u, 2u, 4u, 8u, 64u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps | GpuCap::kWorkstation32G,
    },
    {
        AsicFamily::kNavi48, 0x7551u, 0xC8u, true, true,
        "Navi 48", "Radeon AI PRO R9600D",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 32u, 32u,
        { 4u, 2u, 4u, 8u, 64u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps | GpuCap::kWorkstation32G | GpuCap::kKickerFirmware,
    },
    {
        AsicFamily::kNavi48, 0x7551u, kIpAny, true, false,
        "Navi 48", "Radeon AI PRO R9700",
        { 12u, 0u, 1u }, { 12u, 0u, 1u }, { 12u, 1u, 0u },
        { 7u, 0u, 1u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 3u },
        0x003a0e14u, 32u, 32u,
        { 4u, 2u, 4u, 8u, 64u, 32u, 256u, 64u, 16u },
        kBaseRdna4Caps | GpuCap::kWorkstation32G,
    },

    // Navi 44 (1002:7590) — supports both 8 GB and 16 GB RX 9060 XT configs
    {
        AsicFamily::kNavi44, 0x7590u, 0xC0u, true, false,
        "Navi 44", "Radeon RX 9060 XT",
        { 12u, 0u, 0u }, { 12u, 0u, 0u }, { 12u, 1u, 0u },
        { 7u, 0u, 0u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 2u },
        0x003b0e0du, 8u, 16u,
        { 2u, 2u, 4u, 8u, 32u, 16u, 128u, 32u, 8u },
        kBaseRdna4Caps,
    },
    {
        AsicFamily::kNavi44, 0x7590u, 0xC1u, true, false,
        "Navi 44", "Radeon RX 9060 XT LP",
        { 12u, 0u, 0u }, { 12u, 0u, 0u }, { 12u, 1u, 0u },
        { 7u, 0u, 0u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 2u },
        0x003b0e0du, 8u, 16u,
        { 2u, 2u, 4u, 8u, 32u, 16u, 128u, 32u, 8u },
        kBaseRdna4Caps,
    },
    {
        AsicFamily::kNavi44, 0x7590u, 0xC7u, true, false,
        "Navi 44", "Radeon RX 9060",
        { 12u, 0u, 0u }, { 12u, 0u, 0u }, { 12u, 1u, 0u },
        { 7u, 0u, 0u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 2u },
        0x003b0e0du, 8u, 8u,
        { 2u, 2u, 4u, 8u, 28u, 16u, 128u, 32u, 8u },
        kBaseRdna4Caps,
    },
    {
        AsicFamily::kNavi44, 0x7590u, kIpAny, true, false,
        "Navi 44", "Radeon RX 9060 XT",
        { 12u, 0u, 0u }, { 12u, 0u, 0u }, { 12u, 1u, 0u },
        { 7u, 0u, 0u },  { 5u, 0u, 0u },  { 4u, 0u, 1u }, { 14u, 0u, 2u },
        0x003b0e0du, 8u, 16u,
        { 2u, 2u, 4u, 8u, 32u, 16u, 128u, 32u, 8u },
        kBaseRdna4Caps,
    },
};

constexpr size_t kNumRdna4Skus = sizeof(kRdna4Skus) / sizeof(kRdna4Skus[0]);

} // namespace detail

inline const SkuInfo *lookup_sku(uint16_t vendorId, uint16_t deviceId, uint8_t pciRev) {
    if (vendorId != kVendorAmd) return nullptr;
    const SkuInfo *fallback = nullptr;
    for (size_t i = 0u; i < detail::kNumRdna4Skus; ++i) {
        const SkuInfo &s = detail::kRdna4Skus[i];
        if (s.pciDeviceId != deviceId) continue;
        if (s.pciRev == pciRev) return &s;
        if (s.pciRev == kIpAny && !fallback) fallback = &s;
    }
    return fallback;
}

inline bool sku_vram_plausible(const SkuInfo *sku, uint64_t totalVramBytes) {
    if (!sku || totalVramBytes == 0ull) return false;
    constexpr uint64_t kGiB = 1ull << 30;
    // VBIOS/firmware carves 64-80 MiB below nominal GiB in RCC_CONFIG_MEMSIZE
    // (e.g. ~8112, 12224, ~16304, ~32688 MiB); allow bounded slack below minVramGiB.
    constexpr uint64_t kMaxVbiosReserveBytes = 512ull << 20;
    const uint64_t minNominal = static_cast<uint64_t>(sku->minVramGiB) * kGiB;
    const uint64_t lo = (minNominal > kMaxVbiosReserveBytes)
                            ? (minNominal - kMaxVbiosReserveBytes)
                            : minNominal;
    const uint64_t hi = static_cast<uint64_t>(sku->maxVramGiB) * kGiB;
    return totalVramBytes >= lo && totalVramBytes <= hi;
}

// Per-IP block callback contract; every callback receives the owning GPU's
// opaque instance pointer rather than reading global driver state.
using IpOpStatusFn = int32_t (*)(void *instanceCtx, uint32_t arg);

enum class IpBackendId : uint16_t {
    kInvalid     = 0u,
    kGfx12_0_0   = 0x1200u,
    kGfx12_0_1   = 0x1201u,
    kGfx13_Ext   = 0x1300u,
    kGmc12_0     = 0x2200u,
    kMes12_1     = 0x3210u,
    kSdma7_0     = 0x4700u,
    kVcn5_0      = 0x5500u,
    kDcn4_0_1    = 0x6401u,
    kDcn4_1      = 0x6410u,
};

struct IpBlockOps {
    IpBackendId  backendId { IpBackendId::kInvalid };
    const char  *name      { nullptr };
    IpOpStatusFn earlyInit { nullptr };
    IpOpStatusFn hwInit    { nullptr };
    IpOpStatusFn quiesce   { nullptr };
    IpOpStatusFn suspend   { nullptr };
    IpOpStatusFn resume    { nullptr };
    uint64_t     capBits   { GpuCap::kNone };

    constexpr bool isValid() const {
        return backendId != IpBackendId::kInvalid &&
               name != nullptr &&
               earlyInit != nullptr &&
               hwInit != nullptr &&
               quiesce != nullptr &&
               suspend != nullptr &&
               resume != nullptr;
    }
};

struct IpDispatchRule {
    IpBlockKind      block;
    IpVersionPattern pattern;
    const IpBlockOps *ops;
};

namespace detail {

// Reference built-in callbacks for pure host/table verification; real hardware
// backends plug into the same IpBlockOps contract or extensible dispatch slots.
inline int32_t builtin_op_ok(void *instanceCtx, uint32_t) {
    return instanceCtx != nullptr ? 0 : -1;
}

constexpr IpBlockOps kGfx12_0_0_Ops {
    IpBackendId::kGfx12_0_0, "gfx_v12_0_0",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kGfx12Csa | GpuCap::kComputePm4 | GpuCap::kTimeline64,
};

constexpr IpBlockOps kGfx12_0_1_Ops {
    IpBackendId::kGfx12_0_1, "gfx_v12_0_1",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kGfx12Csa | GpuCap::kComputePm4 | GpuCap::kTimeline64,
};

constexpr IpBlockOps kGmc12_0_Ops {
    IpBackendId::kGmc12_0, "gmc_v12_0",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kNone,
};

constexpr IpBlockOps kMes12_1_Ops {
    IpBackendId::kMes12_1, "mes_v12_1",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kMesUmq,
};

constexpr IpBlockOps kSdma7_0_Ops {
    IpBackendId::kSdma7_0, "sdma_v7_0",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kTimeline64,
};

constexpr IpBlockOps kVcn5_0_Ops {
    IpBackendId::kVcn5_0, "vcn_v5_0",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kVcn5 | GpuCap::kTimeline64,
};

constexpr IpBlockOps kDcn4_0_1_Ops {
    IpBackendId::kDcn4_0_1, "dcn_v4_0_1",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kDcn4Mpo,
};

constexpr IpBlockOps kDcn4_1_Ops {
    IpBackendId::kDcn4_1, "dcn_v4_1",
    &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok, &builtin_op_ok,
    GpuCap::kDcn4Mpo,
};

// Built-in IP Discovery dispatch table. GFX 13.x intentionally has no active
// ops entry here so unimplemented RDNA 5 silicon fails closed until a backend
// is explicitly registered into an extensible slot on IpDispatchTable.
constexpr IpDispatchRule kBuiltinIpRules[] = {
    { IpBlockKind::kGfx,  { 12u, 0u, 0u     }, &kGfx12_0_0_Ops },
    { IpBlockKind::kGfx,  { 12u, 0u, 1u     }, &kGfx12_0_1_Ops },
    { IpBlockKind::kGfx,  { 13u, kIpAny, kIpAny }, nullptr     }, // Reserved RDNA 5 slot (fail-closed)
    { IpBlockKind::kGmc,  { 12u, 0u, kIpAny }, &kGmc12_0_Ops   },
    { IpBlockKind::kMes,  { 12u, 1u, kIpAny }, &kMes12_1_Ops   },
    { IpBlockKind::kSdma, { 7u,  0u, kIpAny }, &kSdma7_0_Ops   },
    { IpBlockKind::kVcn,  { 5u,  0u, kIpAny }, &kVcn5_0_Ops    },
    { IpBlockKind::kDcn,  { 4u,  0u, 1u     }, &kDcn4_0_1_Ops  },
    { IpBlockKind::kDcn,  { 4u,  1u, kIpAny }, &kDcn4_1_Ops    },
};

constexpr size_t kNumBuiltinIpRules = sizeof(kBuiltinIpRules) / sizeof(kBuiltinIpRules[0]);

} // namespace detail

struct IpVersionSet {
    IpVersion versions[static_cast<size_t>(IpBlockKind::kCount)] {};

    constexpr IpVersion get(IpBlockKind b) const {
        const size_t idx = static_cast<size_t>(b);
        return idx < static_cast<size_t>(IpBlockKind::kCount) ? versions[idx] : IpVersion {};
    }

    constexpr void set(IpBlockKind b, IpVersion v) {
        const size_t idx = static_cast<size_t>(b);
        if (idx < static_cast<size_t>(IpBlockKind::kCount)) {
            versions[idx] = v;
        }
    }
};

struct ResolvedIpOps {
    const IpBlockOps *ops[static_cast<size_t>(IpBlockKind::kCount)] {};
    uint64_t          aggregatedCaps { GpuCap::kNone };

    constexpr const IpBlockOps *get(IpBlockKind b) const {
        const size_t idx = static_cast<size_t>(b);
        return idx < static_cast<size_t>(IpBlockKind::kCount) ? ops[idx] : nullptr;
    }
};

enum class DispatchStatus : uint32_t {
    kOk = 0u,
    kMissingRequiredIp,
    kUnsupportedIpVersion,
    kReservedFutureIp,
    kInvalidRule,
    kExtTableFull,
    kDuplicateRule,
};

// Table-driven IP Discovery ops resolver with bounded extensible slots (for
// example, plugging in an RDNA 5 GFX 13.x backend without altering core code).
class IpDispatchTable {
public:
    constexpr void resetExtensions() {
        extCount_ = 0u;
        for (uint32_t i = 0u; i < kMaxExtensibleOps; ++i) {
            extRules_[i] = IpDispatchRule { IpBlockKind::kGfx, {}, nullptr };
        }
    }

    DispatchStatus registerExtension(IpBlockKind block, IpVersionPattern pattern,
                                     const IpBlockOps *ops) {
        if (static_cast<size_t>(block) >= static_cast<size_t>(IpBlockKind::kCount)) {
            return DispatchStatus::kInvalidRule;
        }
        if (pattern.major == 0u || pattern.major == kIpAny || !ops || !ops->isValid()) {
            return DispatchStatus::kInvalidRule;
        }
        for (uint32_t i = 0u; i < extCount_; ++i) {
            if (extRules_[i].block == block &&
                extRules_[i].pattern.major == pattern.major &&
                extRules_[i].pattern.minor == pattern.minor &&
                extRules_[i].pattern.rev == pattern.rev) {
                return DispatchStatus::kDuplicateRule;
            }
        }
        if (extCount_ >= kMaxExtensibleOps) {
            return DispatchStatus::kExtTableFull;
        }
        extRules_[extCount_++] = IpDispatchRule { block, pattern, ops };
        return DispatchStatus::kOk;
    }

    DispatchStatus resolveBlock(IpBlockKind block, IpVersion ver,
                                const IpBlockOps **outOps) const {
        if (outOps) *outOps = nullptr;
        if (static_cast<size_t>(block) >= static_cast<size_t>(IpBlockKind::kCount) ||
            ver.isAbsent()) {
            return DispatchStatus::kUnsupportedIpVersion;
        }

        const IpBlockOps *bestOps = nullptr;
        uint8_t bestSpec = 0u;
        bool sawReserved = false;

        // Extensions are checked first and win ties against built-in rules, so
        // an RDNA 5 GFX 13.x registration cleanly populates the reserved slot.
        for (uint32_t i = 0u; i < extCount_; ++i) {
            const IpDispatchRule &r = extRules_[i];
            if (r.block != block || !r.pattern.matches(ver)) continue;
            const uint8_t spec = r.pattern.specificity();
            if (r.ops && r.ops->isValid() && (!bestOps || spec > bestSpec)) {
                bestOps = r.ops;
                bestSpec = spec;
            }
        }

        for (size_t i = 0u; i < detail::kNumBuiltinIpRules; ++i) {
            const IpDispatchRule &r = detail::kBuiltinIpRules[i];
            if (r.block != block || !r.pattern.matches(ver)) continue;
            if (!r.ops) {
                sawReserved = true;
                continue;
            }
            const uint8_t spec = r.pattern.specificity();
            if (r.ops->isValid() && (!bestOps || spec > bestSpec)) {
                bestOps = r.ops;
                bestSpec = spec;
            }
        }

        if (!bestOps) {
            return sawReserved ? DispatchStatus::kReservedFutureIp
                               : DispatchStatus::kUnsupportedIpVersion;
        }
        if (outOps) *outOps = bestOps;
        return DispatchStatus::kOk;
    }

    // GFX, GMC, MES, and SDMA are mandatory for bring-up. VCN and DCN may be
    // absent ({0,0,0}) on headless or compute-only cards, but any non-zero
    // unsupported version still fails closed.
    DispatchStatus resolveAll(const IpVersionSet &vers, ResolvedIpOps &out,
                              IpBlockKind *failedBlock = nullptr) const {
        out = ResolvedIpOps {};
        for (size_t i = 0u; i < static_cast<size_t>(IpBlockKind::kCount); ++i) {
            const auto blk = static_cast<IpBlockKind>(i);
            const IpVersion v = vers.get(blk);
            const bool optional = (blk == IpBlockKind::kVcn || blk == IpBlockKind::kDcn);
            if (v.isAbsent()) {
                if (!optional) {
                    if (failedBlock) *failedBlock = blk;
                    return DispatchStatus::kMissingRequiredIp;
                }
                continue;
            }
            const IpBlockOps *ops = nullptr;
            const DispatchStatus st = resolveBlock(blk, v, &ops);
            if (st != DispatchStatus::kOk) {
                if (failedBlock) *failedBlock = blk;
                out = ResolvedIpOps {};
                return st;
            }
            out.ops[i] = ops;
            out.aggregatedCaps |= ops->capBits;
        }
        return DispatchStatus::kOk;
    }

    uint32_t extensionCount() const { return extCount_; }

private:
    IpDispatchRule extRules_[kMaxExtensibleOps] {};
    uint32_t       extCount_ { 0u };
};

struct VramGeometry {
    uint64_t totalBytes          { 0ull };
    uint64_t visibleBytes        { 0ull };
    uint64_t highBytes           { 0ull };
    uint64_t bar0Base            { 0ull };
    uint64_t bar0Size            { 0ull };
    uint16_t busWidthBits        { 0u };
    uint8_t  mallSizeMiB         { 0u };
    uint8_t  displayMallChannels { 0u };
    bool     rebarFull           { false };

    constexpr bool isValid() const {
        if (totalBytes == 0ull || visibleBytes == 0ull) return false;
        if (visibleBytes > totalBytes) return false;
        if (highBytes > totalBytes - visibleBytes) return false;
        if (visibleBytes + highBytes != totalBytes) return false;
        if (rebarFull && visibleBytes != totalBytes) return false;
        if (bar0Size != 0ull) {
            if (bar0Size < visibleBytes) return false;
            if (bar0Base > (~0ull - bar0Size)) return false;
        }
        return true;
    }
};

enum class InstanceState : uint32_t {
    kFree   = 0u,
    kActive = 1u,
};

struct GarnetEngineInstance {
    InstanceState  state          { InstanceState::kFree };
    uint32_t       instanceIndex  { kInvalidInstanceId };
    uint64_t       generation     { 0ull };
    uint64_t       pciRegistryId  { 0ull };
    PciBdf         bdf            {};
    uint16_t       pciVendorId    { 0u };
    uint16_t       pciDeviceId    { 0u };
    uint8_t        pciRevId       { 0u };
    bool           isKicker       { false };
    const SkuInfo *sku            { nullptr };
    IpVersionSet   ipVersions     {};
    ResolvedIpOps  ipOps          {};
    VramGeometry   vram           {};
    uint64_t       capabilities   { GpuCap::kNone };
    void          *driverCtx      { nullptr };
    void          *vmCtx          { nullptr };
    void          *displayCtx     { nullptr };
    void          *accelCtx       { nullptr };
};

struct InstanceRegisterParams {
    uint64_t     pciRegistryId { 0ull };
    PciBdf       bdf           {};
    uint16_t     pciVendorId   { 0u };
    uint16_t     pciDeviceId   { 0u };
    uint8_t      pciRevId      { 0u };
    IpVersionSet ipVersions    {};
    VramGeometry vram          {};
    void        *driverCtx     { nullptr };
    void        *vmCtx         { nullptr };
    void        *displayCtx    { nullptr };
    void        *accelCtx      { nullptr };
};

enum class RegistryStatus : uint32_t {
    kOk = 0u,
    kInvalidArgs,
    kUnsupportedSku,
    kInvalidVramGeometry,
    kIpDispatchFailed,
    kDuplicatePciRegId,
    kDuplicateBdf,
    kTableFull,
    kNotFound,
    kStaleGeneration,
};

struct InstanceHandle {
    uint32_t index      { kInvalidInstanceId };
    uint64_t generation { 0ull };

    constexpr bool isValid() const {
        return index < kMaxGpuInstances && generation != 0ull;
    }
};

// Bounded 8-GPU instance table with zero global singletons. Callers synchronize
// mutations externally (IOLock / mutex); each instance owns its own SKU, IP ops,
// VRAM geometry, and subsystem context pointers.
class GarnetEngineRegistry {
public:
    void reset() {
        for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
            slots_[i] = GarnetEngineInstance {};
        }
        nextGeneration_ = 1ull;
    }

    RegistryStatus registerInstance(const InstanceRegisterParams &p,
                                    const IpDispatchTable &dispatch,
                                    InstanceHandle &outHandle,
                                    DispatchStatus *outDispatchStatus = nullptr,
                                    IpBlockKind *outFailedBlock = nullptr) {
        outHandle = InstanceHandle {};
        if (outDispatchStatus) *outDispatchStatus = DispatchStatus::kOk;
        if (outFailedBlock) *outFailedBlock = IpBlockKind::kCount;

        if (p.pciRegistryId == 0ull || !p.bdf.isValid()) {
            return RegistryStatus::kInvalidArgs;
        }
        const SkuInfo *sku = lookup_sku(p.pciVendorId, p.pciDeviceId, p.pciRevId);
        if (!sku || !sku->unlocked) {
            return RegistryStatus::kUnsupportedSku;
        }
        if (!p.vram.isValid() || !sku_vram_plausible(sku, p.vram.totalBytes)) {
            return RegistryStatus::kInvalidVramGeometry;
        }

        // Duplicate PCI identity and BDF checks (non-zero BDF must be unique).
        uint32_t freeIdx = kInvalidInstanceId;
        for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
            if (slots_[i].state == InstanceState::kFree) {
                if (freeIdx == kInvalidInstanceId) freeIdx = i;
                continue;
            }
            if (slots_[i].pciRegistryId == p.pciRegistryId) {
                return RegistryStatus::kDuplicatePciRegId;
            }
            if (!p.bdf.isZero() && slots_[i].bdf == p.bdf) {
                return RegistryStatus::kDuplicateBdf;
            }
        }
        if (freeIdx == kInvalidInstanceId) {
            return RegistryStatus::kTableFull;
        }

        ResolvedIpOps resolved {};
        IpBlockKind failedBlk = IpBlockKind::kCount;
        const DispatchStatus dst = dispatch.resolveAll(p.ipVersions, resolved, &failedBlk);
        if (outDispatchStatus) *outDispatchStatus = dst;
        if (outFailedBlock) *outFailedBlock = failedBlk;
        if (dst != DispatchStatus::kOk) {
            return RegistryStatus::kIpDispatchFailed;
        }

        GarnetEngineInstance &inst = slots_[freeIdx];
        inst = GarnetEngineInstance {};
        inst.state         = InstanceState::kActive;
        inst.instanceIndex = freeIdx;
        inst.generation    = nextGeneration_++;
        inst.pciRegistryId = p.pciRegistryId;
        inst.bdf           = p.bdf;
        inst.pciVendorId   = p.pciVendorId;
        inst.pciDeviceId   = p.pciDeviceId;
        inst.pciRevId      = p.pciRevId;
        inst.isKicker      = sku->isKicker;
        inst.sku           = sku;
        inst.ipVersions    = p.ipVersions;
        inst.ipOps         = resolved;
        inst.vram          = p.vram;
        inst.capabilities  = (sku->baseCaps & ~(GpuCap::kDcn4Mpo | GpuCap::kVcn5)) |
                             resolved.aggregatedCaps |
                             (p.vram.rebarFull ? GpuCap::kRebarFull : GpuCap::kNone);
        inst.driverCtx     = p.driverCtx;
        inst.vmCtx         = p.vmCtx;
        inst.displayCtx    = p.displayCtx;
        inst.accelCtx      = p.accelCtx;

        outHandle = InstanceHandle { freeIdx, inst.generation };
        return RegistryStatus::kOk;
    }

    RegistryStatus unregisterInstance(InstanceHandle h) {
        if (h.index >= kMaxGpuInstances || h.generation == 0ull) {
            return RegistryStatus::kNotFound;
        }
        GarnetEngineInstance &inst = slots_[h.index];
        if (inst.state != InstanceState::kActive) {
            return RegistryStatus::kNotFound;
        }
        if (inst.generation != h.generation) {
            return RegistryStatus::kStaleGeneration;
        }
        inst = GarnetEngineInstance {};
        return RegistryStatus::kOk;
    }

    GarnetEngineInstance *get(InstanceHandle h) {
        if (h.index >= kMaxGpuInstances || h.generation == 0ull) return nullptr;
        GarnetEngineInstance &inst = slots_[h.index];
        if (inst.state != InstanceState::kActive || inst.generation != h.generation) {
            return nullptr;
        }
        return &inst;
    }

    const GarnetEngineInstance *get(InstanceHandle h) const {
        if (h.index >= kMaxGpuInstances || h.generation == 0ull) return nullptr;
        const GarnetEngineInstance &inst = slots_[h.index];
        if (inst.state != InstanceState::kActive || inst.generation != h.generation) {
            return nullptr;
        }
        return &inst;
    }

    const GarnetEngineInstance *getSlot(uint32_t idx) const {
        if (idx >= kMaxGpuInstances || slots_[idx].state != InstanceState::kActive) {
            return nullptr;
        }
        return &slots_[idx];
    }

    InstanceHandle findByPciRegId(uint64_t pciRegId) const {
        if (pciRegId == 0ull) return InstanceHandle {};
        for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
            if (slots_[i].state == InstanceState::kActive &&
                slots_[i].pciRegistryId == pciRegId) {
                return InstanceHandle { i, slots_[i].generation };
            }
        }
        return InstanceHandle {};
    }

    InstanceHandle findByBdf(PciBdf bdf) const {
        if (bdf.isZero() || !bdf.isValid()) return InstanceHandle {};
        for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
            if (slots_[i].state == InstanceState::kActive && slots_[i].bdf == bdf) {
                return InstanceHandle { i, slots_[i].generation };
            }
        }
        return InstanceHandle {};
    }

    uint32_t activeCount() const {
        uint32_t n = 0u;
        for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
            if (slots_[i].state == InstanceState::kActive) ++n;
        }
        return n;
    }

    // Lowest active slot with display capability, falling back to lowest active slot.
    uint32_t primaryIndex() const {
        uint32_t firstActive = kInvalidInstanceId;
        for (uint32_t i = 0u; i < kMaxGpuInstances; ++i) {
            if (slots_[i].state != InstanceState::kActive) continue;
            if (firstActive == kInvalidInstanceId) firstActive = i;
            if (slots_[i].ipOps.get(IpBlockKind::kDcn) != nullptr) return i;
        }
        return firstActive;
    }

private:
    GarnetEngineInstance slots_[kMaxGpuInstances] {};
    uint64_t             nextGeneration_ { 1ull };
};

} // namespace garnet::v030
