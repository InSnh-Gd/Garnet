/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_compute_pure.h - Pure, platform-independent AMD GFX12 (RDNA 4)
 * compute PM4 command builder, ELF mach validator, runtime SKU derivation,
 * and Stage Binding Table layout helpers for Garnet's native compute runtime.
 *
 * Zero Vulkan, zero SPIR-V, zero external translation-layer dependencies.
 */
#ifndef GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_PURE_H
#define GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- GFX12 architecture & ELF e_flags constants ---- */
#define GM_NATIVE_GC_12_0_0_NAVI44              0x000C0000u
#define GM_NATIVE_GC_12_0_1_NAVI48              0x000C0001u

#define GM_NATIVE_EF_AMDGPU_MACH_MASK           0x000000FFu
#define GM_NATIVE_EF_AMDGPU_MACH_GFX1200        0x00000048u
#define GM_NATIVE_EF_AMDGPU_MACH_GFX1201        0x0000004Eu

/* ---- PM4 Type-3 packet opcodes & header helpers ---- */
#define GM_NATIVE_PM4_TYPE3                     3u
#define GM_NATIVE_PM4_SHADER_TYPE_COMPUTE       (1u << 1)

#define GM_NATIVE_PM4_OP_NOP                    0x10u
#define GM_NATIVE_PM4_OP_DISPATCH_DIRECT        0x15u
#define GM_NATIVE_PM4_OP_EVENT_WRITE            0x46u
#define GM_NATIVE_PM4_OP_RELEASE_MEM            0x49u
#define GM_NATIVE_PM4_OP_ACQUIRE_MEM            0x58u
#define GM_NATIVE_PM4_OP_SET_SH_REG             0x76u

#define GM_NATIVE_PM4_PKT3_NOP1                 0xFFFF1000u
#define GM_NATIVE_GFX12_SH_REG_BASE             0x0000B000u

static inline uint32_t gm_native_pm4_pkt3_compute(uint32_t opcode, uint32_t count_minus1) {
    return (GM_NATIVE_PM4_TYPE3 << 30) |
           ((count_minus1 & 0x3FFFu) << 16) |
           ((opcode & 0xFFu) << 8) |
           GM_NATIVE_PM4_SHADER_TYPE_COMPUTE;
}

static inline uint32_t gm_native_gfx12_sh_reg_off(uint32_t byte_addr) {
    return (byte_addr - GM_NATIVE_GFX12_SH_REG_BASE) >> 2;
}

/* ---- Exact GFX12 Compute SH register byte addresses ---- */
#define GM_NATIVE_R_00B800_COMPUTE_DISPATCH_INITIATOR      0x0000B800u
#define GM_NATIVE_R_00B810_COMPUTE_START_X                 0x0000B810u
#define GM_NATIVE_R_00B814_COMPUTE_START_Y                 0x0000B814u
#define GM_NATIVE_R_00B818_COMPUTE_START_Z                 0x0000B818u
#define GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X            0x0000B81Cu
#define GM_NATIVE_R_00B820_COMPUTE_NUM_THREAD_Y            0x0000B820u
#define GM_NATIVE_R_00B824_COMPUTE_NUM_THREAD_Z            0x0000B824u
#define GM_NATIVE_R_00B830_COMPUTE_PGM_LO                  0x0000B830u
#define GM_NATIVE_R_00B834_COMPUTE_PGM_HI                  0x0000B834u
#define GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO 0x0000B840u
#define GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI 0x0000B844u
#define GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1               0x0000B848u
#define GM_NATIVE_R_00B84C_COMPUTE_PGM_RSRC2               0x0000B84Cu
#define GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS         0x0000B854u
#define GM_NATIVE_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0  0x0000B858u
#define GM_NATIVE_R_00B85C_COMPUTE_STATIC_THREAD_MGMT_SE1  0x0000B85Cu
#define GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE            0x0000B860u
#define GM_NATIVE_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2  0x0000B864u
#define GM_NATIVE_R_00B868_COMPUTE_STATIC_THREAD_MGMT_SE3  0x0000B868u
#define GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3               0x0000B8A0u
#define GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE     0x0000B8BCu
#define GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0             0x0000B900u

