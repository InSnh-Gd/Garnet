// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions adapted from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_discovery.cpp,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)

#include "amdgpu_discovery.h"
#include "amdgpu_log.h"

#define DISC_LOG(fmt, ...) AMDGPU_LOG("disc", fmt, ##__VA_ARGS__)

namespace amdgpu {

namespace {

void copy_entry(const IpDiscovery::IpEntry &entry, IPBlock block, IPBaseTable &table) {
    table.setVersion(block, { entry.major, entry.minor, entry.revision });
    const int limit = entry.numBases < IPBaseTable::kMaxBaseSegments
                          ? static_cast<int>(entry.numBases)
                          : IPBaseTable::kMaxBaseSegments;
    for (int seg = 0; seg < limit; ++seg) {
        table.setBase(block, seg, entry.bases[seg]);
    }
}

struct BlockMapping {
    uint16_t hwId;
    uint8_t  instance;
    IPBlock  block;
    bool     required;
};

constexpr BlockMapping kMappings[] = {
    { IpDiscovery::HwGc,     0, IPBlock::GC,     true  },
    { IpDiscovery::HwMp0,    0, IPBlock::MP0,    true  },
    { IpDiscovery::HwMp1,    0, IPBlock::MP1,    true  },
    { IpDiscovery::HwMmhub,  0, IPBlock::MMHUB,  true  },
    { IpDiscovery::HwOsssys, 0, IPBlock::OSSSYS, true  },
    { IpDiscovery::HwHdp,    0, IPBlock::HDP,    true  },
    { IpDiscovery::HwSdma0,  0, IPBlock::SDMA0,  true  },
    { IpDiscovery::HwNbif,   0, IPBlock::NBIO,   true  },
    { IpDiscovery::HwUmc,    0, IPBlock::UMC,    false },
    { IpDiscovery::HwDmu,    0, IPBlock::DMU,    false },
    { kDiscoverySmuioHwId,   0, IPBlock::SMUIO,  false },
    { IpDiscovery::HwThm,    0, IPBlock::THM,    false },
};

} // namespace

bool fill_ip_base_table(const IpDiscovery &disc, IPBaseTable &out,
                        IpDiscovery::VcnInfo &vcnOut) {
    out = IPBaseTable {};
    vcnOut = IpDiscovery::VcnInfo {};
    if (!disc.isValid()) {
        return false;
    }

    for (const BlockMapping &m : kMappings) {
        IpDiscovery::IpEntry entry {};
        if (disc.findIp(m.hwId, m.instance, entry) && entry.numBases > 0u) {
            copy_entry(entry, m.block, out);
        } else if (m.required) {
            DISC_LOG("missing required IP hwId=%u inst=%u", m.hwId, m.instance);
            return false;
        }
    }

    // Mirror GC base into GMC alias for callers addressing GC hub registers.
    if (out.isResolved(IPBlock::GC, 0)) {
        out.setVersion(IPBlock::GMC, out.getVersion(IPBlock::GC));
        for (int seg = 0; seg < IPBaseTable::kMaxBaseSegments; ++seg) {
            if (out.isResolved(IPBlock::GC, seg)) {
                out.setBase(IPBlock::GMC, seg, out.getBase(IPBlock::GC, seg));
            }
        }
    }

    // Optional second SDMA instance (hwId 42 inst 1 or hwId 43 inst 0).
    IpDiscovery::IpEntry sdma1 {};
    if ((disc.findIp(IpDiscovery::HwSdma0, 1, sdma1) || disc.findIp(43u, 0, sdma1)) &&
        sdma1.numBases > 0u) {
        copy_entry(sdma1, IPBlock::SDMA1, out);
    }

    // VCN 5.0.0 discovery is strictly non-fatal to graphics bring-up.
    IpDiscovery::VcnInfo parsedVcn {};
    if (disc.readVcn5(parsedVcn)) {
        vcnOut = parsedVcn;
        for (unsigned i = 0; i < IpDiscovery::VcnInfo::MaxInstances; ++i) {
            if ((parsedVcn.activeMask & (1u << i)) != 0u) {
                copy_entry(parsedVcn.instances[i].ip, IPBlock::VCN, out);
                break;
            }
        }
    } else {
        vcnOut = IpDiscovery::VcnInfo {};
    }

    return true;
}

} // namespace amdgpu
