/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_pm4_blit.c - Host ASan+UBSan golden regression tests for direct GFX12
 * PM4 Blit Command Builder (PKT3_DMA_DATA / CP_DMA), fail-closed eligibility
 * classifiers, linear buffer <-> linear 2D texture copies, IB bounds safety,
 * and mixed RADV <-> PM4 per-CB GL2 coherency + timeline handoff.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pm4/gm_pm4_blit.h"

static unsigned g_checks = 0u;
static unsigned g_failures = 0u;

#define CHECK(cond) do { \
    ++g_checks; \
    if (!(cond)) { \
        ++g_failures; \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    } \
} while (0)

static const uint64_t TEST_SRC_VA   = 0x0000100000100000ull;
static const uint64_t TEST_DST_VA   = 0x0000100020000000ull;
static const uint64_t TEST_TEX_VA   = 0x0000100040000000ull;
static const uint64_t TEST_FENCE_VA = 0x0000100060000000ull;
static const uint64_t TEST_IB_VA    = 0x0000100080000000ull;

static gm_pm4_blit_buf_copy_desc_t make_valid_buf_copy(void) {
    gm_pm4_blit_buf_copy_desc_t d;
    memset(&d, 0, sizeof(d));
    d.gc_version          = GM_PM4_GC_12_0_0_NAVI44;
    d.src_gpu_va          = TEST_SRC_VA;
    d.src_offset          = 64ull;
    d.src_buffer_len      = 1024ull * 1024ull;
    d.dst_gpu_va          = TEST_DST_VA;
    d.dst_offset          = 128ull;
    d.dst_buffer_len      = 1024ull * 1024ull;
    d.size                = 4096ull;
    d.global_env_override = "1";
    d.blit_env_override   = "1";
    return d;
}

static gm_pm4_blit_buf_fill_desc_t make_valid_buf_fill(void) {
    gm_pm4_blit_buf_fill_desc_t d;
    memset(&d, 0, sizeof(d));
    d.gc_version          = GM_PM4_GC_12_0_0_NAVI44;
    d.dst_gpu_va          = TEST_DST_VA;
    d.dst_offset          = 256ull;
    d.dst_buffer_len      = 1024ull * 1024ull;
    d.size                = 4096ull;
    d.value               = 0x5Au;
    d.global_env_override = "1";
    d.blit_env_override   = "1";
    return d;
}

static gm_pm4_blit_buf_tex_desc_t make_valid_buf_tex(void) {
    gm_pm4_blit_buf_tex_desc_t d;
    memset(&d, 0, sizeof(d));
    d.gc_version          = GM_PM4_GC_12_0_0_NAVI44;
    d.dir                 = GM_PM4_BLIT_DIR_BUF_TO_TEX;
    d.buf_gpu_va          = TEST_SRC_VA;
    d.buf_offset          = 0ull;
    d.buf_len             = 1024ull * 1024ull;
    d.buf_bytes_per_row   = 64ull * 4ull;
    d.buf_bytes_per_image = 64ull * 64ull * 4ull;
    d.tex_gpu_va          = TEST_TEX_VA;
    d.tex_backing_len     = 1024ull * 1024ull;
    d.tex_bytes_per_row   = 64ull * 4ull;
    d.tex_width           = 64u;
    d.tex_height          = 64u;
    d.tex_depth           = 1u;
    d.mip_level           = 0u;
    d.array_slice         = 0u;
    d.sample_count        = 1u;
    d.bpp                 = 4u;
    d.block_dim           = 1u;
    d.swizzle_mode        = 0u;
    d.blit_options        = 0u;
    d.origin_x            = 0u;
    d.origin_y            = 0u;
    d.origin_z            = 0u;
    d.extent_w            = 64u;
    d.extent_h            = 64u;
    d.extent_d            = 1u;
    d.tex_is_linear       = true;
    d.tex_has_dcc         = false;
    d.global_env_override = "1";
    d.blit_env_override   = "1";
    return d;
}

static void check_acquire_mem_at(const uint32_t *ib, uint32_t idx) {
    CHECK(ib[idx + 0u] == gm_pm4_pkt3(GM_PM4_OP_ACQUIRE_MEM, 6u));
    CHECK(ib[idx + 1u] == 0u);
    CHECK(ib[idx + 2u] == 0xFFFFFFFFu);
    CHECK(ib[idx + 3u] == 0x00FFFFFFu);
    CHECK(ib[idx + 4u] == 0u);
    CHECK(ib[idx + 5u] == 0u);
    CHECK(ib[idx + 6u] == 10u);
    CHECK(ib[idx + 7u] == GM_GCR_CNTL_DEVICE_FULL);
}

/* 1. Runtime opt-in & kill-switch policy + reason strings */
static void test_runtime_policy(void) {
    /* Global opt-in default OFF blocks blit regardless of blit flag. */
    CHECK(!gm_pm4_blit_runtime_enabled("0", "1"));
    CHECK(!gm_pm4_blit_runtime_enabled("false", "1"));
    CHECK(!gm_pm4_blit_runtime_enabled("", "1"));

    /* Global opt-in ON + blit unset/truthy => enabled. */
    CHECK(gm_pm4_blit_runtime_enabled("1", ""));
    CHECK(gm_pm4_blit_runtime_enabled("1", "1"));
    CHECK(gm_pm4_blit_runtime_enabled("true", "TRUE"));
    CHECK(gm_pm4_blit_runtime_enabled("on", "On"));
    CHECK(gm_pm4_blit_runtime_enabled("yes", "yes"));

    /* Explicit kill-switch GARNET_NATIVE_PM4_BLIT=0 disables blit cleanly. */
    CHECK(!gm_pm4_blit_runtime_enabled("1", "0"));
    CHECK(!gm_pm4_blit_runtime_enabled("1", "false"));
    CHECK(!gm_pm4_blit_runtime_enabled("1", "OFF"));
    CHECK(!gm_pm4_blit_runtime_enabled("1", "No"));
    CHECK(!gm_pm4_blit_runtime_enabled("1", "maybe"));

    /* Process env fallback check (restore cleanly). */
    const char *prev_g = getenv("GARNET_NATIVE_PM4");
    const char *prev_b = getenv("GARNET_NATIVE_PM4_BLIT");
    char saved_g[64] = {0}, saved_b[64] = {0};
    bool had_g = (prev_g != NULL), had_b = (prev_b != NULL);
    if (had_g) snprintf(saved_g, sizeof(saved_g), "%s", prev_g);
    if (had_b) snprintf(saved_b, sizeof(saved_b), "%s", prev_b);

    unsetenv("GARNET_NATIVE_PM4");
    unsetenv("GARNET_NATIVE_PM4_BLIT");
    CHECK(!gm_pm4_blit_runtime_enabled(NULL, NULL));

    setenv("GARNET_NATIVE_PM4", "1", 1);
    CHECK(gm_pm4_blit_runtime_enabled(NULL, NULL));

    setenv("GARNET_NATIVE_PM4_BLIT", "0", 1);
    CHECK(!gm_pm4_blit_runtime_enabled(NULL, NULL));

    setenv("GARNET_NATIVE_PM4_BLIT", "1", 1);
    CHECK(gm_pm4_blit_runtime_enabled(NULL, NULL));

    if (had_g) setenv("GARNET_NATIVE_PM4", saved_g, 1); else unsetenv("GARNET_NATIVE_PM4");
    if (had_b) setenv("GARNET_NATIVE_PM4_BLIT", saved_b, 1); else unsetenv("GARNET_NATIVE_PM4_BLIT");

    /* Reason strings for every enum value + out-of-range sentinel. */
    for (int r = GM_PM4_BLIT_OK; r <= GM_PM4_BLIT_FB_OVERLAP; ++r) {
        const char *s = gm_pm4_blit_reason_str((gm_pm4_blit_reason_t)r);
        CHECK(s != NULL && s[0] != '\0' && strcmp(s, "unknown") != 0);
    }
    CHECK(strcmp(gm_pm4_blit_reason_str((gm_pm4_blit_reason_t)999), "unknown") == 0);
}