#define GM_NATIVE_COMPUTE_MAX_USER_SGPRS                   16u
#define GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64        64u
#define GM_NATIVE_GFX12_CODE_ALIGN_BYTES                   256u
#define GM_NATIVE_GFX12_SCRATCH_ALIGN_BYTES                256u
#define GM_NATIVE_GFX12_MAX_LDS_BYTES                      (64u * 1024u)
#define GM_NATIVE_GFX12_ISA_S_CODE_END                     0xBF9F0000u

/* ---- COMPUTE_DISPATCH_INITIATOR bitfields ---- */
#define GM_NATIVE_DISP_COMPUTE_SHADER_EN                   (1u << 0)
#define GM_NATIVE_DISP_PARTIAL_TG_EN                       (1u << 1)
#define GM_NATIVE_DISP_FORCE_START_AT_000                  (1u << 2)
#define GM_NATIVE_DISP_ORDER_MODE                          (1u << 6)
#define GM_NATIVE_DISP_CS_W32_EN                           (1u << 15)

/* Hardware PARTIAL_TG_EN is strictly kept disabled on GFX12. */
#define GM_NATIVE_DISP_INITIATOR_W32 \
    (GM_NATIVE_DISP_COMPUTE_SHADER_EN | GM_NATIVE_DISP_FORCE_START_AT_000 | \
     GM_NATIVE_DISP_ORDER_MODE | GM_NATIVE_DISP_CS_W32_EN)
#define GM_NATIVE_DISP_INITIATOR_W64 \
    (GM_NATIVE_DISP_COMPUTE_SHADER_EN | GM_NATIVE_DISP_FORCE_START_AT_000 | \
     GM_NATIVE_DISP_ORDER_MODE)

/* ---- GFX12 EVENT_WRITE & ACQUIRE_MEM cache barrier encodings ---- */
#define GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH              0x00000407u
#define GM_NATIVE_MEC_COHER_SIZE_HI                        0x000000FFu
#define GM_NATIVE_ACQUIRE_POLL_INTERVAL                    0x0000000Au

#define GM_NATIVE_GCR_GLI_INV_ALL                          (1u << 0)
#define GM_NATIVE_GCR_GLM_WB                               (1u << 4)
#define GM_NATIVE_GCR_GLM_INV                              (1u << 5)
#define GM_NATIVE_GCR_GLK_WB                               (1u << 6)
#define GM_NATIVE_GCR_GLK_INV                              (1u << 7)
#define GM_NATIVE_GCR_GLV_INV                              (1u << 8)
#define GM_NATIVE_GCR_GL1_INV                              (1u << 9)
#define GM_NATIVE_GCR_GL2_INV                              (1u << 14)
#define GM_NATIVE_GCR_GL2_WB                               (1u << 15)
#define GM_NATIVE_GCR_SEQ_FORWARD                          (1u << 16)

/* Intra-CB compute barrier: L0 vector + scalar cache invalidate only (keeps GL2 hot). */
#define GM_NATIVE_GCR_CNTL_L0_COHERENT \
    (GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV)

/* IB-end host/external visibility barrier: full GL2 writeback + invalidate + L0/L1/GLI rinse. */
#define GM_NATIVE_GCR_CNTL_HOST_VISIBLE \
    (GM_NATIVE_GCR_SEQ_FORWARD | GM_NATIVE_GCR_GL2_WB | GM_NATIVE_GCR_GL2_INV | \
     GM_NATIVE_GCR_GL1_INV | GM_NATIVE_GCR_GLV_INV | GM_NATIVE_GCR_GLK_INV | \
     GM_NATIVE_GCR_GLK_WB | GM_NATIVE_GCR_GLM_INV | GM_NATIVE_GCR_GLM_WB | \
     GM_NATIVE_GCR_GLI_INV_ALL)

