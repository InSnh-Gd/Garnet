// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/amdgpu_imu.h).

#pragma once

#include <stdint.h>

#include "amdgpu_regs.h"

namespace amdgpu {

struct IMUContext {
    bool     inited           = false;
    bool     microcode_loaded = false;
    uint32_t imu_fw_version   = 0;
};

kern_return_t imu_init_full(const DeviceContext &dev, IMUContext &imu);

} // namespace amdgpu