/* 2. Buffer-to-buffer copy: packet layout, chunking > 32736B, GFX vs MEC CP_SYNC */
static void test_buf_copy_packet_encoding_and_chunking(void) {
    /* 2a. Single-chunk copy on MEC vs GFX */
    for (int q = 0; q < 2; ++q) {
        const gm_pm4_blit_queue_t queue = (q == 0) ? GM_PM4_BLIT_QUEUE_COMPUTE : GM_PM4_BLIT_QUEUE_GFX;
        uint32_t ib[64];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44, queue, ib, 64u) == GM_PM4_OK);

        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        gm_pm4_blit_reason_t reason = GM_PM4_BLIT_FB_DISABLED;
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &reason) == GM_PM4_OK);
        CHECK(reason == GM_PM4_BLIT_OK);
        CHECK(enc.len_dw == 8u + 7u);
        CHECK(enc.preamble_emitted);
        CHECK(enc.pm4_dirty_gl2);
        CHECK(enc.ops_emitted == 1u);
        CHECK(enc.dma_packets_emitted == 1u);
        CHECK(enc.barriers_emitted == 1u);
        CHECK(enc.bytes_copied == 4096ull);

        check_acquire_mem_at(ib, 0u);
        const uint64_t exp_src = d.src_gpu_va + d.src_offset;
        const uint64_t exp_dst = d.dst_gpu_va + d.dst_offset;
        const uint32_t exp_ctrl = GM_DMA_DATA_CTRL_COPY_BASE |
                                  ((queue == GM_PM4_BLIT_QUEUE_GFX) ? GM_DMA_DATA_CP_SYNC : 0u);
        CHECK(ib[8u]  == gm_pm4_pkt3(GM_PM4_OP_DMA_DATA, 5u));
        CHECK(ib[9u]  == exp_ctrl);
        CHECK(ib[10u] == (uint32_t)(exp_src & 0xFFFFFFFFull));
        CHECK(ib[11u] == (uint32_t)(exp_src >> 32));
        CHECK(ib[12u] == (uint32_t)(exp_dst & 0xFFFFFFFFull));
        CHECK(ib[13u] == (uint32_t)(exp_dst >> 32));
        CHECK(ib[14u] == (4096u | GM_DMA_DATA_CMD_RAW_WAIT));
    }

    /* 2b. Multi-chunk copy > 32736B (102400B = 3 * 32736 + 4192 => 4 packets) */
    for (int q = 0; q < 2; ++q) {
        const gm_pm4_blit_queue_t queue = (q == 0) ? GM_PM4_BLIT_QUEUE_COMPUTE : GM_PM4_BLIT_QUEUE_GFX;
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_growable(&enc, GM_PM4_GC_12_0_1_NAVI48, queue, 16u, 512u) == GM_PM4_OK);

        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        d.gc_version = GM_PM4_GC_12_0_1_NAVI48;
        d.size       = 102400ull; /* 32736 * 3 = 98208, tail = 4192 */
        gm_pm4_blit_reason_t reason = GM_PM4_BLIT_FB_DISABLED;
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &reason) == GM_PM4_OK);
        CHECK(reason == GM_PM4_BLIT_OK);
        CHECK(enc.dma_packets_emitted == 4u);
        CHECK(enc.len_dw == 8u + 4u * 7u);
        CHECK(enc.bytes_copied == 102400ull);

        const uint32_t exp_chunks[4] = { 32736u, 32736u, 32736u, 4192u };
        uint64_t off = 0ull;
        for (uint32_t i = 0u; i < 4u; ++i) {
            const uint32_t p = 8u + i * 7u;
            const bool is_first = (i == 0u);
            const bool is_last  = (i == 3u);
            const uint32_t exp_ctrl = GM_DMA_DATA_CTRL_COPY_BASE |
                ((queue == GM_PM4_BLIT_QUEUE_GFX && is_last) ? GM_DMA_DATA_CP_SYNC : 0u);
            const uint64_t s = d.src_gpu_va + d.src_offset + off;
            const uint64_t t = d.dst_gpu_va + d.dst_offset + off;
            CHECK(enc.buf[p + 0u] == gm_pm4_pkt3(GM_PM4_OP_DMA_DATA, 5u));
            CHECK(enc.buf[p + 1u] == exp_ctrl);
            CHECK(enc.buf[p + 2u] == (uint32_t)(s & 0xFFFFFFFFull));
            CHECK(enc.buf[p + 3u] == (uint32_t)(s >> 32));
            CHECK(enc.buf[p + 4u] == (uint32_t)(t & 0xFFFFFFFFull));
            CHECK(enc.buf[p + 5u] == (uint32_t)(t >> 32));
            CHECK(enc.buf[p + 6u] == (exp_chunks[i] | (is_first ? GM_DMA_DATA_CMD_RAW_WAIT : 0u)));
            off += exp_chunks[i];
        }
        gm_pm4_blit_encoder_destroy(&enc);
    }

    /* 2c. Exact chunk boundary (32736B => 1 pkt, 32740B => 2 pkts) */
    {
        uint32_t ib[64];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                             GM_PM4_BLIT_QUEUE_GFX, ib, 64u) == GM_PM4_OK);
        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        d.size = GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES;
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, NULL) == GM_PM4_OK);
        CHECK(enc.dma_packets_emitted == 1u);

        d.size = GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES + 4u;
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, NULL) == GM_PM4_OK);
        CHECK(enc.dma_packets_emitted == 3u);
        /* Preamble emitted only once for multiple ops in same encoder. */
        CHECK(enc.barriers_emitted == 1u);
        CHECK(enc.len_dw == 8u + 3u * 7u);
    }
}