/* ---- Stage Binding Table layout (matches NativeMetal-AMD gm_air_to_nir.h) ---- */
#define GM_NATIVE_STAGE_TABLE_MAX_BUFFERS                  31u
#define GM_NATIVE_STAGE_TABLE_DYN_TG_OFF_BASE              256u
#define GM_NATIVE_STAGE_TABLE_IMAGEBLOCK_BASE              384u
#define GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE               400u
#define GM_NATIVE_STAGE_TABLE_TOTAL_BYTES                  416u

/* ---- Compile-time register offset & encoding invariants ---- */
#ifdef __cplusplus
#define GM_NATIVE_STATIC_ASSERT(c, m) static_assert(c, m)
#else
#define GM_NATIVE_STATIC_ASSERT(c, m) _Static_assert(c, m)
#endif

GM_NATIVE_STATIC_ASSERT(GM_NATIVE_DISP_INITIATOR_W32 == 0x00008045u, "GFX12 W32 initiator");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_DISP_INITIATOR_W64 == 0x00000045u, "GFX12 W64 initiator");
GM_NATIVE_STATIC_ASSERT((GM_NATIVE_DISP_INITIATOR_W32 & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u,
                        "PARTIAL_TG_EN must be 0 in W32 initiator");
GM_NATIVE_STATIC_ASSERT((GM_NATIVE_DISP_INITIATOR_W64 & GM_NATIVE_DISP_PARTIAL_TG_EN) == 0u,
                        "PARTIAL_TG_EN must be 0 in W64 initiator");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_L0_COHERENT == 0x00000180u, "GFX12 L0 GLV|GLK inv");
GM_NATIVE_STATIC_ASSERT(GM_NATIVE_GCR_CNTL_HOST_VISIBLE == 0x0001C3F1u, "GFX12 host-visible rinse");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x210u,
                        "COMPUTE_DISPATCH_SCRATCH_BASE_LO offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B844_COMPUTE_DISPATCH_SCRATCH_BASE_HI - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x211u,
                        "COMPUTE_DISPATCH_SCRATCH_BASE_HI offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x218u,
                        "COMPUTE_TMPRING_SIZE offset");
GM_NATIVE_STATIC_ASSERT(((GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE - GM_NATIVE_GFX12_SH_REG_BASE) >> 2) == 0x22Fu,
                        "COMPUTE_DISPATCH_INTERLEAVE offset");

/* ---- Runtime GPU geometry profile (derived from ac_gpu_info or SKU table) ---- */
typedef struct gm_native_gpu_profile {
    bool     is_gfx12;
    uint32_t gc_version;
    uint32_t num_se;
    uint32_t max_se;
    uint32_t max_sa_per_se;
    uint32_t max_good_cu_per_sa;
    uint32_t max_good_cu_per_se;
    uint32_t num_cu;
    uint32_t scratch_wavesize_granularity_shift;
    uint32_t max_scratch_waves;
    uint32_t instr_prefetch_distance;
} gm_native_gpu_profile_t;

typedef struct gm_native_shader_rsrc_input {
    uint32_t num_vgprs;
    uint32_t num_shared_vgprs;
    uint32_t float_mode;
    uint32_t wave_size;
    uint32_t num_user_sgprs;
    uint32_t lds_bytes;
    uint32_t scratch_bytes_per_wave;
    uint32_t exec_size_bytes;
    uint32_t tidig_comp_cnt;
    bool     wgp_mode;
    bool     tgid_x_en;
    bool     tgid_y_en;
    bool     tgid_z_en;
    bool     tg_size_en;
} gm_native_shader_rsrc_input_t;

typedef struct gm_native_shader_rsrc_regs {
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
} gm_native_shader_rsrc_regs_t;

typedef struct gm_native_compute_dispatch {
    uint64_t code_va;
    uint32_t rsrc1;
    uint32_t rsrc2;
    uint32_t rsrc3;
    uint32_t compute_resource_limits;
    uint32_t wave_size;
    uint32_t threads[3];
    uint32_t groups[3];
    uint32_t user_data[GM_NATIVE_COMPUTE_MAX_USER_SGPRS];
    uint32_t num_user_sgprs;
    bool     partial_tg_requested; /* Must be false; hardware PARTIAL_TG_EN is rejected. */
} gm_native_compute_dispatch_t;

