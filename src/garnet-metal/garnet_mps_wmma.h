#ifndef GARNET_MPS_WMMA_H
#define GARNET_MPS_WMMA_H

/*
 * garnet_mps_wmma.h - RDNA 4 (GFX12) native WMMA implicit-GEMM fast path for
 * Apple MPSGraph / MPSNDArrayConvolution (`AMDConvolution::ndArrayConvolution2DAMD_NHWC`).
 *
 * Fail-closed contract:
 *  - Default OFF (`0`): opt-in via `GARNET_MPS_WMMA=1` or `GARNET_MPS_WMMA=2`.
 *  - Opt-in (`1`): 3-term BF16-split FP32-accurate WMMA (`A_hi*B_hi + A_hi*B_lo + A_lo*B_hi`).
 *  - Opt-in (`2`): 1-pass BF16 WMMA.
 *  - Never active in WindowServer.
 *  - Matches ONLY exact verified `AMDConvolution::ndArrayConvolution2DAMD_NHWC`
 *    ABI v4 bind plan + SPIR-V structural proof + dispatch parameter invariants.
 *  - On ANY mismatch, missing cap, or out-of-contract parameter, returns 0 so
 *    GarnetMetal falls back transparently to the standard translated compute PSO.
 */

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "garnet_devcaps.h"
#include "garnet_xlate_v4_bind.h"

#define GARNET_MPS_WMMA_KERNEL_NAME "AMDConvolution::ndArrayConvolution2DAMD_NHWC"

typedef enum {
    GARNET_MPS_WMMA_OFF        = 0,
    GARNET_MPS_WMMA_FP32_SPLIT = 1,
    GARNET_MPS_WMMA_BF16_FAST  = 2,
} garnet_mps_wmma_mode_t;

typedef enum {
    GARNET_MPS_CONV_INVALID     = 0,
    GARNET_MPS_CONV_1X1         = 1,
    GARNET_MPS_CONV_KXK_STRIDE1 = 2,
    GARNET_MPS_CONV_KXK_STRIDED = 3,
} garnet_mps_conv_kind_t;

typedef enum {
    GARNET_MPS_CONV_PATH_1X1      = 0u,
    GARNET_MPS_CONV_PATH_KXK_IC16 = 1u,
    GARNET_MPS_CONV_PATH_KXK_GEN  = 2u,
} garnet_mps_conv_path_t;

typedef enum {
    GARNET_MPS_EPI_NONE              = 0u, /* unstitched buf27 */
    GARNET_MPS_EPI_BIAS              = 1u, /* buf2 -> buf3 */
    GARNET_MPS_EPI_BIAS_RELU         = 2u, /* max(acc + buf2, 0) -> buf3 */
    GARNET_MPS_EPI_BIAS_RELU6        = 3u, /* clamp(acc + buf2, 0, 6) -> buf3 */
    GARNET_MPS_EPI_BIAS_RESIDUAL     = 4u, /* (acc + buf2) + buf3 -> buf4 */
    GARNET_MPS_EPI_BIAS_RELU_RES     = 5u, /* buf0 + max(acc + buf2, 0) -> buf3 */
    GARNET_MPS_EPI_BIAS_TANH_SIGMOID = 6u, /* 0.5 * tanh(min(0.5 * (acc + buf2), 10)) + 0.5 -> buf3 */
    GARNET_MPS_EPI_COUNT             = 7u,
} garnet_mps_epilogue_t;

/* Structural description proven from the translated SPIR-V + ABI v4 bind plan. */
typedef struct {
    uint8_t  eligible;          /* 1 iff all structural proofs passed */
    uint8_t  conv_kind;         /* garnet_mps_conv_kind_t */
    uint8_t  epilogue;          /* garnet_mps_epilogue_t */
    uint8_t  has_buf23;         /* 1 for stitched variants using buffer 23 */
    uint8_t  uses_2d_tiles;     /* 1 if buf26[+160] (tilesY) is read */
    uint8_t  reads_fastdiv_hw;  /* 1 if buf26[+96] (outH*outW) is read */
    uint8_t  reads_in_dims;     /* 1 if buf26[+24] (inW,inH) is read */
    uint8_t  tile_n_shift;      /* log2(orig tileN) from wg.y << shift, 0 if unknown */
    int8_t   src_slot;          /* always 29 */
    int8_t   wt_slot;           /* always 28 */
    int8_t   out_slot;          /* 27, 3, or 4 */
    int8_t   bias_slot;         /* 2 or -1 */
    int8_t   res_slot;          /* 0, 3, or -1 */
    uint8_t  _pad[3];
    uint32_t buf23_min_bytes;   /* minimum required byte length of buf23 */
} garnet_mps_wmma_kernel_info_t;

/* 128-byte push constant block matching mps-wmma/mps_conv2d_wmma.comp exactly. */
typedef struct {
    uint32_t ic;
    uint32_t oc;
    uint32_t src_stride_x;
    uint32_t wt_stride_ic;
    uint32_t in_w;
    uint32_t in_h;
    uint32_t out_w;
    uint32_t out_h;
    uint32_t kw;
    uint32_t kh;
    uint32_t wt_stride_k;
    uint32_t stride_x;
    uint32_t stride_y;
    int32_t  pad_off_x;
    int32_t  pad_off_y;
    uint32_t flags;
    uint32_t src_base_el;
    uint32_t wt_base_el;
    uint32_t out_base_el;
    uint32_t bias_base_el;
    uint32_t res_base_el;
    uint32_t bias_stride_c;
    uint32_t out_stride_c;
    uint32_t out_stride_x;
    uint32_t out_stride_y;
    uint32_t res_stride_c;
    uint32_t res_stride_x;
    uint32_t res_stride_y;
    uint32_t k_total;
    uint32_t m_total;
    uint32_t _pad0;
    uint32_t _pad1;
} garnet_mps_wmma_push_t;

_Static_assert(sizeof(garnet_mps_wmma_push_t) == 128u, "WMMA Conv2D push constant block must be 128 bytes");

/* Dispatch-time inputs passed by the compute encoder for fail-closed validation. */
typedef struct {
    const uint8_t *buf26;
    size_t         buf26_len;
    const uint8_t *buf23;
    size_t         buf23_len;
    uint32_t       orig_grid_y;
    uint32_t       orig_grid_z;
    uint64_t       src_off,  src_len;
    uint64_t       wt_off,   wt_len;
    uint64_t       out_off,  out_len;
    uint64_t       bias_off, bias_len;
    uint64_t       res_off,  res_len;
    uintptr_t      src_id, wt_id, out_id, bias_id, res_id;
    uint32_t       min_ssbo_align; /* Vulkan minStorageBufferOffsetAlignment (>= 4, power of 2) */
    uint8_t        allow_small;    /* 0 in production (skip tiny layers); 1 in accuracy tests */
} garnet_mps_wmma_dispatch_in_t;

/* Validated dispatch plan output for Vulkan recording. */
typedef struct {
    garnet_mps_wmma_push_t pc;
    uint32_t grid_x;
    uint32_t grid_y;
    uint32_t grid_z;
    uint32_t spec_split_bf16;
    uint32_t spec_conv_path;
    uint32_t spec_epilogue;
    uint64_t src_desc_off;
    uint64_t wt_desc_off;
    uint64_t out_desc_off;
    uint64_t bias_desc_off;
    uint64_t res_desc_off;
} garnet_mps_wmma_dispatch_out_t;

static inline garnet_mps_wmma_mode_t garnet_mps_wmma_parse_mode(int is_ws, const char *env_val) {
    if (is_ws) return GARNET_MPS_WMMA_OFF;
    if (!env_val || !env_val[0]) return GARNET_MPS_WMMA_OFF;
    if (strcmp(env_val, "0") == 0 || strcmp(env_val, "off") == 0 || strcmp(env_val, "false") == 0)
        return GARNET_MPS_WMMA_OFF;
    if (strcmp(env_val, "1") == 0 || strcmp(env_val, "split") == 0 ||
        strcmp(env_val, "fp32") == 0 || strcmp(env_val, "on") == 0 || strcmp(env_val, "true") == 0)
        return GARNET_MPS_WMMA_FP32_SPLIT;
    if (strcmp(env_val, "2") == 0 || strcmp(env_val, "fast") == 0 || strcmp(env_val, "bf16") == 0)
        return GARNET_MPS_WMMA_BF16_FAST;
    return GARNET_MPS_WMMA_OFF;
}

static inline int garnet_mps_wmma_device_caps_ok(
    const rdna4dc_matrix_caps *mcaps,
    int subgroup_size_control,
    int compute_full_subgroups,
    uint32_t min_subgroup_size,
    uint32_t max_subgroup_size,
    int shader_float16,
    uint32_t max_workgroup_invocations) {
    if (!mcaps || mcaps->count == 0u) return 0;
    if ((mcaps->types & RDNA4DC_MATRIX_BF16) == 0u) return 0;
    if (!rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_F32)) return 0;
    if (!subgroup_size_control || !compute_full_subgroups) return 0;
    if (min_subgroup_size == 0u || min_subgroup_size > 32u || max_subgroup_size < 32u) return 0;
    if (!shader_float16) return 0;
    if (max_workgroup_invocations < 128u) return 0;
    return 1;
}

