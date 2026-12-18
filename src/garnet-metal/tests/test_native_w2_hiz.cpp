/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_w2_hiz.cpp - Offline host verification for Wave 2 GFX12 HiZ FULL_REZ:
 *   - PA_SC_HIZ_INFO.FORMAT(0) (UNORM16) even for Z32F
 *   - DB_Z_INFO.TILE_SURFACE_ENABLE == 0 on GFX12
 *   - PA_SC_HIS_INFO == 0 & DB_STENCIL_INFO.TILE_STENCIL_DISABLE == 1
 *   - PA_SC_HIZ_BASE / PA_SC_HIZ_BASE_EXT / PA_SC_HIZ_SIZE_XY (incl. >40-bit VA)
 *   - Dynamic PA_SC_MODE_CNTL_1.WALK_ALIGN8_PRIM_FITS_ST (0 w/ HiZ, 1 w/o HiZ)
 *   - FULL_REZ + GPU 4B hiz_metadata_va + CP_COND_EXEC + EARLY_Z_THEN_RE_Z
 *   - PKT3_WRITE_DATA invalidation on Z+S depth write (and none on read-only)
 *   - Meta clear op keeping HiZ enabled even when ps_exports_depth=true
 *   - GARNET_NATIVE_HIZ=0 kill-switch & chip_rev==0 guard
 *   - Alignment / zero-VA / zero-tile validation & fail-closed behavior
 *   - SDMA7 CONSTANT_FILL 0xFFFF0000u initial HiZ clear packet encoding
 */
#include "native/gm_native_blit_pure.h"
#include "native/gm_native_gfx_pure.h"
#include "native/gm_native_gfx_state.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static int g_checks = 0;

#define CHECK(expr)                                                                 \
    do {                                                                            \
        ++g_checks;                                                                 \
        if (!(expr)) {                                                              \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);    \
            return 1;                                                               \
        }                                                                           \
    } while (0)

static gm_native_gfx_depth_target_t make_valid_hiz_dt(gm_native_gfx_format_t fmt,
                                                      uint64_t hiz_va,
                                                      uint64_t meta_va) {
    gm_native_gfx_depth_target_t dt = {};
    dt.z_gpu_va = 0x0000008100000000ull; /* >40-bit VA exercises BASE_EXT */
    if (fmt == GM_NATIVE_FMT_DEPTH32F_S8)
        dt.stencil_gpu_va = 0x0000008101000000ull;
    dt.hiz_gpu_va = hiz_va;
    dt.hiz_metadata_va = meta_va;
    dt.format = fmt;
    dt.width = 1920u;
    dt.height = 1080u;
    dt.sample_count = 1u;
    dt.hiz_width_in_tiles = 240u;  /* align(ceil(1920/8), 2) = 240 */
    dt.hiz_height_in_tiles = 136u; /* align(ceil(1080/8), 2) = 136 */
    dt.z_swizzle_mode = 3u;
    dt.s_swizzle_mode = 3u;
    dt.hiz_swizzle_mode = 3u;
    dt.hiz_enabled = true;
    dt.z_compress_disable = true;
    dt.s_compress_disable = true;
    return dt;
}