typedef enum gm_native_barrier_kind {
    GM_NATIVE_BARRIER_L0_COHERENT  = 0, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM (0x180 GLV_INV|GLK_INV) */
    GM_NATIVE_BARRIER_HOST_VISIBLE = 1, /* CS_PARTIAL_FLUSH + ACQUIRE_MEM (0x1C3F1 GL2_WB|GL2_INV|L0) */
} gm_native_barrier_kind_t;

typedef struct gm_native_compute_ib {
    uint32_t *buf;
    uint32_t  len_dw;
    uint32_t  cap_dw;
    bool      overflowed;
    uint32_t  dispatches_emitted;
    uint32_t  l0_barriers_emitted;
    uint32_t  host_barriers_emitted;
} gm_native_compute_ib_t;

/* ---- Validation & runtime derivation helpers ---- */

static inline bool gm_native_va_is_canonical_48(uint64_t va) {
    const uint64_t hi = va >> 47;
    return hi == 0ull || hi == 0x1FFFFull;
}

/*
 * Accept both GFX1200 (0x48, Navi 44) and GFX1201 (0x4E, Navi 48) ELF mach values
 * on GFX12 devices because Mesa ACO emits EF_AMDGPU_MACH_AMDGCN_GFX1201 (0x4E)
 * for all GFX12 shaders while LLVM/hardware tooling for Navi 44 may emit 0x48.
 */
static inline bool gm_native_gfx12_elf_mach_valid(bool is_gfx12, uint32_t elf_e_flags) {
    if (!is_gfx12)
        return false;
    const uint32_t mach = elf_e_flags & GM_NATIVE_EF_AMDGPU_MACH_MASK;
    return mach == GM_NATIVE_EF_AMDGPU_MACH_GFX1200 ||
           mach == GM_NATIVE_EF_AMDGPU_MACH_GFX1201;
}

static inline bool gm_native_gpu_profile_from_geometry(gm_native_gpu_profile_t *out,
                                                       uint32_t gc_version,
                                                       uint32_t num_se,
                                                       uint32_t num_cu_total) {
    if (!out || num_se == 0u || num_cu_total == 0u)
        return false;
    if (gc_version != GM_NATIVE_GC_12_0_0_NAVI44 && gc_version != GM_NATIVE_GC_12_0_1_NAVI48)
        return false;

    const uint32_t max_sa_per_se = 2u;
    const uint32_t cu_per_se = (num_cu_total + num_se - 1u) / num_se;
    const uint32_t cu_per_sa = (cu_per_se + max_sa_per_se - 1u) / max_sa_per_se;
    const uint32_t max_waves_per_tg = 32u;
    uint32_t max_scratch_waves = 32u * cu_per_sa * max_sa_per_se * num_se;
    if (max_scratch_waves < max_waves_per_tg)
        max_scratch_waves = max_waves_per_tg;

    memset(out, 0, sizeof(*out));
    out->is_gfx12 = true;
    out->gc_version = gc_version;
    out->num_se = num_se;
    out->max_se = num_se;
    out->max_sa_per_se = max_sa_per_se;
    out->max_good_cu_per_sa = cu_per_sa;
    out->max_good_cu_per_se = cu_per_se;
    out->num_cu = num_cu_total;
    out->scratch_wavesize_granularity_shift = 8u; /* 256B on GFX11+ */
    out->max_scratch_waves = max_scratch_waves;
    out->instr_prefetch_distance = 3u;
    return true;
}

/* Matches Mesa ac_get_compute_resource_limits() for GFX12. */
static inline uint32_t gm_native_derive_compute_resource_limits(const gm_native_gpu_profile_t *prof,
                                                                uint32_t waves_per_workgroup,
                                                                uint32_t max_waves_per_sh) {
    if (!prof || !prof->is_gfx12)
        return 0u;

    uint32_t limits = 0u;
    if (waves_per_workgroup > 0u && (waves_per_workgroup % 4u) == 0u)
        limits |= (1u << 22); /* SIMD_DEST_CNTL */

    if ((prof->max_good_cu_per_se % 4u) != 0u && waves_per_workgroup == 1u)
        limits |= (1u << 23); /* FORCE_SIMD_DIST */

    /* On GFX12, WAVES_PER_SH holds waves per SE. */
    const uint32_t waves_per_se = max_waves_per_sh * prof->max_sa_per_se;
    limits |= (waves_per_se & 0x3FFu);
    return limits;
}

