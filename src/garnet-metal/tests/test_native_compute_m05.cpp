/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Host ASan+UBSan unit tests for Garnet's pure-native GFX12 compute PM4 runtime:
 * - AMDGPU ELF mach acceptance (0x48 Navi 44 and 0x4E Navi 48 on GFX12 only)
 * - Dynamic SKU derivation across all 6 virtual RDNA 4 SKU profiles
 * - GFX12 scratch ring preamble (COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI + COMPUTE_TMPRING_SIZE)
 * - Decision 6 / Decision 11 invariants (PARTIAL_TG_EN=0, INTERLEAVE=64, L0 0x180 vs IB-end 0x1C3F1)
 * - Stage Binding Table zero-page safety (no 0x0 BDA in unbound slots)
 */
#include "native/gm_native_compute_pure.h"
#include "rdna4_emu_types.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

static int g_tests_run = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

struct ParsedShWrite {
    uint32_t reg_byte;
    uint32_t value;
};

static int test_elf_mach_validation() {
    ++g_tests_run;
    /* GFX12 must accept both 0x48 (GFX1200 / Navi 44) and 0x4E (GFX1201 / Navi 48). */
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x00000048u));
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x0000004Eu));
    /* Upper feature bits (e.g. XNACK/SRAMECC) preserve low-byte mach match. */
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x00000448u));
    CHECK(gm_native_gfx12_elf_mach_valid(true, 0x0000044Eu));

    /* Reject GFX11 / GFX10 / invalid mach values even when is_gfx12 is true. */
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x00000041u));
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x00000037u));
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x00000000u));
    CHECK(!gm_native_gfx12_elf_mach_valid(true, 0x000000FFu));

    /* Reject non-GFX12 device level regardless of mach. */
    CHECK(!gm_native_gfx12_elf_mach_valid(false, 0x00000048u));
    CHECK(!gm_native_gfx12_elf_mach_valid(false, 0x0000004Eu));
    return 0;
}

static int test_all_six_rdna4_sku_profiles() {
    ++g_tests_run;
    CHECK(RDNA4_SKU_COUNT == 6);

    for (int i = 0; i < RDNA4_SKU_COUNT; ++i) {
        const rdna4_sku_profile_t *sku = rdna4_get_sku_profile(static_cast<rdna4_sku_id_t>(i));
        CHECK(sku != nullptr);

        const uint32_t gc_ver =
            (static_cast<uint32_t>(sku->gc_major) << 16) |
            (static_cast<uint32_t>(sku->gc_minor) << 8) |
            static_cast<uint32_t>(sku->gc_rev);

        gm_native_gpu_profile_t prof = {};
        CHECK(gm_native_gpu_profile_from_geometry(&prof, gc_ver, sku->num_se, sku->num_cu_total));
        CHECK(prof.is_gfx12);
        CHECK(prof.num_se == sku->num_se);
        CHECK(prof.max_se == sku->num_se);
        CHECK(prof.num_cu == sku->num_cu_total);
        CHECK(prof.scratch_wavesize_granularity_shift == 8u);

        if (sku->is_navi48) {
            CHECK(gc_ver == GM_NATIVE_GC_12_0_1_NAVI48);
            CHECK(prof.num_se == 4u);
            CHECK(prof.num_cu == 64u);
            CHECK(prof.max_scratch_waves == 2048u);
        } else {
            CHECK(gc_ver == GM_NATIVE_GC_12_0_0_NAVI44);
            CHECK(prof.num_se == 2u);
            CHECK(prof.num_cu == 32u);
            CHECK(prof.max_scratch_waves == 1024u);
        }

        /* COMPUTE_RESOURCE_LIMITS derivation */
        const uint32_t lim_1w = gm_native_derive_compute_resource_limits(&prof, 1u, 0u);
        CHECK((lim_1w & (1u << 22)) == 0u); /* SIMD_DEST_CNTL=0 for 1 wave/WG */
        CHECK((lim_1w & (1u << 23)) == 0u); /* 16 CUs/SE is multiple of 4 => FORCE_SIMD_DIST=0 */
        CHECK((lim_1w & 0x3FFu) == 0u);

        const uint32_t lim_4w = gm_native_derive_compute_resource_limits(&prof, 4u, 16u);
        CHECK((lim_4w & (1u << 22)) != 0u);              /* SIMD_DEST_CNTL=1 for 4 waves/WG */
        CHECK((lim_4w & 0x3FFu) == 16u * prof.max_sa_per_se); /* GFX12 WAVES_PER_SH is per SE */

        /* Scratch wavesize alignment + odd 256B channel interleave */
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 0u) == 0u);
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 1u) == 256u);
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 256u) == 256u);
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 512u) == 768u);  /* odd 256B multiple */
        CHECK(gm_native_align_scratch_bytes_per_wave(&prof, 1024u) == 1280u); /* odd 256B multiple */

        /* COMPUTE_TMPRING_SIZE derivation: WAVES is per-SE, WAVESIZE is bytes >> 8 */
        uint32_t tmpring = 0u;
        uint64_t total_bytes = 0ull;
        const uint32_t bpw = gm_native_align_scratch_bytes_per_wave(&prof, 1024u); /* 1280 = 5 * 256 */
        CHECK(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, bpw,
                                                    &tmpring, &total_bytes));
        const uint32_t expected_waves_per_se = prof.max_scratch_waves / prof.max_se;
        CHECK(expected_waves_per_se == 512u); /* Both Navi 44 (1024/2) and Navi 48 (2048/4) => 512 waves/SE */
        CHECK((tmpring & 0xFFFu) == expected_waves_per_se);
        CHECK(((tmpring >> 12u) & 0x3FFFFu) == (bpw >> 8u));
        CHECK(total_bytes == static_cast<uint64_t>(prof.max_scratch_waves) * bpw);

        /* Unaligned scratch bytes must fail closed. */
        CHECK(!gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, 100u,
                                                     &tmpring, &total_bytes));
    }
    return 0;
}

