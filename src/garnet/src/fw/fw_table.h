// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
// Firmware table declarations shared across embedded (GARNET_EMBED_FW=1)
// and external SHA-256 verified (GARNET_EMBED_FW=0) builds.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace amdgpu {

struct AsicInfo;

enum class FwId : uint32_t {
    PSP_SOS = 0,
    PSP_TA,
    GC_IMU,
    GC_PFP,
    GC_ME,
    GC_MEC,
    GC_MES,
    GC_MES1,
    GC_UNI_MES,
    GC_RLC,
    GC_TOC,
    SMU,
    SDMA,
    DCN_DMUB,
    VCN,
    Count,
};

struct FwBlob {
    const uint8_t *data;
    size_t         size;
    const char    *name;
    FwId           id;
};

const FwBlob *fw_get(FwId id);
const FwBlob *fw_find_by_name(const char *name);
bool          fw_chip_complete(const AsicInfo *asic);

// External VFS firmware lifecycle (active when GARNET_EMBED_FW == 0;
// embedded builds always report ready). `maxWaitMs == 0` uses the default
// garnet_fw::kFwMountWaitBudgetMs ceiling.
bool        fw_ensure_loaded(const AsicInfo *asic,
                             const char **outStatus = nullptr,
                             const char **outSource = nullptr,
                             uint32_t maxWaitMs = 0u);
void        fw_release_runtime();
const char *fw_status_name();
const char *fw_source_name();
bool        fw_is_externalized();

} // namespace amdgpu