/* 3. Buffer constant fill: word replication, chunking, RAW_WAIT chaining, 4B alignment */
static void test_buf_fill_encoding_and_edges(void) {
    CHECK(gm_pm4_blit_fill_word(0x00u) == 0x00000000u);
    CHECK(gm_pm4_blit_fill_word(0x5Au) == 0x5A5A5A5Au);
    CHECK(gm_pm4_blit_fill_word(0xA5u) == 0xA5A5A5A5u);
    CHECK(gm_pm4_blit_fill_word(0xFFu) == 0xFFFFFFFFu);

    uint32_t ib[128];
    gm_pm4_blit_encoder_t enc;
    CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                         GM_PM4_BLIT_QUEUE_GFX, ib, 128u) == GM_PM4_OK);

    /* Op 1: single-chunk fill (no prior ops => RAW_WAIT == 0) */
    gm_pm4_blit_buf_fill_desc_t f1 = make_valid_buf_fill();
    f1.value = 0xABu;
    gm_pm4_blit_reason_t reason = GM_PM4_BLIT_FB_DISABLED;
    CHECK(gm_pm4_blit_fill_buffer(&enc, &f1, &reason) == GM_PM4_OK);
    CHECK(reason == GM_PM4_BLIT_OK);
    CHECK(enc.len_dw == 8u + 7u);
    CHECK(enc.bytes_filled == 4096ull);
    CHECK(ib[8u]  == gm_pm4_pkt3(GM_PM4_OP_DMA_DATA, 5u));
    CHECK(ib[9u]  == (GM_DMA_DATA_CTRL_FILL_BASE | GM_DMA_DATA_CP_SYNC));
    CHECK(ib[10u] == 0xABABABABu);
    CHECK(ib[11u] == 0u); /* src_hi always 0 for DATA fill */
    CHECK(ib[12u] == (uint32_t)((f1.dst_gpu_va + f1.dst_offset) & 0xFFFFFFFFull));
    CHECK(ib[13u] == (uint32_t)((f1.dst_gpu_va + f1.dst_offset) >> 32));
    CHECK(ib[14u] == 4096u); /* no RAW_WAIT on first op */

    /* Op 2: multi-chunk fill (70000B => 32736 + 32736 + 4528) chains with RAW_WAIT on chunk 0 */
    gm_pm4_blit_buf_fill_desc_t f2 = make_valid_buf_fill();
    f2.size  = 70000ull;
    f2.value = 0x3Cu;
    CHECK(gm_pm4_blit_fill_buffer(&enc, &f2, &reason) == GM_PM4_OK);
    CHECK(enc.ops_emitted == 2u);
    CHECK(enc.dma_packets_emitted == 4u);
    CHECK(enc.bytes_filled == 74096ull);

    /* Chunk 0 of f2 at idx 15 */
    CHECK(ib[15u + 1u] == GM_DMA_DATA_CTRL_FILL_BASE); /* not last => CP_SYNC clear */
    CHECK(ib[15u + 2u] == 0x3C3C3C3Cu);
    CHECK(ib[15u + 3u] == 0u);
    CHECK(ib[15u + 6u] == (32736u | GM_DMA_DATA_CMD_RAW_WAIT));
    /* Chunk 1 of f2 at idx 22 */
    CHECK(ib[22u + 1u] == GM_DMA_DATA_CTRL_FILL_BASE);
    CHECK(ib[22u + 6u] == 32736u);
    /* Chunk 2 (final) of f2 at idx 29 */
    CHECK(ib[29u + 1u] == (GM_DMA_DATA_CTRL_FILL_BASE | GM_DMA_DATA_CP_SYNC));
    CHECK(ib[29u + 6u] == 4528u);

    /* Non-4B unaligned edges fail closed to RADV without touching IB. */
    const uint32_t len_before = enc.len_dw;
    gm_pm4_blit_buf_fill_desc_t bad = make_valid_buf_fill();
    bad.dst_offset = 1ull;
    CHECK(gm_pm4_blit_fill_buffer(&enc, &bad, &reason) == GM_PM4_FALLBACK_RADV);
    CHECK(reason == GM_PM4_BLIT_FB_UNALIGNED);

    bad = make_valid_buf_fill();
    bad.size = 6ull;
    CHECK(gm_pm4_blit_fill_buffer(&enc, &bad, &reason) == GM_PM4_FALLBACK_RADV);
    CHECK(reason == GM_PM4_BLIT_FB_UNALIGNED);

    bad = make_valid_buf_fill();
    bad.dst_gpu_va = TEST_DST_VA + 2ull;
    CHECK(gm_pm4_blit_fill_buffer(&enc, &bad, &reason) == GM_PM4_FALLBACK_RADV);
    CHECK(reason == GM_PM4_BLIT_FB_UNALIGNED);
    CHECK(enc.len_dw == len_before);
}