/* Matches Mesa ac_compute_scratch_wavesize() for GFX12 (256B granularity + odd-channel interleave). */
static inline uint32_t gm_native_align_scratch_bytes_per_wave(const gm_native_gpu_profile_t *prof,
                                                              uint32_t raw_bytes_per_wave) {
    if (!prof || !prof->is_gfx12 || raw_bytes_per_wave == 0u)
        return 0u;
    const uint32_t gran = 1u << prof->scratch_wavesize_granularity_shift;
    uint32_t aligned = (raw_bytes_per_wave + gran - 1u) & ~(gran - 1u);
    /* Odd multiple of 256B spreads scratch allocations across GDDR6 memory channels. */
    aligned |= gran;
    return aligned;
}

/* Matches Mesa ac_get_scratch_tmpring_size() for GFX12 (WAVES is per-SE, WAVESIZE in 256B units). */
static inline bool gm_native_derive_scratch_tmpring_size(const gm_native_gpu_profile_t *prof,
                                                         uint32_t num_scratch_waves,
                                                         uint32_t bytes_per_wave,
                                                         uint32_t *out_tmpring_size,
                                                         uint64_t *out_total_bytes) {
    if (!prof || !prof->is_gfx12 || prof->max_se == 0u || !out_tmpring_size || !out_total_bytes)
        return false;
    const uint32_t gran_mask = (1u << prof->scratch_wavesize_granularity_shift) - 1u;
    if ((bytes_per_wave & gran_mask) != 0u)
        return false;

    if (bytes_per_wave == 0u || num_scratch_waves == 0u) {
        *out_tmpring_size = 0u;
        *out_total_bytes = 0ull;
        return true;
    }

    const uint32_t waves_per_se = num_scratch_waves / prof->max_se;
    const uint32_t wavesize_units = bytes_per_wave >> prof->scratch_wavesize_granularity_shift;
    if (waves_per_se == 0u || waves_per_se > 0xFFFu || wavesize_units > 0x3FFFFu)
        return false;

    *out_tmpring_size = (waves_per_se & 0xFFFu) | ((wavesize_units & 0x3FFFFu) << 12u);
    *out_total_bytes = (uint64_t)num_scratch_waves * (uint64_t)bytes_per_wave;
    return true;
}

/* Encode GFX12 COMPUTE_PGM_RSRC1/2/3 from ACO ac_shader_config + argument layout. */
static inline bool gm_native_derive_shader_rsrc(const gm_native_gpu_profile_t *prof,
                                                const gm_native_shader_rsrc_input_t *in,
                                                gm_native_shader_rsrc_regs_t *out) {
    if (!prof || !prof->is_gfx12 || !in || !out)
        return false;
    if (in->wave_size != 32u && in->wave_size != 64u)
        return false;
    if (in->num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS)
        return false;
    if (in->lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES)
        return false;
    if ((in->num_shared_vgprs % 8u) != 0u)
        return false;

    const uint32_t vgpr_gran = (in->wave_size == 32u) ? 8u : 4u;
    const uint32_t num_vgprs = in->num_vgprs > 0u ? in->num_vgprs : 1u;
    const uint32_t vgpr_blocks = (num_vgprs - 1u) / vgpr_gran;
    if (vgpr_blocks > 0x3Fu)
        return false;

    const uint32_t rsrc1 =
        (vgpr_blocks & 0x3Fu) |
        ((in->float_mode & 0xFFu) << 12u) |
        (in->wgp_mode ? (1u << 29) : 0u);

    const uint32_t lds_blocks = (in->lds_bytes + 511u) / 512u;
    const uint32_t rsrc2 =
        (in->scratch_bytes_per_wave > 0u ? 1u : 0u) |
        ((in->num_user_sgprs & 0x1Fu) << 1u) |
        (in->tgid_x_en ? (1u << 7) : 0u) |
        (in->tgid_y_en ? (1u << 8) : 0u) |
        (in->tgid_z_en ? (1u << 9) : 0u) |
        (in->tg_size_en ? (1u << 10) : 0u) |
        ((in->tidig_comp_cnt & 0x3u) << 11u) |
        ((lds_blocks & 0x1FFu) << 15u);

    const uint32_t aligned_exec =
        (in->exec_size_bytes + prof->instr_prefetch_distance * 128u + 127u) & ~127u;
    uint32_t inst_pref_size = (aligned_exec + 127u) / 128u;
    if (inst_pref_size > 128u)
        inst_pref_size = 128u;
    const uint32_t shared_vgpr_blocks = (in->num_shared_vgprs / 8u) & 0xFu;
    const uint32_t rsrc3 = shared_vgpr_blocks | ((inst_pref_size & 0xFFu) << 4u);

    out->rsrc1 = rsrc1;
    out->rsrc2 = rsrc2;
    out->rsrc3 = rsrc3;
    return true;
}

