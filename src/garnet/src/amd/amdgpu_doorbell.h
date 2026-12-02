// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// BAR2 doorbell aperture validation and RDNA4 (soc24) doorbell index setup.

#pragma once

#include "amdgpu_regs.h"

namespace amdgpu {

kern_return_t doorbell_init(DeviceContext &dev, DoorbellState &db);

} // namespace amdgpu
