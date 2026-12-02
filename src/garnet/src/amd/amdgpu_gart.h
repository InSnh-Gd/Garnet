// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Portions ported from lemonade-sdk/mac-amdgpu (dext/amdgpu/amdgpu_gart.h,
// commit 99f17badeb85d1596ed0487993d09d05fa812fa5):
//   Copyright (c) 2026 Geramy Loveless (MIT License)

#pragma once

#include <stdint.h>

#include "amdgpu_ip.h"
#include "amdgpu_regs.h"
#include "amdgpu_sysmem.h"

namespace amdgpu {

struct GMCContext;

struct GARTBinding {
    SysMem   sysmem      {};
    uint64_t busAddr     { 0 };
    void    *cpuAddr     { nullptr };
    uint64_t sizeBytes   { 0 };
    uint64_t gartOffset  { 0 };
    uint64_t gartMCAddr  { 0 };
    uint32_t numGPUPages { 0 };
    bool     ownsSysMem  { false };
    bool     ready       { false };
};

struct GARTContext {
    bool        enabled             { false };
    uint64_t    pageTableVRAMOffset { 0 };
    uint64_t    pageTableSize       { 0 };
    uint32_t    numPTEs             { 0 };
    uint64_t    gartStart           { 0 };
    uint64_t    gartEnd             { 0 };
    uint64_t    gartSize            { 0 };
    uint64_t    nextOffset          { 0 };
    GMCContext *gmc                 { nullptr };
    bool        reads_supported     { false };
};

kern_return_t gart_init(DeviceContext &dev, GMCContext &gmc, GARTContext &gart);

kern_return_t gart_bind_sysmem(DeviceContext &dev, GARTContext &gart,
                               uint64_t sizeBytes, uint64_t alignment,
                               GARTBinding *outBinding);

kern_return_t gart_bind_existing(DeviceContext &dev, GARTContext &gart,
                                 uint64_t busAddr, uint64_t sizeBytes,
                                 GARTBinding *binding);

kern_return_t gart_unbind(DeviceContext &dev, GARTContext &gart,
                          GARTBinding *binding);

} // namespace amdgpu