/* 4. Low-level DMA emitter SAIC/DAIC/RAW_WAIT/CP_SYNC + raw finalize */
static void test_low_level_dma_and_saic_daic(void) {
    uint32_t ib[64];
    gm_pm4_blit_encoder_t enc;
    CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                         GM_PM4_BLIT_QUEUE_COMPUTE, ib, 64u) == GM_PM4_OK);

    CHECK(gm_pm4_blit_emit_dma_data(&enc, TEST_SRC_VA, TEST_DST_VA, 128u,
                                    false, true, true, true, true) == GM_PM4_OK);
    /* MEC strips CP_SYNC; SAIC_NO_INC + DAIC_NO_INC + RAW_WAIT all encoded in DW6. */
    CHECK(ib[9u]  == GM_DMA_DATA_CTRL_COPY_BASE);
    CHECK(ib[14u] == (128u | GM_DMA_DATA_CMD_SAIC_NO_INC |
                      GM_DMA_DATA_CMD_DAIC_NO_INC | GM_DMA_DATA_CMD_RAW_WAIT));
    CHECK(enc.pm4_dirty_gl2);

    /* Finalize after raw emit_dma_data emits trailing ACQUIRE_MEM and pads to 8-dw. */
    CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_OK);
    CHECK(!enc.pm4_dirty_gl2);
    CHECK((enc.len_dw & 7u) == 0u);
    CHECK(enc.len_dw == 24u); /* 8 preamble + 7 dma + 8 acquire + 1 nop */
    check_acquire_mem_at(ib, 15u);
    CHECK(ib[23u] == GM_PM4_PKT3_NOP1);

    /* Invalid low-level args rejected cleanly. */
    CHECK(gm_pm4_blit_emit_dma_data(&enc, TEST_SRC_VA, TEST_DST_VA, 0u,
                                    false, false, false, false, false) == GM_PM4_ERR_INVALID_ARG);
    CHECK(gm_pm4_blit_emit_dma_data(&enc, TEST_SRC_VA, TEST_DST_VA,
                                    GM_PM4_BLIT_DMA_MAX_CHUNK_BYTES + 1u,
                                    false, false, false, false, false) == GM_PM4_ERR_INVALID_ARG);
    CHECK(gm_pm4_blit_emit_dma_data(&enc, 0ull, TEST_DST_VA, 64u,
                                    false, false, false, false, false) == GM_PM4_ERR_INVALID_ARG);
    CHECK(gm_pm4_blit_emit_dma_data(&enc, TEST_SRC_VA, 0x0001000000000000ull, 64u,
                                    false, false, false, false, false) == GM_PM4_ERR_INVALID_ARG);
}

/* 5. Buffer copy & fill fail-closed matrix (including high-canonical VA edge cases) */
static void test_buf_copy_and_fill_fail_closed_matrix(void) {
    uint32_t ib[64];
    gm_pm4_blit_encoder_t enc;
    CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                         GM_PM4_BLIT_QUEUE_GFX, ib, 64u) == GM_PM4_OK);
    gm_pm4_blit_reason_t r = GM_PM4_BLIT_OK;

    /* Kill-switch disabled */
    gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
    d.blit_env_override = "0";
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_DISABLED);

    /* Non-GFX12 GPU (RDNA3 GC 11.0.0) & encoder GC version mismatch */
    d = make_valid_buf_copy();
    d.gc_version = 0x0B0000u;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_GPU);

    d = make_valid_buf_copy();
    d.gc_version = GM_PM4_GC_12_0_1_NAVI48; /* enc is 1200 */
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_GPU);

    /* Host-import sync & read-only dst */
    d = make_valid_buf_copy();
    d.needs_host_import_sync = true;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_HOST_IMPORT_SYNC);

    d = make_valid_buf_copy();
    d.dst_read_only = true;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_HOST_IMPORT_SYNC);

    /* Size zero, > 64 MiB cap, out-of-bounds offset/size */
    d = make_valid_buf_copy();
    d.size = 0ull;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_SIZE_OVERFLOW);

    d = make_valid_buf_copy();
    d.src_buffer_len = GM_PM4_BLIT_MAX_OP_BYTES + 4096ull;
    d.dst_buffer_len = GM_PM4_BLIT_MAX_OP_BYTES + 4096ull;
    d.size = GM_PM4_BLIT_MAX_OP_BYTES + 4ull;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_SIZE_OVERFLOW);

    d = make_valid_buf_copy();
    d.src_offset = d.src_buffer_len - 2048ull;
    d.size = 4096ull;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_SIZE_OVERFLOW);

    /* Null VA, non-canonical 48-bit VA, and canonical sign-seam crossing */
    d = make_valid_buf_copy();
    d.src_gpu_va = 0ull;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_NO_GPU_VA);

    d = make_valid_buf_copy();
    d.dst_gpu_va = 0x0001000000000000ull; /* bit 48 set without sign extension */
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_NO_GPU_VA);

    d = make_valid_buf_copy();
    d.src_gpu_va = 0x00007FFFFFFFFF00ull;
    d.src_offset = 0ull;
    d.size       = 512ull; /* crosses canonical low->non-canonical seam */
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_NO_GPU_VA);

    /* Unaligned src/dst/size */
    d = make_valid_buf_copy();
    d.src_offset = 66ull;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNALIGNED);

    /* Overlapping src/dst (exact, partial, and high-canonical upper end) */
    d = make_valid_buf_copy();
    d.dst_gpu_va = d.src_gpu_va;
    d.dst_offset = d.src_offset + 2048ull;
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_OVERLAP);

    d = make_valid_buf_copy();
    d.src_gpu_va = 0xFFFFFFFFFFFFF400ull;
    d.src_offset = 0ull;
    d.dst_gpu_va = 0xFFFFFFFFFFFFF800ull;
    d.dst_offset = 0ull;
    d.size       = 2048ull; /* [F400..FBFF] overlaps [F800..FFFF] ending at UINT64_MAX */
    CHECK(gm_pm4_blit_copy_buffer(&enc, &d, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_OVERLAP);

    /* Zero dwords emitted across all rejected attempts. */
    CHECK(enc.len_dw == 0u);
    CHECK(!enc.pm4_dirty_gl2);

    /* Touching-but-non-overlapping high-canonical VA ranges MUST succeed. */
    d = make_valid_buf_copy();
    d.src_gpu_va = 0xFFFFFFFFFFFFE000ull;
    d.src_offset = 0ull;
    d.dst_gpu_va = 0xFFFFFFFFFFFFF000ull;
    d.dst_offset = 0ull;
    d.size       = 4096ull; /* dst spans [0xFFFF...F000 .. 0xFFFF...FFFF] */
    CHECK(gm_pm4_blit_classify_buf_copy(&d) == GM_PM4_BLIT_OK);

    /* Fill fail-closed spot checks */
    gm_pm4_blit_buf_fill_desc_t f = make_valid_buf_fill();
    f.global_env_override = "0";
    CHECK(gm_pm4_blit_classify_buf_fill(&f) == GM_PM4_BLIT_FB_DISABLED);
    f = make_valid_buf_fill();
    f.dst_gpu_va = 0ull;
    CHECK(gm_pm4_blit_classify_buf_fill(&f) == GM_PM4_BLIT_FB_NO_GPU_VA);
    f = make_valid_buf_fill();
    f.needs_host_import_sync = true;
    CHECK(gm_pm4_blit_classify_buf_fill(&f) == GM_PM4_BLIT_FB_HOST_IMPORT_SYNC);
    f = make_valid_buf_fill();
    f.size = 0ull;
    CHECK(gm_pm4_blit_classify_buf_fill(&f) == GM_PM4_BLIT_FB_SIZE_OVERFLOW);
}

