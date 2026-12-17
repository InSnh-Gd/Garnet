// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Lazy PSP firmware payload inventory and VRAM staging adapter.

#pragma once

#include <stdint.h>
#include <IOKit/IOReturn.h>

#include "amdgpu_psp.h"

namespace amdgpu {

struct DeviceContext;

constexpr uint32_t kFwLoaderMaxEntries = 48u;

struct FwPayloadEntry {
    uint32_t       fwType = 0;
    const uint8_t *src    = nullptr;
    uint32_t       size   = 0;
    uint64_t       mc     = 0;
    bool           staged = false;
};

struct FwLoaderState {
    DeviceContext *dev         = nullptr;
    PSPContext    *psp         = nullptr;
    FwPayloadEntry entries[kFwLoaderMaxEntries] {};
    uint32_t       count       = 0;
    uint32_t       vcnVersion  = 0;
    bool           smuPresent  = false;
    bool           imuPresent  = false;
    bool           rlcPresent  = false;
    bool           cpPresent   = false;
    bool           mesPresent  = false;
    bool           sdmaPresent      = false;
    bool           dmubPresent      = false;
    bool           vcnPresent       = false;
    bool           pspTaPresent     = false;
    bool           pspTaHdcpPresent = false;
    bool           pspTaDtmPresent  = false;
    uint32_t       pspTaHdcpVersion = 0;
    uint32_t       pspTaDtmVersion  = 0;
};

kern_return_t         fw_loader_prepare(DeviceContext &dev, PSPContext &psp, FwLoaderState &state);
const FwPayloadEntry *fw_loader_find(const FwLoaderState &state, uint32_t fwType);
FirmwareLoader        fw_loader_make(FwLoaderState &state);

} // namespace amdgpu