/* 1. Exact Mesa 27 GFX12 HiZ register encoding (FORMAT(0) for Z32F, no HiS, no HTILE bit). */
static int test_hiz_reg_suite_and_format0() {
    std::vector<uint32_t> buf(2048u, 0u);
    gm_native_gfx_ib_chain_t chain;
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000160000000ull,
                                           static_cast<uint32_t>(buf.size())));

    gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
    CHECK(wa.hiz_wa == GM_NATIVE_GFX12_HIZ_WA_FULL_REZ);
    CHECK(!wa.is_chip_rev_0);

    gm_native_gfx_encoder_t enc;
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
    enc.enable_hiz = true;

    const uint64_t hiz_va = 0x0000034000000000ull; /* bits [47:40] = 0x03 -> BASE_EXT */
    const uint64_t meta_va = 0x0000034100000000ull;
    const auto dt = make_valid_hiz_dt(GM_NATIVE_FMT_DEPTH32_FLOAT, hiz_va, meta_va);

    CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
    CHECK(enc.pass_has_hiz);
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

    gm_native_gfx_ib_oracle_t o;
    CHECK(gm_native_oracle_parse_chain(&o, &chain));
    CHECK(o.malformed_packets == 0u);
    CHECK(o.out_of_range_regs == 0u);

    uint32_t v = 0u;
    /* PA_SC_HIZ_INFO: SURFACE_ENABLE=1, FORMAT=0 (UNORM16 EVEN FOR Z32F!), SW_MODE=3 */
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, &v));
    CHECK((v & GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE) != 0u);
    CHECK((v & (1u << 1)) == 0u); /* FORMAT MUST be 0 on GFX12! */
    CHECK(((v >> 2) & 0x7u) == 3u);

    /* HiS MUST be disabled in both PA_SC_HIS_INFO and DB_STENCIL_INFO. */
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028B98_PA_SC_HIS_INFO, &v));
    CHECK(v == 0u);
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_02801C_DB_STENCIL_INFO, &v));
    CHECK((v & GM_NATIVE_DB_STENCIL_INFO_TILE_DISABLE) != 0u);

    /* DB_Z_INFO must NOT set HTILE TILE_SURFACE_ENABLE on GFX12. */
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028018_DB_Z_INFO, &v));
    CHECK((v & GM_NATIVE_DB_Z_INFO_TILE_SURFACE_EN) == 0u);

    /* PA_SC_HIZ_BASE / BASE_EXT / SIZE_XY exact 64-bit encoding. */
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028B9C_PA_SC_HIZ_BASE, &v));
    CHECK(v == static_cast<uint32_t>((hiz_va >> 8) & 0xFFFFFFFFu));
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028BA0_PA_SC_HIZ_BASE_EXT, &v));
    CHECK(v == static_cast<uint32_t>((hiz_va >> 40) & 0xFFu));
    CHECK(v == 0x03u);
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028BA4_PA_SC_HIZ_SIZE_XY, &v));
    CHECK(v == ((240u - 1u) | ((136u - 1u) << 16)));

    /* Dynamic WALK_ALIGN8_PRIM_FITS_ST == 0 when HiZ is active. */
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, &v));
    CHECK((v & GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST) == 0u);

    /* Also verify clearing depth target restores WALK_ALIGN8_PRIM_FITS_ST == 1. */
    gm_native_gfx_ib_chain_init(&chain, 512u);
    CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000160010000ull,
                                           static_cast<uint32_t>(buf.size())));
    gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
    CHECK(gm_native_gfx_encoder_set_depth_target(&enc, nullptr));
    CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));
    CHECK(gm_native_oracle_parse_chain(&o, &chain));
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, &v));
    CHECK((v & GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST) != 0u);
    CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, &v));
    CHECK(v == 0u);
    return 0;
}