static inline uint32_t garnet_mps_read_u32_le(const uint8_t *p, size_t off) {
    uint32_t v = 0u;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

static inline int32_t garnet_mps_read_i32_le(const uint8_t *p, size_t off) {
    int32_t v = 0;
    memcpy(&v, p + off, sizeof(v));
    return v;
}

/* Pure-C SPIR-V opcodes & GLSL.std.450 IDs used by the structural recognizer. */
enum {
    GMPS_SPV_MAGIC            = 0x07230203u,
    GMPS_SPV_OP_EXT_INST_IMP  = 11u,
    GMPS_SPV_OP_EXT_INST      = 12u,
    GMPS_SPV_OP_TYPE_INT      = 21u,
    GMPS_SPV_OP_TYPE_FLOAT    = 22u,
    GMPS_SPV_OP_TYPE_IMAGE    = 25u,
    GMPS_SPV_OP_TYPE_SAMP_IMG = 27u,
    GMPS_SPV_OP_TYPE_PTR      = 32u,
    GMPS_SPV_OP_CONSTANT      = 43u,
    GMPS_SPV_OP_FUNCTION      = 54u,
    GMPS_SPV_OP_FUNC_CALL     = 57u,
    GMPS_SPV_OP_VARIABLE      = 59u,
    GMPS_SPV_OP_LOAD          = 61u,
    GMPS_SPV_OP_ACCESS_CHAIN  = 65u,
    GMPS_SPV_OP_DECORATE      = 71u,
    GMPS_SPV_OP_COMP_EXTRACT  = 81u,
    GMPS_SPV_OP_FNEGATE       = 127u,
    GMPS_SPV_OP_IADD          = 128u,
    GMPS_SPV_OP_FADD          = 129u,
    GMPS_SPV_OP_FSUB          = 131u,
    GMPS_SPV_OP_FMUL          = 133u,
    GMPS_SPV_OP_FDIV          = 136u,
    GMPS_SPV_OP_FREM          = 140u,
    GMPS_SPV_OP_FMOD          = 141u,
    GMPS_SPV_OP_SELECT        = 169u,
    GMPS_SPV_OP_SHR_LOGICAL   = 194u,
    GMPS_SPV_OP_SHL           = 196u,
    GMPS_SPV_OP_ATOMIC_MIN    = 227u,
    GMPS_SPV_OP_ATOMIC_MAX    = 242u,
    GMPS_SPV_DEC_BUILTIN      = 11u,
    GMPS_SPV_BI_WORKGROUP_ID  = 26u,
    GMPS_SPV_SC_PUSH_CONST    = 9u,
    GMPS_GLSL_TANH            = 21u,
    GMPS_GLSL_FMIN            = 37u,
    GMPS_GLSL_UMIN            = 38u,
    GMPS_GLSL_SMIN            = 39u,
    GMPS_GLSL_FMAX            = 40u,
    GMPS_GLSL_UMAX            = 41u,
    GMPS_GLSL_SMAX            = 42u,
    GMPS_GLSL_FCLAMP          = 43u,
    GMPS_GLSL_UCLAMP          = 44u,
    GMPS_GLSL_SCLAMP          = 45u,
    GMPS_GLSL_NMIN            = 79u,
    GMPS_GLSL_NMAX            = 80u,
    GMPS_GLSL_NCLAMP          = 81u,
};

enum {
    GMPS_EXT_RELU   = 1u << 0,
    GMPS_EXT_CLAMP  = 1u << 1,
    GMPS_EXT_MIN    = 1u << 2,
    GMPS_EXT_TANH   = 1u << 3,
    GMPS_EXT_OTHER  = 1u << 4,
};

enum {
    GMPS_B26_0   = 1u << 0,
    GMPS_B26_4   = 1u << 1,
    GMPS_B26_8   = 1u << 2,
    GMPS_B26_12  = 1u << 3,
    GMPS_B26_16  = 1u << 4,
    GMPS_B26_24  = 1u << 5,
    GMPS_B26_32  = 1u << 6,
    GMPS_B26_40  = 1u << 7,
    GMPS_B26_44  = 1u << 8,
    GMPS_B26_48  = 1u << 9,
    GMPS_B26_52  = 1u << 10,
    GMPS_B26_64  = 1u << 11,
    GMPS_B26_96  = 1u << 12,
    GMPS_B26_112 = 1u << 13,
    GMPS_B26_144 = 1u << 14,
    GMPS_B26_160 = 1u << 15,
    GMPS_B26_176 = 1u << 16,
};

enum {
    GMPS_B23_32  = 1u << 0,
    GMPS_B23_36  = 1u << 1,
    GMPS_B23_40  = 1u << 2,
    GMPS_B23_192 = 1u << 3,
    GMPS_B23_272 = 1u << 4,
    GMPS_B23_276 = 1u << 5,
    GMPS_B23_280 = 1u << 6,
    GMPS_B23_352 = 1u << 7,
    GMPS_B23_356 = 1u << 8,
    GMPS_B23_360 = 1u << 9,
};

static inline uint32_t garnet_mps_b26_bit(uint32_t off) {
    switch (off) {
    case 0u:   return GMPS_B26_0;
    case 4u:   return GMPS_B26_4;
    case 8u:   return GMPS_B26_8;
    case 12u:  return GMPS_B26_12;
    case 16u:  return GMPS_B26_16;
    case 24u:  return GMPS_B26_24;
    case 32u:  return GMPS_B26_32;
    case 40u:  return GMPS_B26_40;
    case 44u:  return GMPS_B26_44;
    case 48u:  return GMPS_B26_48;
    case 52u:  return GMPS_B26_52;
    case 64u:  return GMPS_B26_64;
    case 96u:  return GMPS_B26_96;
    case 112u: return GMPS_B26_112;
    case 144u: return GMPS_B26_144;
    case 160u: return GMPS_B26_160;
    case 176u: return GMPS_B26_176;
    default:   return 0u;
    }
}

static inline uint32_t garnet_mps_b23_bit(uint32_t off) {
    switch (off) {
    case 32u:  return GMPS_B23_32;
    case 36u:  return GMPS_B23_36;
    case 40u:  return GMPS_B23_40;
    case 192u: return GMPS_B23_192;
    case 272u: return GMPS_B23_272;
    case 276u: return GMPS_B23_276;
    case 280u: return GMPS_B23_280;
    case 352u: return GMPS_B23_352;
    case 356u: return GMPS_B23_356;
    case 360u: return GMPS_B23_360;
    default:   return 0u;
    }
}

/*
 * Structurally proves whether a translated ABI v4 compute kernel is a verified
 * FP32 `AMDConvolution::ndArrayConvolution2DAMD_NHWC` variant supported by our
 * GFX12 WMMA implicit-GEMM shader. Returns 1 on verified match, 0 otherwise.
 */
static inline int garnet_mps_wmma_match_spv(
    const char *fn_name,
    const rdna4x_v4_bind_plan_t *plan,
    const uint32_t *words,
    size_t word_count,
    garnet_mps_wmma_kernel_info_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!fn_name || !plan || !words || word_count < 5u || !out) return 0;
    if (strcmp(fn_name, GARNET_MPS_WMMA_KERNEL_NAME) != 0) return 0;

    /* 1. Verify ABI v4 bind plan invariants. */
    if (plan->uses_bindless_heap || plan->private_arena_slot_bytes ||
        plan->needs_zero_address || plan->uses_multi_level_rt || plan->nset0 == 0u)
        return 0;
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp || sp->required_subgroup_size != 32u || sp->argument_table_size != 0u) return 0;

    uint32_t slot_mask = 0u;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        if (b->vk_type != 7u /* VK_DESCRIPTOR_TYPE_STORAGE_BUFFER */ ||
            b->source_kind != RDNA4X_V4_SET0_SRC_BUFFER ||
            b->slot_stage != RDNA4X_V4_STAGE_KERNEL ||
            b->count != 1u || b->slot_index >= 31u)
            return 0;
        if (slot_mask & (1u << b->slot_index)) return 0;
        slot_mask |= (1u << b->slot_index);
    }

    const uint32_t sig_a = (1u << 26) | (1u << 27) | (1u << 28) | (1u << 29);
    const uint32_t sig_b = (1u << 2)  | (1u << 3)  | (1u << 23) | (1u << 26) | (1u << 28) | (1u << 29);
    const uint32_t sig_c = (1u << 2)  | (1u << 3)  | (1u << 4)  | (1u << 23) | (1u << 26) | (1u << 28) | (1u << 29);
    const uint32_t sig_d = (1u << 0)  | (1u << 2)  | (1u << 3)  | (1u << 23) | (1u << 26) | (1u << 28) | (1u << 29);

    int sig_kind = 0;
    int8_t out_slot = -1, bias_slot = -1, res_slot = -1;
    uint8_t has_buf23 = 0u;
    uint32_t buf23_min_bytes = 0u;
    if (slot_mask == sig_a) {
        sig_kind = 1; out_slot = 27; bias_slot = -1; res_slot = -1; has_buf23 = 0u; buf23_min_bytes = 0u;
    } else if (slot_mask == sig_b) {
        sig_kind = 2; out_slot = 3;  bias_slot = 2;  res_slot = -1; has_buf23 = 1u; buf23_min_bytes = 284u;
    } else if (slot_mask == sig_c) {
        sig_kind = 3; out_slot = 4;  bias_slot = 2;  res_slot = 3;  has_buf23 = 1u; buf23_min_bytes = 364u;
    } else if (slot_mask == sig_d) {
        sig_kind = 4; out_slot = 3;  bias_slot = 2;  res_slot = 0;  has_buf23 = 1u; buf23_min_bytes = 284u;
    } else {
        return 0;
    }

    /* Map push-constant struct member indices for buf26 and buf23 SlotBindOffsets. */
    int mem_buf26 = -1, mem_buf23 = -1;
    for (uint32_t i = 0u; i < sp->npush; ++i) {
        const rdna4x_v4_push_entry_t *pf = &sp->push[i];
        if (pf->kind == RDNA4X_V4_PF_SLOT_BIND_OFFSET &&
            pf->slot_stage == RDNA4X_V4_STAGE_KERNEL &&
            pf->in_arg_table == 0u && pf->size == 4u && pf->offset >= 32u && ((pf->offset - 32u) & 3u) == 0u) {
            const int mem = (int)((pf->offset - 32u) / 4u) + 1;
            if (pf->slot_index == 26u) mem_buf26 = mem;
            if (pf->slot_index == 23u) mem_buf23 = mem;
        }
    }
    if (mem_buf26 < 1 || (has_buf23 && mem_buf23 < 1)) return 0;

    /* 2. Validate SPIR-V header and bound. */
    if (words[0] != GMPS_SPV_MAGIC) return 0;
    const uint32_t bound = words[3];
    if (bound < 8u || bound > 16384u) return 0;

    /* Cap SSA ID bound at 4096 to keep stack metadata tables small (~24 KiB). */
    enum { GMPS_MAX_BOUND = 4096u };
    if (bound > GMPS_MAX_BOUND) return 0;

    uint32_t uconst_val[GMPS_MAX_BOUND];
    uint8_t  uconst_ok[GMPS_MAX_BOUND];
    uint8_t  id_tag[GMPS_MAX_BOUND]; /* 1=push_var, 2=ac_b26, 3=ld_b26, 4=off_b26, 5=ac_b23, 6=ld_b23, 7=off_b23, 8=wgid_var, 9=wgid_vec, 10=wg_y */
    memset(uconst_ok, 0, bound);
    memset(id_tag, 0, bound);

    uint32_t uint32_ty = 0u, float32_ty = 0u, glsl_ext_id = 0u;
    uint32_t push_ptr_ty = 0u;
    uint32_t func_count = 0u, fmul_count = 0u;
    uint32_t ext_mask = 0u;
    uint32_t b26_mask = 0u, b23_mask = 0u;
    int      bad_b26 = 0, bad_b23 = 0;
    uint32_t fconst_flags = 0u; /* bit0=0.0, bit1=6.0, bit2=0.5, bit3=10.0, bit4=other */
    uint8_t  tile_n_shift = 0u;

    size_t pos = 5u;
    while (pos < word_count) {
        const uint32_t hdr = words[pos];
        const uint32_t wc = hdr >> 16u;
        const uint32_t op = hdr & 0xffffu;
        if (wc == 0u || pos + wc > word_count) return 0;
        const uint32_t *ins = words + pos;
        pos += wc;

        switch (op) {
        case GMPS_SPV_OP_EXT_INST_IMP:
            if (wc >= 4u && ins[1] < bound) {
                /* Check "GLSL.std.450" */
                const char *s = (const char *)&ins[2];
                if (strncmp(s, "GLSL.std.450", 12) == 0) glsl_ext_id = ins[1];
            }
            break;

        case GMPS_SPV_OP_TYPE_INT:
            if (wc >= 4u && ins[1] < bound && ins[2] == 32u && ins[3] == 0u && uint32_ty == 0u)
                uint32_ty = ins[1];
            break;

        case GMPS_SPV_OP_TYPE_FLOAT:
            if (wc < 3u || ins[2] != 32u) return 0; /* Reject FP16/BF16/FP64 shaders */
            if (ins[1] < bound && float32_ty == 0u) float32_ty = ins[1];
            break;

        case GMPS_SPV_OP_TYPE_IMAGE:
        case GMPS_SPV_OP_TYPE_SAMP_IMG:
        case GMPS_SPV_OP_FUNC_CALL:
        case GMPS_SPV_OP_FNEGATE:
        case GMPS_SPV_OP_FSUB:
        case GMPS_SPV_OP_FDIV:
        case GMPS_SPV_OP_FREM:
        case GMPS_SPV_OP_FMOD:
            return 0;

        case GMPS_SPV_OP_TYPE_PTR:
            if (wc >= 4u && ins[1] < bound && ins[2] == GMPS_SPV_SC_PUSH_CONST && push_ptr_ty == 0u)
                push_ptr_ty = ins[1];
            break;

        case GMPS_SPV_OP_VARIABLE:
            if (wc >= 4u && ins[2] < bound) {
                if (ins[3] == GMPS_SPV_SC_PUSH_CONST) id_tag[ins[2]] = 1u;
            }
            break;

        case GMPS_SPV_OP_DECORATE:
            if (wc >= 4u && ins[1] < bound && ins[2] == GMPS_SPV_DEC_BUILTIN && ins[3] == GMPS_SPV_BI_WORKGROUP_ID)
                id_tag[ins[1]] = 8u;
            break;

        case GMPS_SPV_OP_CONSTANT:
            if (wc == 4u && ins[2] < bound) {
                if (ins[1] == uint32_ty) {
                    uconst_val[ins[2]] = ins[3];
                    uconst_ok[ins[2]] = 1u;
                } else if (ins[1] == float32_ty) {
                    float fv = 0.0f;
                    memcpy(&fv, &ins[3], sizeof(fv));
                    if (fv == 0.0f)       fconst_flags |= 1u << 0;
                    else if (fv == 6.0f)  fconst_flags |= 1u << 1;
                    else if (fv == 0.5f)  fconst_flags |= 1u << 2;
                    else if (fv == 10.0f) fconst_flags |= 1u << 3;
                    else                  fconst_flags |= 1u << 4;
                }
            }
            break;

        case GMPS_SPV_OP_FUNCTION:
            func_count++;
            if (func_count > 1u) return 0;
            break;

        case GMPS_SPV_OP_ACCESS_CHAIN:
            /* OpAccessChain %ptr_ty %res %base %idx0 */
            if (wc == 5u && ins[2] < bound && ins[3] < bound && ins[4] < bound) {
                if (id_tag[ins[3]] == 1u && uconst_ok[ins[4]]) {
                    const int mem = (int)uconst_val[ins[4]];
                    if (mem == mem_buf26) id_tag[ins[2]] = 2u;
                    else if (has_buf23 && mem == mem_buf23) id_tag[ins[2]] = 5u;
                }
            }
            break;

        case GMPS_SPV_OP_LOAD:
            if (wc >= 4u && ins[2] < bound && ins[3] < bound) {
                if (id_tag[ins[3]] == 2u) id_tag[ins[2]] = 3u;
                else if (id_tag[ins[3]] == 5u) id_tag[ins[2]] = 6u;
                else if (id_tag[ins[3]] == 8u) id_tag[ins[2]] = 9u;
            }
            break;

        case GMPS_SPV_OP_SELECT:
            /* OpSelect %ty %res %cond %obj1 %obj2 */
            if (wc == 6u && ins[2] < bound && ins[4] < bound && ins[5] < bound) {
                if (id_tag[ins[4]] == 3u || id_tag[ins[5]] == 3u) id_tag[ins[2]] = 4u;
                else if (id_tag[ins[4]] == 6u || id_tag[ins[5]] == 6u) id_tag[ins[2]] = 7u;
            }
            break;

        case GMPS_SPV_OP_SHR_LOGICAL:
            /* Direct shift of off_b26 means byte offset 0 is loaded from buf26. */
            if (wc == 5u && ins[3] < bound && id_tag[ins[3]] == 4u)
                b26_mask |= GMPS_B26_0;
            break;

        case GMPS_SPV_OP_IADD:
            if (wc == 5u && ins[2] < bound && ins[3] < bound && ins[4] < bound) {
                if (id_tag[ins[3]] == 9u || id_tag[ins[4]] == 9u) {
                    /* DispatchRegion.origin + gl_WorkGroupID */
                    id_tag[ins[2]] = 9u;
                } else if (id_tag[ins[3]] == 4u && uconst_ok[ins[4]]) {
                    const uint32_t bit = garnet_mps_b26_bit(uconst_val[ins[4]]);
                    if (bit) b26_mask |= bit; else bad_b26 = 1;
                } else if (id_tag[ins[4]] == 4u && uconst_ok[ins[3]]) {
                    const uint32_t bit = garnet_mps_b26_bit(uconst_val[ins[3]]);
                    if (bit) b26_mask |= bit; else bad_b26 = 1;
                } else if (id_tag[ins[3]] == 7u && uconst_ok[ins[4]]) {
                    const uint32_t bit = garnet_mps_b23_bit(uconst_val[ins[4]]);
                    if (bit) b23_mask |= bit; else bad_b23 = 1;
                } else if (id_tag[ins[4]] == 7u && uconst_ok[ins[3]]) {
                    const uint32_t bit = garnet_mps_b23_bit(uconst_val[ins[3]]);
                    if (bit) b23_mask |= bit; else bad_b23 = 1;
                }
            }
            break;

        case GMPS_SPV_OP_COMP_EXTRACT:
            /* OpCompositeExtract %ty %res %composite idx */
            if (wc == 5u && ins[2] < bound && ins[3] < bound && id_tag[ins[3]] == 9u && ins[4] == 1u)
                id_tag[ins[2]] = 10u; /* wg.y */
            break;

        case GMPS_SPV_OP_SHL:
            if (wc == 5u && ins[3] < bound && ins[4] < bound &&
                id_tag[ins[3]] == 10u && uconst_ok[ins[4]] &&
                uconst_val[ins[4]] >= 2u && uconst_val[ins[4]] <= 7u && tile_n_shift == 0u) {
                tile_n_shift = (uint8_t)uconst_val[ins[4]];
            }
            break;

        case GMPS_SPV_OP_FMUL:
            fmul_count++;
            break;

        case GMPS_SPV_OP_EXT_INST:
            if (wc < 5u || ins[3] != glsl_ext_id) return 0;
            if (ins[1] == float32_ty) {
                switch (ins[4]) {
                case GMPS_GLSL_NMAX:
                case GMPS_GLSL_FMAX:   ext_mask |= GMPS_EXT_RELU;  break;
                case GMPS_GLSL_NCLAMP:
                case GMPS_GLSL_FCLAMP: ext_mask |= GMPS_EXT_CLAMP; break;
                case GMPS_GLSL_NMIN:
                case GMPS_GLSL_FMIN:   ext_mask |= GMPS_EXT_MIN;   break;
                case GMPS_GLSL_TANH:   ext_mask |= GMPS_EXT_TANH;  break;
                default:               ext_mask |= GMPS_EXT_OTHER; break;
                }
            } else if (ins[1] == uint32_ty) {
                switch (ins[4]) {
                case GMPS_GLSL_UMIN:
                case GMPS_GLSL_SMIN:
                case GMPS_GLSL_UMAX:
                case GMPS_GLSL_SMAX:
                case GMPS_GLSL_UCLAMP:
                case GMPS_GLSL_SCLAMP: break;
                default:               ext_mask |= GMPS_EXT_OTHER; break;
                }
            } else {
                ext_mask |= GMPS_EXT_OTHER;
            }
            break;

        default:
            if (op >= GMPS_SPV_OP_ATOMIC_MIN && op <= GMPS_SPV_OP_ATOMIC_MAX) return 0;
            break;
        }
    }

    if (func_count != 1u || fmul_count == 0u || bad_b26 || bad_b23) return 0;
    if ((ext_mask & GMPS_EXT_OTHER) != 0u || (fconst_flags & (1u << 4)) != 0u) return 0;

    /* Must read core buf26 fields: IC(+0), srcStrideX(+8), wtStrideIC(+16), outW/outH(+32), fastdiv_tiles(+144). */
    const uint32_t b26_req = GMPS_B26_0 | GMPS_B26_8 | GMPS_B26_16 | GMPS_B26_32 | GMPS_B26_144;
    if ((b26_mask & b26_req) != b26_req) return 0;

    /* Classify conv_kind (fail-closed on partial/unknown combinations). */
    const int reads_kh     = (b26_mask & GMPS_B26_44) != 0u;
    const int reads_pad    = (b26_mask & GMPS_B26_64) != 0u;
    const int reads_stride = (b26_mask & GMPS_B26_52) != 0u;
    uint8_t conv_kind = GARNET_MPS_CONV_INVALID;
    if (!reads_kh && !reads_pad && !reads_stride) {
        conv_kind = GARNET_MPS_CONV_1X1;
    } else if (reads_kh && reads_pad && !reads_stride &&
               (b26_mask & (GMPS_B26_24 | GMPS_B26_40 | GMPS_B26_48)) == (GMPS_B26_24 | GMPS_B26_40 | GMPS_B26_48)) {
        conv_kind = GARNET_MPS_CONV_KXK_STRIDE1;
    } else if (reads_kh && reads_pad && reads_stride &&
               (b26_mask & (GMPS_B26_24 | GMPS_B26_40 | GMPS_B26_48)) == (GMPS_B26_24 | GMPS_B26_40 | GMPS_B26_48)) {
        conv_kind = GARNET_MPS_CONV_KXK_STRIDED;
    } else {
        return 0;
    }

    /* Verify buf23 offsets and classify epilogue (exact match, fail-closed). */
    uint8_t epilogue = GARNET_MPS_EPI_NONE;
    if (sig_kind == 1) {
        if ((b26_mask & GMPS_B26_12) == 0u || b23_mask != 0u) return 0;
        if (ext_mask != 0u || (fconst_flags & ~(1u << 0)) != 0u || fmul_count != 1u) return 0;
        epilogue = GARNET_MPS_EPI_NONE;
    } else if (sig_kind == 2) {
        const uint32_t req23 = GMPS_B23_192 | GMPS_B23_272 | GMPS_B23_276 | GMPS_B23_280;
        if (b23_mask != req23) return 0;
        if (ext_mask == 0u && (fconst_flags & ~(1u << 0)) == 0u && fmul_count == 1u) {
            epilogue = GARNET_MPS_EPI_BIAS;
        } else if (ext_mask == GMPS_EXT_RELU && (fconst_flags & ~(1u << 0)) == 0u && fmul_count == 1u) {
            epilogue = GARNET_MPS_EPI_BIAS_RELU;
        } else if (ext_mask == GMPS_EXT_CLAMP &&
                   (fconst_flags & ~((1u << 0) | (1u << 1))) == 0u &&
                   (fconst_flags & (1u << 1)) != 0u && fmul_count == 1u) {
            epilogue = GARNET_MPS_EPI_BIAS_RELU6;
        } else if (ext_mask == (GMPS_EXT_MIN | GMPS_EXT_TANH) &&
                   (fconst_flags & ~((1u << 0) | (1u << 2) | (1u << 3))) == 0u &&
                   (fconst_flags & ((1u << 2) | (1u << 3))) == ((1u << 2) | (1u << 3)) &&
                   fmul_count <= 4u) {
            epilogue = GARNET_MPS_EPI_BIAS_TANH_SIGMOID;
        } else {
            return 0;
        }
    } else if (sig_kind == 3) {
        const uint32_t req23 = GMPS_B23_192 | GMPS_B23_272 | GMPS_B23_276 | GMPS_B23_280 |
                               GMPS_B23_352 | GMPS_B23_356 | GMPS_B23_360;
        if (b23_mask != req23) return 0;
        if (ext_mask != 0u || (fconst_flags & ~(1u << 0)) != 0u || fmul_count != 1u) return 0;
        epilogue = GARNET_MPS_EPI_BIAS_RESIDUAL;
    } else if (sig_kind == 4) {
        const uint32_t req23 = GMPS_B23_32 | GMPS_B23_36 | GMPS_B23_40 |
                               GMPS_B23_192 | GMPS_B23_272 | GMPS_B23_276 | GMPS_B23_280;
        if (b23_mask != req23) return 0;
        if (ext_mask != GMPS_EXT_RELU || (fconst_flags & ~(1u << 0)) != 0u || fmul_count != 1u) return 0;
        epilogue = GARNET_MPS_EPI_BIAS_RELU_RES;
    } else {
        return 0;
    }

    out->eligible         = 1u;
    out->conv_kind        = conv_kind;
    out->epilogue         = epilogue;
    out->has_buf23        = has_buf23;
    out->uses_2d_tiles    = (b26_mask & GMPS_B26_160) ? 1u : 0u;
    out->reads_fastdiv_hw = (b26_mask & GMPS_B26_96)  ? 1u : 0u;
    out->reads_in_dims    = (b26_mask & GMPS_B26_24)  ? 1u : 0u;
    out->tile_n_shift     = tile_n_shift;
    out->src_slot         = 29;
    out->wt_slot          = 28;
    out->out_slot         = out_slot;
    out->bias_slot        = bias_slot;
    out->res_slot         = res_slot;
    out->buf23_min_bytes  = buf23_min_bytes;
    return 1;
}

