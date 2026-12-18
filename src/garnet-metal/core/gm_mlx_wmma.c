/*
 * gm_mlx_wmma.c - Fail-closed recognizer and dispatch planner for MLX Metal 3
 * dense FP16/BF16 GEMM (`steel_gemm_fused_{nn,nt,tn,tt}_{float16,bfloat16}_*`).
 */
#include "gm_mlx_wmma.h"

#include <limits.h>
#include <string.h>

static bool gm_mlx_parse_u16_tag(const char **p, const char *tag, uint16_t min_v,
                                 uint16_t max_v, uint16_t *out) {
    const size_t tlen = strlen(tag);
    if (strncmp(*p, tag, tlen) != 0) return false;
    const char *s = *p + tlen;
    if (*s < '0' || *s > '9') return false;
    uint32_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint32_t)(*s - '0');
        if (v > (uint32_t)max_v) return false;
        ++s;
    }
    if (v < (uint32_t)min_v) return false;
    *p = s;
    *out = (uint16_t)v;
    return true;
}

static bool gm_mlx_mul_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a == 0ull || b == 0ull) {
        *out = 0ull;
        return true;
    }
    if (a > UINT64_MAX / b) return false;
    *out = a * b;
    return true;
}

static bool gm_mlx_add_u64(uint64_t a, uint64_t b, uint64_t *out) {
    if (a > UINT64_MAX - b) return false;
    *out = a + b;
    return true;
}

static bool gm_mlx_check_buf_span(uint64_t off, uint64_t len, uint32_t align,
                                  uint64_t batch_cnt, uint64_t batch_stride_el,
                                  uint64_t matrix_span_el,
                                  uint64_t *desc_off_out, uint32_t *base_el_out) {
    if ((off & 1ull) != 0ull) return false;
    if (off > len) return false;
    const uint64_t mask = (uint64_t)align - 1ull;
    const uint64_t desc_off = off & ~mask;
    const uint64_t residual_bytes = off - desc_off;
    if ((residual_bytes & 1ull) != 0ull) return false;
    const uint64_t base_el = residual_bytes >> 1u;
    if (base_el > (uint64_t)UINT32_MAX) return false;

    uint64_t batch_span_el = 0ull;
    if (batch_cnt > 1ull) {
        if (!gm_mlx_mul_u64(batch_cnt - 1ull, batch_stride_el, &batch_span_el)) return false;
    }
    uint64_t total_el = 0ull;
    if (!gm_mlx_add_u64(base_el, batch_span_el, &total_el)) return false;
    if (!gm_mlx_add_u64(total_el, matrix_span_el, &total_el)) return false;
    /* Shader indexes SSBO elements with 32-bit unsigned indices. */
    if (total_el > (uint64_t)UINT32_MAX) return false;

    uint64_t needed_bytes = 0ull;
    if (!gm_mlx_mul_u64(total_el, 2ull, &needed_bytes)) return false;
    if (needed_bytes > len - desc_off) return false;

    *desc_off_out = desc_off;
    *base_el_out = (uint32_t)base_el;
    return true;
}

bool gm_mlx_wmma_parse_enabled(bool is_ws, const char *env_val) {
    if (is_ws) return false; /* M4EX06: permanently disabled in WindowServer */
    if (!env_val || !env_val[0]) return true; /* Default ON */
    if (strcmp(env_val, "0") == 0 ||
        strcmp(env_val, "off") == 0 ||
        strcmp(env_val, "false") == 0 ||
        strcmp(env_val, "no") == 0) {
        return false;
    }
    return true;
}

