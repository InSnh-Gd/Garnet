// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Per-ASIC firmware loader translating Garnet firmware table blobs into
// lazily staged PSP LOAD_IP_FW payloads.

#pragma once

#include <stdint.h>

#include "amdgpu_psp.h"
#include "amdgpu_regs.h"

namespace amdgpu {

struct FwPayloadEntry {
    uint32_t       fw_type = 0;
    const uint8_t *src     = nullptr;
    uint32_t       size    = 0;
    uint64_t       mc      = 0;
    bool           staged  = false;
};

constexpr uint32_t kFwLoaderMaxEntries = 48u;

struct FwLoaderState {
    DeviceContext  *dev         = nullptr;
    PSPContext     *psp         = nullptr;
    FwPayloadEntry  entries[kFwLoaderMaxEntries] = {};
    uint32_t        count       = 0;
    bool            smuPresent  = false;
    bool            imuPresent  = false;
    bool            rlcPresent  = false;
    bool            cpPresent   = false;
    bool            mesPresent  = false;
    bool            sdmaPresent = false;
    bool            dmubPresent = false;
    uint32_t        vcnVersion  = 0;
};

kern_return_t fw_loader_prepare(DeviceContext &dev, PSPContext &psp, FwLoaderState &state);
const FwPayloadEntry *fw_loader_find(const FwLoaderState &state, uint32_t fw_type);
FirmwareLoader fw_loader_make(FwLoaderState &state);

} // namespace amdgpu