static int test_shader_rsrc_and_stage_table_zero_page() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));

    gm_native_shader_rsrc_input_t in = {};
    in.num_vgprs = 24u;
    in.num_shared_vgprs = 0u;
    in.float_mode = 0xC0u;
    in.wave_size = 64u;
    in.num_user_sgprs = 4u;
    in.lds_bytes = 2048u;
    in.scratch_bytes_per_wave = 1280u;
    in.exec_size_bytes = 320u;
    in.tidig_comp_cnt = 2u;
    in.wgp_mode = true;
    in.tgid_x_en = true;
    in.tgid_y_en = true;
    in.tgid_z_en = true;
    in.tg_size_en = false;

    gm_native_shader_rsrc_regs_t regs = {};
    CHECK(gm_native_derive_shader_rsrc(&prof, &in, &regs));

    /* Wave64 VGPR granularity = 4: (24 - 1) / 4 = 5 */
    CHECK((regs.rsrc1 & 0x3Fu) == 5u);
    CHECK(((regs.rsrc1 >> 12u) & 0xFFu) == 0xC0u);
    CHECK((regs.rsrc1 & (1u << 29)) != 0u); /* WGP_MODE */

    /* RSRC2: SCRATCH_EN=1, USER_SGPR=4, TGID_XYZ=1, TIDIG_COMP_CNT=2, LDS_SIZE=4 (2048/512) */
    CHECK((regs.rsrc2 & 1u) == 1u);
    CHECK(((regs.rsrc2 >> 1u) & 0x1Fu) == 4u);
    CHECK(((regs.rsrc2 >> 7u) & 0x7u) == 0x7u);
    CHECK(((regs.rsrc2 >> 11u) & 0x3u) == 2u);
    CHECK(((regs.rsrc2 >> 15u) & 0x1FFu) == 4u);

    /* RSRC3: INST_PREF_SIZE in bits [11:4] must be non-zero and <= 128 */
    const uint32_t inst_pref = (regs.rsrc3 >> 4u) & 0xFFu;
    CHECK(inst_pref > 0u && inst_pref <= 128u);

    /* Stage Binding Table: unbound slots MUST receive zero_page_va (never 0x0 BDA). */
    uint8_t table[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES];
    const uint64_t zero_va = 0x0000000100004000ull;
    const uint64_t bufs[3] = {0x0000000100010000ull, 0ull, 0x0000000100020000ull};
    const uint32_t grid[3] = {1024u, 2u, 1u};
    CHECK(gm_native_build_stage_table(table, bufs, 3u, zero_va, grid));

    for (uint32_t slot = 0u; slot < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++slot) {
        uint64_t got_va = 0ull;
        std::memcpy(&got_va, table + slot * 8u, sizeof(got_va));
        CHECK(got_va != 0ull);
        if (slot == 0u) CHECK(got_va == bufs[0]);
        else if (slot == 2u) CHECK(got_va == bufs[2]);
        else CHECK(got_va == zero_va);
    }

    uint32_t got_grid[3] = {};
    std::memcpy(got_grid, table + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, sizeof(got_grid));
    CHECK(got_grid[0] == 1024u && got_grid[1] == 2u && got_grid[2] == 1u);

    /* Zero zero_page_va must fail closed. */
    CHECK(!gm_native_build_stage_table(table, bufs, 3u, 0ull, grid));
    /* Non-canonical VA must fail closed. */
    const uint64_t bad_va[1] = {0x0001000000001000ull};
    CHECK(!gm_native_build_stage_table(table, bad_va, 1u, zero_va, grid));
    return 0;
}