bool gm_mlx_wmma_device_caps_ok(
    const rdna4dc_matrix_caps *mcaps,
    gm_mlx_wmma_dtype_t dtype,
    bool subgroup_size_control,
    bool compute_full_subgroups,
    uint32_t min_subgroup_size,
    uint32_t max_subgroup_size,
    bool shader_float16,
    bool shader_bfloat16,
    bool storage_buffer_16bit,
    uint32_t max_workgroup_invocations) {
    if (!mcaps || mcaps->count == 0u) return false;
    if (!subgroup_size_control || !compute_full_subgroups || !storage_buffer_16bit) return false;
    if (min_subgroup_size == 0u || min_subgroup_size > 32u || max_subgroup_size < 32u) return false;
    if (max_workgroup_invocations < 128u) return false;

    if (dtype == GM_MLX_WMMA_DTYPE_FP16) {
        if (!shader_float16) return false;
        if ((mcaps->types & RDNA4DC_MATRIX_F16) == 0u) return false;
        if (!rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_F16, RDNA4DC_MATRIX_F32))
            return false;
        return true;
    }
    if (dtype == GM_MLX_WMMA_DTYPE_BF16) {
        if (!shader_bfloat16) return false;
        if ((mcaps->types & RDNA4DC_MATRIX_BF16) == 0u) return false;
        if (!rdna4dc_tensor_matrix_supported(mcaps, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_F32))
            return false;
        return true;
    }
    return false;
}