/*
 * Populate a 416-byte Stage Binding Table for gm_air_to_nir compute shaders.
 * Unbound slots are ALWAYS filled with zero_page_gpu_va (never 0x0 BDA).
 */
static inline bool gm_native_build_stage_table(uint8_t out_table[GM_NATIVE_STAGE_TABLE_TOTAL_BYTES],
                                               const uint64_t *buffer_vas,
                                               uint32_t num_buffers,
                                               uint64_t zero_page_gpu_va,
                                               const uint32_t grid_size[3]) {
    if (!out_table || zero_page_gpu_va == 0ull || !gm_native_va_is_canonical_48(zero_page_gpu_va))
        return false;
    if (num_buffers > GM_NATIVE_STAGE_TABLE_MAX_BUFFERS)
        return false;
    if (num_buffers > 0u && !buffer_vas)
        return false;

    memset(out_table, 0, GM_NATIVE_STAGE_TABLE_TOTAL_BYTES);
    for (uint32_t slot = 0u; slot < GM_NATIVE_STAGE_TABLE_MAX_BUFFERS; ++slot) {
        uint64_t va = zero_page_gpu_va;
        if (slot < num_buffers && buffer_vas[slot] != 0ull) {
            if (!gm_native_va_is_canonical_48(buffer_vas[slot]))
                return false;
            va = buffer_vas[slot];
        }
        memcpy(out_table + slot * 8u, &va, sizeof(va));
    }
    if (grid_size) {
        memcpy(out_table + GM_NATIVE_STAGE_TABLE_GRID_SIZE_BASE, grid_size, 3u * sizeof(uint32_t));
    }
    return true;
}

/* ---- Pure GFX12 compute PM4 IB builder ---- */

static inline bool gm_native_ib_init(gm_native_compute_ib_t *ib, uint32_t *buf, uint32_t cap_dw) {
    if (!ib || !buf || cap_dw < 32u)
        return false;
    memset(ib, 0, sizeof(*ib));
    ib->buf = buf;
    ib->cap_dw = cap_dw;
    return true;
}

static inline bool gm_native_ib_reserve(gm_native_compute_ib_t *ib, uint32_t need_dw) {
    if (!ib || !ib->buf || ib->overflowed)
        return false;
    if (need_dw > ib->cap_dw || ib->len_dw > ib->cap_dw - need_dw) {
        ib->overflowed = true;
        return false;
    }
    return true;
}

static inline void gm_native_ib_put(gm_native_compute_ib_t *ib, uint32_t dw) {
    ib->buf[ib->len_dw++] = dw;
}

static inline void gm_native_ib_emit_sh_seq(gm_native_compute_ib_t *ib,
                                            uint32_t byte_reg,
                                            const uint32_t *vals,
                                            uint32_t count) {
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_SET_SH_REG, count));
    gm_native_ib_put(ib, gm_native_gfx12_sh_reg_off(byte_reg));
    for (uint32_t i = 0u; i < count; ++i)
        gm_native_ib_put(ib, vals[i]);
}