static inline int garnet_mps_align_buf_offset(uint64_t off, uint64_t buf_len, uint64_t req_elems,
                                              uint32_t align, uint64_t *desc_off, uint32_t *base_el) {
    if ((off & 3ull) != 0ull || align < 4u || (align & (align - 1u)) != 0u) return 0;
    if (req_elems == 0ull || req_elems > (uint64_t)UINT32_MAX) return 0;
    const uint64_t req_bytes = req_elems * 4ull;
    if (off > buf_len || req_bytes > buf_len - off) return 0;
    const uint64_t a = (uint64_t)align;
    const uint64_t aligned = off & ~(a - 1ull);
    const uint64_t delta = off - aligned;
    if ((delta & 3ull) != 0ull) return 0;
    const uint64_t base = delta >> 2u;
    /* All SSBO element indices in mps_conv2d_wmma.comp are 32-bit uint. */
    if (base > (uint64_t)UINT32_MAX - req_elems) return 0;
    *desc_off = aligned;
    *base_el = (uint32_t)base;
    return 1;
}

/*
 * Returns 1 iff (i0, i1, i2) -> i0*s0 + i1*s1 + i2*s2 is strictly injective over
 * [0, d0) x [0, d1) x [0, d2). Rejects broadcast (zero stride on dim > 1) and
 * overlapping output strides that would cause inter-workgroup write races.
 */