bool gm_mlx_wmma_classify_kernel(
    const char *fn_name,
    const rdna4x_v4_bind_plan_t *plan,
    const gm_mlx_wmma_fc_flags_t *fc_flags,
    gm_mlx_wmma_kernel_info_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!fn_name || !plan || !out) return false;

    /* 1. Strict kernel name grammar:
     *    steel_gemm_fused_{nn,nt,tn,tt}_{float16,bfloat16}_{float16,bfloat16}_bm<BM>_bn<BN>_bk<BK>_wm<WM>_wn<WN> */
    static const char kPrefix[] = "steel_gemm_fused_";
    const size_t plen = sizeof(kPrefix) - 1u;
    if (strncmp(fn_name, kPrefix, plen) != 0) return false;

    const char *p = fn_name + plen;
    uint8_t trans_a = 0u, trans_b = 0u;
    if ((p[0] != 'n' && p[0] != 't') || (p[1] != 'n' && p[1] != 't') || p[2] != '_')
        return false;
    trans_a = (p[0] == 't') ? 1u : 0u;
    trans_b = (p[1] == 't') ? 1u : 0u;
    p += 3;

    gm_mlx_wmma_dtype_t dtype = GM_MLX_WMMA_DTYPE_NONE;
    static const char kF16[] = "float16_float16";
    static const char kBF16[] = "bfloat16_bfloat16";
    if (strncmp(p, kF16, sizeof(kF16) - 1u) == 0) {
        dtype = GM_MLX_WMMA_DTYPE_FP16;
        p += sizeof(kF16) - 1u;
    } else if (strncmp(p, kBF16, sizeof(kBF16) - 1u) == 0) {
        dtype = GM_MLX_WMMA_DTYPE_BF16;
        p += sizeof(kBF16) - 1u;
    } else {
        return false;
    }

    uint16_t bm = 0u, bn = 0u, bk = 0u, wm = 0u, wn = 0u;
    if (!gm_mlx_parse_u16_tag(&p, "_bm", 8u, 256u, &bm)) return false;
    if (!gm_mlx_parse_u16_tag(&p, "_bn", 8u, 256u, &bn)) return false;
    if (!gm_mlx_parse_u16_tag(&p, "_bk", 8u, 256u, &bk)) return false;
    if (!gm_mlx_parse_u16_tag(&p, "_wm", 1u, 16u, &wm)) return false;
    if (!gm_mlx_parse_u16_tag(&p, "_wn", 1u, 16u, &wn)) return false;
    if (*p != '\0') {
        /* MLX 0.32+ embeds specialized boolean flags directly in the kernel name suffix.
         * Accept ONLY pure dense GEMM (`has_batch_n`, `use_out_source_n`, `do_axpby_n`)
         * with any `{t,n}` alignment combination; fail closed on all other suffixes. */
        static const char kPureSuffix[] = "_has_batch_n_use_out_source_n_do_axpby_n_align_M_";
        if (strncmp(p, kPureSuffix, sizeof(kPureSuffix) - 1u) != 0) return false;
        p += sizeof(kPureSuffix) - 1u;
        if (p[0] != 't' && p[0] != 'n') return false;
        p += 1;
        static const char kAlignN[] = "_align_N_";
        if (strncmp(p, kAlignN, sizeof(kAlignN) - 1u) != 0) return false;
        p += sizeof(kAlignN) - 1u;
        if (p[0] != 't' && p[0] != 'n') return false;
        p += 1;
        static const char kAlignK[] = "_align_K_";
        if (strncmp(p, kAlignK, sizeof(kAlignK) - 1u) != 0) return false;
        p += sizeof(kAlignK) - 1u;
        if ((p[0] != 't' && p[0] != 'n') || p[1] != '\0') return false;
    }

    /* 2. Explicit function-constant gate (if supplied): reject fused epilogue & broadcast batch. */
    if (fc_flags && fc_flags->has_explicit_fcs) {
        if (fc_flags->has_batch || fc_flags->use_out_source || fc_flags->do_axpby)
            return false;
    }

    /* 3. Strict ABI v4 bind-plan proof:
     *    Pure dense `steel_gemm_fused` (use_out_source=false, has_batch=false) MUST bind
     *    EXACTLY buffer slots {0 (A), 1 (B), 3 (D), 4 (GEMMParams)} across set0 storage
     *    descriptors and/or 64-bit PhysicalStorageBuffer BDA push fields (`SLOT_GUEST_BASE`,
     *    `SLOT_BOUNDS`, `SLOT_BIND_OFFSET`). Any presence of slot 2 (C), slot 5
     *    (GEMMAddMMParams), slot 6/7 (batch_shape/strides), bindless heap, argument table,
     *    or texture/extra resource fails closed. */
    if (plan->uses_bindless_heap || plan->uses_multi_level_rt) {
        return false;
    }
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp || sp->argument_table_size != 0u) return false;

    uint32_t slot_mask = 0u;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        if (b->vk_type != 7u /* VK_DESCRIPTOR_TYPE_STORAGE_BUFFER */ ||
            b->source_kind != RDNA4X_V4_SET0_SRC_BUFFER ||
            b->slot_stage != RDNA4X_V4_STAGE_KERNEL ||
            b->count != 1u || b->slot_index >= 31u) {
            return false;
        }
        slot_mask |= (1u << b->slot_index);
    }
    for (uint32_t i = 0u; i < sp->npush; ++i) {
        const rdna4x_v4_push_entry_t *pf = &sp->push[i];
        switch (pf->kind) {
        case RDNA4X_V4_PF_SLOT_GUEST_BASE:
        case RDNA4X_V4_PF_SLOT_BOUNDS:
        case RDNA4X_V4_PF_SLOT_BIND_OFFSET:
            if (pf->slot_stage != RDNA4X_V4_STAGE_KERNEL || pf->slot_index >= 31u)
                return false;
            slot_mask |= (1u << pf->slot_index);
            break;
        case RDNA4X_V4_PF_DISPATCH_REGION:
        case RDNA4X_V4_PF_PRIVATE_ARENA_ADDR:
        case RDNA4X_V4_PF_ZERO_ADDRESS:
            break;
        default:
            return false;
        }
    }
    const uint32_t kExpectedSlots = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    if (slot_mask != kExpectedSlots) return false;

    out->eligible = 1u;
    out->dtype    = (uint8_t)dtype;
    out->trans_a  = trans_a;
    out->trans_b  = trans_b;
    out->bm       = bm;
    out->bn       = bn;
    out->bk       = bk;
    out->wm       = (uint8_t)wm;
    out->wn       = (uint8_t)wn;
    return true;
}

