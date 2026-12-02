// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Geramy Loveless (upstream mac-amdgpu MIT base)
// Copyright (c) 2026 Garnet Contributors.
//
// Ported from lemonade-sdk/mac-amdgpu @ 99f17badeb85d1596ed0487993d09d05fa812fa5
// (dext/amdgpu/imu_v12_0.cpp).

#include "amdgpu_imu.h"

#include <IOKit/IOReturn.h>

#include "amdgpu_log.h"

namespace amdgpu {

kern_return_t
imu_init_full(const DeviceContext &dev, IMUContext &imu)
{
    (void)dev;
    if (!imu.microcode_loaded) {
        IMU_LOG("init_full: IMU_I/IMU_D not yet loaded via PSP — deferring");
        return kIOReturnNotReady;
    }

    imu.inited = true;
    IMU_LOG("init_full: IMU microcode staged (ver=%#x); RLC autoload brings IMU online",
            imu.imu_fw_version);
    return kIOReturnSuccess;
}

} // namespace amdgpu
