// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Pure bridge helpers mapping live IpDiscovery / IPBaseTable / VRAM state into
// garnet::v030::GarnetEngineRegistry and garnet::v030::IpDispatchTable.
// Zero IOKit or framework headers so host ASan+UBSan tests exercise the exact
// same classification and fail-closed gates as Garnet.kext.

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "../../v030/garnet_ip_dispatch_pure.h"

namespace amdgpu {
namespace ip_dispatch {

// Default ON; boot-arg garnet-ip-dispatch=0 disables v0.3.0 table-driven IP
// dispatch and engine registry cleanly with legacy fallback.
constexpr bool boot_enabled(bool present, uint32_t val) {
    return !present || val != 0u;
}

inline garnet::v030::IpVersion to_v030_ver(IPVersion v) {
    return garnet::v030::IpVersion { v.major, v.minor, v.rev };
}

// Construct a v0.3.0 IpVersionSet from Garnet's resolved IPBaseTable.
// On RDNA 4 silicon, MES 12.1.0 is integrated with GC 12.0.{0,1} (no separate
// IP Discovery HW ID); future GFX 13.x intentionally leaves MES unresolved and
// fails closed at kGfx with DispatchStatus::kReservedFutureIp.
inline garnet::v030::IpVersionSet build_ip_version_set(const IPBaseTable &ip,
                                                       bool hasActiveVcn,
                                                       bool hasDcn) {
    garnet::v030::IpVersionSet out {};
    const IPVersion gcVer = ip.getVersion(IPBlock::GC);
    const IPVersion gmcVer = ip.isResolved(IPBlock::GMC) ? ip.getVersion(IPBlock::GMC) : gcVer;
    const IPVersion sdmaVer = ip.getVersion(IPBlock::SDMA0);

    out.set(garnet::v030::IpBlockKind::kGfx, to_v030_ver(gcVer));
    out.set(garnet::v030::IpBlockKind::kGmc, to_v030_ver(gmcVer));
    if (gcVer.major == 12u && gcVer.minor == 0u && (gcVer.rev == 0u || gcVer.rev == 1u)) {
        out.set(garnet::v030::IpBlockKind::kMes, garnet::v030::IpVersion { 12u, 1u, 0u });
    }
    out.set(garnet::v030::IpBlockKind::kSdma, to_v030_ver(sdmaVer));

    if (hasActiveVcn && ip.isResolved(IPBlock::VCN)) {
        out.set(garnet::v030::IpBlockKind::kVcn, to_v030_ver(ip.getVersion(IPBlock::VCN)));
    }
    if (hasDcn && ip.isResolved(IPBlock::DMU)) {
        out.set(garnet::v030::IpBlockKind::kDcn, to_v030_ver(ip.getVersion(IPBlock::DMU)));
    }
    return out;
}

inline garnet::v030::VramGeometry build_vram_geometry(uint64_t totalBytes,
                                                      uint64_t visibleBytes,
                                                      uint64_t bar0Phys,
                                                      uint64_t bar0Size,
                                                      const garnet::v030::SkuInfo *sku) {
    garnet::v030::VramGeometry g {};
    if (totalBytes == 0ull) return g;
    const uint64_t vis = (visibleBytes > totalBytes) ? totalBytes : visibleBytes;
    g.totalBytes   = totalBytes;
    g.visibleBytes = vis;
    g.highBytes    = totalBytes - vis;
    g.bar0Base     = bar0Phys;
    g.bar0Size     = bar0Size;
    g.rebarFull    = (vis == totalBytes);
    if (sku) {
        g.busWidthBits        = sku->geometry.vramBusWidthBits;
        g.mallSizeMiB         = sku->geometry.mallSizeMiB;
        g.displayMallChannels = sku->geometry.displayMallChans;
    }
    return g;
}

inline const char *dispatch_status_name(garnet::v030::DispatchStatus st) {
    switch (st) {
    case garnet::v030::DispatchStatus::kOk:                   return "ok";
    case garnet::v030::DispatchStatus::kMissingRequiredIp:    return "missing-required-ip";
    case garnet::v030::DispatchStatus::kUnsupportedIpVersion: return "unsupported-ip-version";
    case garnet::v030::DispatchStatus::kReservedFutureIp:     return "reserved-future-ip";
    case garnet::v030::DispatchStatus::kInvalidRule:          return "invalid-rule";
    case garnet::v030::DispatchStatus::kExtTableFull:         return "ext-table-full";
    case garnet::v030::DispatchStatus::kDuplicateRule:        return "duplicate-rule";
    }
    return "unknown";
}

inline const char *registry_status_name(garnet::v030::RegistryStatus st) {
    switch (st) {
    case garnet::v030::RegistryStatus::kOk:                  return "active";
    case garnet::v030::RegistryStatus::kInvalidArgs:         return "invalid-args";
    case garnet::v030::RegistryStatus::kUnsupportedSku:      return "unsupported-sku";
    case garnet::v030::RegistryStatus::kInvalidVramGeometry: return "invalid-vram-geometry";
    case garnet::v030::RegistryStatus::kIpDispatchFailed:    return "ip-dispatch-failed";
    case garnet::v030::RegistryStatus::kDuplicatePciRegId:   return "duplicate-pci-reg-id";
    case garnet::v030::RegistryStatus::kDuplicateBdf:        return "duplicate-bdf";
    case garnet::v030::RegistryStatus::kTableFull:           return "table-full";
    case garnet::v030::RegistryStatus::kNotFound:            return "not-found";
    case garnet::v030::RegistryStatus::kStaleGeneration:     return "stale-generation";
    }
    return "unknown";
}

inline const char *ip_block_kind_name(garnet::v030::IpBlockKind b) {
    switch (b) {
    case garnet::v030::IpBlockKind::kGfx:  return "gfx";
    case garnet::v030::IpBlockKind::kGmc:  return "gmc";
    case garnet::v030::IpBlockKind::kMes:  return "mes";
    case garnet::v030::IpBlockKind::kSdma: return "sdma";
    case garnet::v030::IpBlockKind::kVcn:  return "vcn";
    case garnet::v030::IpBlockKind::kDcn:  return "dcn";
    case garnet::v030::IpBlockKind::kCount: break;
    }
    return "unknown";
}

} // namespace ip_dispatch
} // namespace amdgpu