bool gm_mlx_wmma_prepare_dispatch(
    const gm_mlx_wmma_kernel_info_t *kinfo,
    const gm_mlx_wmma_dispatch_in_t *in,
    gm_mlx_wmma_dispatch_out_t *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!kinfo || !kinfo->eligible || !in || !out) return false;
    if (kinfo->dtype != GM_MLX_WMMA_DTYPE_FP16 && kinfo->dtype != GM_MLX_WMMA_DTYPE_BF16)
        return false;
    if (kinfo->bm == 0u || kinfo->bn == 0u || kinfo->bk == 0u) return false;

    /* Validate params buffer (at least up through `batch_ndim` at byte offset 64..68). */
    if (!in->params_ptr || in->params_len < 68u) return false;
    if (in->d_read_only) return false;
    if (in->a_id == 0u || in->b_id == 0u || in->d_id == 0u) return false;
    if (in->d_id == in->a_id || in->d_id == in->b_id) return false;

    uint32_t align = in->min_ssbo_align;
    if (align < 4u || (align & (align - 1u)) != 0u) return false;

    gm_mlx_gemm_params_t gp;
    memset(&gp, 0, sizeof(gp));
    memcpy(&gp, in->params_ptr, in->params_len >= sizeof(gp) ? sizeof(gp) : 68u);

    if (gp.M <= 0 || gp.N <= 0 || gp.K <= 0) return false;
    if (gp.lda <= 0 || gp.ldb <= 0 || gp.ldd <= 0) return false;
    if (gp.batch_ndim < 0 || gp.batch_ndim > 1) return false;
    if (gp.swizzle_log < 0 || gp.swizzle_log > 8) return false;

    const uint32_t M = (uint32_t)gp.M;
    const uint32_t N = (uint32_t)gp.N;
    const uint32_t K = (uint32_t)gp.K;
    const uint32_t lda = (uint32_t)gp.lda;
    const uint32_t ldb = (uint32_t)gp.ldb;
    const uint32_t ldd = (uint32_t)gp.ldd;

    /* Verify leading-dimension invariants for the transpose mode. */
    if (kinfo->trans_a == 0u) {
        if (lda < K) return false;
    } else {
        if (lda < M) return false;
    }
    if (kinfo->trans_b == 0u) {
        if (ldb < N) return false;
    } else {
        if (ldb < K) return false;
    }
    if (ldd < N) return false;

    /* Cross-check MLX `GEMMParams` tile counts & swizzled launch grid against kernel geometry. */
    const uint64_t exp_tm64 = ((uint64_t)M + (uint64_t)kinfo->bm - 1ull) / (uint64_t)kinfo->bm;
    const uint64_t exp_tn64 = ((uint64_t)N + (uint64_t)kinfo->bn - 1ull) / (uint64_t)kinfo->bn;
    const uint32_t exp_kiter = K / (uint32_t)kinfo->bk;
    if (gp.tiles_m <= 0 || gp.tiles_n <= 0) return false;
    if ((uint64_t)(uint32_t)gp.tiles_m != exp_tm64) return false;
    if ((uint64_t)(uint32_t)gp.tiles_n != exp_tn64) return false;
    if (gp.gemm_k_iterations_aligned < 0 || (uint32_t)gp.gemm_k_iterations_aligned != exp_kiter)
        return false;

    const uint32_t tile = 1u << (uint32_t)gp.swizzle_log;
    const uint64_t exp_gx = (uint64_t)(uint32_t)gp.tiles_n * (uint64_t)tile;
    const uint64_t exp_gy = ((uint64_t)(uint32_t)gp.tiles_m + (uint64_t)tile - 1ull) / (uint64_t)tile;
    if (in->orig_grid_x == 0u || in->orig_grid_y == 0u || in->orig_grid_z == 0u) return false;
    if ((uint64_t)in->orig_grid_x != exp_gx || (uint64_t)in->orig_grid_y != exp_gy) return false;

    const uint32_t batch_cnt = in->orig_grid_z;
    uint32_t bsa = 0u, bsb = 0u, bsd = 0u;
    if (batch_cnt > 1u) {
        if (gp.batch_stride_a < 0 || gp.batch_stride_b < 0 || gp.batch_stride_d <= 0)
            return false;
        if ((uint64_t)gp.batch_stride_a > (uint64_t)UINT32_MAX ||
            (uint64_t)gp.batch_stride_b > (uint64_t)UINT32_MAX ||
            (uint64_t)gp.batch_stride_d > (uint64_t)UINT32_MAX) {
            return false;
        }
        bsa = (uint32_t)gp.batch_stride_a;
        bsb = (uint32_t)gp.batch_stride_b;
        bsd = (uint32_t)gp.batch_stride_d;
    }

    /* Exact element-span bounds checks for A, B, and D. */
    const uint64_t a_rows = kinfo->trans_a ? (uint64_t)K : (uint64_t)M;
    const uint64_t a_cols = kinfo->trans_a ? (uint64_t)M : (uint64_t)K;
    const uint64_t b_rows = kinfo->trans_b ? (uint64_t)N : (uint64_t)K;
    const uint64_t b_cols = kinfo->trans_b ? (uint64_t)K : (uint64_t)N;

    uint64_t a_span = 0ull, b_span = 0ull, d_span = 0ull;
    if (!gm_mlx_mul_u64(a_rows - 1ull, (uint64_t)lda, &a_span) ||
        !gm_mlx_add_u64(a_span, a_cols, &a_span)) {
        return false;
    }
    if (!gm_mlx_mul_u64(b_rows - 1ull, (uint64_t)ldb, &b_span) ||
        !gm_mlx_add_u64(b_span, b_cols, &b_span)) {
        return false;
    }
    if (!gm_mlx_mul_u64((uint64_t)M - 1ull, (uint64_t)ldd, &d_span) ||
        !gm_mlx_add_u64(d_span, (uint64_t)N, &d_span)) {
        return false;
    }
    /* For batched output D, consecutive batch slices must not overlap. */
    if (batch_cnt > 1u && (uint64_t)bsd < d_span) return false;

    uint64_t a_desc = 0ull, b_desc = 0ull, d_desc = 0ull;
    uint32_t a_base = 0u, b_base = 0u, d_base = 0u;
    if (!gm_mlx_check_buf_span(in->a_off, in->a_len, align, batch_cnt, bsa, a_span, &a_desc, &a_base))
        return false;
    if (!gm_mlx_check_buf_span(in->b_off, in->b_len, align, batch_cnt, bsb, b_span, &b_desc, &b_base))
        return false;
    if (!gm_mlx_check_buf_span(in->d_off, in->d_len, align, batch_cnt, bsd, d_span, &d_desc, &d_base))
        return false;

    const uint64_t wmma_tm = ((uint64_t)M + 63ull) / 64ull;
    const uint64_t wmma_tn = ((uint64_t)N + 63ull) / 64ull;
    if (wmma_tm == 0ull || wmma_tn == 0ull || wmma_tm > 65535ull || wmma_tn > 65535ull)
        return false;

    out->grid_x = (uint32_t)wmma_tn;
    out->grid_y = (uint32_t)wmma_tm;
    out->grid_z = batch_cnt;
    out->spec_trans_a = (uint32_t)kinfo->trans_a;
    out->spec_trans_b = (uint32_t)kinfo->trans_b;
    out->spec_aligned = ((M % 64u) == 0u && (N % 64u) == 0u && (K % 32u) == 0u) ? 1u : 0u;
    out->a_desc_off = a_desc;
    out->b_desc_off = b_desc;
    out->d_desc_off = d_desc;

    out->pc.m = M;
    out->pc.n = N;
    out->pc.k = K;
    out->pc.lda = lda;
    out->pc.ldb = ldb;
    out->pc.ldd = ldd;
    out->pc.a_base_el = a_base;
    out->pc.b_base_el = b_base;
    out->pc.d_base_el = d_base;
    out->pc.batch_stride_a = bsa;
    out->pc.batch_stride_b = bsb;
    out->pc.batch_stride_d = bsd;
    out->pc.tiles_m = (uint32_t)wmma_tm;
    out->pc.tiles_n = (uint32_t)wmma_tn;
    out->pc._pad0 = 0u;
    out->pc._pad1 = 0u;
    return true;
}