/*
 * Emit GFX12 compute queue IB preamble:
 * - COMPUTE_STATIC_THREAD_MGMT_SE0..3 = 0xFFFFFFFF
 * - COMPUTE_DISPATCH_INTERLEAVE = 64
 * - COMPUTE_START_X/Y/Z = 0
 * - When scratch_tmpring_size != 0: R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO/HI +
 *   R_00B860_COMPUTE_TMPRING_SIZE (never legacy shader-symbol scratch patching).
 */
static inline bool gm_native_ib_emit_preamble(gm_native_compute_ib_t *ib,
                                              uint64_t scratch_gpu_va,
                                              uint32_t scratch_tmpring_size) {
    const bool has_scratch = (scratch_tmpring_size != 0u);
    if (has_scratch) {
        if (scratch_gpu_va == 0ull ||
            (scratch_gpu_va & (GM_NATIVE_GFX12_SCRATCH_ALIGN_BYTES - 1u)) != 0ull ||
            !gm_native_va_is_canonical_48(scratch_gpu_va)) {
            return false;
        }
    }

    const uint32_t need_dw = 4u + 4u + 3u + 5u + (has_scratch ? (4u + 3u) : 0u);
    if (!gm_native_ib_reserve(ib, need_dw))
        return false;

    const uint32_t se_all[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};
    const uint32_t interleave = GM_NATIVE_COMPUTE_DISPATCH_INTERLEAVE_1D_64;
    const uint32_t start_zero[3] = {0u, 0u, 0u};

    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B858_COMPUTE_STATIC_THREAD_MGMT_SE0, se_all, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B864_COMPUTE_STATIC_THREAD_MGMT_SE2, se_all, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B8BC_COMPUTE_DISPATCH_INTERLEAVE, &interleave, 1u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B810_COMPUTE_START_X, start_zero, 3u);

    if (has_scratch) {
        const uint32_t scratch_base[2] = {
            (uint32_t)(scratch_gpu_va >> 8),
            (uint32_t)((scratch_gpu_va >> 40) & 0xFFu),
        };
        gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B840_COMPUTE_DISPATCH_SCRATCH_BASE_LO,
                                 scratch_base, 2u);
        gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B860_COMPUTE_TMPRING_SIZE,
                                 &scratch_tmpring_size, 1u);
    }
    return true;
}

static inline bool gm_native_ib_emit_dispatch(gm_native_compute_ib_t *ib,
                                              const gm_native_compute_dispatch_t *d) {
    if (!ib || !d)
        return false;
    /* Hardware PARTIAL_TG_EN is strictly disallowed on GFX12. */
    if (d->partial_tg_requested)
        return false;
    if (d->code_va == 0ull || (d->code_va & (GM_NATIVE_GFX12_CODE_ALIGN_BYTES - 1u)) != 0ull ||
        !gm_native_va_is_canonical_48(d->code_va)) {
        return false;
    }
    if (d->wave_size != 32u && d->wave_size != 64u)
        return false;
    if (d->num_user_sgprs > GM_NATIVE_COMPUTE_MAX_USER_SGPRS)
        return false;
    if (d->threads[0] == 0u || d->threads[1] == 0u || d->threads[2] == 0u)
        return false;
    const uint64_t tg_total =
        (uint64_t)d->threads[0] * (uint64_t)d->threads[1] * (uint64_t)d->threads[2];
    if (tg_total > 1024ull)
        return false;
    if (d->groups[0] == 0u || d->groups[1] == 0u || d->groups[2] == 0u)
        return false;

    const uint32_t user_dw = d->num_user_sgprs > 0u ? (2u + d->num_user_sgprs) : 0u;
    /* PGM_LO/HI (4) + RSRC1/2 (4) + RSRC3 (3) + LIMITS (3) + NUM_THREAD (5) + USER_DATA + DISPATCH_DIRECT (5) */
    const uint32_t need_dw = 4u + 4u + 3u + 3u + 5u + user_dw + 5u;
    if (!gm_native_ib_reserve(ib, need_dw))
        return false;

    const uint32_t pgm[2] = {
        (uint32_t)(d->code_va >> 8),
        (uint32_t)(d->code_va >> 40),
    };
    const uint32_t r12[2] = {d->rsrc1, d->rsrc2};

    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B830_COMPUTE_PGM_LO, pgm, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B848_COMPUTE_PGM_RSRC1, r12, 2u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B8A0_COMPUTE_PGM_RSRC3, &d->rsrc3, 1u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B854_COMPUTE_RESOURCE_LIMITS,
                             &d->compute_resource_limits, 1u);
    gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B81C_COMPUTE_NUM_THREAD_X, d->threads, 3u);
    if (d->num_user_sgprs > 0u) {
        gm_native_ib_emit_sh_seq(ib, GM_NATIVE_R_00B900_COMPUTE_USER_DATA_0,
                                 d->user_data, d->num_user_sgprs);
    }

    const uint32_t initiator =
        (d->wave_size == 32u) ? GM_NATIVE_DISP_INITIATOR_W32 : GM_NATIVE_DISP_INITIATOR_W64;
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_DISPATCH_DIRECT, 3u));
    gm_native_ib_put(ib, d->groups[0]);
    gm_native_ib_put(ib, d->groups[1]);
    gm_native_ib_put(ib, d->groups[2]);
    gm_native_ib_put(ib, initiator);

    ib->dispatches_emitted++;
    return true;
}