/* 2. FULL_REZ + CP_COND_EXEC + EARLY_Z_THEN_RE_Z + WRITE_DATA invalidation. */
static int test_full_rez_cond_exec_and_invalidation() {
    std::vector<uint32_t> buf(2048u, 0u);
    const uint64_t hiz_va = 0x0000008340000000ull;
    const uint64_t meta_va = 0x0000008341000000ull;
    gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);

    /* Case A: Depth-only (no stencil) -> emits COND_EXEC(meta_va, 6) restoring HiZ + EARLY_Z_THEN_LATE_Z. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000161000000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        enc.enable_hiz = true;

        const auto dt = make_valid_hiz_dt(GM_NATIVE_FMT_DEPTH32F_S8, hiz_va, meta_va);
        gm_native_gfx_depth_stencil_state_t ds = {};
        ds.depth_test_enable = true;
        ds.depth_write_enable = true;
        ds.depth_compare_func = GM_NATIVE_CMP_GREATER; /* Reverse-Z */
        ds.stencil_enable = false;
        ds.early_z_enable = true;

        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
        CHECK(enc.cond_exec_emitted == 1u);
        CHECK(enc.hiz_invalidations_emitted == 0u);
        CHECK(enc.pass_hiz_info_active);
        /* Shadow entries for PA_SC_HIZ_INFO & DB_SHADER_CONTROL must be invalidated. */
        CHECK(!gm_native_shadow_test(enc.shadow.ctx_valid,
                                     gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_028B94_PA_SC_HIZ_INFO)));
        CHECK(!gm_native_shadow_test(enc.shadow.ctx_valid,
                                     gm_native_gfx12_ctx_reg_off(GM_NATIVE_R_02806C_DB_SHADER_CONTROL)));
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t o;
        CHECK(gm_native_oracle_parse_chain(&o, &chain));
        CHECK(o.cond_exec_pkts == 1u);
        CHECK(o.write_data_pkts == 0u);
        CHECK(o.last_cond_exec_va == meta_va);
        CHECK(o.last_cond_exec_count == 6u); /* PA_SC_HIZ_INFO (3 DW) + DB_SHADER_CONTROL (3 DW) */

        /* Verify the unconditional pre-COND_EXEC write switched to RE_Z, and the
         * post-COND_EXEC body restores HiZ=ON (FORMAT=0) and EARLY_Z_THEN_LATE_Z. */
        bool saw_rez = false;
        bool saw_restore_hiz = false;
        for (uint32_t i = 0u; i + 5u < chain.chunks[0].len_dw; ++i) {
            if (chain.chunks[0].buf[i] == gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_COND_EXEC, 3u)) {
                CHECK(i >= 6u);
                const uint32_t prev_hiz_val = chain.chunks[0].buf[i - 4u];
                const uint32_t prev_db_sc = chain.chunks[0].buf[i - 1u];
                CHECK((prev_hiz_val & GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE) == 0u);
                saw_rez = ((prev_db_sc & GM_NATIVE_DB_SC_Z_ORDER(3u)) ==
                           GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_RE_Z));
                const uint32_t post_hiz_val = chain.chunks[0].buf[i + 7u];
                const uint32_t post_db_sc = chain.chunks[0].buf[i + 10u];
                saw_restore_hiz = ((post_hiz_val & GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE) != 0u) &&
                                  ((post_hiz_val & (1u << 1)) == 0u) &&
                                  ((post_db_sc & GM_NATIVE_DB_SC_Z_ORDER(3u)) ==
                                   GM_NATIVE_DB_SC_Z_ORDER(GM_NATIVE_DB_SC_Z_ORDER_EARLY_Z_THEN_LATE_Z));
            }
        }
        CHECK(saw_rez);
        CHECK(saw_restore_hiz);
    }

    /* Case B: Z+S conflict with depth write -> disables HiZ and emits WRITE_DATA(0) to meta_va. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000161010000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        enc.enable_hiz = true;

        const auto dt = make_valid_hiz_dt(GM_NATIVE_FMT_DEPTH32F_S8, hiz_va, meta_va);
        gm_native_gfx_depth_stencil_state_t ds = {};
        ds.depth_test_enable = true;
        ds.depth_write_enable = true;
        ds.depth_compare_func = GM_NATIVE_CMP_LESS;
        ds.stencil_enable = true;
        ds.early_z_enable = true;

        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
        CHECK(enc.hiz_wa_overrides == 1u);
        CHECK(enc.hiz_invalidations_emitted == 1u);
        CHECK(!enc.pass_hiz_info_active);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t o;
        CHECK(gm_native_oracle_parse_chain(&o, &chain));
        CHECK(o.cond_exec_pkts == 0u);
        CHECK(o.write_data_pkts == 1u);
        CHECK(o.last_write_data_va == meta_va);
        CHECK(o.last_write_data_val == 0u);
    }

    /* Case C: Z+S conflict read-only depth -> disables HiZ, NO metadata invalidation. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000161020000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        enc.enable_hiz = true;

        const auto dt = make_valid_hiz_dt(GM_NATIVE_FMT_DEPTH32F_S8, hiz_va, meta_va);
        gm_native_gfx_depth_stencil_state_t ds = {};
        ds.depth_test_enable = true;
        ds.depth_write_enable = false;
        ds.depth_compare_func = GM_NATIVE_CMP_LESS;
        ds.stencil_enable = true;

        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
        CHECK(enc.hiz_wa_overrides == 1u);
        CHECK(enc.hiz_invalidations_emitted == 0u);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t o;
        CHECK(gm_native_oracle_parse_chain(&o, &chain));
        CHECK(o.write_data_pkts == 0u);
    }

    /* Case D: Internal meta clear op keeps HiZ enabled even on ps_exports_depth=true. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000161030000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        enc.enable_hiz = true;

        auto dt = make_valid_hiz_dt(GM_NATIVE_FMT_DEPTH32_FLOAT, hiz_va, meta_va);
        dt.hiz_is_meta_op = true;
        gm_native_gfx_depth_stencil_state_t ds = {};
        ds.depth_test_enable = true;
        ds.depth_write_enable = true;
        ds.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
        ds.ps_exports_depth = true;

        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(gm_native_gfx_encoder_set_depth_stencil_state(&enc, &ds));
        CHECK(enc.pass_hiz_info_active);
        CHECK(enc.cond_exec_emitted == 0u);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t o;
        CHECK(gm_native_oracle_parse_chain(&o, &chain));
        uint32_t hiz_val = 0u;
        CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, &hiz_val));
        CHECK((hiz_val & GM_NATIVE_PA_SC_HIZ_SURFACE_ENABLE) != 0u);
    }

    return 0;
}

/* 3. chip_rev == 0 guard, GARNET_NATIVE_HIZ=0 kill-switch, and validation/fail-closed. */
static int test_guards_killswitch_and_validation() {
    std::vector<uint32_t> buf(2048u, 0u);
    const uint64_t hiz_va = 0x0000000180000000ull;
    const uint64_t meta_va = 0x0000000181000000ull;
    auto dt = make_valid_hiz_dt(GM_NATIVE_FMT_DEPTH32_FLOAT, hiz_va, meta_va);

    /* chip_rev == 0 disables HiZ and sets WALK_ALIGN8_PRIM_FITS_ST = 1. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000162000000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
        wa.is_chip_rev_0 = true;
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        enc.enable_hiz = true;

        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(!enc.pass_has_hiz);
        CHECK(gm_native_gfx_ib_chain_finalize(&chain, false));

        gm_native_gfx_ib_oracle_t o;
        CHECK(gm_native_oracle_parse_chain(&o, &chain));
        uint32_t v = 0u;
        CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028B94_PA_SC_HIZ_INFO, &v));
        CHECK(v == 0u);
        CHECK(gm_native_oracle_get_reg(&o, GM_NATIVE_R_028A4C_PA_SC_MODE_CNTL_1, &v));
        CHECK((v & GM_NATIVE_PA_SC_MODE1_WALK_ALIGN8_PRIM_FITS_ST) != 0u);
    }

    /* GARNET_NATIVE_HIZ=0 kill-switch disables HiZ via gm_native_hiz_enabled(). */
    {
        CHECK(setenv("GARNET_NATIVE_HIZ", "0", 1) == 0);
        CHECK(!gm_native_hiz_enabled());

        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000162010000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        CHECK(!enc.enable_hiz);
        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &dt));
        CHECK(!enc.pass_has_hiz);

        CHECK(unsetenv("GARNET_NATIVE_HIZ") == 0);
        CHECK(gm_native_hiz_enabled());
    }

    /* Validation rejects misaligned HiZ VA, misaligned meta VA, zero tile dimensions;
     * null hiz_gpu_va fails closed with HiZ disabled. */
    {
        gm_native_gfx_ib_chain_t chain;
        gm_native_gfx_ib_chain_init(&chain, 512u);
        CHECK(gm_native_gfx_ib_chain_add_chunk(&chain, buf.data(), 0x0000000162020000ull,
                                               static_cast<uint32_t>(buf.size())));
        gm_native_gfx12_wa_config_t wa = gm_native_gfx12_default_wa_config(2680u);
        gm_native_gfx_encoder_t enc;
        gm_native_gfx_encoder_init(&enc, &chain, nullptr, &wa);
        enc.enable_hiz = true;

        auto bad = dt;
        bad.hiz_gpu_va = hiz_va + 0x1000ull; /* not 64 KiB aligned for SW_64KB_2D */
        CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &bad));

        bad = dt;
        bad.hiz_swizzle_mode = 2u;
        bad.hiz_gpu_va = hiz_va + 0x80ull; /* not 256B aligned */
        CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &bad));

        bad = dt;
        bad.hiz_metadata_va = meta_va + 2ull; /* not 4B aligned */
        CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &bad));

        bad = dt;
        bad.hiz_width_in_tiles = 0u;
        CHECK(!gm_native_gfx_encoder_set_depth_target(&enc, &bad));

        bad = dt;
        bad.hiz_gpu_va = 0ull; /* fail-closed: disables HiZ instead of faulting GPU */
        CHECK(gm_native_gfx_encoder_set_depth_target(&enc, &bad));
        CHECK(!enc.pass_has_hiz);
    }

    /* SDMA7 CONST_FILL packet encodes 0xFFFF0000u initial HiZ clear value. */
    {
        uint32_t pkt[GM_NATIVE_SDMA7_CONST_FILL_DWORDS] = {};
        CHECK(gm_native_sdma7_build_const_fill(pkt, hiz_va, 65536ull,
                                               GM_NATIVE_GFX12_HIZ_INITIAL_VALUE));
        CHECK((pkt[0] & 0xFFu) == GM_NATIVE_SDMA7_OP_CONST_FILL);
        CHECK(pkt[1] == static_cast<uint32_t>(hiz_va & 0xFFFFFFFFull));
        CHECK(pkt[2] == static_cast<uint32_t>(hiz_va >> 32));
        CHECK(pkt[3] == 0xFFFF0000u);
        CHECK(pkt[4] == 65535u);
    }

    return 0;
}

int main() {
    if (test_hiz_reg_suite_and_format0() != 0)
        return 1;
    if (test_full_rez_cond_exec_and_invalidation() != 0)
        return 1;
    if (test_guards_killswitch_and_validation() != 0)
        return 1;
    std::printf("PASS: test_native_w2_hiz (%d checks)\n", g_checks);
    return 0;
}
