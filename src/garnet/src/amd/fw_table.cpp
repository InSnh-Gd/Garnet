// Firmware tables for the explicitly selected ASIC (see ../fw/fw_table.h).
// Supports two compile-time modes selected by GARNET_EMBED_FW (default 1):
//   - GARNET_EMBED_FW=1 (embedded): generated $(BUILD)/firmware/fw_<blob>.c files
//     provide each payload and size; absent blobs are zero-length stubs.
//   - GARNET_EMBED_FW=0 (externalized): generated $(BUILD)/firmware/fw_manifest.c
//     pins exact byte sizes and 32-byte SHA-256 digests in read-only __TEXT,__const;
//     fw_vfs_loader.cpp authenticates and loads the active ASIC's blobs from
//     /Library/Application Support/Garnet/firmware/ into wired kernel memory.
// The tables are filled lazily because external size values are not constant
// expressions and a kext must not depend on C++ global-constructor ordering.
#include "../fw/fw_table.h"
#include "amdgpu_asic.h"
#include "garnet_fw_loader_pure.h"

#ifndef GARNET_EMBED_FW
#define GARNET_EMBED_FW 1
#endif

namespace amdgpu {

#if GARNET_EMBED_FW
// ---- symbols from generated $(BUILD)/firmware/fw_*.c files ----
//
// Names/format match tools/embed-firmware.py's output and the existing
// historical hand-written firmware source: `const uint8_t <sym>[]` (64-byte
// aligned) + `const size_t <sym>_size`.
#define FW_DECL(sym) extern const uint8_t fw_##sym[]; extern const size_t fw_##sym##_size;
extern "C" {
// Navi 48 (GC 12.0.1, MP0 14.0.3)
FW_DECL(psp_14_0_3_sos) FW_DECL(psp_14_0_3_ta)
FW_DECL(gc_12_0_1_imu) FW_DECL(gc_12_0_1_pfp) FW_DECL(gc_12_0_1_me) FW_DECL(gc_12_0_1_mec)
FW_DECL(gc_12_0_1_uni_mes) FW_DECL(gc_12_0_1_rlc)
FW_DECL(smu_14_0_3) FW_DECL(sdma_7_0_1)
// Navi 44 (GC 12.0.0, MP0 14.0.2)
FW_DECL(psp_14_0_2_sos) FW_DECL(psp_14_0_2_ta)
FW_DECL(gc_12_0_0_imu) FW_DECL(gc_12_0_0_pfp) FW_DECL(gc_12_0_0_me) FW_DECL(gc_12_0_0_mec)
FW_DECL(gc_12_0_0_uni_mes) FW_DECL(gc_12_0_0_rlc)
FW_DECL(smu_14_0_2) FW_DECL(sdma_7_0_0)
FW_DECL(dcn_4_0_1_dmcub) FW_DECL(vcn_5_0_0)
} // extern "C"
#undef FW_DECL
#else
// ---- compile-time SHA-256 manifest from $(BUILD)/firmware/fw_manifest.c ----
extern "C" {
extern const uint32_t              g_garnet_fw_manifest_chips;
extern const uint32_t              g_garnet_fw_manifest_count;
extern const GarnetFwManifestEntry g_garnet_fw_manifest[garnet_fw::kFwChips][garnet_fw::kFwIdCount];
} // extern "C"
#endif

namespace {

constexpr uint32_t kCount = static_cast<uint32_t>(FwId::Count);
constexpr uint32_t kChips = 2;   // 0 = Navi 48, 1 = Navi 44

static_assert(kCount == garnet_fw::kFwIdCount, "FwId::Count must match garnet_fw::kFwIdCount");
static_assert(kChips == garnet_fw::kFwChips, "kChips must match garnet_fw::kFwChips");

// Plain zero-initialized statics — no constructor, lands in .bss.
FwBlob g_table[kChips][kCount];
bool   g_built = false;
#if GARNET_EMBED_FW
garnet_fw::FwLoadStatus g_embeddedStatus = garnet_fw::FwLoadStatus::NotLoaded;
#else
volatile uint32_t g_externalReady = 0u;
#endif

// Explicit chip slot: Navi 48 -> 0, Navi 44 -> 1. Any other id (including
// Unknown and nullptr) has no slot and fails instead of aliasing a chip.
bool chip_index_for(const AsicInfo *a, uint32_t &out) {
    if (!a) return false;
    if (a->id == AsicId::Navi48) { out = 0u; return true; }
    if (a->id == AsicId::Navi44) { out = 1u; return true; }
    return false;
}

void set(uint32_t chip, FwId id, const uint8_t *data, size_t size, const char *name) {
    g_table[chip][static_cast<uint32_t>(id)] = FwBlob{ data, size, name, id };
}

void build_table() {
    if (g_built) return;
    const AsicInfo *chips[kChips] = { asic_by_id(AsicId::Navi48), asic_by_id(AsicId::Navi44) };
#if GARNET_EMBED_FW
    const uint8_t *data[kChips][kCount] = {
        { fw_psp_14_0_3_sos, fw_psp_14_0_3_ta, fw_gc_12_0_1_imu, fw_gc_12_0_1_pfp, fw_gc_12_0_1_me,
          fw_gc_12_0_1_mec, nullptr, nullptr, fw_gc_12_0_1_uni_mes, fw_gc_12_0_1_rlc, nullptr,
          fw_smu_14_0_3, fw_sdma_7_0_1, fw_dcn_4_0_1_dmcub, fw_vcn_5_0_0 },
        { fw_psp_14_0_2_sos, fw_psp_14_0_2_ta, fw_gc_12_0_0_imu, fw_gc_12_0_0_pfp, fw_gc_12_0_0_me,
          fw_gc_12_0_0_mec, nullptr, nullptr, fw_gc_12_0_0_uni_mes, fw_gc_12_0_0_rlc, nullptr,
          fw_smu_14_0_2, fw_sdma_7_0_0, fw_dcn_4_0_1_dmcub, fw_vcn_5_0_0 },
    };
    const size_t size[kChips][kCount] = {
        { fw_psp_14_0_3_sos_size, fw_psp_14_0_3_ta_size, fw_gc_12_0_1_imu_size, fw_gc_12_0_1_pfp_size,
          fw_gc_12_0_1_me_size, fw_gc_12_0_1_mec_size, 0, 0, fw_gc_12_0_1_uni_mes_size,
          fw_gc_12_0_1_rlc_size, 0, fw_smu_14_0_3_size, fw_sdma_7_0_1_size,
          fw_dcn_4_0_1_dmcub_size, fw_vcn_5_0_0_size },
        { fw_psp_14_0_2_sos_size, fw_psp_14_0_2_ta_size, fw_gc_12_0_0_imu_size, fw_gc_12_0_0_pfp_size,
          fw_gc_12_0_0_me_size, fw_gc_12_0_0_mec_size, 0, 0, fw_gc_12_0_0_uni_mes_size,
          fw_gc_12_0_0_rlc_size, 0, fw_smu_14_0_2_size, fw_sdma_7_0_0_size,
          fw_dcn_4_0_1_dmcub_size, fw_vcn_5_0_0_size },
    };
    for (uint32_t c = 0; c < kChips; c++) {
        const AsicFwNames &n = chips[c]->fw;
        const char *names[kCount] = { n.psp_sos, n.psp_ta, n.gc_imu, n.gc_pfp, n.gc_me, n.gc_mec, n.gc_mes,
                                      n.gc_mes1, n.gc_uni_mes, n.gc_rlc, n.gc_toc, n.smu, n.sdma, n.dcn_dmcub, n.vcn };
        for (uint32_t i = 0; i < kCount; i++)
            set(c, static_cast<FwId>(i), size[c][i] ? data[c][i] : nullptr, size[c][i], names[i]);
    }
#else
    for (uint32_t c = 0; c < kChips; c++) {
        const AsicFwNames &n = chips[c]->fw;
        const char *names[kCount] = { n.psp_sos, n.psp_ta, n.gc_imu, n.gc_pfp, n.gc_me, n.gc_mec, n.gc_mes,
                                      n.gc_mes1, n.gc_uni_mes, n.gc_rlc, n.gc_toc, n.smu, n.sdma, n.dcn_dmcub, n.vcn };
        for (uint32_t i = 0; i < kCount; i++)
            set(c, static_cast<FwId>(i), nullptr, 0u, names[i]);
    }
#endif
    g_built = true;
}

bool str_eq(const char *a, const char *b) {
    while (*a != '\0' && *b != '\0') {
        if (*a != *b) return false;
        ++a;
        ++b;
    }
    return *a == *b;
}

#if GARNET_EMBED_FW
bool is_optional(uint32_t i) {
    const FwId id = static_cast<FwId>(i);
    return id == FwId::GC_MES || id == FwId::GC_MES1 || id == FwId::GC_TOC ||
           id == FwId::DCN_DMUB || id == FwId::VCN;
}
#endif

} // anonymous namespace

const FwBlob *fw_get(FwId id) {
    build_table();
    uint32_t idx = static_cast<uint32_t>(id);
    if (idx >= kCount) return nullptr;
    uint32_t c = 0;
    if (!chip_index_for(asic_current(), c)) return nullptr;
#if !GARNET_EMBED_FW
    (void)__atomic_load_n(&g_externalReady, __ATOMIC_ACQUIRE);
#endif
    return &g_table[c][idx];
}

const FwBlob *fw_find_by_name(const char *name) {
    if (name == nullptr) return nullptr;
    build_table();
    uint32_t c = 0;
    if (!chip_index_for(asic_current(), c)) return nullptr;
#if !GARNET_EMBED_FW
    (void)__atomic_load_n(&g_externalReady, __ATOMIC_ACQUIRE);
#endif
    for (uint32_t i = 0; i < kCount; ++i) {
        if (str_eq(g_table[c][i].name, name)) return &g_table[c][i];
    }
    return nullptr;
}

bool fw_chip_complete(const AsicInfo *asic) {
    if (asic == nullptr) return false;
    build_table();
    uint32_t c = 0;
    if (!chip_index_for(asic, c)) return false;
#if GARNET_EMBED_FW
    for (uint32_t i = 0; i < kCount; ++i)
        if (!is_optional(i) && g_table[c][i].size == 0) return false;
    return true;
#else
    return garnet_fw::manifest_chip_complete(g_garnet_fw_manifest[c]);
#endif
}

bool fw_is_externalized() {
#if GARNET_EMBED_FW
    return false;
#else
    return true;
#endif
}

#if GARNET_EMBED_FW

bool fw_ensure_loaded(const AsicInfo *asic, const char **outStatus, const char **outSource) {
    if (!asic) {
        g_embeddedStatus = garnet_fw::FwLoadStatus::NoChipSelected;
        if (outStatus) *outStatus = garnet_fw::status_name(g_embeddedStatus);
        if (outSource) *outSource = "unavailable";
        return false;
    }
    if (!fw_chip_complete(asic)) {
        g_embeddedStatus = garnet_fw::FwLoadStatus::ManifestIncomplete;
        if (outStatus) *outStatus = garnet_fw::status_name(g_embeddedStatus);
        if (outSource) *outSource = "unavailable";
        return false;
    }
    g_embeddedStatus = garnet_fw::FwLoadStatus::ReadyEmbedded;
    if (outStatus) *outStatus = garnet_fw::status_name(g_embeddedStatus);
    if (outSource) *outSource = "embedded";
    return true;
}

void fw_release_runtime() {
    // Embedded firmware lives in read-only __TEXT,__const; nothing to free.
}

const char *fw_status_name() {
    return garnet_fw::status_name(g_embeddedStatus);
}

const char *fw_source_name() {
    return g_embeddedStatus == garnet_fw::FwLoadStatus::ReadyEmbedded ? "embedded" : "embedded";
}

#else

// Internal bridge called by fw_vfs_loader.cpp once externalized blobs pass SHA-256 verification.
void fw_table_publish_external(uint32_t chip, const garnet_fw::ExternalCache &cache) {
    build_table();
    if (chip >= kChips) return;
    for (uint32_t i = 0u; i < kCount; ++i) {
        g_table[chip][i].data = cache.slots[i].data;
        g_table[chip][i].size = cache.slots[i].size;
    }
    __atomic_store_n(&g_externalReady, 1u, __ATOMIC_RELEASE);
}

void fw_table_clear_external() {
    __atomic_store_n(&g_externalReady, 0u, __ATOMIC_RELEASE);
    if (!g_built) return;
    for (uint32_t c = 0u; c < kChips; ++c) {
        for (uint32_t i = 0u; i < kCount; ++i) {
            g_table[c][i].data = nullptr;
            g_table[c][i].size = 0u;
        }
    }
}

#endif

} // namespace amdgpu