/* 6. Linear buffer <-> linear 2D texture copy & full fail-closed eligibility matrix */
static void test_linear_buf_tex_and_fail_closed_matrix(void) {
    /* 6a. Coalesced 1D linear BUF_TO_TEX (128x128 RGBA8 = 65536B => 3 chunked pkts) */
    {
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_growable(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                                GM_PM4_BLIT_QUEUE_GFX, 16u, 256u) == GM_PM4_OK);
        gm_pm4_blit_buf_tex_desc_t d = make_valid_buf_tex();
        d.tex_width         = 128u;
        d.tex_height        = 128u;
        d.extent_w          = 128u;
        d.extent_h          = 128u;
        d.buf_bytes_per_row = 128ull * 4ull;
        d.tex_bytes_per_row = 128ull * 4ull;

        gm_pm4_blit_buf_tex_plan_t plan;
        CHECK(gm_pm4_blit_classify_buf_tex(&d, &plan) == GM_PM4_BLIT_OK);
        CHECK(plan.coalesced_1d);
        CHECK(plan.total_bytes == 65536ull);

        gm_pm4_blit_reason_t reason = GM_PM4_BLIT_FB_DISABLED;
        CHECK(gm_pm4_blit_copy_buf_tex(&enc, &d, &reason) == GM_PM4_OK);
        CHECK(reason == GM_PM4_BLIT_OK);
        /* 65536 = 32736 + 32736 + 64 => 3 packets */
        CHECK(enc.dma_packets_emitted == 3u);
        CHECK(enc.bytes_copied == 65536ull);
        /* Packet 0 src=buf, dst=tex; Packet 2 has CP_SYNC and byte_count=64 */
        CHECK(enc.buf[8u + 2u] == (uint32_t)(TEST_SRC_VA & 0xFFFFFFFFull));
        CHECK(enc.buf[8u + 4u] == (uint32_t)(TEST_TEX_VA & 0xFFFFFFFFull));
        CHECK(enc.buf[8u + 2u * 7u + 1u] == (GM_DMA_DATA_CTRL_COPY_BASE | GM_DMA_DATA_CP_SYNC));
        CHECK(enc.buf[8u + 2u * 7u + 6u] == 64u);
        gm_pm4_blit_encoder_destroy(&enc);
    }

    /* 6b. Strided 2D sub-rect TEX_TO_BUF (16x4 at (8,3) in 64x32 RGBA8, buf_bpr=128, tex_bpr=256) */
    {
        uint32_t ib[128];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                             GM_PM4_BLIT_QUEUE_GFX, ib, 128u) == GM_PM4_OK);
        gm_pm4_blit_buf_tex_desc_t d = make_valid_buf_tex();
        d.dir               = GM_PM4_BLIT_DIR_TEX_TO_BUF;
        d.buf_offset        = 512ull;
        d.buf_bytes_per_row = 128ull;
        d.tex_bytes_per_row = 256ull;
        d.tex_width         = 64u;
        d.tex_height        = 32u;
        d.origin_x          = 8u;
        d.origin_y          = 3u;
        d.extent_w          = 16u;
        d.extent_h          = 4u;

        gm_pm4_blit_buf_tex_plan_t plan;
        CHECK(gm_pm4_blit_classify_buf_tex(&d, &plan) == GM_PM4_BLIT_OK);
        CHECK(!plan.coalesced_1d);
        CHECK(plan.row_bytes == 64ull);
        CHECK(plan.row_count == 4u);
        CHECK(plan.total_bytes == 256ull);
        CHECK(plan.tex_start_va == TEST_TEX_VA + 3ull * 256ull + 8ull * 4ull);
        CHECK(plan.buf_start_va == TEST_SRC_VA + 512ull);

        CHECK(gm_pm4_blit_copy_buf_tex(&enc, &d, NULL) == GM_PM4_OK);
        CHECK(enc.dma_packets_emitted == 4u);
        CHECK(enc.bytes_copied == 256ull);
        for (uint32_t row = 0u; row < 4u; ++row) {
            const uint32_t p = 8u + row * 7u;
            const uint64_t exp_src = plan.tex_start_va + (uint64_t)row * 256ull;
            const uint64_t exp_dst = plan.buf_start_va + (uint64_t)row * 128ull;
            const uint32_t exp_ctrl = GM_DMA_DATA_CTRL_COPY_BASE |
                                      ((row == 3u) ? GM_DMA_DATA_CP_SYNC : 0u);
            const uint32_t exp_cmd = 64u | ((row == 0u) ? GM_DMA_DATA_CMD_RAW_WAIT : 0u);
            CHECK(ib[p + 1u] == exp_ctrl);
            CHECK(ib[p + 2u] == (uint32_t)(exp_src & 0xFFFFFFFFull));
            CHECK(ib[p + 3u] == (uint32_t)(exp_src >> 32));
            CHECK(ib[p + 4u] == (uint32_t)(exp_dst & 0xFFFFFFFFull));
            CHECK(ib[p + 5u] == (uint32_t)(exp_dst >> 32));
            CHECK(ib[p + 6u] == exp_cmd);
        }
    }

    /* 6c. Single-row with buf_bytes_per_row == 0 admitted; multi-row rejected. */
    {
        gm_pm4_blit_buf_tex_desc_t d = make_valid_buf_tex();
        d.extent_h = 1u;
        d.buf_bytes_per_row = 0ull;
        gm_pm4_blit_buf_tex_plan_t plan;
        CHECK(gm_pm4_blit_classify_buf_tex(&d, &plan) == GM_PM4_BLIT_OK);
        CHECK(plan.coalesced_1d);

        d.extent_h = 2u;
        CHECK(gm_pm4_blit_classify_buf_tex(&d, &plan) == GM_PM4_BLIT_FB_SIZE_OVERFLOW);
    }

    /* 6d. Complete fail-closed eligibility matrix (zero IB writes on rejection) */
    uint32_t ib[64];
    gm_pm4_blit_encoder_t enc;
    CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                         GM_PM4_BLIT_QUEUE_COMPUTE, ib, 64u) == GM_PM4_OK);
    gm_pm4_blit_reason_t r = GM_PM4_BLIT_OK;

    /* Tiled / Inline DCC / non-zero swizzle MUST fail closed to RADV */
    gm_pm4_blit_buf_tex_desc_t bad = make_valid_buf_tex();
    bad.tex_is_linear = false;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_TILED_DCC);

    bad = make_valid_buf_tex();
    bad.tex_has_dcc = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_TILED_DCC);

    bad = make_valid_buf_tex();
    bad.swizzle_mode = 1u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_TILED_DCC);

    /* MSAA */
    bad = make_valid_buf_tex();
    bad.sample_count = 4u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_MSAA);

    /* Depth/stencil & blit options */
    bad = make_valid_buf_tex();
    bad.is_depth_stencil = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_DEPTH_STENCIL);

    bad = make_valid_buf_tex();
    bad.blit_options = 1u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_DEPTH_STENCIL);

    /* Compressed (BC/ASTC/ETC) */
    bad = make_valid_buf_tex();
    bad.is_compressed = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_COMPRESSED);

    bad = make_valid_buf_tex();
    bad.block_dim = 4u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_COMPRESSED);

    /* Planar YUV / cross-format / 3D / mip>0 / array_slice>0 / bad bpp */
    bad = make_valid_buf_tex();
    bad.is_planar_or_yuv = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT);

    bad = make_valid_buf_tex();
    bad.is_cross_format = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT);

    bad = make_valid_buf_tex();
    bad.is_3d = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT);

    bad = make_valid_buf_tex();
    bad.mip_level = 1u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT);

    bad = make_valid_buf_tex();
    bad.array_slice = 1u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT);

    bad = make_valid_buf_tex();
    bad.bpp = 3u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_FORMAT);

    /* IOSurface / host-import sync / read-only dst */
    bad = make_valid_buf_tex();
    bad.is_iosurface = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_HOST_IMPORT_SYNC);

    bad = make_valid_buf_tex();
    bad.needs_host_import_sync = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_HOST_IMPORT_SYNC);

    bad = make_valid_buf_tex();
    bad.dst_read_only = true;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_HOST_IMPORT_SYNC);

    /* Null GPU VA */
    bad = make_valid_buf_tex();
    bad.tex_gpu_va = 0ull;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_NO_GPU_VA);

    /* Unaligned row / pitch */
    bad = make_valid_buf_tex();
    bad.bpp = 1u;
    bad.extent_w = 3u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNALIGNED);

    /* Out-of-bounds rect & excessive uncoalesced row count */
    bad = make_valid_buf_tex();
    bad.origin_x = 32u;
    bad.extent_w = 33u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_SIZE_OVERFLOW);

    bad = make_valid_buf_tex();
    bad.tex_width         = 16u;
    bad.tex_height        = GM_PM4_BLIT_MAX_ROW_COPIES + 2u;
    bad.extent_w          = 8u; /* sub-rect => uncoalesced */
    bad.extent_h          = GM_PM4_BLIT_MAX_ROW_COPIES + 1u;
    bad.buf_bytes_per_row = 32ull;
    bad.tex_bytes_per_row = 64ull;
    bad.buf_len           = 16ull << 20;
    bad.tex_backing_len   = 16ull << 20;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_SIZE_OVERFLOW);

    /* Overlapping buffer and linear-texture backing VA */
    bad = make_valid_buf_tex();
    bad.tex_gpu_va = bad.buf_gpu_va + 1024ull;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_OVERLAP);

    /* Kill-switch & non-GFX12 GPU */
    bad = make_valid_buf_tex();
    bad.blit_env_override = "0";
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_DISABLED);

    bad = make_valid_buf_tex();
    bad.gc_version = 0x0B0000u;
    CHECK(gm_pm4_blit_copy_buf_tex(&enc, &bad, &r) == GM_PM4_FALLBACK_RADV);
    CHECK(r == GM_PM4_BLIT_FB_UNSUPPORTED_GPU);

    CHECK(enc.len_dw == 0u);
    CHECK(!enc.pm4_dirty_gl2);
}