static inline int garnet_mps_strides_injective(uint32_t d0, uint32_t s0,
                                               uint32_t d1, uint32_t s1,
                                               uint32_t d2, uint32_t s2) {
    uint32_t dims[3], strides[3];
    uint32_t n = 0u;
    const uint32_t in_d[3] = { d0, d1, d2 };
    const uint32_t in_s[3] = { s0, s1, s2 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (in_d[i] <= 1u) continue;
        if (in_s[i] == 0u) return 0;
        dims[n] = in_d[i];
        strides[n] = in_s[i];
        n++;
    }
    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t j = i + 1u; j < n; ++j) {
            if (strides[j] < strides[i]) {
                uint32_t td = dims[i]; dims[i] = dims[j]; dims[j] = td;
                uint32_t ts = strides[i]; strides[i] = strides[j]; strides[j] = ts;
            }
        }
    }
    uint64_t max_prev = 0ull;
    for (uint32_t i = 0u; i < n; ++i) {
        if ((uint64_t)strides[i] <= max_prev) return 0;
        max_prev += (uint64_t)(dims[i] - 1u) * (uint64_t)strides[i];
    }
    return 1;
}

/*
 * Validates runtime parameter structs (`buf26`, `buf23`), tensor strides, buffer
 * bounds, non-aliasing, and batch == 1 invariants. Packs 128-byte push constants
 * and WMMA dispatch grid. Returns 1 iff safe to dispatch WMMA; 0 -> fail closed.
 */
static inline int garnet_mps_wmma_prepare_dispatch(
    const garnet_mps_wmma_kernel_info_t *kinfo,
    garnet_mps_wmma_mode_t mode,
    const garnet_mps_wmma_dispatch_in_t *in,
    garnet_mps_wmma_dispatch_out_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!kinfo || !kinfo->eligible || mode == GARNET_MPS_WMMA_OFF || !in || !out) return 0;
    if (!in->buf26 || in->buf26_len < 176u) return 0;
    if (kinfo->has_buf23 && (!in->buf23 || in->buf23_len < kinfo->buf23_min_bytes)) return 0;
    if (in->orig_grid_y == 0u || in->orig_grid_z == 0u) return 0;

    /* Reject aliasing of output with input, weights, or bias. */
    if (!in->src_id || !in->wt_id || !in->out_id) return 0;
    if (in->out_id == in->src_id || in->out_id == in->wt_id) return 0;
    if (kinfo->bias_slot >= 0 && (!in->bias_id || in->out_id == in->bias_id)) return 0;
    if (kinfo->res_slot >= 0 && !in->res_id) return 0;

    const uint32_t ic           = garnet_mps_read_u32_le(in->buf26, 0u);
    const uint32_t oc           = garnet_mps_read_u32_le(in->buf26, 4u);
    const uint32_t src_stride_x = garnet_mps_read_u32_le(in->buf26, 8u);
    const uint32_t dst_stride_x = garnet_mps_read_u32_le(in->buf26, 12u);
    const uint32_t wt_stride_ic = garnet_mps_read_u32_le(in->buf26, 16u);
    const uint32_t out_w        = garnet_mps_read_u32_le(in->buf26, 32u);
    const uint32_t out_h        = garnet_mps_read_u32_le(in->buf26, 36u);

    if (ic == 0u || ic > 16384u || oc == 0u || oc > 16384u) return 0;
    if (out_w == 0u || out_w > 16384u || out_h == 0u || out_h > 16384u) return 0;
    if (src_stride_x < ic || wt_stride_ic < oc) return 0;

    /* Cross-check OC against original Metal dispatch grid.height and tileN. */
    if (kinfo->tile_n_shift >= 2u && kinfo->tile_n_shift <= 7u) {
        const uint32_t tile_n = 1u << kinfo->tile_n_shift;
        if (((oc + tile_n - 1u) / tile_n) != in->orig_grid_y) return 0;
    }

    /* Enforce batch size N == 1 via buf26 fastdiv_tiles (+144 / +160).
     * For 2D-tiled dispatches, fail closed whenever tiles_1 != 1 or orig_grid_z > tiles_0
     * because the embedded Conv2D shader dispatches grid_z = 1 and cannot step batch strides. */
    const uint32_t tiles_0 = garnet_mps_read_u32_le(in->buf26, 144u);
    if (tiles_0 == 0u) return 0;
    if (kinfo->uses_2d_tiles) {
        const uint32_t tiles_1 = garnet_mps_read_u32_le(in->buf26, 160u);
        if (tiles_1 != 1u || in->orig_grid_z > tiles_0)
            return 0;
    } else {
        if (in->orig_grid_z > tiles_0) return 0;
    }

    const uint64_t m_total64 = (uint64_t)out_w * (uint64_t)out_h;
    if (m_total64 == 0ull || m_total64 > 16777216ull) return 0;
    const uint32_t m_total = (uint32_t)m_total64;

    uint32_t in_w = out_w, in_h = out_h, kw = 1u, kh = 1u, wt_stride_k = 0u;
    uint32_t stride_x = 1u, stride_y = 1u;
    int32_t  pad_off_x = 0, pad_off_y = 0;

    if (kinfo->conv_kind == GARNET_MPS_CONV_1X1) {
        if (kinfo->reads_fastdiv_hw && garnet_mps_read_u32_le(in->buf26, 96u) != m_total) return 0;
        if (kinfo->reads_in_dims) {
            if (garnet_mps_read_u32_le(in->buf26, 24u) != out_w ||
                garnet_mps_read_u32_le(in->buf26, 28u) != out_h)
                return 0;
        }
    } else {
        in_w        = garnet_mps_read_u32_le(in->buf26, 24u);
        in_h        = garnet_mps_read_u32_le(in->buf26, 28u);
        kw          = garnet_mps_read_u32_le(in->buf26, 40u);
        kh          = garnet_mps_read_u32_le(in->buf26, 44u);
        wt_stride_k = garnet_mps_read_u32_le(in->buf26, 48u);
        pad_off_x   = garnet_mps_read_i32_le(in->buf26, 64u);
        pad_off_y   = garnet_mps_read_i32_le(in->buf26, 68u);
        if (in_w == 0u || in_w > 16384u || in_h == 0u || in_h > 16384u) return 0;
        if (kw == 0u || kw > 15u || kh == 0u || kh > 15u) return 0;
        if (pad_off_x < -64 || pad_off_x > 64 || pad_off_y < -64 || pad_off_y > 64) return 0;
        if (kinfo->conv_kind == GARNET_MPS_CONV_KXK_STRIDED) {
            stride_x = garnet_mps_read_u32_le(in->buf26, 52u);
            stride_y = stride_x;
            if (stride_x == 0u || stride_x > 8u) return 0;
        }
        if ((uint64_t)kw * (uint64_t)kh > 1ull &&
            (uint64_t)wt_stride_k < (uint64_t)ic * (uint64_t)wt_stride_ic)
            return 0;
    }

    const uint64_t k_total64 = (uint64_t)kh * (uint64_t)kw * (uint64_t)ic;
    if (k_total64 == 0ull || k_total64 > 65536ull) return 0;
    const uint32_t k_total = (uint32_t)k_total64;

    /* Production profitability floor: skip tiny layers where 64x64 WMMA tiles waste lanes. */
    if (!in->allow_small && (m_total < 16u || oc < 16u || k_total < 16u)) return 0;

    /* Decode output / bias / residual strides from buf23 (or buf26[+12] if unstitched). */
    uint32_t bias_stride_c = 0u;
    uint32_t out_stride_c = 1u, out_stride_x = 0u, out_stride_y = 0u;
    uint32_t res_stride_c = 0u, res_stride_x = 0u, res_stride_y = 0u;

    if (!kinfo->has_buf23) {
        if (dst_stride_x < oc) return 0;
        out_stride_c = 1u;
        out_stride_x = dst_stride_x;
        const uint64_t sy64 = (uint64_t)out_w * (uint64_t)dst_stride_x;
        if (sy64 > UINT32_MAX) return 0;
        out_stride_y = (uint32_t)sy64;
    } else if (kinfo->epilogue == GARNET_MPS_EPI_BIAS_RESIDUAL) {
        bias_stride_c = garnet_mps_read_u32_le(in->buf23, 192u);
        res_stride_c  = garnet_mps_read_u32_le(in->buf23, 272u);
        res_stride_x  = garnet_mps_read_u32_le(in->buf23, 276u);
        res_stride_y  = garnet_mps_read_u32_le(in->buf23, 280u);
        out_stride_c  = garnet_mps_read_u32_le(in->buf23, 352u);
        out_stride_x  = garnet_mps_read_u32_le(in->buf23, 356u);
        out_stride_y  = garnet_mps_read_u32_le(in->buf23, 360u);
    } else if (kinfo->epilogue == GARNET_MPS_EPI_BIAS_RELU_RES) {
        res_stride_c  = garnet_mps_read_u32_le(in->buf23, 32u);
        res_stride_x  = garnet_mps_read_u32_le(in->buf23, 36u);
        res_stride_y  = garnet_mps_read_u32_le(in->buf23, 40u);
        bias_stride_c = garnet_mps_read_u32_le(in->buf23, 192u);
        out_stride_c  = garnet_mps_read_u32_le(in->buf23, 272u);
        out_stride_x  = garnet_mps_read_u32_le(in->buf23, 276u);
        out_stride_y  = garnet_mps_read_u32_le(in->buf23, 280u);
    } else {
        bias_stride_c = garnet_mps_read_u32_le(in->buf23, 192u);
        out_stride_c  = garnet_mps_read_u32_le(in->buf23, 272u);
        out_stride_x  = garnet_mps_read_u32_le(in->buf23, 276u);
        out_stride_y  = garnet_mps_read_u32_le(in->buf23, 280u);
    }

    /* Output layout must be strictly injective (no zero/broadcast or overlapping strides). */
    if (!garnet_mps_strides_injective(oc, out_stride_c, out_w, out_stride_x, out_h, out_stride_y))
        return 0;

    /* If residual shares the output buffer, allow ONLY exact 1:1 in-place element mapping. */
    if (kinfo->res_slot >= 0 && in->out_id == in->res_id) {
        if (in->out_off != in->res_off ||
            out_stride_c != res_stride_c ||
            out_stride_x != res_stride_x ||
            out_stride_y != res_stride_y)
            return 0;
    }

    /* Validate all buffer byte bounds and align descriptor offsets. */
    const uint32_t align = in->min_ssbo_align ? in->min_ssbo_align : 16u;
    const uint64_t src_elems = ((uint64_t)in_h * (uint64_t)in_w - 1ull) * (uint64_t)src_stride_x + (uint64_t)ic;
    const uint64_t wt_elems  = ((uint64_t)kh * (uint64_t)kw - 1ull) * (uint64_t)wt_stride_k +
                               (uint64_t)(ic - 1u) * (uint64_t)wt_stride_ic + (uint64_t)oc;
    const uint64_t out_elems = (uint64_t)(oc - 1u) * (uint64_t)out_stride_c +
                               (uint64_t)(out_w - 1u) * (uint64_t)out_stride_x +
                               (uint64_t)(out_h - 1u) * (uint64_t)out_stride_y + 1ull;

    if (!garnet_mps_align_buf_offset(in->src_off, in->src_len, src_elems, align,
                                     &out->src_desc_off, &out->pc.src_base_el)) return 0;
    if (!garnet_mps_align_buf_offset(in->wt_off, in->wt_len, wt_elems, align,
                                     &out->wt_desc_off, &out->pc.wt_base_el)) return 0;
    if (!garnet_mps_align_buf_offset(in->out_off, in->out_len, out_elems, align,
                                     &out->out_desc_off, &out->pc.out_base_el)) return 0;

    if (kinfo->bias_slot >= 0) {
        const uint64_t bias_elems = (uint64_t)(oc - 1u) * (uint64_t)bias_stride_c + 1ull;
        if (!garnet_mps_align_buf_offset(in->bias_off, in->bias_len, bias_elems, align,
                                         &out->bias_desc_off, &out->pc.bias_base_el)) return 0;
    }
    if (kinfo->res_slot >= 0) {
        const uint64_t res_elems = (uint64_t)(oc - 1u) * (uint64_t)res_stride_c +
                                   (uint64_t)(out_w - 1u) * (uint64_t)res_stride_x +
                                   (uint64_t)(out_h - 1u) * (uint64_t)res_stride_y + 1ull;
        if (!garnet_mps_align_buf_offset(in->res_off, in->res_len, res_elems, align,
                                         &out->res_desc_off, &out->pc.res_base_el)) return 0;
    }

    /* Select specialized shader path. */
    uint32_t conv_path = GARNET_MPS_CONV_PATH_KXK_GEN;
    if (kinfo->conv_kind == GARNET_MPS_CONV_1X1) {
        conv_path = GARNET_MPS_CONV_PATH_1X1;
    } else if ((ic & 15u) == 0u) {
        conv_path = GARNET_MPS_CONV_PATH_KXK_IC16;
    }

    const uint32_t split_bf16 = (mode == GARNET_MPS_WMMA_FP32_SPLIT) ? 1u : 0u;

    out->pc.ic            = ic;
    out->pc.oc            = oc;
    out->pc.src_stride_x  = src_stride_x;
    out->pc.wt_stride_ic  = wt_stride_ic;
    out->pc.in_w          = in_w;
    out->pc.in_h          = in_h;
    out->pc.out_w         = out_w;
    out->pc.out_h         = out_h;
    out->pc.kw            = kw;
    out->pc.kh            = kh;
    out->pc.wt_stride_k   = wt_stride_k;
    out->pc.stride_x      = stride_x;
    out->pc.stride_y      = stride_y;
    out->pc.pad_off_x     = pad_off_x;
    out->pc.pad_off_y     = pad_off_y;
    out->pc.flags         = (kinfo->conv_kind == GARNET_MPS_CONV_1X1 ? 1u : 0u) |
                            (split_bf16 << 1u) | ((uint32_t)kinfo->epilogue << 4u);
    out->pc.bias_stride_c = bias_stride_c;
    out->pc.out_stride_c  = out_stride_c;
    out->pc.out_stride_x  = out_stride_x;
    out->pc.out_stride_y  = out_stride_y;
    out->pc.res_stride_c  = res_stride_c;
    out->pc.res_stride_x  = res_stride_x;
    out->pc.res_stride_y  = res_stride_y;
    out->pc.k_total       = k_total;
    out->pc.m_total       = m_total;

    out->grid_x          = (m_total + 63u) / 64u;
    out->grid_y          = (oc + 63u) / 64u;
    out->grid_z          = 1u;
    out->spec_split_bf16 = split_bf16;
    out->spec_conv_path  = conv_path;
    out->spec_epilogue   = kinfo->epilogue;
    return 1;
}

