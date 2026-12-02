// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Garnet Contributors.
//
// Dual-mode per-ASIC firmware registry supporting embedded firmware arrays
// (GARNET_EMBED_FW=1) and external SHA-256-verified VFS loading
// (GARNET_EMBED_FW=0). Fails closed when no ASIC is selected or unknown.

#ifndef GARNET_EMBED_FW
#define GARNET_EMBED_FW 1
#endif

#include "../fw/fw_table.h"
#include "amdgpu_asic.h"
#include "garnet_fw_loader_pure.h"

#include <stddef.h>
#include <stdint.h>

namespace amdgpu {

namespace {

bool str_eq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a != '\0' && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool chip_index(const AsicInfo *asic, uint32_t &outIdx) {
    if (!asic) return false;
    if (asic->id == AsicId::Navi48) { outIdx = 0u; return true; }
    if (asic->id == AsicId::Navi44) { outIdx = 1u; return true; }
    return false;
}

} // namespace

#if GARNET_EMBED_FW

extern "C" {
#define DECL_FW(sym) \
    extern const uint8_t fw_##sym[]; \
    extern const size_t  fw_##sym##_size

DECL_FW(psp_14_0_3_sos);
DECL_FW(psp_14_0_3_ta);
DECL_FW(gc_12_0_1_imu);
DECL_FW(gc_12_0_1_pfp);
DECL_FW(gc_12_0_1_me);
DECL_FW(gc_12_0_1_mec);
DECL_FW(gc_12_0_1_uni_mes);
DECL_FW(gc_12_0_1_rlc);
DECL_FW(smu_14_0_3);
DECL_FW(sdma_7_0_1);

DECL_FW(psp_14_0_2_sos);
DECL_FW(psp_14_0_2_ta);
DECL_FW(gc_12_0_0_imu);
DECL_FW(gc_12_0_0_pfp);
DECL_FW(gc_12_0_0_me);
DECL_FW(gc_12_0_0_mec);
DECL_FW(gc_12_0_0_uni_mes);
DECL_FW(gc_12_0_0_rlc);
DECL_FW(smu_14_0_2);
DECL_FW(sdma_7_0_0);

DECL_FW(dcn_4_0_1_dmcub);
DECL_FW(vcn_5_0_0);

#undef DECL_FW
} // extern "C"

namespace {

constexpr uint32_t kBlobCount = static_cast<uint32_t>(FwId::Count);

struct RawFwRef {
    const uint8_t *data;
    const size_t  *sizePtr;
    const char    *name;
    FwId           id;
    bool           required;
};

#define REF_REQ(sym, id) { fw_##sym, &fw_##sym##_size, #sym, FwId::id, true }
#define REF_OPT(sym, id) { fw_##sym, &fw_##sym##_size, #sym, FwId::id, false }
#define REF_NONE(nm, id) { nullptr,  nullptr,          nm,   FwId::id, false }

static const RawFwRef kRawTable[garnet_fw::kFwChips][kBlobCount] = {
    // 0: Navi 48 (GC 12.0.1, PSP 14.0.3, SMU 14.0.3, SDMA 7.0.1)
    {
        REF_REQ(psp_14_0_3_sos,    PSP_SOS),
        REF_REQ(psp_14_0_3_ta,     PSP_TA),
        REF_REQ(gc_12_0_1_imu,     GC_IMU),
        REF_REQ(gc_12_0_1_pfp,     GC_PFP),
        REF_REQ(gc_12_0_1_me,      GC_ME),
        REF_REQ(gc_12_0_1_mec,     GC_MEC),
        REF_NONE("gc_12_0_1_mes",  GC_MES),
        REF_NONE("gc_12_0_1_mes1", GC_MES1),
        REF_REQ(gc_12_0_1_uni_mes, GC_UNI_MES),
        REF_REQ(gc_12_0_1_rlc,     GC_RLC),
        REF_NONE("gc_12_0_1_toc",  GC_TOC),
        REF_REQ(smu_14_0_3,        SMU),
        REF_REQ(sdma_7_0_1,        SDMA),
        REF_REQ(dcn_4_0_1_dmcub,   DCN_DMUB),
        REF_OPT(vcn_5_0_0,         VCN),
    },
    // 1: Navi 44 (GC 12.0.0, PSP 14.0.2, SMU 14.0.2, SDMA 7.0.0)
    {
        REF_REQ(psp_14_0_2_sos,    PSP_SOS),
        REF_REQ(psp_14_0_2_ta,     PSP_TA),
        REF_REQ(gc_12_0_0_imu,     GC_IMU),
        REF_REQ(gc_12_0_0_pfp,     GC_PFP),
        REF_REQ(gc_12_0_0_me,      GC_ME),
        REF_REQ(gc_12_0_0_mec,     GC_MEC),
        REF_NONE("gc_12_0_0_mes",  GC_MES),
        REF_NONE("gc_12_0_0_mes1", GC_MES1),
        REF_REQ(gc_12_0_0_uni_mes, GC_UNI_MES),
        REF_REQ(gc_12_0_0_rlc,     GC_RLC),
        REF_NONE("gc_12_0_0_toc",  GC_TOC),
        REF_REQ(smu_14_0_2,        SMU),
        REF_REQ(sdma_7_0_0,        SDMA),
        REF_REQ(dcn_4_0_1_dmcub,   DCN_DMUB),
        REF_OPT(vcn_5_0_0,         VCN),
    },
};

#undef REF_REQ
#undef REF_OPT
#undef REF_NONE

// Populated lazily without global constructors.
static FwBlob gLiveBlobs[garnet_fw::kFwChips][kBlobCount];
static bool   gLiveReady = false;

void sync_embedded_table() {
    if (gLiveReady) return;
    for (uint32_t c = 0; c < garnet_fw::kFwChips; ++c) {
        for (uint32_t i = 0; i < kBlobCount; ++i) {
            const RawFwRef &r = kRawTable[c][i];
            const size_t sz = r.sizePtr ? *r.sizePtr : 0u;
            gLiveBlobs[c][i].data = (r.data && sz > 0u) ? r.data : nullptr;
            gLiveBlobs[c][i].size = sz;
            gLiveBlobs[c][i].name = r.name;
            gLiveBlobs[c][i].id = r.id;
        }
    }
    gLiveReady = true;
}

} // namespace

const FwBlob *fw_get(FwId id) {
    const uint32_t idx = static_cast<uint32_t>(id);
    if (idx >= kBlobCount) return nullptr;
    uint32_t chip = 0u;
    if (!chip_index(asic_current(), chip)) return nullptr;
    sync_embedded_table();
    return &gLiveBlobs[chip][idx];
}

const FwBlob *fw_find_by_name(const char *name) {
    if (!name || name[0] == '\0') return nullptr;
    uint32_t chip = 0u;
    if (!chip_index(asic_current(), chip)) return nullptr;
    sync_embedded_table();
    for (uint32_t i = 0; i < kBlobCount; ++i) {
        if (str_eq(gLiveBlobs[chip][i].name, name)) {
            return &gLiveBlobs[chip][i];
        }
    }
    return nullptr;
}

bool fw_chip_complete(const AsicInfo *asic) {
    uint32_t chip = 0u;
    if (!chip_index(asic, chip)) return false;
    sync_embedded_table();
    for (uint32_t i = 0; i < kBlobCount; ++i) {
        if (kRawTable[chip][i].required && gLiveBlobs[chip][i].size == 0u) {
            return false;
        }
    }
    return true;
}

bool fw_ensure_loaded(const AsicInfo *asic, const char **outStatus, const char **outSource) {
    const bool ok = fw_chip_complete(asic);
    if (outStatus) *outStatus = ok ? "ready-embedded" : "manifest-incomplete";
    if (outSource) *outSource = ok ? "embedded" : "unavailable";
    return ok;
}

void fw_release_runtime() {}
bool fw_is_externalized() { return false; }
const char *fw_status_name() { return "ready-embedded"; }
const char *fw_source_name() { return "embedded"; }

#else // GARNET_EMBED_FW == 0

extern "C" {
extern const GarnetFwManifestEntry g_garnet_fw_manifest[garnet_fw::kFwChips][garnet_fw::kFwIdCount];
}

namespace {

constexpr uint32_t kBlobCount = static_cast<uint32_t>(FwId::Count);
static_assert(kBlobCount == garnet_fw::kFwIdCount, "FwId::Count must match kFwIdCount");

static FwBlob   gExtBlobs[garnet_fw::kFwChips][kBlobCount];
static bool     gExtInited = false;
static uint32_t gExtPublishedChip = 0xFFFFFFFFu;

void ensure_ext_init() {
    if (gExtInited) return;
    for (uint32_t c = 0; c < garnet_fw::kFwChips; ++c) {
        for (uint32_t i = 0; i < kBlobCount; ++i) {
            gExtBlobs[c][i].data = nullptr;
            gExtBlobs[c][i].size = 0u;
            gExtBlobs[c][i].name = g_garnet_fw_manifest[c][i].name;
            gExtBlobs[c][i].id = static_cast<FwId>(i);
        }
    }
    gExtInited = true;
}

} // namespace

void fw_table_publish_external(uint32_t chip, const garnet_fw::ExternalCache &cache) {
    ensure_ext_init();
    if (chip >= garnet_fw::kFwChips) return;
    for (uint32_t i = 0; i < kBlobCount; ++i) {
        gExtBlobs[chip][i].data = cache.slots[i].data;
        gExtBlobs[chip][i].size = cache.slots[i].size;
        gExtBlobs[chip][i].name = g_garnet_fw_manifest[chip][i].name;
        gExtBlobs[chip][i].id = static_cast<FwId>(i);
    }
    gExtPublishedChip = chip;
}

void fw_table_clear_external() {
    ensure_ext_init();
    for (uint32_t c = 0; c < garnet_fw::kFwChips; ++c) {
        for (uint32_t i = 0; i < kBlobCount; ++i) {
            gExtBlobs[c][i].data = nullptr;
            gExtBlobs[c][i].size = 0u;
        }
    }
    gExtPublishedChip = 0xFFFFFFFFu;
}

const FwBlob *fw_get(FwId id) {
    const uint32_t idx = static_cast<uint32_t>(id);
    if (idx >= kBlobCount) return nullptr;
    uint32_t chip = 0u;
    if (!chip_index(asic_current(), chip)) return nullptr;
    ensure_ext_init();
    return &gExtBlobs[chip][idx];
}

const FwBlob *fw_find_by_name(const char *name) {
    if (!name || name[0] == '\0') return nullptr;
    uint32_t chip = 0u;
    if (!chip_index(asic_current(), chip)) return nullptr;
    ensure_ext_init();
    for (uint32_t i = 0; i < kBlobCount; ++i) {
        if (str_eq(gExtBlobs[chip][i].name, name)) {
            return &gExtBlobs[chip][i];
        }
    }
    return nullptr;
}

bool fw_chip_complete(const AsicInfo *asic) {
    uint32_t chip = 0u;
    if (!chip_index(asic, chip)) return false;
    return garnet_fw::manifest_chip_complete(g_garnet_fw_manifest[chip]);
}

bool fw_is_externalized() { return true; }

#endif // GARNET_EMBED_FW

} // namespace amdgpu