/* 7. IB growth, atomic fixed-IB overflow safety, finalize, and submit framing */
static void test_ib_growth_overflow_finalize_and_framing(void) {
    /* 7a. Fixed IB atomic overflow on copy (needs 15 dw, cap 10 dw => 0 written) */
    {
        uint32_t ib[10];
        memset(ib, 0xCC, sizeof(ib));
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                             GM_PM4_BLIT_QUEUE_COMPUTE, ib, 10u) == GM_PM4_OK);
        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, NULL) == GM_PM4_ERR_IB_OVERFLOW);
        CHECK(enc.overflowed);
        CHECK(enc.len_dw == 0u);
        CHECK(ib[0] == 0xCCCCCCCCu);
        CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_ERR_INVALID_ARG);
    }

    /* 7b. Fixed IB fits copy (15 dw) but not finalize GL2 barrier + pad (needs 15+10+7 = 32 dw) */
    {
        uint32_t ib[20];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                             GM_PM4_BLIT_QUEUE_GFX, ib, 20u) == GM_PM4_OK);
        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, NULL) == GM_PM4_OK);
        CHECK(enc.len_dw == 15u);
        /* Finalize fails atomically: zero partial PFP_SYNC_ME/ACQUIRE_MEM written! */
        CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_ERR_IB_OVERFLOW);
        CHECK(enc.overflowed);
        CHECK(enc.len_dw == 15u);
        /* Subsequent finalize stays failed even if pm4_dirty_gl2 were false. */
        CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_ERR_IB_OVERFLOW);
    }

    /* 7c. Growable IB grows cleanly, finalizes with GFX PFP_SYNC_ME + ACQUIRE_MEM + NOP pad */
    {
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_growable(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                                GM_PM4_BLIT_QUEUE_GFX, 8u, 1024u) == GM_PM4_OK);
        gm_pm4_blit_buf_copy_desc_t c = make_valid_buf_copy();
        c.size = 90000ull; /* 3 packets */
        CHECK(gm_pm4_blit_copy_buffer(&enc, &c, NULL) == GM_PM4_OK);

        gm_pm4_blit_buf_fill_desc_t f = make_valid_buf_fill();
        f.size = 8192ull; /* 1 packet */
        CHECK(gm_pm4_blit_fill_buffer(&enc, &f, NULL) == GM_PM4_OK);

        /* Before finalize: 8 preamble + 4 * 7 = 36 dwords (unaligned => framing must reject) */
        CHECK(enc.len_dw == 36u);
        gm_pm4_blit_submit_frame_t frame;
        CHECK(gm_pm4_blit_frame_submit(&enc, 7u, TEST_IB_VA, false, 0u, 0u, &frame) ==
              GM_PM4_ERR_INVALID_ARG);

        /* Finalize: +2 PFP_SYNC_ME +8 ACQUIRE_MEM = 46 dw, +2 NOP1 = 48 dw */
        CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_OK);
        CHECK(!enc.pm4_dirty_gl2);
        CHECK(enc.len_dw == 48u);
        CHECK((enc.len_dw & 7u) == 0u);
        CHECK(enc.buf[36u] == gm_pm4_pkt3(GM_PM4_OP_PFP_SYNC_ME, 0u));
        CHECK(enc.buf[37u] == 0u);
        check_acquire_mem_at(enc.buf, 38u);
        CHECK(enc.buf[46u] == GM_PM4_PKT3_NOP1);
        CHECK(enc.buf[47u] == GM_PM4_PKT3_NOP1);

        /* Wire framing checks */
        CHECK(gm_pm4_blit_frame_submit(&enc, 42u, TEST_IB_VA, true, 9u, 64u, &frame) == GM_PM4_OK);
        CHECK(frame.hdr.abi == RDNA4N_ABI_VERSION);
        CHECK(frame.hdr.ctx_id == 42u);
        CHECK(frame.hdr.num_ibs == 1u);
        CHECK(frame.hdr.flags == RDNA4N_CS_HAS_FENCE);
        CHECK(frame.hdr.fence_handle == 9u);
        CHECK(frame.hdr.fence_offset == 64u);
        CHECK(frame.ib.flags == RDNA4N_IB_FLAG_EMIT_MEM_SYNC);
        CHECK(frame.ib.va_start == TEST_IB_VA);
        CHECK(frame.ib.ib_bytes == 48u * 4u);
        CHECK(frame.ib.ip_type == RDNA4N_HW_IP_GFX);

        /* Invalid framing args rejected */
        CHECK(gm_pm4_blit_frame_submit(&enc, 0u, TEST_IB_VA, false, 0u, 0u, &frame) ==
              GM_PM4_ERR_INVALID_ARG);
        CHECK(gm_pm4_blit_frame_submit(&enc, 42u, TEST_IB_VA + 2ull, false, 0u, 0u, &frame) ==
              GM_PM4_ERR_INVALID_ARG);
        CHECK(gm_pm4_blit_frame_submit(&enc, 42u, TEST_IB_VA, true, 0u, 0u, &frame) ==
              GM_PM4_ERR_INVALID_ARG);
        CHECK(gm_pm4_blit_frame_submit(&enc, 42u, TEST_IB_VA, true, 9u, 4u, &frame) ==
              GM_PM4_ERR_INVALID_ARG);

        gm_pm4_blit_encoder_destroy(&enc);
    }

    /* 7d. Growable IB max_dw ceiling enforced cleanly & COMPUTE IP framing verified */
    {
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_growable(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                                GM_PM4_BLIT_QUEUE_COMPUTE, 8u, 32u) == GM_PM4_OK);
        gm_pm4_blit_buf_copy_desc_t c = make_valid_buf_copy();
        c.size = 4096ull;
        CHECK(gm_pm4_blit_copy_buffer(&enc, &c, NULL) == GM_PM4_OK);
        CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_OK);
        CHECK(enc.len_dw == 24u);

        gm_pm4_blit_submit_frame_t frame;
        CHECK(gm_pm4_blit_frame_submit(&enc, 11u, TEST_IB_VA, false, 0u, 0u, &frame) == GM_PM4_OK);
        CHECK(frame.ib.ip_type == RDNA4N_HW_IP_COMPUTE);
        CHECK(frame.hdr.flags == 0u);

        /* Pushing past max_dw=32 fails cleanly without OOB. */
        c.size = 102400ull; /* 4 pkts = 28 dw > remaining 8 dw */
        CHECK(gm_pm4_blit_copy_buffer(&enc, &c, NULL) == GM_PM4_ERR_IB_OVERFLOW);
        CHECK(enc.overflowed);
        gm_pm4_blit_encoder_destroy(&enc);
    }

    /* 7e. Non-GFX12 init falls back cleanly. */
    {
        uint32_t ib[16];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, 0x0B0000u, GM_PM4_BLIT_QUEUE_GFX, ib, 16u) ==
              GM_PM4_FALLBACK_RADV);
        CHECK(gm_pm4_blit_encoder_init_growable(&enc, 0x0B0000u, GM_PM4_BLIT_QUEUE_COMPUTE, 16u, 64u) ==
              GM_PM4_FALLBACK_RADV);
    }
}