/* Host BF16 round-to-nearest-even helpers for exact WMMA numerical simulation. */
static inline uint16_t garnet_mps_f32_to_bf16_rne(float v) {
    uint32_t b = 0u;
    memcpy(&b, &v, sizeof(b));
    if ((b & 0x7fffffffu) >= 0x7f800000u) return (uint16_t)(b >> 16u);
    const uint32_t lsb = (b >> 16u) & 1u;
    b += 0x7fffu + lsb;
    return (uint16_t)(b >> 16u);
}

static inline float garnet_mps_bf16_to_f32(uint16_t h) {
    const uint32_t b = ((uint32_t)h) << 16u;
    float v = 0.0f;
    memcpy(&v, &b, sizeof(v));
    return v;
}

static inline void garnet_mps_f32_split_bf16(float v, float *hi_out, float *lo_out) {
    const float hi = garnet_mps_bf16_to_f32(garnet_mps_f32_to_bf16_rne(v));
    const float lo = garnet_mps_bf16_to_f32(garnet_mps_f32_to_bf16_rne(v - hi));
    *hi_out = hi;
    *lo_out = lo;
}

/*
 * Exact host simulation of `mps_conv2d_wmma.comp` (3-term BF16-split or 1-pass BF16
 * with FP32 accumulation + fused epilogue) for offline verification against IEEE FP32.
 */
static inline void garnet_mps_wmma_eval_host(
    const garnet_mps_wmma_push_t *pc,
    const float *src,
    const float *wt,
    const float *bias,
    const float *res,
    float *dst,
    int split_bf16,
    garnet_mps_epilogue_t epilogue) {
    for (uint32_t oy = 0u; oy < pc->out_h; ++oy) {
        for (uint32_t ox = 0u; ox < pc->out_w; ++ox) {
            for (uint32_t n = 0u; n < pc->oc; ++n) {
                float acc = 0.0f;
                for (uint32_t ky = 0u; ky < pc->kh; ++ky) {
                    const int32_t iy = (int32_t)(oy * pc->stride_y) + pc->pad_off_y + (int32_t)ky;
                    if (iy < 0 || iy >= (int32_t)pc->in_h) continue;
                    for (uint32_t kx = 0u; kx < pc->kw; ++kx) {
                        const int32_t ix = (int32_t)(ox * pc->stride_x) + pc->pad_off_x + (int32_t)kx;
                        if (ix < 0 || ix >= (int32_t)pc->in_w) continue;
                        const uint32_t src_pix = pc->src_base_el +
                            ((uint32_t)iy * pc->in_w + (uint32_t)ix) * pc->src_stride_x;
                        const uint32_t wt_tap = pc->wt_base_el + (ky * pc->kw + kx) * pc->wt_stride_k;
                        for (uint32_t c0 = 0u; c0 < pc->ic; c0 += 16u) {
                            float s_hh = 0.0f, s_hl = 0.0f, s_lh = 0.0f;
                            const uint32_t c_end = (c0 + 16u < pc->ic) ? (c0 + 16u) : pc->ic;
                            for (uint32_t c = c0; c < c_end; ++c) {
                                float ah, al, bh, bl;
                                garnet_mps_f32_split_bf16(src[src_pix + c], &ah, &al);
                                garnet_mps_f32_split_bf16(wt[wt_tap + c * pc->wt_stride_ic + n], &bh, &bl);
                                s_hh += ah * bh;
                                if (split_bf16) {
                                    s_hl += ah * bl;
                                    s_lh += al * bh;
                                }
                            }
                            acc += s_hh;
                            if (split_bf16) acc = (acc + s_hl) + s_lh;
                        }
                    }
                }
                float val = acc;
                if (epilogue == GARNET_MPS_EPI_BIAS) {
                    val = bias[pc->bias_base_el + n * pc->bias_stride_c] + val;
                } else if (epilogue == GARNET_MPS_EPI_BIAS_RELU) {
                    const float t = bias[pc->bias_base_el + n * pc->bias_stride_c] + val;
                    val = t > 0.0f ? t : 0.0f;
                } else if (epilogue == GARNET_MPS_EPI_BIAS_RELU6) {
                    float t = bias[pc->bias_base_el + n * pc->bias_stride_c] + val;
                    if (t < 0.0f) t = 0.0f;
                    if (t > 6.0f) t = 6.0f;
                    val = t;
                } else if (epilogue == GARNET_MPS_EPI_BIAS_RESIDUAL) {
                    const float b = bias[pc->bias_base_el + n * pc->bias_stride_c];
                    const float r = res[pc->res_base_el + n * pc->res_stride_c +
                                        ox * pc->res_stride_x + oy * pc->res_stride_y];
                    val = (b + val) + r;
                } else if (epilogue == GARNET_MPS_EPI_BIAS_RELU_RES) {
                    const float b = bias[pc->bias_base_el + n * pc->bias_stride_c];
                    const float r = res[pc->res_base_el + n * pc->res_stride_c +
                                        ox * pc->res_stride_x + oy * pc->res_stride_y];
                    const float t = b + val;
                    val = r + (t > 0.0f ? t : 0.0f);
                } else if (epilogue == GARNET_MPS_EPI_BIAS_TANH_SIGMOID) {
                    const float b = bias[pc->bias_base_el + n * pc->bias_stride_c];
                    float y = (b + val) * 0.5f;
                    if (y > 10.0f) y = 10.0f;
                    val = tanhf(y) * 0.5f + 0.5f;
                }
                const uint32_t dst_idx = pc->out_base_el + n * pc->out_stride_c +
                                         ox * pc->out_stride_x + oy * pc->out_stride_y;
                dst[dst_idx] = val;
            }
        }
    }
}

/* ============================================================================
 * Extended GFX12 WMMA Recognition, Validation & Reference Simulation:
 *   1. FP16 / BF16 / FP8 (E4M3FN, E5M2) MPSGraph / MPSMatrixMultiplication GEMM
 *   2. NCHW Conv2D (FP32 BF16-split, FP16, BF16)
 * ============================================================================ */

#define GARNET_MPS_WMMA_NCHW_KERNEL_NAME "AMDConvolution::ndArrayConvolution2DAMD_NCHW"

typedef enum {
    GARNET_MPS_GEMM_INVALID  = 0u,
    GARNET_MPS_GEMM_FP16     = 1u,
    GARNET_MPS_GEMM_F1632    = 2u,
    GARNET_MPS_GEMM_BF16     = 3u,
    GARNET_MPS_GEMM_FP8_E4M3 = 4u,
    GARNET_MPS_GEMM_FP8_E5M2 = 5u,
} garnet_mps_gemm_dtype_t;

typedef struct {
    uint8_t eligible;
    uint8_t dtype;       /* garnet_mps_gemm_dtype_t */
    uint8_t trans_a;
    uint8_t trans_b;
    uint8_t aligned;
    uint8_t is_ndarray;  /* 1 for MPSNDArrayMatrixMultiplication */
    uint8_t out_is_f32;  /* 1 for F1632 / FP8 / FP32 output */
    uint8_t _pad;
    int8_t  a_slot;      /* 0 */
    int8_t  b_slot;      /* 1 */
    int8_t  c_slot;      /* 2 */
    int8_t  d_slot;      /* 3 */
    int8_t  params_slot; /* 4 */
    uint8_t _pad2[3];
} garnet_mps_gemm_kernel_info_t;

typedef struct {
    uint32_t m;
    uint32_t n;
    uint32_t k;
    uint32_t lda_bytes;
    uint32_t ldb_bytes;
    uint32_t ldc_bytes;
    uint32_t ldd_bytes;
    float    alpha;
    float    beta;
    uint32_t batch;
    uint64_t batch_stride_a;
    uint64_t batch_stride_b;
    uint64_t batch_stride_c;
    uint64_t batch_stride_d;
    uint64_t a_off, a_len;
    uint64_t b_off, b_len;
    uint64_t c_off, c_len;
    uint64_t d_off, d_len;
    uintptr_t a_id, b_id, c_id, d_id;
    uint32_t min_ssbo_align;
    uint8_t  d_read_only;
    uint8_t  allow_small;
} garnet_mps_gemm_dispatch_in_t;

typedef struct {
    uint32_t m, n, k, batch;
    uint32_t lda_el, ldb_el, ldc_el, ldd_el;
    uint32_t grid_x, grid_y, grid_z;
    uint32_t spec_dtype;
    uint32_t spec_trans_flags;
    float    alpha;
    float    beta;
    uint64_t a_desc_off, b_desc_off, c_desc_off, d_desc_off;
    uint32_t a_base_el, b_base_el, c_base_el, d_base_el;
} garnet_mps_gemm_dispatch_out_t;

