// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions adapted from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_discovery.h,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)

#pragma once

#include "amdgpu_ip.h"
#include "ipdiscovery.hpp"

namespace amdgpu {

// Populates IPBaseTable and optional VCN 5.0.0 topology from a validated
// IpDiscovery instance. Returns false if any required graphics/bring-up IP
// block is missing. Optional blocks (THM, SMUIO, DMU, UMC, VCN) never fail
// graphics bring-up when absent or malformed.
bool fill_ip_base_table(const IpDiscovery &disc, IPBaseTable &out,
                        IpDiscovery::VcnInfo &vcnOut);

} // namespace amdgpu