/* 8. Mixed RADV <-> PM4 Blit per-CB GL2 coherency & 64-bit RELEASE_MEM timeline handoff */
static void test_mixed_radv_pm4_cb_sync_and_release_mem(void) {
    for (int q = 0; q < 2; ++q) {
        const gm_pm4_blit_queue_t queue = (q == 0) ? GM_PM4_BLIT_QUEUE_COMPUTE : GM_PM4_BLIT_QUEUE_GFX;
        const bool is_gfx = (queue == GM_PM4_BLIT_QUEUE_GFX);

        gm_pm4_blit_cb_sync_t sync;
        gm_pm4_blit_cb_sync_init(&sync);
        CHECK(sync.active_domain == GM_PM4_BLIT_CB_IDLE);
        CHECK(!sync.pm4_dirty_gl2);
        CHECK(!gm_pm4_blit_cb_consume_radv_post_barrier(&sync));

        /* RADV draws/dispatches first in this CB. */
        gm_pm4_blit_cb_note_radv_work(&sync);
        CHECK(sync.active_domain == GM_PM4_BLIT_CB_RADV);
        CHECK(sync.radv_dirty_for_pm4);

        /* Switch into PM4 blit encoder => emits 8-dw ACQUIRE_MEM preamble. */
        uint32_t ib[128];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44, queue, ib, 128u) == GM_PM4_OK);
        CHECK(gm_pm4_blit_cb_enter_pm4(&sync, &enc) == GM_PM4_OK);
        CHECK(sync.active_domain == GM_PM4_BLIT_CB_PM4_BLIT);
        CHECK(sync.radv_to_pm4_transitions == 1u);
        CHECK(sync.timeline_handoffs == 1u);
        CHECK(sync.gl2_flushes_emitted == 1u);
        CHECK(enc.preamble_emitted);
        CHECK(enc.len_dw == 8u);
        check_acquire_mem_at(ib, 0u);

        /* Emit PM4 buffer copy (must NOT emit duplicate preamble!). */
        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, NULL) == GM_PM4_OK);
        gm_pm4_blit_cb_note_pm4_write(&sync);
        CHECK(enc.len_dw == 15u);
        CHECK(enc.barriers_emitted == 1u);
        CHECK(sync.pm4_dirty_gl2);

        /* Leave PM4 back to RADV with GL2 barrier + 64-bit RELEASE_MEM timeline signal. */
        const uint64_t timeline_val = 0x123456789ABCDEF0ull;
        CHECK(gm_pm4_blit_cb_leave_pm4_for_radv(&sync, &enc, true,
                                                TEST_FENCE_VA, timeline_val, true) == GM_PM4_OK);
        CHECK(sync.active_domain == GM_PM4_BLIT_CB_RADV);
        CHECK(!sync.pm4_dirty_gl2);
        CHECK(!enc.pm4_dirty_gl2);
        CHECK(sync.needs_radv_post_barrier);
        CHECK(sync.pm4_to_radv_transitions == 1u);
        CHECK(sync.timeline_handoffs == 2u);
        CHECK(sync.gl2_flushes_emitted == 2u);
        CHECK(enc.fences_emitted == 1u);

        uint32_t off = 15u;
        if (is_gfx) {
            CHECK(ib[off + 0u] == gm_pm4_pkt3(GM_PM4_OP_PFP_SYNC_ME, 0u));
            CHECK(ib[off + 1u] == 0u);
            off += 2u;
        }
        check_acquire_mem_at(ib, off);
        off += 8u;

        /* Verify 8-dw RELEASE_MEM with GL2 WB+INV and 64-bit timeline value + interrupt. */
        CHECK(ib[off + 0u] == gm_pm4_pkt3(GM_PM4_OP_RELEASE_MEM, 6u));
        CHECK(ib[off + 1u] == gm_pm4_release_mem_dw1(GM_GFX12_EVENT_CACHE_FLUSH_AND_INV_TS, true));
        CHECK(ib[off + 2u] == gm_pm4_release_mem_dw2(GM_RM_DATA_SEL_64BIT, GM_RM_INT_SEL_SEND_INT));
        CHECK(ib[off + 3u] == (uint32_t)(TEST_FENCE_VA & 0xFFFFFFF8ull));
        CHECK(ib[off + 4u] == (uint32_t)(TEST_FENCE_VA >> 32));
        CHECK(ib[off + 5u] == (uint32_t)(timeline_val & 0xFFFFFFFFull));
        CHECK(ib[off + 6u] == (uint32_t)(timeline_val >> 32));
        CHECK(ib[off + 7u] == 0u);
        CHECK(enc.len_dw == off + 8u);

        /* Consume post-barrier flag once before RADV resumes. */
        CHECK(gm_pm4_blit_cb_consume_radv_post_barrier(&sync));
        CHECK(!gm_pm4_blit_cb_consume_radv_post_barrier(&sync));

        /* Finalize should NOT emit a redundant GL2 barrier because leave already cleared dirty. */
        const uint32_t barriers_before = enc.barriers_emitted;
        CHECK(gm_pm4_blit_encoder_finalize(&enc) == GM_PM4_OK);
        CHECK(enc.barriers_emitted == barriers_before);
        CHECK((enc.len_dw & 7u) == 0u);
    }

    /* Atomic rollback checks on leave_pm4_for_radv (invalid fence VA + fixed IB overflow) */
    {
        gm_pm4_blit_cb_sync_t sync;
        gm_pm4_blit_cb_sync_init(&sync);
        uint32_t ib[24];
        gm_pm4_blit_encoder_t enc;
        CHECK(gm_pm4_blit_encoder_init_fixed(&enc, GM_PM4_GC_12_0_0_NAVI44,
                                             GM_PM4_BLIT_QUEUE_COMPUTE, ib, 24u) == GM_PM4_OK);
        gm_pm4_blit_buf_copy_desc_t d = make_valid_buf_copy();
        CHECK(gm_pm4_blit_copy_buffer(&enc, &d, NULL) == GM_PM4_OK); /* 15 dw */
        gm_pm4_blit_cb_note_pm4_write(&sync);

        /* Bad fence VA => invalid arg, zero dwords written, state preserved. */
        CHECK(gm_pm4_blit_cb_leave_pm4_for_radv(&sync, &enc, true, 0ull, 1ull, false) ==
              GM_PM4_ERR_INVALID_ARG);
        CHECK(gm_pm4_blit_cb_leave_pm4_for_radv(&sync, &enc, true, TEST_FENCE_VA + 4ull, 1ull, false) ==
              GM_PM4_ERR_INVALID_ARG);
        CHECK(enc.len_dw == 15u);
        CHECK(sync.pm4_dirty_gl2);
        CHECK(sync.active_domain == GM_PM4_BLIT_CB_PM4_BLIT);

        /* Needs 8 (GL2) + 8 (RELEASE_MEM) = 16 dw, only 9 dw left => atomic overflow, 0 dw written! */
        CHECK(gm_pm4_blit_cb_leave_pm4_for_radv(&sync, &enc, true, TEST_FENCE_VA, 7ull, false) ==
              GM_PM4_ERR_IB_OVERFLOW);
        CHECK(enc.overflowed);
        CHECK(enc.len_dw == 15u);
        CHECK(sync.pm4_dirty_gl2);
        CHECK(sync.pm4_to_radv_transitions == 0u);
    }
}

int main(void) {
    test_runtime_policy();
    test_buf_copy_packet_encoding_and_chunking();
    test_buf_fill_encoding_and_edges();
    test_low_level_dma_and_saic_daic();
    test_buf_copy_and_fill_fail_closed_matrix();
    test_linear_buf_tex_and_fail_closed_matrix();
    test_ib_growth_overflow_finalize_and_framing();
    test_mixed_radv_pm4_cb_sync_and_release_mem();

    if (g_failures > 0u) {
        fprintf(stderr, "test_pm4_blit: %u/%u checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_pm4_blit: %u/%u checks PASSED\n", g_checks, g_checks);
    return 0;
}