static inline int garnet_mps_gemm_device_caps_ok(
    const rdna4dc_matrix_caps *mcaps,
    garnet_mps_gemm_dtype_t dtype,
    int subgroup_size_control,
    int compute_full_subgroups,
    uint32_t min_subgroup_size,
    uint32_t max_subgroup_size,
    int shader_float16,
    int shader_bfloat16,
    int shader_float8,
    uint32_t max_workgroup_invocations) {
    if (!mcaps || mcaps->count == 0u) return 0;
    if (!subgroup_size_control || !compute_full_subgroups) return 0;
    if (min_subgroup_size == 0u || min_subgroup_size > 32u || max_subgroup_size < 32u) return 0;
    if (max_workgroup_invocations < 128u) return 0;

    switch (dtype) {
    case GARNET_MPS_GEMM_FP16:
        if (!shader_float16) return 0;
        return rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_F16, RDNA4DC_MATRIX_F16) ||
               rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_F16, RDNA4DC_MATRIX_F32);
    case GARNET_MPS_GEMM_F1632:
        if (!shader_float16) return 0;
        return rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_F16, RDNA4DC_MATRIX_F32);
    case GARNET_MPS_GEMM_BF16:
        if (!shader_bfloat16) return 0;
        return rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_F32);
    case GARNET_MPS_GEMM_FP8_E4M3:
        if (!shader_float8) return 0;
        return rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_E4M3, RDNA4DC_MATRIX_F32);
    case GARNET_MPS_GEMM_FP8_E5M2:
        if (!shader_float8) return 0;
        return rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_E5M2, RDNA4DC_MATRIX_F32);
    default:
        return 0;
    }
}

static inline int garnet_mps_gemm_parse_trans(const char *fn_name,
                                              uint8_t *trans_a,
                                              uint8_t *trans_b,
                                              uint8_t *aligned) {
    if (!fn_name || !trans_a || !trans_b || !aligned) return 0;
    *trans_a = 0u;
    *trans_b = 0u;
    *aligned = (strstr(fn_name, "Unaligned") == NULL) ? 1u : 0u;
    if (strstr(fn_name, "NN") != NULL) { *trans_a = 0u; *trans_b = 0u; return 1; }
    if (strstr(fn_name, "NT") != NULL) { *trans_a = 0u; *trans_b = 1u; return 1; }
    if (strstr(fn_name, "TN") != NULL) { *trans_a = 1u; *trans_b = 0u; return 1; }
    if (strstr(fn_name, "TT") != NULL) { *trans_a = 1u; *trans_b = 1u; return 1; }
    return 0;
}

static inline int garnet_mps_gemm_match_spv(
    const char *fn_name,
    const rdna4x_v4_bind_plan_t *plan,
    const uint32_t *words,
    size_t word_count,
    garnet_mps_gemm_kernel_info_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!fn_name || !plan || !out) return 0;

    uint8_t is_ndarray = (strstr(fn_name, "NDArrayMatrixMultiply") != NULL ||
                          strstr(fn_name, "ndArrayMatrixMultiply") != NULL ||
                          strstr(fn_name, "MPSNDArrayMatrixMultiplication") != NULL) ? 1u : 0u;
    uint8_t is_mps_mm = (strstr(fn_name, "MatrixMultiply") != NULL ||
                         strstr(fn_name, "MPSMatrixMultiplication") != NULL ||
                         is_ndarray) ? 1u : 0u;
    if (!is_mps_mm) return 0;

    garnet_mps_gemm_dtype_t dtype = GARNET_MPS_GEMM_INVALID;
    uint8_t out_is_f32 = 0u;
    if (strstr(fn_name, "fp8e4m3") != NULL || strstr(fn_name, "f8e4m3") != NULL ||
        strstr(fn_name, "E4M3") != NULL) {
        dtype = GARNET_MPS_GEMM_FP8_E4M3;
        out_is_f32 = 1u;
    } else if (strstr(fn_name, "fp8e5m2") != NULL || strstr(fn_name, "f8e5m2") != NULL ||
               strstr(fn_name, "E5M2") != NULL) {
        dtype = GARNET_MPS_GEMM_FP8_E5M2;
        out_is_f32 = 1u;
    } else if (strstr(fn_name, "f1632") != NULL) {
        dtype = GARNET_MPS_GEMM_F1632;
        out_is_f32 = 1u;
    } else if (strstr(fn_name, "bf16") != NULL || strstr(fn_name, "BF16") != NULL) {
        dtype = GARNET_MPS_GEMM_BF16;
        out_is_f32 = (strstr(fn_name, "bf1632") != NULL) ? 1u : 0u;
    } else if (strstr(fn_name, "f16") != NULL || strstr(fn_name, "fp16") != NULL ||
               strstr(fn_name, "FP16") != NULL) {
        dtype = GARNET_MPS_GEMM_FP16;
        out_is_f32 = 0u;
    } else {
        return 0;
    }

    uint8_t ta = 0u, tb = 0u, al = 1u;
    if (!garnet_mps_gemm_parse_trans(fn_name, &ta, &tb, &al)) return 0;

    /* Verify ABI v4 bind plan invariants: wave32, no bindless/arena, 5 storage buffers 0..4. */
    if (plan->uses_bindless_heap || plan->private_arena_slot_bytes ||
        plan->needs_zero_address || plan->uses_multi_level_rt || plan->nset0 < 5u)
        return 0;
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp || sp->required_subgroup_size != 32u || sp->argument_table_size != 0u) return 0;

    uint32_t slot_mask = 0u;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        if (b->vk_type != 7u || b->source_kind != RDNA4X_V4_SET0_SRC_BUFFER ||
            b->slot_stage != RDNA4X_V4_STAGE_KERNEL || b->count != 1u || b->slot_index >= 31u)
            return 0;
        slot_mask |= (1u << b->slot_index);
    }
    const uint32_t req_mask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4);
    if ((slot_mask & req_mask) != req_mask) return 0;

    /* Optional SPIR-V structural safety scan (forbid atomics, calls, images). */
    if (words && word_count >= 5u) {
        if (words[0] != GMPS_SPV_MAGIC) return 0;
        for (size_t pos = 5u; pos < word_count;) {
            const uint32_t wc = words[pos] >> 16u;
            const uint16_t op = (uint16_t)(words[pos] & 0xffffu);
            if (wc == 0u || pos + wc > word_count) return 0;
            if (op == GMPS_SPV_OP_FUNC_CALL || op == GMPS_SPV_OP_TYPE_IMAGE ||
                op == GMPS_SPV_OP_TYPE_SAMP_IMG ||
                (op >= GMPS_SPV_OP_ATOMIC_MIN && op <= GMPS_SPV_OP_ATOMIC_MAX)) {
                return 0;
            }
            pos += wc;
        }
    }

    out->eligible = 1u;
    out->dtype = (uint8_t)dtype;
    out->trans_a = ta;
    out->trans_b = tb;
    out->aligned = al;
    out->is_ndarray = is_ndarray;
    out->out_is_f32 = out_is_f32;
    out->a_slot = 0;
    out->b_slot = 1;
    out->c_slot = 2;
    out->d_slot = 3;
    out->params_slot = 4;
    return 1;
}

static inline int garnet_mps_align_elem_offset(
    uint64_t byte_off,
    uint64_t buf_len,
    uint64_t elems_needed,
    uint32_t elem_bytes,
    uint32_t min_align,
    uint64_t *desc_off_out,
    uint32_t *base_el_out) {
    if (elem_bytes == 0u || elems_needed == 0ull || elems_needed > UINT64_MAX / (uint64_t)elem_bytes)
        return 0;
    const uint64_t bytes_needed = elems_needed * (uint64_t)elem_bytes;
    if ((byte_off % (uint64_t)elem_bytes) != 0ull) return 0;
    if (byte_off > buf_len || bytes_needed > buf_len - byte_off) return 0;
    uint32_t align = min_align ? min_align : 16u;
    if (align < elem_bytes) align = elem_bytes;
    if ((align & (align - 1u)) != 0u) return 0;
    const uint64_t desc_off = byte_off & ~((uint64_t)align - 1ull);
    const uint64_t delta = byte_off - desc_off;
    if ((delta % (uint64_t)elem_bytes) != 0ull) return 0;
    const uint64_t base_el = delta / (uint64_t)elem_bytes;
    if (base_el > UINT32_MAX) return 0;
    *desc_off_out = desc_off;
    *base_el_out = (uint32_t)base_el;
    return 1;
}

static inline int garnet_mps_gemm_prepare_dispatch(
    const garnet_mps_gemm_kernel_info_t *kinfo,
    const garnet_mps_gemm_dispatch_in_t *in,
    garnet_mps_gemm_dispatch_out_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!kinfo || !kinfo->eligible || !in || !out) return 0;
    if (in->d_read_only) return 0;
    if (!in->a_id || !in->b_id || !in->d_id) return 0;
    if (in->d_id == in->a_id || in->d_id == in->b_id) return 0;

    if (in->m == 0u || in->n == 0u || in->k == 0u ||
        in->m > 65536u || in->n > 65536u || in->k > 65536u)
        return 0;
    if (!in->allow_small && (in->m < 16u || in->n < 16u || in->k < 16u)) return 0;

    const uint32_t elem_in =
        (kinfo->dtype == GARNET_MPS_GEMM_FP8_E4M3 || kinfo->dtype == GARNET_MPS_GEMM_FP8_E5M2) ? 1u : 2u;
    const uint32_t elem_out = kinfo->out_is_f32 ? 4u : 2u;
    const uint32_t a_rows = kinfo->trans_a ? in->k : in->m;
    const uint32_t a_cols = kinfo->trans_a ? in->m : in->k;
    const uint32_t b_rows = kinfo->trans_b ? in->n : in->k;
    const uint32_t b_cols = kinfo->trans_b ? in->k : in->n;

    if (in->lda_bytes < (uint64_t)a_cols * elem_in || (in->lda_bytes % elem_in) != 0u) return 0;
    if (in->ldb_bytes < (uint64_t)b_cols * elem_in || (in->ldb_bytes % elem_in) != 0u) return 0;
    if (in->ldd_bytes < (uint64_t)in->n * elem_out || (in->ldd_bytes % elem_out) != 0u) return 0;

    const int use_c = (in->beta != 0.0f && in->c_id != 0u) ? 1 : 0;
    if (use_c) {
        if (in->ldc_bytes < (uint64_t)in->n * elem_out || (in->ldc_bytes % elem_out) != 0u) return 0;
    }

    const uint32_t batch = in->batch ? in->batch : 1u;
    if (batch > 1u && (in->batch_stride_a == 0ull || in->batch_stride_b == 0ull || in->batch_stride_d == 0ull))
        return 0;
    if (batch > 1u && use_c && in->batch_stride_c == 0ull) return 0;

    const uint32_t lda_el = in->lda_bytes / elem_in;
    const uint32_t ldb_el = in->ldb_bytes / elem_in;
    const uint32_t ldc_el = use_c ? (in->ldc_bytes / elem_out) : 0u;
    const uint32_t ldd_el = in->ldd_bytes / elem_out;

    const uint64_t a_single = (uint64_t)(a_rows - 1u) * lda_el + a_cols;
    const uint64_t b_single = (uint64_t)(b_rows - 1u) * ldb_el + b_cols;
    const uint64_t d_single = (uint64_t)(in->m - 1u) * ldd_el + in->n;
    const uint64_t a_elems = a_single + (uint64_t)(batch - 1u) * (in->batch_stride_a / elem_in);
    const uint64_t b_elems = b_single + (uint64_t)(batch - 1u) * (in->batch_stride_b / elem_in);
    const uint64_t d_elems = d_single + (uint64_t)(batch - 1u) * (in->batch_stride_d / elem_out);
    if (batch > 1u && ((in->batch_stride_a % elem_in) != 0ull ||
                       (in->batch_stride_b % elem_in) != 0ull ||
                       (in->batch_stride_d % elem_out) != 0ull))
        return 0;

    const uint32_t align = in->min_ssbo_align ? in->min_ssbo_align : 16u;
    if (!garnet_mps_align_elem_offset(in->a_off, in->a_len, a_elems, elem_in, align,
                                      &out->a_desc_off, &out->a_base_el)) return 0;
    if (!garnet_mps_align_elem_offset(in->b_off, in->b_len, b_elems, elem_in, align,
                                      &out->b_desc_off, &out->b_base_el)) return 0;
    if (!garnet_mps_align_elem_offset(in->d_off, in->d_len, d_elems, elem_out, align,
                                      &out->d_desc_off, &out->d_base_el)) return 0;
    if (use_c) {
        if (batch > 1u && (in->batch_stride_c % elem_out) != 0ull) return 0;
        const uint64_t c_single = (uint64_t)(in->m - 1u) * ldc_el + in->n;
        const uint64_t c_elems = c_single + (uint64_t)(batch - 1u) * (in->batch_stride_c / elem_out);
        if (!garnet_mps_align_elem_offset(in->c_off, in->c_len, c_elems, elem_out, align,
                                          &out->c_desc_off, &out->c_base_el)) return 0;
    }

    out->m = in->m;
    out->n = in->n;
    out->k = in->k;
    out->batch = batch;
    out->lda_el = lda_el;
    out->ldb_el = ldb_el;
    out->ldc_el = ldc_el;
    out->ldd_el = ldd_el;
    out->grid_x = (in->n + 63u) / 64u;
    out->grid_y = (in->m + 63u) / 64u;
    out->grid_z = batch;
    out->spec_dtype = kinfo->dtype;
    out->spec_trans_flags = (kinfo->trans_a ? 1u : 0u) | (kinfo->trans_b ? 2u : 0u);
    out->alpha = in->alpha;
    out->beta = in->beta;
    return 1;
}