static inline bool gm_native_ib_emit_barrier(gm_native_compute_ib_t *ib,
                                             gm_native_barrier_kind_t kind) {
    if (!gm_native_ib_reserve(ib, 10u))
        return false;

    const uint32_t gcr_cntl = (kind == GM_NATIVE_BARRIER_HOST_VISIBLE)
                                  ? GM_NATIVE_GCR_CNTL_HOST_VISIBLE
                                  : GM_NATIVE_GCR_CNTL_L0_COHERENT;

    /* EVENT_WRITE(CS_PARTIAL_FLUSH) */
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_EVENT_WRITE, 0u));
    gm_native_ib_put(ib, GM_NATIVE_EVENT_WORD_CS_PARTIAL_FLUSH);

    /* ACQUIRE_MEM (MEC COHER_SIZE_HI = 0xFF) */
    gm_native_ib_put(ib, gm_native_pm4_pkt3_compute(GM_NATIVE_PM4_OP_ACQUIRE_MEM, 6u));
    gm_native_ib_put(ib, 0x00000000u);                  /* CP_COHER_CNTL (unused on GFX10+) */
    gm_native_ib_put(ib, 0xFFFFFFFFu);                  /* COHER_SIZE */
    gm_native_ib_put(ib, GM_NATIVE_MEC_COHER_SIZE_HI);  /* COHER_SIZE_HI */
    gm_native_ib_put(ib, 0x00000000u);                  /* COHER_BASE */
    gm_native_ib_put(ib, 0x00000000u);                  /* COHER_BASE_HI */
    gm_native_ib_put(ib, GM_NATIVE_ACQUIRE_POLL_INTERVAL);
    gm_native_ib_put(ib, gcr_cntl);

    if (kind == GM_NATIVE_BARRIER_HOST_VISIBLE)
        ib->host_barriers_emitted++;
    else
        ib->l0_barriers_emitted++;
    return true;
}

/* Emit IB-end host-visibility flush (0x1C3F1) and pad to 8-dword MEC alignment. */
static inline bool gm_native_ib_finalize(gm_native_compute_ib_t *ib) {
    if (!gm_native_ib_emit_barrier(ib, GM_NATIVE_BARRIER_HOST_VISIBLE))
        return false;
    const uint32_t pad = (8u - (ib->len_dw & 7u)) & 7u;
    if (!gm_native_ib_reserve(ib, pad))
        return false;
    for (uint32_t i = 0u; i < pad; ++i)
        gm_native_ib_put(ib, GM_NATIVE_PM4_PKT3_NOP1);
    return true;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_NATIVE_GM_NATIVE_COMPUTE_PURE_H */