static int test_pm4_ib_packets_scratch_barriers_and_no_partial_tg() {
    ++g_tests_run;
    gm_native_gpu_profile_t prof = {};
    CHECK(gm_native_gpu_profile_from_geometry(&prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u));

    uint32_t ib_words[512];
    gm_native_compute_ib_t ib;
    CHECK(gm_native_ib_init(&ib, ib_words, 512u));

    const uint64_t scratch_va = 0x0000000123456000ull;
    const uint32_t bpw = gm_native_align_scratch_bytes_per_wave(&prof, 512u);
    uint32_t tmpring = 0u;
    uint64_t scratch_bytes = 0ull;
    CHECK(gm_native_derive_scratch_tmpring_size(&prof, prof.max_scratch_waves, bpw,
                                                &tmpring, &scratch_bytes));

    /* Unaligned scratch VA must fail closed. */
    CHECK(!gm_native_ib_emit_preamble(&ib, scratch_va + 4ull, tmpring));
    CHECK(gm_native_ib_emit_preamble(&ib, scratch_va, tmpring));

    /* Dispatch 1: Wave64 */
    gm_native_compute_dispatch_t d0 = {};
    d0.code_va = 0x0000000100100000ull;
    d0.rsrc1 = 0x200C0003u;
    d0.rsrc2 = 0x00001B89u; /* SCRATCH_EN=1 */
    d0.rsrc3 = 0x00000050u;
    d0.compute_resource_limits = gm_native_derive_compute_resource_limits(&prof, 1u, 0u);
    d0.wave_size = 64u;
    d0.threads[0] = 64u; d0.threads[1] = 1u; d0.threads[2] = 1u;
    d0.groups[0] = 16u; d0.groups[1] = 1u; d0.groups[2] = 1u;
    d0.user_data[0] = 0x00200000u;
    d0.user_data[1] = 0x00000001u;
    d0.user_data[2] = 0x002001A0u;
    d0.user_data[3] = 0x00000001u;
    d0.num_user_sgprs = 4u;

    /* Hardware PARTIAL_TG_EN request MUST be rejected! */
    d0.partial_tg_requested = true;
    CHECK(!gm_native_ib_emit_dispatch(&ib, &d0));
    d0.partial_tg_requested = false;
    CHECK(gm_native_ib_emit_dispatch(&ib, &d0));

    /* Intra-CB L0-only barrier (0x180 GLV_INV | GLK_INV) */
    CHECK(gm_native_ib_emit_barrier(&ib, GM_NATIVE_BARRIER_L0_COHERENT));

    /* Dispatch 2: Wave32 */
    gm_native_compute_dispatch_t d1 = d0;
    d1.code_va = 0x0000000100100400ull;
    d1.wave_size = 32u;
    d1.threads[0] = 32u;
    CHECK(gm_native_ib_emit_dispatch(&ib, &d1));

    /* IB-end host-visible rinse (0x1C3F1) + 8-dw alignment pad */
    CHECK(gm_native_ib_finalize(&ib));
    CHECK(!ib.overflowed);
    CHECK((ib.len_dw & 7u) == 0u);
    CHECK(ib.dispatches_emitted == 2u);
    CHECK(ib.l0_barriers_emitted == 1u);
    CHECK(ib.host_barriers_emitted == 1u);

    /* Walk every PM4 packet in the emitted IB and verify exact hardware encodings. */
    bool saw_interleave_64 = false;
    bool saw_scratch_lo = false;
    bool saw_scratch_hi = false;
    bool saw_tmpring = false;
    bool saw_w64_dispatch = false;
    bool saw_w32_dispatch = false;
    uint32_t saw_l0_acquire = 0u;
    uint32_t saw_host_acquire = 0u;

    uint32_t pos = 0u;
    while (pos < ib.len_dw) {
        const uint32_t hdr = ib.buf[pos];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            ++pos;
            continue;
        }
        CHECK((hdr >> 30) == GM_NATIVE_PM4_TYPE3);
        const uint32_t op = (hdr >> 8) & 0xFFu;
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFu) + 1u;
        CHECK(pos + 1u + cnt <= ib.len_dw);

        if (op == GM_NATIVE_PM4_OP_SET_SH_REG) {
            const uint32_t reg_off = ib.buf[pos + 1u];
            for (uint32_t j = 0u; j + 1u < cnt; ++j) {
                const uint32_t byte_addr = GM_NATIVE_GFX12_SH_REG_BASE + ((reg_off + j) << 2);
                const uint32_t val = ib.buf[pos + 2u + j];
                if (byte_addr == GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE) {
                    CHECK(val == 64u);
                    saw_interleave_64 = true;
                } else if (byte_addr == GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO) {
                    CHECK(val == static_cast<uint32_t>(scratch_va >> 8));
                    saw_scratch_lo = true;
                } else if (byte_addr == GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI) {
                    CHECK(val == static_cast<uint32_t>((scratch_va >> 40) & 0xFFu));
                    saw_scratch_hi = true;
                } else if (byte_addr == GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE) {
                    CHECK(val == tmpring);
                    saw_tmpring = true;
                }
            }
        } else if (op == GM_NATIVE_PM4_OP_DISPATCH_DIRECT) {
            CHECK(cnt == 4u);
            const uint32_t init = ib.buf[pos + 4u];
            /* PARTIAL_TG_EN (bit 1) MUST NEVER BE SET! */
            CHECK((init & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u);
            if (init == GM_NATIVE_DISP_INITIATOR_W64) saw_w64_dispatch = true;
            else if (init == GM_NATIVE_DISP_INITIATOR_W32) saw_w32_dispatch = true;
            else CHECK(false);
        } else if (op == GM_NATIVE_PM4_OP_ACQUIRE_MEM) {
            CHECK(cnt == 7u);
            CHECK(ib.buf[pos + 2u] == 0xFFFFFFFFu);
            CHECK(ib.buf[pos + 3u] == GM_NATIVE_MEC_COHER_SIZE_HI);
            const uint32_t gcr = ib.buf[pos + 7u];
            if (gcr == GM_NATIVE_GCR_CNTL_L0_COHERENT) ++saw_l0_acquire;
            else if (gcr == GM_NATIVE_GCR_CNTL_HOST_VISIBLE) ++saw_host_acquire;
            else CHECK(false);
        } else if (op == GM_NATIVE_PM4_OP_EVENT_WRITE) {
            CHECK(cnt == 1u);
            CHECK(ib.buf[pos + 1u] == GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH);
        } else {
            CHECK(false);
        }

        pos += 1u + cnt;
    }

    CHECK(saw_interleave_64);
    CHECK(saw_scratch_lo && saw_scratch_hi && saw_tmpring);
    CHECK(saw_w64_dispatch && saw_w32_dispatch);
    CHECK(saw_l0_acquire == 1u);
    CHECK(saw_host_acquire == 1u);
    return 0;
}

} // namespace

int main() {
    if (test_elf_mach_validation() != 0) return 1;
    if (test_all_six_rdna4_sku_profiles() != 0) return 1;
    if (test_shader_rsrc_and_stage_table_zero_page() != 0) return 1;
    if (test_pm4_ib_packets_scratch_barriers_and_no_partial_tg() != 0) return 1;
    std::printf("test_native_compute_m05: %d/4 suites PASS (all 6 RDNA 4 SKUs verified)\n", g_tests_run);
    return 0;
}