/* Host IEEE-754 FP16 & OCP FP8 (E4M3FN / E5M2) round-to-nearest-even helpers for WMMA simulation. */
static inline uint16_t garnet_mps_f32_to_f16_rne(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    const uint16_t sign = (uint16_t)((u >> 16u) & 0x8000u);
    const int32_t exp = (int32_t)((u >> 23u) & 0xffu) - 127;
    const uint32_t frac = u & 0x7fffffu;
    if (exp == 128) return (uint16_t)(sign | 0x7c00u | (frac ? 0x0200u : 0u));
    if (exp > 15) return (uint16_t)(sign | 0x7c00u);
    if (exp < -24) return sign;
    if (exp < -14) {
        const uint32_t shift = (uint32_t)(-14 - exp);
        const uint32_t mant = (0x800000u | frac) >> (shift + 13u);
        return (uint16_t)(sign | (uint16_t)mant);
    }
    const uint32_t r = frac + 0xfffu + ((frac >> 13u) & 1u);
    int32_t e16 = exp + 15;
    uint32_t m16 = r >> 13u;
    if (m16 >= 0x400u) { m16 = 0u; e16++; }
    if (e16 >= 31) return (uint16_t)(sign | 0x7c00u);
    return (uint16_t)(sign | ((uint16_t)e16 << 10u) | (uint16_t)m16);
}

static inline float garnet_mps_f16_to_f32(uint16_t h) {
    const uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16u;
    const uint32_t exp = (h >> 10u) & 0x1fu;
    const uint32_t frac = h & 0x3ffu;
    uint32_t u = 0u;
    if (exp == 0u) {
        if (frac == 0u) {
            u = sign;
        } else {
            int32_t e = -14;
            uint32_t f = frac;
            while ((f & 0x400u) == 0u) { f <<= 1u; e--; }
            f &= 0x3ffu;
            u = sign | ((uint32_t)(e + 127) << 23u) | (f << 13u);
        }
    } else if (exp == 31u) {
        u = sign | 0x7f800000u | (frac << 13u);
    } else {
        u = sign | ((exp + 112u) << 23u) | (frac << 13u);
    }
    float out = 0.0f;
    memcpy(&out, &u, sizeof(out));
    return out;
}

static inline uint8_t garnet_mps_f32_to_fp8_e4m3_rne(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    const uint8_t sign = (uint8_t)((u >> 24u) & 0x80u);
    if (isnan(v)) return (uint8_t)(sign | 0x7fu);
    float av = fabsf(v);
    if (av > 448.0f) return (uint8_t)(sign | 0x7eu); /* E4M3FN saturates to max finite 448 */
    if (av < ldexpf(1.0f, -10)) return sign;
    int e = 0;
    float m = frexpf(av, &e); /* av = m * 2^e, m in [0.5, 1) */
    int exp_unbiased = e - 1;
    if (exp_unbiased < -6) {
        int q = (int)lrintf(ldexpf(av, 9));
        if (q < 0) q = 0;
        if (q > 7) return (uint8_t)(sign | 0x08u);
        return (uint8_t)(sign | (uint8_t)q);
    }
    int q = (int)lrintf((m * 2.0f - 1.0f) * 8.0f);
    int e4 = exp_unbiased + 7;
    if (q >= 8) { q = 0; e4++; }
    if (e4 > 15 || (e4 == 15 && q >= 7)) return (uint8_t)(sign | 0x7eu);
    return (uint8_t)(sign | ((uint8_t)e4 << 3u) | (uint8_t)q);
}

static inline float garnet_mps_fp8_e4m3_to_f32(uint8_t b) {
    const float sign = (b & 0x80u) ? -1.0f : 1.0f;
    const uint32_t e = (b >> 3u) & 0x0fu;
    const uint32_t m = b & 0x07u;
    if (e == 15u && m == 7u) return NAN;
    if (e == 0u) return sign * ldexpf((float)m, -9);
    return sign * ldexpf(1.0f + (float)m / 8.0f, (int)e - 7);
}

static inline uint8_t garnet_mps_f32_to_fp8_e5m2_rne(float v) {
    uint32_t u = 0u;
    memcpy(&u, &v, sizeof(u));
    const uint8_t sign = (uint8_t)((u >> 24u) & 0x80u);
    if (isnan(v)) return (uint8_t)(sign | 0x7fu);
    float av = fabsf(v);
    if (av > 57344.0f) return (uint8_t)(sign | 0x7bu); /* saturate max finite 57344 */
    if (av < ldexpf(1.0f, -17)) return sign;
    int e = 0;
    float m = frexpf(av, &e);
    int exp_unbiased = e - 1;
    if (exp_unbiased < -14) {
        int q = (int)lrintf(ldexpf(av, 16));
        if (q < 0) q = 0;
        if (q > 3) return (uint8_t)(sign | 0x04u);
        return (uint8_t)(sign | (uint8_t)q);
    }
    int q = (int)lrintf((m * 2.0f - 1.0f) * 4.0f);
    int e5 = exp_unbiased + 15;
    if (q >= 4) { q = 0; e5++; }
    if (e5 >= 31) return (uint8_t)(sign | 0x7bu);
    return (uint8_t)(sign | ((uint8_t)e5 << 2u) | (uint8_t)q);
}

static inline float garnet_mps_fp8_e5m2_to_f32(uint8_t b) {
    const float sign = (b & 0x80u) ? -1.0f : 1.0f;
    const uint32_t e = (b >> 2u) & 0x1fu;
    const uint32_t m = b & 0x03u;
    if (e == 31u) return m ? NAN : (sign * INFINITY);
    if (e == 0u) return sign * ldexpf((float)m, -16);
    return sign * ldexpf(1.0f + (float)m / 4.0f, (int)e - 15);
}

static inline float garnet_mps_quantize_dtype(float v, garnet_mps_gemm_dtype_t dtype) {
    switch (dtype) {
    case GARNET_MPS_GEMM_FP16:
    case GARNET_MPS_GEMM_F1632:
        return garnet_mps_f16_to_f32(garnet_mps_f32_to_f16_rne(v));
    case GARNET_MPS_GEMM_BF16:
        return garnet_mps_bf16_to_f32(garnet_mps_f32_to_bf16_rne(v));
    case GARNET_MPS_GEMM_FP8_E4M3:
        return garnet_mps_fp8_e4m3_to_f32(garnet_mps_f32_to_fp8_e4m3_rne(v));
    case GARNET_MPS_GEMM_FP8_E5M2:
        return garnet_mps_fp8_e5m2_to_f32(garnet_mps_f32_to_fp8_e5m2_rne(v));
    default:
        return v;
    }
}

/* Host WMMA GEMM simulation (FP32 accumulation over quantized FP16/BF16/FP8 inputs). */
static inline void garnet_mps_gemm_eval_host(
    const garnet_mps_gemm_dispatch_out_t *plan,
    const float *a,
    const float *b,
    const float *c,
    float *d) {
    const garnet_mps_gemm_dtype_t dt = (garnet_mps_gemm_dtype_t)plan->spec_dtype;
    const int ta = (plan->spec_trans_flags & 1u) != 0u;
    const int tb = (plan->spec_trans_flags & 2u) != 0u;
    for (uint32_t row = 0u; row < plan->m; ++row) {
        for (uint32_t col = 0u; col < plan->n; ++col) {
            float acc = 0.0f;
            for (uint32_t kk = 0u; kk < plan->k; ++kk) {
                const uint32_t ai = ta ? (kk * plan->lda_el + row) : (row * plan->lda_el + kk);
                const uint32_t bi = tb ? (col * plan->ldb_el + kk) : (kk * plan->ldb_el + col);
                const float av = garnet_mps_quantize_dtype(a[plan->a_base_el + ai], dt);
                const float bv = garnet_mps_quantize_dtype(b[plan->b_base_el + bi], dt);
                acc += av * bv;
            }
            float val = plan->alpha * acc;
            if (plan->beta != 0.0f && c) {
                val += plan->beta * c[plan->c_base_el + row * plan->ldc_el + col];
            }
            if (dt == GARNET_MPS_GEMM_FP16) {
                val = garnet_mps_f16_to_f32(garnet_mps_f32_to_f16_rne(val));
            }
            d[plan->d_base_el + row * plan->ldd_el + col] = val;
        }
    }
}

/* ---- NCHW Conv2D WMMA Recognition, Validation & Host Reference ---- */

typedef enum {
    GARNET_MPS_NCHW_INVALID = 0u,
    GARNET_MPS_NCHW_FP32    = 1u,
    GARNET_MPS_NCHW_FP16    = 2u,
    GARNET_MPS_NCHW_BF16    = 3u,
} garnet_mps_nchw_dtype_t;

typedef struct {
    uint8_t eligible;
    uint8_t dtype;       /* garnet_mps_nchw_dtype_t */
    uint8_t is_winograd;
    uint8_t epilogue;    /* garnet_mps_epilogue_t */
    int8_t  src_slot;
    int8_t  wt_slot;
    int8_t  out_slot;
    int8_t  bias_slot;
} garnet_mps_nchw_kernel_info_t;

typedef struct {
    uint32_t batch;
    uint32_t ic;
    uint32_t oc;
    uint32_t in_h;
    uint32_t in_w;
    uint32_t out_h;
    uint32_t out_w;
    uint32_t kh;
    uint32_t kw;
    uint32_t stride_y;
    uint32_t stride_x;
    uint32_t dilation_y;
    uint32_t dilation_x;
    int32_t  pad_y;
    int32_t  pad_x;
    uint32_t groups;
    uint64_t src_off, src_len;
    uint64_t wt_off,  wt_len;
    uint64_t out_off, out_len;
    uint64_t bias_off, bias_len;
    uintptr_t src_id, wt_id, out_id, bias_id;
    uint32_t min_ssbo_align;
    uint8_t  out_read_only;
    uint8_t  allow_small;
} garnet_mps_nchw_dispatch_in_t;

typedef struct {
    uint32_t batch, ic, oc;
    uint32_t in_h, in_w, out_h, out_w;
    uint32_t kh, kw, stride_y, stride_x, dilation_y, dilation_x;
    int32_t  pad_y, pad_x;
    uint32_t m_total, k_total;
    uint32_t grid_x, grid_y, grid_z;
    uint32_t spec_dtype;
    uint32_t spec_split_bf16;
    uint32_t spec_epilogue;
    uint64_t src_desc_off, wt_desc_off, out_desc_off, bias_desc_off;
    uint32_t src_base_el, wt_base_el, out_base_el, bias_base_el;
} garnet_mps_nchw_dispatch_out_t;

