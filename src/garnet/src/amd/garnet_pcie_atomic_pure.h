#pragma once

#include <stddef.h>
#include <stdint.h>

#include "garnet_boot_default_pure.h"

namespace amdgpu {

// PCIe Capability (ID 0x10) registers and AtomicOps bit definitions (PCIe Base Spec 7.5.3).
constexpr uint8_t  kPcieCapIdExpress           = 0x10u;
constexpr uint8_t  kPcieCapRegFlags            = 0x02u;
constexpr uint8_t  kPcieCapRegDevCap2          = 0x24u;
constexpr uint8_t  kPcieCapRegDevCtl2          = 0x28u;
constexpr uint8_t  kPcieCapMinOffset           = 0x40u;
constexpr uint8_t  kPcieCapMaxOffsetV1         = 0xFCu;
constexpr uint8_t  kPcieCapMaxOffsetV2         = 0xD4u; // 0xD4 + 0x28 = 0xFC (2-byte DEVCTL2 fits in 0x00..0xFF)

constexpr uint16_t kPcieCapVersionMask         = 0x000Fu;
constexpr uint16_t kPcieCapPortTypeShift       = 4u;
constexpr uint8_t  kPcieCapPortTypeMask        = 0x0Fu;

constexpr uint8_t  kPciePortEndpoint           = 0x0u;
constexpr uint8_t  kPciePortLegacyEndpoint     = 0x1u;
constexpr uint8_t  kPciePortRootPort           = 0x4u;
constexpr uint8_t  kPciePortUpstreamSwitch     = 0x5u;
constexpr uint8_t  kPciePortDownstreamSwitch   = 0x6u;

constexpr uint32_t kPcieDevCap2AtomicRoute     = 1u << 6;
constexpr uint32_t kPcieDevCap2AtomicComp32    = 1u << 7;
constexpr uint32_t kPcieDevCap2AtomicComp64    = 1u << 8;
constexpr uint32_t kPcieDevCap2AtomicComp128   = 1u << 9;

constexpr uint16_t kPcieDevCtl2AtomicReq       = 1u << 6;
constexpr uint16_t kPcieDevCtl2AtomicEgressBlock = 1u << 7;

constexpr size_t   kPcieAtomicMaxHops          = 16u;

enum PcieAtomicVerdict : uint32_t {
    kAtomicDisabledByDefault = 0u,
    kAtomicEnabled32And64    = 1u,
    kAtomicEnabled32Only     = 2u,
    kAtomicUnsupportedRoot   = 3u,
    kAtomicUnsupportedSwitch = 4u,
    kAtomicEgressBlocked     = 5u,
    kAtomicMalformedChain    = 6u,
};

struct PcieAtomicHop {
    bool     hasPcieCap;
    uint16_t pcieCap;
    uint32_t devCap2;
    uint16_t devCtl2;
};

struct PcieAtomicResult {
    PcieAtomicVerdict verdict;
    bool              shouldEnableEndpoint;
    bool              capable32;
    bool              capable64;
    bool              capable128;
    uint16_t          newEndpointDevCtl2;
    uint32_t          failingHop;
};

constexpr uint8_t garnet_pcie_cap_version(uint16_t pcieCap) {
    return static_cast<uint8_t>(pcieCap & kPcieCapVersionMask);
}

constexpr uint8_t garnet_pcie_port_type(uint16_t pcieCap) {
    return static_cast<uint8_t>((pcieCap >> kPcieCapPortTypeShift) & kPcieCapPortTypeMask);
}

constexpr bool garnet_pcie_atomic_boot_enabled(bool present, uint32_t value) {
    return garnetboot::on_unless_zero(present, value);
}

inline bool garnet_pcie_hop_v2_valid(const PcieAtomicHop &h) {
    return h.hasPcieCap &&
           h.pcieCap != 0xFFFFu &&
           h.devCap2 != 0xFFFFFFFFu &&
           h.devCtl2 != 0xFFFFu &&
           garnet_pcie_cap_version(h.pcieCap) >= 2u;
}

// Evaluates [endpoint, switch..., root_port] fail-closed. Never authorizes an
// endpoint DEVCTL2 write unless optInEnabled is true and every hop verifies.
inline PcieAtomicResult garnet_pcie_eval_atomic_chain(const PcieAtomicHop *hops,
                                                      size_t count,
                                                      bool optInEnabled) {
    PcieAtomicResult res {};
    res.verdict = kAtomicMalformedChain;

    if (count > kPcieAtomicMaxHops) {
        res.failingHop = static_cast<uint32_t>(kPcieAtomicMaxHops);
        return res;
    }
    if (hops == nullptr || count == 0u) {
        res.failingHop = 0u;
        return res;
    }

    const PcieAtomicHop &ep = hops[0];
    res.newEndpointDevCtl2 = ep.devCtl2;
    if (!garnet_pcie_hop_v2_valid(ep)) {
        res.failingHop = 0u;
        return res;
    }
    const uint8_t epType = garnet_pcie_port_type(ep.pcieCap);
    if (epType != kPciePortEndpoint && epType != kPciePortLegacyEndpoint) {
        res.failingHop = 0u;
        return res;
    }
    if (count < 2u) {
        res.failingHop = 0u;
        return res;
    }

    for (size_t i = 1u; i + 1u < count; ++i) {
        const PcieAtomicHop &sw = hops[i];
        if (!garnet_pcie_hop_v2_valid(sw)) {
            res.failingHop = static_cast<uint32_t>(i);
            return res;
        }
        const uint8_t swType = garnet_pcie_port_type(sw.pcieCap);
        if (swType != kPciePortUpstreamSwitch && swType != kPciePortDownstreamSwitch) {
            res.failingHop = static_cast<uint32_t>(i);
            return res;
        }
        if ((sw.devCap2 & kPcieDevCap2AtomicRoute) == 0u) {
            res.verdict = kAtomicUnsupportedSwitch;
            res.failingHop = static_cast<uint32_t>(i);
            return res;
        }
        if ((sw.devCtl2 & kPcieDevCtl2AtomicEgressBlock) != 0u) {
            res.verdict = kAtomicEgressBlocked;
            res.failingHop = static_cast<uint32_t>(i);
            return res;
        }
    }

    const size_t rpIdx = count - 1u;
    const PcieAtomicHop &rp = hops[rpIdx];
    if (!garnet_pcie_hop_v2_valid(rp) || garnet_pcie_port_type(rp.pcieCap) != kPciePortRootPort) {
        res.failingHop = static_cast<uint32_t>(rpIdx);
        return res;
    }
    if ((rp.devCtl2 & kPcieDevCtl2AtomicEgressBlock) != 0u) {
        res.verdict = kAtomicEgressBlocked;
        res.failingHop = static_cast<uint32_t>(rpIdx);
        return res;
    }

    const bool comp32  = (rp.devCap2 & kPcieDevCap2AtomicComp32) != 0u;
    const bool comp64  = (rp.devCap2 & kPcieDevCap2AtomicComp64) != 0u;
    const bool comp128 = (rp.devCap2 & kPcieDevCap2AtomicComp128) != 0u;
    // PCIe Base Spec 7.5.3.15 requires 32-bit completer support as the baseline for 64-bit.
    if (!comp32) {
        res.verdict = kAtomicUnsupportedRoot;
        res.failingHop = static_cast<uint32_t>(rpIdx);
        return res;
    }

    res.capable32 = true;
    res.capable64 = comp64;
    res.capable128 = comp128;
    if (!optInEnabled) {
        res.verdict = kAtomicDisabledByDefault;
        res.shouldEnableEndpoint = false;
        res.newEndpointDevCtl2 = ep.devCtl2;
        return res;
    }

    res.verdict = comp64 ? kAtomicEnabled32And64 : kAtomicEnabled32Only;
    res.shouldEnableEndpoint = true;
    res.newEndpointDevCtl2 = static_cast<uint16_t>(ep.devCtl2 | kPcieDevCtl2AtomicReq);
    return res;
}

constexpr const char *garnet_pcie_atomic_status_str(const PcieAtomicResult &r) {
    switch (r.verdict) {
    case kAtomicDisabledByDefault:
        return r.capable64 ? "off (capable: 32+64)" : "off (capable: 32)";
    case kAtomicEnabled32And64:
        return "enabled (32+64)";
    case kAtomicEnabled32Only:
        return "enabled (32)";
    case kAtomicUnsupportedRoot:
        return "unsupported-root";
    case kAtomicUnsupportedSwitch:
        return "unsupported-switch";
    case kAtomicEgressBlocked:
        return "egress-blocked";
    case kAtomicMalformedChain:
    default:
        return "malformed-chain";
    }
}

} // namespace amdgpu