static inline int garnet_mps_nchw_match_spv(
    const char *fn_name,
    const rdna4x_v4_bind_plan_t *plan,
    const uint32_t *words,
    size_t word_count,
    garnet_mps_nchw_kernel_info_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!fn_name || !plan || !out) return 0;

    const int is_conv = (strstr(fn_name, "ndArrayConvolution2DAMD_NCHW") != NULL ||
                         strstr(fn_name, "MPSGraphConvolution2D_NCHW") != NULL);
    const int is_wino = (strstr(fn_name, "ndArrayWinogradAMD_NCHW") != NULL);
    if (!is_conv && !is_wino) return 0;

    if (plan->uses_bindless_heap || plan->private_arena_slot_bytes ||
        plan->needs_zero_address || plan->uses_multi_level_rt || plan->nset0 < 3u)
        return 0;
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp || sp->required_subgroup_size != 32u || sp->argument_table_size != 0u) return 0;

    uint32_t slot_mask = 0u;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        if (b->vk_type != 7u || b->source_kind != RDNA4X_V4_SET0_SRC_BUFFER ||
            b->slot_stage != RDNA4X_V4_STAGE_KERNEL || b->count != 1u || b->slot_index >= 31u)
            return 0;
        slot_mask |= (1u << b->slot_index);
    }

    int8_t src_slot = 0, wt_slot = 1, out_slot = 2, bias_slot = -1;
    const uint32_t amd_nchw_mask = (1u << 26) | (1u << 27) | (1u << 28) | (1u << 29);
    const uint32_t std_nchw_mask = (1u << 0) | (1u << 1) | (1u << 2);
    if ((slot_mask & amd_nchw_mask) == amd_nchw_mask) {
        src_slot = 29; wt_slot = 28; out_slot = 27;
        bias_slot = (slot_mask & (1u << 2)) ? 2 : -1;
    } else if ((slot_mask & std_nchw_mask) == std_nchw_mask) {
        src_slot = 0; wt_slot = 1; out_slot = 2;
        bias_slot = (slot_mask & (1u << 3)) ? 3 : -1;
    } else {
        return 0;
    }

    garnet_mps_nchw_dtype_t dtype = GARNET_MPS_NCHW_FP32;
    if (strstr(fn_name, "bf16") != NULL || strstr(fn_name, "BF16") != NULL) {
        dtype = GARNET_MPS_NCHW_BF16;
    } else if (strstr(fn_name, "f16") != NULL || strstr(fn_name, "fp16") != NULL ||
               strstr(fn_name, "FP16") != NULL) {
        dtype = GARNET_MPS_NCHW_FP16;
    }

    if (words && word_count >= 5u) {
        if (words[0] != GMPS_SPV_MAGIC) return 0;
        int has_f16 = 0;
        for (size_t pos = 5u; pos < word_count;) {
            const uint32_t wc = words[pos] >> 16u;
            const uint16_t op = (uint16_t)(words[pos] & 0xffffu);
            if (wc == 0u || pos + wc > word_count) return 0;
            if (op == GMPS_SPV_OP_FUNC_CALL || op == GMPS_SPV_OP_TYPE_IMAGE ||
                op == GMPS_SPV_OP_TYPE_SAMP_IMG ||
                (op >= GMPS_SPV_OP_ATOMIC_MIN && op <= GMPS_SPV_OP_ATOMIC_MAX)) {
                return 0;
            }
            if (op == GMPS_SPV_OP_TYPE_FLOAT && wc >= 3u && words[pos + 2u] == 16u) {
                has_f16 = 1;
            }
            pos += wc;
        }
        if (has_f16 && dtype == GARNET_MPS_NCHW_FP32) dtype = GARNET_MPS_NCHW_FP16;
    }

    out->eligible = 1u;
    out->dtype = (uint8_t)dtype;
    out->is_winograd = is_wino ? 1u : 0u;
    out->epilogue = (bias_slot >= 0) ? (uint8_t)GARNET_MPS_EPI_BIAS : (uint8_t)GARNET_MPS_EPI_NONE;
    out->src_slot = src_slot;
    out->wt_slot = wt_slot;
    out->out_slot = out_slot;
    out->bias_slot = bias_slot;
    return 1;
}

static inline int garnet_mps_nchw_prepare_dispatch(
    const garnet_mps_nchw_kernel_info_t *kinfo,
    garnet_mps_wmma_mode_t mode,
    const garnet_mps_nchw_dispatch_in_t *in,
    garnet_mps_nchw_dispatch_out_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!kinfo || !kinfo->eligible || !in || !out) return 0;
    if (kinfo->dtype == GARNET_MPS_NCHW_FP32 && mode == GARNET_MPS_WMMA_OFF) return 0;
    if (in->out_read_only) return 0;
    if (!in->src_id || !in->wt_id || !in->out_id) return 0;
    if (in->out_id == in->src_id || in->out_id == in->wt_id) return 0;

    const uint32_t batch = in->batch ? in->batch : 1u;
    const uint32_t groups = in->groups ? in->groups : 1u;
    if (groups != 1u) return 0; /* Fail-closed on grouped / depthwise convolutions. */
    if (in->ic == 0u || in->oc == 0u || in->in_h == 0u || in->in_w == 0u ||
        in->out_h == 0u || in->out_w == 0u || in->kh == 0u || in->kw == 0u)
        return 0;
    if (in->kh > 15u || in->kw > 15u || in->in_h > 16384u || in->in_w > 16384u) return 0;
    const uint32_t sy = in->stride_y ? in->stride_y : 1u;
    const uint32_t sx = in->stride_x ? in->stride_x : 1u;
    const uint32_t dy = in->dilation_y ? in->dilation_y : 1u;
    const uint32_t dx = in->dilation_x ? in->dilation_x : 1u;
    if (sy > 8u || sx > 8u || dy > 8u || dx > 8u) return 0;
    if (in->pad_y < -64 || in->pad_y > 64 || in->pad_x < -64 || in->pad_x > 64) return 0;

    const uint64_t m_total64 = (uint64_t)in->out_h * (uint64_t)in->out_w;
    const uint64_t k_total64 = (uint64_t)in->ic * (uint64_t)in->kh * (uint64_t)in->kw;
    if (m_total64 == 0ull || m_total64 > UINT32_MAX || k_total64 == 0ull || k_total64 > 65536ull)
        return 0;
    if (!in->allow_small && (m_total64 < 16ull || in->oc < 16u || k_total64 < 16ull)) return 0;

    const uint32_t elem_bytes = (kinfo->dtype == GARNET_MPS_NCHW_FP32) ? 4u : 2u;
    const uint64_t src_elems = (uint64_t)batch * in->ic * in->in_h * in->in_w;
    const uint64_t wt_elems  = (uint64_t)in->oc * in->ic * in->kh * in->kw;
    const uint64_t out_elems = (uint64_t)batch * in->oc * in->out_h * in->out_w;
    const uint32_t align = in->min_ssbo_align ? in->min_ssbo_align : 16u;

    if (!garnet_mps_align_elem_offset(in->src_off, in->src_len, src_elems, elem_bytes, align,
                                      &out->src_desc_off, &out->src_base_el)) return 0;
    if (!garnet_mps_align_elem_offset(in->wt_off, in->wt_len, wt_elems, elem_bytes, align,
                                      &out->wt_desc_off, &out->wt_base_el)) return 0;
    if (!garnet_mps_align_elem_offset(in->out_off, in->out_len, out_elems, elem_bytes, align,
                                      &out->out_desc_off, &out->out_base_el)) return 0;
    if (kinfo->bias_slot >= 0 && in->bias_id != 0u) {
        if (!garnet_mps_align_elem_offset(in->bias_off, in->bias_len, in->oc, elem_bytes, align,
                                          &out->bias_desc_off, &out->bias_base_el)) return 0;
    }

    out->batch = batch;
    out->ic = in->ic;
    out->oc = in->oc;
    out->in_h = in->in_h;
    out->in_w = in->in_w;
    out->out_h = in->out_h;
    out->out_w = in->out_w;
    out->kh = in->kh;
    out->kw = in->kw;
    out->stride_y = sy;
    out->stride_x = sx;
    out->dilation_y = dy;
    out->dilation_x = dx;
    out->pad_y = in->pad_y;
    out->pad_x = in->pad_x;
    out->m_total = (uint32_t)m_total64;
    out->k_total = (uint32_t)k_total64;
    out->grid_x = ((uint32_t)m_total64 + 63u) / 64u;
    out->grid_y = (in->oc + 63u) / 64u;
    out->grid_z = batch;
    out->spec_dtype = kinfo->dtype;
    out->spec_split_bf16 = (kinfo->dtype == GARNET_MPS_NCHW_FP32 && mode == GARNET_MPS_WMMA_FP32_SPLIT) ? 1u : 0u;
    out->spec_epilogue = kinfo->epilogue;
    return 1;
}

/* Host WMMA NCHW Conv2D simulation (FP32 3-term BF16-split, FP16, or BF16 with FP32 acc). */
static inline void garnet_mps_nchw_eval_host(
    const garnet_mps_nchw_dispatch_out_t *plan,
    const float *src,
    const float *wt,
    const float *bias,
    float *dst) {
    const garnet_mps_nchw_dtype_t dt = (garnet_mps_nchw_dtype_t)plan->spec_dtype;
    for (uint32_t n = 0u; n < plan->batch; ++n) {
        for (uint32_t oc = 0u; oc < plan->oc; ++oc) {
            for (uint32_t oy = 0u; oy < plan->out_h; ++oy) {
                for (uint32_t ox = 0u; ox < plan->out_w; ++ox) {
                    float acc = 0.0f;
                    for (uint32_t ic = 0u; ic < plan->ic; ++ic) {
                        for (uint32_t ky = 0u; ky < plan->kh; ++ky) {
                            const int32_t iy = (int32_t)(oy * plan->stride_y) - plan->pad_y +
                                               (int32_t)(ky * plan->dilation_y);
                            if (iy < 0 || iy >= (int32_t)plan->in_h) continue;
                            for (uint32_t kx = 0u; kx < plan->kw; ++kx) {
                                const int32_t ix = (int32_t)(ox * plan->stride_x) - plan->pad_x +
                                                   (int32_t)(kx * plan->dilation_x);
                                if (ix < 0 || ix >= (int32_t)plan->in_w) continue;
                                const uint64_t si = (uint64_t)plan->src_base_el +
                                    (((uint64_t)n * plan->ic + ic) * plan->in_h + (uint64_t)iy) * plan->in_w + (uint64_t)ix;
                                const uint64_t wi = (uint64_t)plan->wt_base_el +
                                    (((uint64_t)oc * plan->ic + ic) * plan->kh + ky) * plan->kw + kx;
                                if (dt == GARNET_MPS_NCHW_FP32) {
                                    float ah, al, bh, bl;
                                    garnet_mps_f32_split_bf16(src[si], &ah, &al);
                                    garnet_mps_f32_split_bf16(wt[wi], &bh, &bl);
                                    acc += ah * bh;
                                    if (plan->spec_split_bf16) acc = (acc + ah * bl) + al * bh;
                                } else if (dt == GARNET_MPS_NCHW_FP16) {
                                    float av = garnet_mps_f16_to_f32(garnet_mps_f32_to_f16_rne(src[si]));
                                    float bv = garnet_mps_f16_to_f32(garnet_mps_f32_to_f16_rne(wt[wi]));
                                    acc += av * bv;
                                } else {
                                    float av = garnet_mps_bf16_to_f32(garnet_mps_f32_to_bf16_rne(src[si]));
                                    float bv = garnet_mps_bf16_to_f32(garnet_mps_f32_to_bf16_rne(wt[wi]));
                                    acc += av * bv;
                                }
                            }
                        }
                    }
                    float val = acc;
                    if (plan->spec_epilogue == GARNET_MPS_EPI_BIAS && bias) {
                        val += bias[plan->bias_base_el + oc];
                    } else if (plan->spec_epilogue == GARNET_MPS_EPI_BIAS_RELU && bias) {
                        val += bias[plan->bias_base_el + oc];
                        if (val < 0.0f) val = 0.0f;
                    }
                    if (dt == GARNET_MPS_NCHW_FP16) {
                        val = garnet_mps_f16_to_f32(garnet_mps_f32_to_f16_rne(val));
                    } else if (dt == GARNET_MPS_NCHW_BF16) {
                        val = garnet_mps_bf16_to_f32(garnet_mps_f32_to_bf16_rne(val));
                    }
                    const uint64_t di = (uint64_t)plan->out_base_el +
                        (((uint64_t)n * plan->oc + oc) * plan->out_h + oy) * plan->out_w + ox;
                    dst[di] = val;
                }
            }
        }
    }
}

#endif /* GARNET_MPS_WMMA_H */
