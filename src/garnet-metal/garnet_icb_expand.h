// Pure-C SPIR-V generator for the Metal 2 GPU Indirect Command Buffer expander.
// Expands direct or GPU-indirect slot ranges in strict slot order without CPU readback.
#ifndef RDNA4_ICB_EXPAND_H
#define RDNA4_ICB_EXPAND_H

#include "garnet_icb_abi.h"
#include "garnet_buffer_ranges.h"
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define RDNA4_ICB_MAX_EXPAND_BUCKETS 160u /* 32 candidate pipelines * 5 primitive topologies */

typedef struct {
    uint64_t token;
    uint32_t is_tess;
    uint32_t prim_type;
} rdna4_icb_bucket_t;

typedef struct {
    uint32_t direct_location;             /* +0   (dword 0) */
    uint32_t direct_length;               /* +4   (dword 1) */
    uint32_t use_indirect_range;          /* +8   (dword 2) */
    uint32_t max_output_slots;            /* +12  (dword 3) */
    uint32_t inherit_pipeline;            /* +16  (dword 4) */
    uint32_t inherit_buffers;             /* +20  (dword 5) */
    uint32_t num_buckets;                 /* +24  (dword 6) */
    uint32_t _pad0;                       /* +28  (dword 7) */
    uint64_t parent_pipeline_token;       /* +32  (dword 8..9) */
    uint64_t parent_tess_factor_bda;      /* +40  (dword 10..11) */
    uint64_t parent_tess_factor_size;     /* +48  (dword 12..13) */
    uint32_t parent_tess_factor_stride;   /* +56  (dword 14) */
    float    parent_tess_factor_scale;    /* +60  (dword 15) */
    rdna4_icb_bucket_t buckets[RDNA4_ICB_MAX_EXPAND_BUCKETS]; /* +64 (dwords 16..655) */
    rdna4_buffer_table parent_v_table;    /* +2624 (dwords 656..847) */
    rdna4_buffer_table parent_f_table;    /* +3392 (dwords 848..1039) */
    uint64_t parent_vb_bda[32];           /* +4160 (dwords 1040..1103) */
    uint64_t parent_vb_size[32];          /* +4416 (dwords 1104..1167) */
} rdna4_icb_expand_cfg_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(rdna4_icb_bucket_t) == 16, "rdna4_icb_bucket_t must be 16 bytes");
_Static_assert(sizeof(rdna4_icb_expand_cfg_t) == 4672, "rdna4_icb_expand_cfg_t must be 4672 bytes");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, parent_pipeline_token) == 32, "cfg parent_pipeline_token offset");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, parent_tess_factor_scale) == 60, "cfg parent_tess_factor_scale offset");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, buckets) == 64, "cfg buckets offset");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, parent_v_table) == 2624, "cfg parent_v_table offset");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, parent_f_table) == 3392, "cfg parent_f_table offset");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, parent_vb_bda) == 4160, "cfg parent_vb_bda offset");
_Static_assert(offsetof(rdna4_icb_expand_cfg_t, parent_vb_size) == 4416, "cfg parent_vb_size offset");
#endif

typedef struct {
    uint32_t *w;
    size_t len, cap;
    int oom;
} rdna4_icbe_buf_t;

static inline void rdna4_icbe_push(rdna4_icbe_buf_t *b, uint32_t x) {
    if (b->oom) return;
    if (b->len == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 512;
        uint32_t *nw = (uint32_t *)realloc(b->w, nc * sizeof(uint32_t));
        if (!nw) { b->oom = 1; return; }
        b->w = nw; b->cap = nc;
    }
    b->w[b->len++] = x;
}

static inline void rdna4_icbe_op(rdna4_icbe_buf_t *b, uint16_t op, uint16_t wc) {
    rdna4_icbe_push(b, ((uint32_t)wc << 16) | op);
}

static inline void rdna4_icbe_str(rdna4_icbe_buf_t *b, const char *s) {
    size_t n = strlen(s) + 1;
    size_t nw = (n + 3) / 4;
    for (size_t i = 0; i < nw; i++) {
        uint32_t w = 0;
        for (size_t k = 0; k < 4 && (i * 4 + k) < n; k++)
            w |= (uint32_t)(uint8_t)s[i * 4 + k] << (k * 8);
        rdna4_icbe_push(b, w);
    }
}

static inline void rdna4_icbe_dec(rdna4_icbe_buf_t *b, uint32_t target, uint32_t dec, int has_arg, uint32_t arg) {
    rdna4_icbe_op(b, 71, has_arg ? 4 : 3);
    rdna4_icbe_push(b, target); rdna4_icbe_push(b, dec);
    if (has_arg) rdna4_icbe_push(b, arg);
}

static inline void rdna4_icbe_mdec(rdna4_icbe_buf_t *b, uint32_t st, uint32_t mi, uint32_t dec, uint32_t arg) {
    rdna4_icbe_op(b, 72, 5);
    rdna4_icbe_push(b, st); rdna4_icbe_push(b, mi); rdna4_icbe_push(b, dec); rdna4_icbe_push(b, arg);
}

typedef struct {
    rdna4_icbe_buf_t dec, types, vars, code;
    uint32_t next_id;
    uint32_t t_void, t_bool, t_u32, t_v3u32, t_fn;
    uint32_t t_p_in_v3u32, t_p_sb_u32, t_rt_u32, t_st_buf, t_p_sb_st;
    uint32_t v_gid, v_buf[8];
    uint32_t c_u32[64];
} rdna4_icbe_ctx_t;

static inline uint32_t rdna4_icbe_id(rdna4_icbe_ctx_t *k) { return k->next_id++; }

static inline uint32_t rdna4_icbe_const(rdna4_icbe_ctx_t *k, uint32_t val) {
    if (val < 64 && k->c_u32[val]) return k->c_u32[val];
    uint32_t id = rdna4_icbe_id(k);
    rdna4_icbe_op(&k->types, 43, 4);
    rdna4_icbe_push(&k->types, k->t_u32); rdna4_icbe_push(&k->types, id); rdna4_icbe_push(&k->types, val);
    if (val < 64) k->c_u32[val] = id;
    return id;
}

static inline uint32_t rdna4_icbe_op1(rdna4_icbe_ctx_t *k, uint16_t op, uint32_t rt, uint32_t a) {
    uint32_t id = rdna4_icbe_id(k);
    rdna4_icbe_op(&k->code, op, 4);
    rdna4_icbe_push(&k->code, rt); rdna4_icbe_push(&k->code, id); rdna4_icbe_push(&k->code, a);
    return id;
}

static inline uint32_t rdna4_icbe_op2(rdna4_icbe_ctx_t *k, uint16_t op, uint32_t rt, uint32_t a, uint32_t b) {
    uint32_t id = rdna4_icbe_id(k);
    rdna4_icbe_op(&k->code, op, 5);
    rdna4_icbe_push(&k->code, rt); rdna4_icbe_push(&k->code, id); rdna4_icbe_push(&k->code, a); rdna4_icbe_push(&k->code, b);
    return id;
}

static inline uint32_t rdna4_icbe_sel(rdna4_icbe_ctx_t *k, uint32_t rt, uint32_t c, uint32_t tv, uint32_t fv) {
    uint32_t id = rdna4_icbe_id(k);
    rdna4_icbe_op(&k->code, 169, 6);
    rdna4_icbe_push(&k->code, rt); rdna4_icbe_push(&k->code, id);
    rdna4_icbe_push(&k->code, c); rdna4_icbe_push(&k->code, tv); rdna4_icbe_push(&k->code, fv);
    return id;
}

static inline uint32_t rdna4_icbe_ld(rdna4_icbe_ctx_t *k, uint32_t var_id, uint32_t idx_id) {
    uint32_t ac = rdna4_icbe_id(k), val = rdna4_icbe_id(k);
    uint32_t c0 = rdna4_icbe_const(k, 0);
    rdna4_icbe_op(&k->code, 65, 6);
    rdna4_icbe_push(&k->code, k->t_p_sb_u32); rdna4_icbe_push(&k->code, ac);
    rdna4_icbe_push(&k->code, var_id); rdna4_icbe_push(&k->code, c0); rdna4_icbe_push(&k->code, idx_id);
    rdna4_icbe_op(&k->code, 61, 4);
    rdna4_icbe_push(&k->code, k->t_u32); rdna4_icbe_push(&k->code, val); rdna4_icbe_push(&k->code, ac);
    return val;
}

static inline uint32_t rdna4_icbe_ld_c(rdna4_icbe_ctx_t *k, uint32_t var_id, uint32_t off) {
    return rdna4_icbe_ld(k, var_id, rdna4_icbe_const(k, off));
}

static inline void rdna4_icbe_st(rdna4_icbe_ctx_t *k, uint32_t var_id, uint32_t idx_id, uint32_t val_id) {
    uint32_t ac = rdna4_icbe_id(k);
    uint32_t c0 = rdna4_icbe_const(k, 0);
    rdna4_icbe_op(&k->code, 65, 6);
    rdna4_icbe_push(&k->code, k->t_p_sb_u32); rdna4_icbe_push(&k->code, ac);
    rdna4_icbe_push(&k->code, var_id); rdna4_icbe_push(&k->code, c0); rdna4_icbe_push(&k->code, idx_id);
    rdna4_icbe_op(&k->code, 62, 3);
    rdna4_icbe_push(&k->code, ac); rdna4_icbe_push(&k->code, val_id);
}

static inline void rdna4_icbe_lbl(rdna4_icbe_ctx_t *k, uint32_t lbl) {
    rdna4_icbe_op(&k->code, 248, 2); rdna4_icbe_push(&k->code, lbl);
}

static inline void rdna4_icbe_br(rdna4_icbe_ctx_t *k, uint32_t lbl) {
    rdna4_icbe_op(&k->code, 249, 2); rdna4_icbe_push(&k->code, lbl);
}

static inline void rdna4_icbe_smerge(rdna4_icbe_ctx_t *k, uint32_t merge_lbl) {
    rdna4_icbe_op(&k->code, 247, 3); rdna4_icbe_push(&k->code, merge_lbl); rdna4_icbe_push(&k->code, 0);
}

static inline void rdna4_icbe_lmerge(rdna4_icbe_ctx_t *k, uint32_t merge_lbl, uint32_t cont_lbl) {
    rdna4_icbe_op(&k->code, 246, 4); rdna4_icbe_push(&k->code, merge_lbl); rdna4_icbe_push(&k->code, cont_lbl); rdna4_icbe_push(&k->code, 0);
}

static inline void rdna4_icbe_bcond(rdna4_icbe_ctx_t *k, uint32_t cond, uint32_t t_lbl, uint32_t f_lbl) {
    rdna4_icbe_op(&k->code, 250, 4); rdna4_icbe_push(&k->code, cond); rdna4_icbe_push(&k->code, t_lbl); rdna4_icbe_push(&k->code, f_lbl);
}

static inline uint32_t rdna4_icbe_phi1(rdna4_icbe_ctx_t *k, uint32_t rt, uint32_t v0, uint32_t l0, uint32_t v1, uint32_t l1) {
    uint32_t id = rdna4_icbe_id(k);
    rdna4_icbe_op(&k->code, 245, 7);
    rdna4_icbe_push(&k->code, rt); rdna4_icbe_push(&k->code, id);
    rdna4_icbe_push(&k->code, v0); rdna4_icbe_push(&k->code, l0);
    rdna4_icbe_push(&k->code, v1); rdna4_icbe_push(&k->code, l1);
    return id;
}

static inline int rdna4_icb_emit_expand_spv(uint32_t **out_words, size_t *out_nwords) {
    if (!out_words || !out_nwords) return 0;
    rdna4_icbe_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.next_id = 1;

    uint32_t fn_main = rdna4_icbe_id(&ctx);
    ctx.t_void = rdna4_icbe_id(&ctx);
    ctx.t_bool = rdna4_icbe_id(&ctx);
    ctx.t_u32 = rdna4_icbe_id(&ctx);
    ctx.t_v3u32 = rdna4_icbe_id(&ctx);
    ctx.t_fn = rdna4_icbe_id(&ctx);
    ctx.t_p_in_v3u32 = rdna4_icbe_id(&ctx);
    ctx.t_p_sb_u32 = rdna4_icbe_id(&ctx);
    ctx.t_rt_u32 = rdna4_icbe_id(&ctx);
    ctx.t_st_buf = rdna4_icbe_id(&ctx);
    ctx.t_p_sb_st = rdna4_icbe_id(&ctx);
    ctx.v_gid = rdna4_icbe_id(&ctx);
    for (int i = 0; i < 8; i++) ctx.v_buf[i] = rdna4_icbe_id(&ctx);

    rdna4_icbe_op(&ctx.types, 19, 2); rdna4_icbe_push(&ctx.types, ctx.t_void);
    rdna4_icbe_op(&ctx.types, 20, 2); rdna4_icbe_push(&ctx.types, ctx.t_bool);
    rdna4_icbe_op(&ctx.types, 21, 4); rdna4_icbe_push(&ctx.types, ctx.t_u32); rdna4_icbe_push(&ctx.types, 32); rdna4_icbe_push(&ctx.types, 0);
    rdna4_icbe_op(&ctx.types, 23, 4); rdna4_icbe_push(&ctx.types, ctx.t_v3u32); rdna4_icbe_push(&ctx.types, ctx.t_u32); rdna4_icbe_push(&ctx.types, 3);
    rdna4_icbe_op(&ctx.types, 33, 3); rdna4_icbe_push(&ctx.types, ctx.t_fn); rdna4_icbe_push(&ctx.types, ctx.t_void);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_in_v3u32); rdna4_icbe_push(&ctx.types, 1); rdna4_icbe_push(&ctx.types, ctx.t_v3u32);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_sb_u32); rdna4_icbe_push(&ctx.types, 12); rdna4_icbe_push(&ctx.types, ctx.t_u32);
    rdna4_icbe_op(&ctx.types, 29, 3); rdna4_icbe_push(&ctx.types, ctx.t_rt_u32); rdna4_icbe_push(&ctx.types, ctx.t_u32);
    rdna4_icbe_op(&ctx.types, 30, 3); rdna4_icbe_push(&ctx.types, ctx.t_st_buf); rdna4_icbe_push(&ctx.types, ctx.t_rt_u32);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_sb_st); rdna4_icbe_push(&ctx.types, 12); rdna4_icbe_push(&ctx.types, ctx.t_st_buf);

    rdna4_icbe_dec(&ctx.dec, ctx.v_gid, 11, 1, 28); // BuiltIn GlobalInvocationId
    rdna4_icbe_dec(&ctx.dec, ctx.t_rt_u32, 6, 1, 4); // ArrayStride 4
    rdna4_icbe_mdec(&ctx.dec, ctx.t_st_buf, 0, 35, 0); // Offset 0
    rdna4_icbe_dec(&ctx.dec, ctx.t_st_buf, 2, 0, 0);   // Block
    for (uint32_t i = 0; i < 8; i++) {
        rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 34, 1, 0);
        rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 33, 1, i);
        if (i < 3) rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 24, 0, 0); // NonWritable
        else rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 25, 0, 0);       // NonReadable
    }

    rdna4_icbe_op(&ctx.vars, 59, 4); rdna4_icbe_push(&ctx.vars, ctx.t_p_in_v3u32); rdna4_icbe_push(&ctx.vars, ctx.v_gid); rdna4_icbe_push(&ctx.vars, 1);
    for (int i = 0; i < 8; i++) {
        rdna4_icbe_op(&ctx.vars, 59, 4); rdna4_icbe_push(&ctx.vars, ctx.t_p_sb_st); rdna4_icbe_push(&ctx.vars, ctx.v_buf[i]); rdna4_icbe_push(&ctx.vars, 12);
    }

    uint32_t c0 = rdna4_icbe_const(&ctx, 0), c1 = rdna4_icbe_const(&ctx, 1), c2 = rdna4_icbe_const(&ctx, 2), c3 = rdna4_icbe_const(&ctx, 3);
    uint32_t c4 = rdna4_icbe_const(&ctx, 4), c16 = rdna4_icbe_const(&ctx, 16), c31 = rdna4_icbe_const(&ctx, 31);
    uint32_t c_64g_hi = rdna4_icbe_const(&ctx, 0x10u);
    uint32_t c_vs_str = rdna4_icbe_const(&ctx, RDNA4_ICB_VS_PARAMS_STRIDE / 4u);
    uint32_t c_ts_str = rdna4_icbe_const(&ctx, RDNA4_ICB_TESS_PARAMS_STRIDE / 4u);
    uint32_t c_tb_str = rdna4_icbe_const(&ctx, RDNA4_ICB_TABLE_V2_STRIDE / 4u);
    uint32_t c_slot_dw = rdna4_icbe_const(&ctx, RDNA4_ICB_SLOT_DWORDS);
    uint32_t c_64 = rdna4_icbe_const(&ctx, 64), c_128 = rdna4_icbe_const(&ctx, 128);
    uint32_t c_78 = rdna4_icbe_const(&ctx, 78);

    uint32_t b_entry = rdna4_icbe_id(&ctx), b_act = rdna4_icbe_id(&ctx), b_slot = rdna4_icbe_id(&ctx);
    uint32_t b_hdr_v = rdna4_icbe_id(&ctx), b_hdr_c = rdna4_icbe_id(&ctx), b_hdr_d = rdna4_icbe_id(&ctx);
    uint32_t b_emit = rdna4_icbe_id(&ctx), b_dl_h = rdna4_icbe_id(&ctx), b_dl_b = rdna4_icbe_id(&ctx);
    uint32_t b_dl_c = rdna4_icbe_id(&ctx), b_dl_d = rdna4_icbe_id(&ctx), b_ret = rdna4_icbe_id(&ctx);

    // Function main
    rdna4_icbe_op(&ctx.code, 54, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_void); rdna4_icbe_push(&ctx.code, fn_main); rdna4_icbe_push(&ctx.code, 0); rdna4_icbe_push(&ctx.code, ctx.t_fn);
    rdna4_icbe_lbl(&ctx, b_entry);

    uint32_t gid_v = rdna4_icbe_id(&ctx), k = rdna4_icbe_id(&ctx);
    rdna4_icbe_op(&ctx.code, 61, 4); rdna4_icbe_push(&ctx.code, ctx.t_v3u32); rdna4_icbe_push(&ctx.code, gid_v); rdna4_icbe_push(&ctx.code, ctx.v_gid);
    rdna4_icbe_op(&ctx.code, 81, 5); rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, k); rdna4_icbe_push(&ctx.code, gid_v); rdna4_icbe_push(&ctx.code, 0);

    uint32_t max_out = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 3);
    uint32_t k_in = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, max_out); // ULessThan
    rdna4_icbe_smerge(&ctx, b_ret);
    rdna4_icbe_bcond(&ctx, k_in, b_act, b_ret);

    // b_act: determine active range and output bases
    rdna4_icbe_lbl(&ctx, b_act);
    uint32_t dir_loc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 0);
    uint32_t dir_len = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 1);
    uint32_t use_ind = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 2);
    uint32_t inh_pipe = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 4);
    uint32_t inh_buf = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 5);
    uint32_t num_bkt = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 6);
    uint32_t ptok_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 8);
    uint32_t ptok_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 9);
    uint32_t pf_scale = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 15);
    uint32_t ind_loc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[2], 0);
    uint32_t ind_len = rdna4_icbe_ld_c(&ctx, ctx.v_buf[2], 1);
    uint32_t u_ind_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, use_ind, c0);
    uint32_t loc = rdna4_icbe_sel(&ctx, ctx.t_u32, u_ind_b, ind_loc, dir_loc);
    uint32_t rlen = rdna4_icbe_sel(&ctx, ctx.t_u32, u_ind_b, ind_len, dir_len);
    uint32_t max_cmd = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 1);
    uint32_t cmd_types = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 2);

    uint32_t c_len = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, rlen);
    uint32_t c_loc = rdna4_icbe_op2(&ctx, 178, ctx.t_bool, loc, max_cmd); // ULessThanEqual
    uint32_t rem_cmd = rdna4_icbe_op2(&ctx, 130, ctx.t_u32, max_cmd, loc);
    uint32_t c_rem = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, rem_cmd);
    uint32_t act0 = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, c_len, c_loc);
    uint32_t in_range = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, act0, c_rem);

    uint32_t vpbase = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_vs_str);
    uint32_t tpbase = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_ts_str);
    uint32_t tbbase = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_tb_str);

    rdna4_icbe_smerge(&ctx, b_emit);
    rdna4_icbe_bcond(&ctx, in_range, b_slot, b_emit);

    // b_slot: read slot[loc + k], validate draw, populate vs/tess params & v/f tables
    rdna4_icbe_lbl(&ctx, b_slot);
    uint32_t slot_idx = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, loc, k);
    uint32_t smul = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, slot_idx, c_slot_dw);
    uint32_t sbase = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c16, smul);

    uint32_t kind = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sbase);
    uint32_t prim = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c1));
    uint32_t itype = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c2));
    uint32_t sflags = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c3));
    uint32_t stok_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c4));
    uint32_t stok_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 5)));
    uint32_t scnt = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 8)));
    uint32_t sinst = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 9)));
    uint32_t sfirst = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 10)));
    uint32_t sbinst = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 11)));
    uint32_t sbvert = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 12)));
    uint32_t spcp = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 13)));
    uint32_t ststride = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 14)));
    uint32_t ibda_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 16)));
    uint32_t ibda_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 17)));
    uint32_t pbda_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 18)));
    uint32_t pbda_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 19)));
    uint32_t fbda_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 20)));
    uint32_t fbda_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 21)));

    // Validate draw
    uint32_t k_ge1 = rdna4_icbe_op2(&ctx, 174, ctx.t_bool, kind, c1);
    uint32_t k_le4 = rdna4_icbe_op2(&ctx, 178, ctx.t_bool, kind, c4);
    uint32_t k_ok = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, k_ge1, k_le4);
    uint32_t f_inv = rdna4_icbe_op2(&ctx, 199, ctx.t_u32, sflags, c2);
    uint32_t f_inv0 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, f_inv, c0);
    uint32_t inh_p_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, inh_pipe, c0);
    uint32_t f_ps = rdna4_icbe_op2(&ctx, 199, ctx.t_u32, sflags, c1);
    uint32_t f_ps1 = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, f_ps, c0);
    uint32_t pso_ok = rdna4_icbe_op2(&ctx, 166, ctx.t_bool, inh_p_b, f_ps1);
    uint32_t kind_m1 = rdna4_icbe_op2(&ctx, 130, ctx.t_u32, kind, c1);
    uint32_t kbit = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, c1, kind_m1); // ShiftLeftLogical
    uint32_t c_perm = rdna4_icbe_op2(&ctx, 199, ctx.t_u32, cmd_types, kbit);
    uint32_t c_perm1 = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, c_perm, c0);
    uint32_t nz_cnt = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, scnt, c0);
    uint32_t nz_inst = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, sinst, c0);
    uint32_t v01 = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, k_ok, f_inv0);
    uint32_t v23 = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, pso_ok, c_perm1);
    uint32_t v45 = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, nz_cnt, nz_inst);
    uint32_t s_valid = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 167, ctx.t_bool, v01, v23), v45);
    uint32_t is_tess = rdna4_icbe_op2(&ctx, 174, ctx.t_bool, kind, c3);
    uint32_t is_idx_g = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, kind, c2);
    uint32_t s_d2 = rdna4_icbe_sel(&ctx, ctx.t_u32, is_idx_g, c0, sfirst);
    uint32_t s_tok_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_p_b, ptok_lo, stok_lo);
    uint32_t s_tok_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_p_b, ptok_hi, stok_hi);

    // Populate out_vs_params[k] scalar fields (dwords 0..7)
    rdna4_icbe_st(&ctx, ctx.v_buf[4], vpbase, kind);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c1), itype);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c2), sbvert);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c3), prim);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c4), ibda_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 5)), ibda_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 6)), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 7)), c0);

    // Populate out_tess_params[k] header fields (dwords 0..15)
    uint32_t fb_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, fbda_lo, fbda_hi), c0);
    uint32_t pb_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, pbda_lo, pbda_hi), c0);
    uint32_t ib_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, ibda_lo, ibda_hi), c0);
    uint32_t fsz_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, fb_nz, c_64g_hi, c0);
    uint32_t psz_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, pb_nz, c_64g_hi, c0);
    uint32_t isz_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, ib_nz, c_64g_hi, c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], tpbase, fbda_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, c1), fbda_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, c2), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, c3), fsz_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, c4), rdna4_icbe_sel(&ctx, ctx.t_u32, fb_nz, ststride, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 5)), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 6)), pbda_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 7)), pbda_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 8)), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 9)), psz_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 10)), ibda_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 11)), ibda_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 12)), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 13)), isz_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 14)), pf_scale);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_const(&ctx, 15)), spcp);

    // Zero tail [31] of vs_params and tables, and loop s = 0..30 to copy tables & vb_bdas
    uint32_t inh_buf_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, inh_buf, c0);
    uint32_t s_var = rdna4_icbe_id(&ctx), s_next = rdna4_icbe_id(&ctx);
    rdna4_icbe_br(&ctx, b_hdr_v);

    rdna4_icbe_lbl(&ctx, b_hdr_v);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, s_var);
    rdna4_icbe_push(&ctx.code, c0); rdna4_icbe_push(&ctx.code, b_slot);
    rdna4_icbe_push(&ctx.code, s_next); rdna4_icbe_push(&ctx.code, b_hdr_c);
    uint32_t s_lt31 = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, s_var, c31);
    rdna4_icbe_lmerge(&ctx, b_hdr_d, b_hdr_c);
    uint32_t b_hdr_body = rdna4_icbe_id(&ctx);
    rdna4_icbe_bcond(&ctx, s_lt31, b_hdr_body, b_hdr_d);

    rdna4_icbe_lbl(&ctx, b_hdr_body);
    uint32_t s2 = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, s_var, c1);
    // Slot vertex_bda at sbase + 24 + 2*s, fragment_bda at sbase + 88 + 2*s
    uint32_t sv_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 24), s2));
    uint32_t sf_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 88), s2));
    uint32_t sv_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sv_off);
    uint32_t sv_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sv_off, c1));
    uint32_t sf_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sf_off);
    uint32_t sf_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sf_off, c1));

    // Parent v_table at cfg + 656 + 2*s (addr), 656+64+2*s (len), 656+128+2*s (acc); f_table at +848
    uint32_t pva_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 656), s2);
    uint32_t pvl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pva_off, c_64);
    uint32_t pvc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pva_off, c_128);
    uint32_t pfa_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 848), s2);
    uint32_t pfl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfa_off, c_64);
    uint32_t pfc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfa_off, c_128);

    uint32_t pv_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pva_off);
    uint32_t pv_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pva_off, c1));
    uint32_t pvl_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvl_off);
    uint32_t pvl_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvl_off, c1));
    uint32_t pvc_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvc_off);
    uint32_t pvc_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvc_off, c1));

    uint32_t pf_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pfa_off);
    uint32_t pf_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfa_off, c1));
    uint32_t pfl_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pfl_off);
    uint32_t pfl_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfl_off, c1));
    uint32_t pfc_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pfc_off);
    uint32_t pfc_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfc_off, c1));

    uint32_t sv_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, sv_lo, sv_hi), c0);
    uint32_t sf_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, sf_lo, sf_hi), c0);

    uint32_t ev_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pv_lo, sv_lo);
    uint32_t ev_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pv_hi, sv_hi);
    uint32_t evl_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvl_lo, c0);
    uint32_t evl_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvl_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, sv_nz, c_64g_hi, c0));
    uint32_t evc_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvc_lo, rdna4_icbe_sel(&ctx, ctx.t_u32, sv_nz, c3, c0));
    uint32_t evc_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvc_hi, c0);

    uint32_t ef_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pf_lo, sf_lo);
    uint32_t ef_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pf_hi, sf_hi);
    uint32_t efl_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfl_lo, c0);
    uint32_t efl_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfl_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, sf_nz, c_64g_hi, c0));
    uint32_t efc_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfc_lo, rdna4_icbe_sel(&ctx, ctx.t_u32, sf_nz, c3, c0));
    uint32_t efc_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfc_hi, c0);

    // Write out_v_table (v_buf[6]) and out_f_table (v_buf[7])
    uint32_t ta_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tbbase, s2);
    uint32_t tl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c_64);
    uint32_t tc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c_128);
    rdna4_icbe_st(&ctx, ctx.v_buf[6], ta_off, ev_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c1), ev_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[6], tl_off, evl_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tl_off, c1), evl_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[6], tc_off, evc_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tc_off, c1), evc_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], ta_off, ef_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c1), ef_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], tl_off, efl_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tl_off, c1), efl_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], tc_off, efc_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tc_off, c1), efc_hi);

    // Parent VB BDAs at cfg + 1040 + 2*s, parent VB sizes at cfg + 1104 + 2*s
    uint32_t pvb_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 1040), s2);
    uint32_t pvbs_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 1104), s2);
    uint32_t pvb_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvb_off);
    uint32_t pvb_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvb_off, c1));
    uint32_t pvbs_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvbs_off);
    uint32_t pvbs_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvbs_off, c1));
    uint32_t ovb_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvb_lo, sv_lo);
    uint32_t ovb_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvb_hi, sv_hi);
    uint32_t ovbs_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvbs_lo, c0);
    uint32_t ovbs_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvbs_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, sv_nz, c_64g_hi, c0));

    uint32_t vpv_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 8), s2));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], vpv_off, ovb_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpv_off, c1), ovb_hi);

    uint32_t tpv_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c16, s2));
    uint32_t tpvs_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c_78, s2));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], tpv_off, ovb_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpv_off, c1), ovb_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], tpvs_off, ovbs_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tpvs_off, c1), ovbs_hi);

    rdna4_icbe_br(&ctx, b_hdr_c);
    rdna4_icbe_lbl(&ctx, b_hdr_c);
    rdna4_icbe_op(&ctx.code, 128, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, s_next); rdna4_icbe_push(&ctx.code, s_var); rdna4_icbe_push(&ctx.code, c1);
    rdna4_icbe_br(&ctx, b_hdr_v);

    rdna4_icbe_lbl(&ctx, b_hdr_d);
    /* Zero [31] slots of out_vs_params, out_v_table, and out_f_table. */
    uint32_t vp31 = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 70));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], vp31, c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vp31, c1), c0);
    uint32_t t31_a = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tbbase, rdna4_icbe_const(&ctx, 62));
    uint32_t t31_l = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c_64);
    uint32_t t31_c = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c_128);
    for (int tv = 6; tv <= 7; tv++) {
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], t31_a, c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c1), c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], t31_l, c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_l, c1), c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], t31_c, c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_c, c1), c0);
    }
    rdna4_icbe_br(&ctx, b_emit);

    // b_emit: phi results across [b_act -> b_emit] vs [b_hdr_d -> b_emit], then emit num_buckets draw commands
    rdna4_icbe_lbl(&ctx, b_emit);
    uint32_t c_false_id = rdna4_icbe_id(&ctx);
    rdna4_icbe_op(&ctx.types, 42, 3); rdna4_icbe_push(&ctx.types, ctx.t_bool); rdna4_icbe_push(&ctx.types, c_false_id);
    uint32_t p_valid = rdna4_icbe_phi1(&ctx, ctx.t_bool, s_valid, b_hdr_d, c_false_id, b_act);
    uint32_t p_itess = rdna4_icbe_phi1(&ctx, ctx.t_bool, is_tess, b_hdr_d, c_false_id, b_act);
    uint32_t p_prim = rdna4_icbe_phi1(&ctx, ctx.t_u32, prim, b_hdr_d, c0, b_act);
    uint32_t p_tlo = rdna4_icbe_phi1(&ctx, ctx.t_u32, s_tok_lo, b_hdr_d, c0, b_act);
    uint32_t p_thi = rdna4_icbe_phi1(&ctx, ctx.t_u32, s_tok_hi, b_hdr_d, c0, b_act);
    uint32_t p_d0 = rdna4_icbe_phi1(&ctx, ctx.t_u32, scnt, b_hdr_d, c0, b_act);
    uint32_t p_d1 = rdna4_icbe_phi1(&ctx, ctx.t_u32, sinst, b_hdr_d, c0, b_act);
    uint32_t p_d2 = rdna4_icbe_phi1(&ctx, ctx.t_u32, s_d2, b_hdr_d, c0, b_act);
    uint32_t p_d3 = rdna4_icbe_phi1(&ctx, ctx.t_u32, sbinst, b_hdr_d, c0, b_act);

    uint32_t b_var = rdna4_icbe_id(&ctx), b_next = rdna4_icbe_id(&ctx);
    rdna4_icbe_br(&ctx, b_dl_h);
    rdna4_icbe_lbl(&ctx, b_dl_h);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, b_var);
    rdna4_icbe_push(&ctx.code, c0); rdna4_icbe_push(&ctx.code, b_emit);
    rdna4_icbe_push(&ctx.code, b_next); rdna4_icbe_push(&ctx.code, b_dl_c);
    uint32_t b_lt = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, b_var, num_bkt);
    rdna4_icbe_lmerge(&ctx, b_dl_d, b_dl_c);
    rdna4_icbe_bcond(&ctx, b_lt, b_dl_b, b_dl_d);

    rdna4_icbe_lbl(&ctx, b_dl_b);
    uint32_t b_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c16, rdna4_icbe_op2(&ctx, 196, ctx.t_u32, b_var, c2));
    uint32_t bt_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], b_off);
    uint32_t bt_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, b_off, c1));
    uint32_t bt_tess = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, b_off, c2));
    uint32_t bt_prim = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, b_off, c3));

    uint32_t eq_lo = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, p_tlo, bt_lo);
    uint32_t eq_hi = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, p_thi, bt_hi);
    uint32_t eq_tok = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, eq_lo, eq_hi);
    uint32_t bt_tess_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, bt_tess, c0);
    uint32_t not_itess = rdna4_icbe_op1(&ctx, 168, ctx.t_bool, p_itess); // LogicalNot
    uint32_t eq_prim = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, p_prim, bt_prim);
    uint32_t match_g = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, not_itess, eq_prim);
    uint32_t match_k = rdna4_icbe_sel(&ctx, ctx.t_bool, bt_tess_b, p_itess, match_g);
    uint32_t m0 = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, p_valid, eq_tok);
    uint32_t matched = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, m0, match_k);

    uint32_t draw_idx = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, num_bkt), b_var);
    uint32_t dbase = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, draw_idx, c2); // * 4 dwords
    rdna4_icbe_st(&ctx, ctx.v_buf[3], dbase, rdna4_icbe_sel(&ctx, ctx.t_u32, matched, p_d0, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dbase, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, matched, p_d1, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dbase, c2), rdna4_icbe_sel(&ctx, ctx.t_u32, matched, p_d2, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dbase, c3), rdna4_icbe_sel(&ctx, ctx.t_u32, matched, p_d3, c0));

    rdna4_icbe_br(&ctx, b_dl_c);
    rdna4_icbe_lbl(&ctx, b_dl_c);
    rdna4_icbe_op(&ctx.code, 128, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, b_next); rdna4_icbe_push(&ctx.code, b_var); rdna4_icbe_push(&ctx.code, c1);
    rdna4_icbe_br(&ctx, b_dl_h);

    rdna4_icbe_lbl(&ctx, b_dl_d);
    rdna4_icbe_br(&ctx, b_ret);
    rdna4_icbe_lbl(&ctx, b_ret);
    rdna4_icbe_op(&ctx.code, 253, 1);
    rdna4_icbe_op(&ctx.code, 56, 1);

    rdna4_icbe_buf_t spv = {0};
    rdna4_icbe_push(&spv, 0x07230203u);
    rdna4_icbe_push(&spv, 0x00010500u);
    rdna4_icbe_push(&spv, 0);
    rdna4_icbe_push(&spv, ctx.next_id);
    rdna4_icbe_push(&spv, 0);
    rdna4_icbe_op(&spv, 17, 2); rdna4_icbe_push(&spv, 1); // Capability Shader
    rdna4_icbe_op(&spv, 14, 3); rdna4_icbe_push(&spv, 0); rdna4_icbe_push(&spv, 1); // Logical GLSL450
    rdna4_icbe_op(&spv, 15, (uint16_t)(3 + 2 + 9));
    rdna4_icbe_push(&spv, 5); // GLCompute
    rdna4_icbe_push(&spv, fn_main);
    rdna4_icbe_str(&spv, "main");
    rdna4_icbe_push(&spv, ctx.v_gid);
    for (int i = 0; i < 8; i++) rdna4_icbe_push(&spv, ctx.v_buf[i]);
    rdna4_icbe_op(&spv, 16, 6);
    rdna4_icbe_push(&spv, fn_main); rdna4_icbe_push(&spv, 17); // LocalSize
    rdna4_icbe_push(&spv, 64); rdna4_icbe_push(&spv, 1); rdna4_icbe_push(&spv, 1);
    for (size_t i = 0; i < ctx.dec.len; i++) rdna4_icbe_push(&spv, ctx.dec.w[i]);
    for (size_t i = 0; i < ctx.types.len; i++) rdna4_icbe_push(&spv, ctx.types.w[i]);
    for (size_t i = 0; i < ctx.vars.len; i++) rdna4_icbe_push(&spv, ctx.vars.w[i]);
    for (size_t i = 0; i < ctx.code.len; i++) rdna4_icbe_push(&spv, ctx.code.w[i]);

    free(ctx.dec.w); free(ctx.types.w); free(ctx.vars.w); free(ctx.code.w);
    if (ctx.dec.oom || ctx.types.oom || ctx.vars.oom || ctx.code.oom || spv.oom) {
        free(spv.w); return 0;
    }
    *out_words = spv.w;
    *out_nwords = spv.len;
    return 1;
}

/* ---- DGC GPU compaction configs and SPIR-V 1.5 emitters ---- */

typedef struct {
    uint32_t direct_location;             /* +0  (dw 0) */
    uint32_t direct_length;               /* +4  (dw 1) */
    uint32_t use_indirect_range;          /* +8  (dw 2) */
    uint32_t max_output_slots;            /* +12 (dw 3) */
    uint32_t inherit_pipeline;            /* +16 (dw 4) */
    uint32_t inherit_buffers;             /* +20 (dw 5) */
    uint32_t num_buckets;                 /* +24 (dw 6): up to 4096 via separate buckets SSBO */
    uint32_t token_stride_dwords;         /* +28 (dw 7) */
    uint64_t parent_pipeline_token;       /* +32 (dw 8..9) */
    uint64_t ktable_base_bda;             /* +40 (dw 10..11) */
    uint32_t ies_offset_dwords;           /* +48 (dw 12) */
    uint32_t pc_offset_dwords;            /* +52 (dw 13) */
    uint32_t disp_offset_dwords;          /* +56 (dw 14) */
    uint32_t has_push_const;              /* +60 (dw 15) */
    rdna4_buffer_table parent_k_table;    /* +64 (dw 16..207) */
} rdna4_icb_dgc_compute_cfg_t;

typedef struct {
    uint32_t direct_location;             /* +0  (dw 0) */
    uint32_t direct_length;               /* +4  (dw 1) */
    uint32_t use_indirect_range;          /* +8  (dw 2) */
    uint32_t max_output_slots;            /* +12 (dw 3) */
    uint32_t inherit_pipeline;            /* +16 (dw 4) */
    uint32_t inherit_buffers;             /* +20 (dw 5) */
    uint32_t num_buckets;                 /* +24 (dw 6) */
    uint32_t ordered_mode;                /* +28 (dw 7): 1=1:1 slot order (nb==1), 0=compact per bucket */
    uint64_t parent_pipeline_token;       /* +32 (dw 8..9) */
    uint64_t vtable_base_bda;             /* +40 (dw 10..11) */
    uint64_t ftable_base_bda;             /* +48 (dw 12..13) */
    uint64_t vsparams_base_bda;           /* +56 (dw 14..15) */
    uint32_t token_stride_dwords;         /* +64 (dw 16) */
    uint32_t draw_kind;                   /* +68 (dw 17): 0=direct, 1=indexed */
    uint32_t has_push_const;              /* +72 (dw 18): 0=none, 1=3x BDA (6 dw), 2=slotIdx (1 dw) */
    uint32_t has_index_buffer;            /* +76 (dw 19) */
    uint32_t pc_offset_dwords;            /* +80 (dw 20) */
    uint32_t ib_offset_dwords;            /* +84 (dw 21) */
    uint32_t draw_offset_dwords;          /* +88 (dw 22) */
    uint32_t _pad0;                       /* +92 (dw 23) */
    rdna4_icb_bucket_t buckets[RDNA4_ICB_MAX_EXPAND_BUCKETS]; /* +96 (dw 24..663) */
    rdna4_buffer_table parent_v_table;    /* +2656 (dw 664..855) */
    rdna4_buffer_table parent_f_table;    /* +3424 (dw 856..1047) */
    uint64_t parent_vb_bda[32];           /* +4192 (dw 1048..1111) */
} rdna4_icb_dgc_render_cfg_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(rdna4_icb_dgc_compute_cfg_t) == 832, "rdna4_icb_dgc_compute_cfg_t must be 832 bytes");
_Static_assert(offsetof(rdna4_icb_dgc_compute_cfg_t, ktable_base_bda) == 40, "dgc compute ktable_base_bda offset");
_Static_assert(offsetof(rdna4_icb_dgc_compute_cfg_t, parent_k_table) == 64, "dgc compute parent_k_table offset");
_Static_assert(sizeof(rdna4_icb_dgc_render_cfg_t) == 4448, "rdna4_icb_dgc_render_cfg_t must be 4448 bytes");
_Static_assert(offsetof(rdna4_icb_dgc_render_cfg_t, buckets) == 96, "dgc render buckets offset");
_Static_assert(offsetof(rdna4_icb_dgc_render_cfg_t, parent_v_table) == 2656, "dgc render parent_v_table offset");
_Static_assert(offsetof(rdna4_icb_dgc_render_cfg_t, parent_f_table) == 3424, "dgc render parent_f_table offset");
_Static_assert(offsetof(rdna4_icb_dgc_render_cfg_t, parent_vb_bda) == 4192, "dgc render parent_vb_bda offset");
#endif

static inline uint32_t rdna4_icbe_atomic_add(rdna4_icbe_ctx_t *k, uint32_t var_id, uint32_t idx_id, uint32_t val_id) {
    uint32_t ac = rdna4_icbe_id(k), res = rdna4_icbe_id(k);
    uint32_t c0 = rdna4_icbe_const(k, 0u);
    uint32_t c1 = rdna4_icbe_const(k, 1u);
    rdna4_icbe_op(&k->code, 65, 6);
    rdna4_icbe_push(&k->code, k->t_p_sb_u32); rdna4_icbe_push(&k->code, ac);
    rdna4_icbe_push(&k->code, var_id); rdna4_icbe_push(&k->code, c0); rdna4_icbe_push(&k->code, idx_id);
    rdna4_icbe_op(&k->code, 234, 7); /* OpAtomicIAdd: scope=Device(1), sem=None(0) */
    rdna4_icbe_push(&k->code, k->t_u32); rdna4_icbe_push(&k->code, res);
    rdna4_icbe_push(&k->code, ac); rdna4_icbe_push(&k->code, c1);
    rdna4_icbe_push(&k->code, c0); rdna4_icbe_push(&k->code, val_id);
    return res;
}

/* Compute DGC compactor (set 0, 7 SSBOs):
 *  0: icbBacking (RO), 1: rdna4_icb_dgc_compute_cfg_t (RO), 2: indirectRange (RO),
 *  3: outDgcStream (WO), 4: outKTable (WO), 5: outCounter[4] (RW, [0]=activeCount),
 *  6: buckets rdna4_icb_compute_bucket_t[num_buckets] (RO). */
static inline int rdna4_icb_emit_compute_dgc_pack_spv(uint32_t **out_words, size_t *out_nwords) {
    if (!out_words || !out_nwords) return 0;
    rdna4_icbe_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.next_id = 1u;

    uint32_t fn_main = rdna4_icbe_id(&ctx);
    ctx.t_void = rdna4_icbe_id(&ctx);
    ctx.t_bool = rdna4_icbe_id(&ctx);
    ctx.t_u32 = rdna4_icbe_id(&ctx);
    ctx.t_v3u32 = rdna4_icbe_id(&ctx);
    ctx.t_fn = rdna4_icbe_id(&ctx);
    ctx.t_p_in_v3u32 = rdna4_icbe_id(&ctx);
    ctx.t_p_sb_u32 = rdna4_icbe_id(&ctx);
    ctx.t_rt_u32 = rdna4_icbe_id(&ctx);
    ctx.t_st_buf = rdna4_icbe_id(&ctx);
    ctx.t_p_sb_st = rdna4_icbe_id(&ctx);
    ctx.v_gid = rdna4_icbe_id(&ctx);
    for (int i = 0; i < 7; i++) ctx.v_buf[i] = rdna4_icbe_id(&ctx);

    rdna4_icbe_op(&ctx.types, 19, 2); rdna4_icbe_push(&ctx.types, ctx.t_void);
    rdna4_icbe_op(&ctx.types, 20, 2); rdna4_icbe_push(&ctx.types, ctx.t_bool);
    rdna4_icbe_op(&ctx.types, 21, 4); rdna4_icbe_push(&ctx.types, ctx.t_u32); rdna4_icbe_push(&ctx.types, 32u); rdna4_icbe_push(&ctx.types, 0u);
    rdna4_icbe_op(&ctx.types, 23, 4); rdna4_icbe_push(&ctx.types, ctx.t_v3u32); rdna4_icbe_push(&ctx.types, ctx.t_u32); rdna4_icbe_push(&ctx.types, 3u);
    rdna4_icbe_op(&ctx.types, 33, 3); rdna4_icbe_push(&ctx.types, ctx.t_fn); rdna4_icbe_push(&ctx.types, ctx.t_void);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_in_v3u32); rdna4_icbe_push(&ctx.types, 1u); rdna4_icbe_push(&ctx.types, ctx.t_v3u32);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_sb_u32); rdna4_icbe_push(&ctx.types, 12u); rdna4_icbe_push(&ctx.types, ctx.t_u32);
    rdna4_icbe_op(&ctx.types, 29, 3); rdna4_icbe_push(&ctx.types, ctx.t_rt_u32); rdna4_icbe_push(&ctx.types, ctx.t_u32);
    rdna4_icbe_op(&ctx.types, 30, 3); rdna4_icbe_push(&ctx.types, ctx.t_st_buf); rdna4_icbe_push(&ctx.types, ctx.t_rt_u32);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_sb_st); rdna4_icbe_push(&ctx.types, 12u); rdna4_icbe_push(&ctx.types, ctx.t_st_buf);

    rdna4_icbe_dec(&ctx.dec, ctx.v_gid, 11u, 1, 28u);
    rdna4_icbe_dec(&ctx.dec, ctx.t_rt_u32, 6u, 1, 4u);
    rdna4_icbe_mdec(&ctx.dec, ctx.t_st_buf, 0u, 35u, 0u);
    rdna4_icbe_dec(&ctx.dec, ctx.t_st_buf, 2u, 0, 0u);
    for (uint32_t i = 0; i < 7u; i++) {
        rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 34u, 1, 0u);
        rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 33u, 1, i);
        if (i <= 2u || i == 6u) rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 24u, 0, 0u);
        else if (i == 3u || i == 4u) rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 25u, 0, 0u);
    }

    rdna4_icbe_op(&ctx.vars, 59, 4); rdna4_icbe_push(&ctx.vars, ctx.t_p_in_v3u32); rdna4_icbe_push(&ctx.vars, ctx.v_gid); rdna4_icbe_push(&ctx.vars, 1u);
    for (int i = 0; i < 7; i++) {
        rdna4_icbe_op(&ctx.vars, 59, 4); rdna4_icbe_push(&ctx.vars, ctx.t_p_sb_st); rdna4_icbe_push(&ctx.vars, ctx.v_buf[i]); rdna4_icbe_push(&ctx.vars, 12u);
    }

    uint32_t c0 = rdna4_icbe_const(&ctx, 0u), c1 = rdna4_icbe_const(&ctx, 1u), c2 = rdna4_icbe_const(&ctx, 2u);
    uint32_t c3 = rdna4_icbe_const(&ctx, 3u), c4 = rdna4_icbe_const(&ctx, 4u), c5 = rdna4_icbe_const(&ctx, 5u);
    uint32_t c6 = rdna4_icbe_const(&ctx, 6u), c16 = rdna4_icbe_const(&ctx, 16u), c31 = rdna4_icbe_const(&ctx, 31u);
    uint32_t c32 = rdna4_icbe_const(&ctx, 32u), c_64 = rdna4_icbe_const(&ctx, 64u), c_128 = rdna4_icbe_const(&ctx, 128u);
    uint32_t c_magic = rdna4_icbe_const(&ctx, RDNA4_ICB_MAGIC);
    uint32_t c_64g_hi = rdna4_icbe_const(&ctx, 0x10u);
    uint32_t c_tb_str = rdna4_icbe_const(&ctx, RDNA4_ICB_TABLE_V2_STRIDE / 4u);
    uint32_t c_tb_bytes = rdna4_icbe_const(&ctx, RDNA4_ICB_TABLE_V2_STRIDE);
    uint32_t c_slot_dw = rdna4_icbe_const(&ctx, RDNA4_ICB_SLOT_DWORDS);
    uint32_t c_none = rdna4_icbe_const(&ctx, UINT32_MAX);

    uint32_t b_entry = rdna4_icbe_id(&ctx), b_act = rdna4_icbe_id(&ctx), b_act_end = rdna4_icbe_id(&ctx);
    uint32_t b_slot = rdna4_icbe_id(&ctx), b_slot_end = rdna4_icbe_id(&ctx);
    uint32_t b_ml_h = rdna4_icbe_id(&ctx), b_ml_b = rdna4_icbe_id(&ctx), b_ml_c = rdna4_icbe_id(&ctx), b_ml_d = rdna4_icbe_id(&ctx);
    uint32_t b_pack = rdna4_icbe_id(&ctx), b_pack_end = rdna4_icbe_id(&ctx);
    uint32_t b_kt_h = rdna4_icbe_id(&ctx), b_kt_b = rdna4_icbe_id(&ctx), b_kt_c = rdna4_icbe_id(&ctx), b_kt_d = rdna4_icbe_id(&ctx);
    uint32_t b_pc = rdna4_icbe_id(&ctx), b_pc_end = rdna4_icbe_id(&ctx);
    uint32_t b_ret = rdna4_icbe_id(&ctx);

    rdna4_icbe_op(&ctx.code, 54, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_void); rdna4_icbe_push(&ctx.code, fn_main); rdna4_icbe_push(&ctx.code, 0u); rdna4_icbe_push(&ctx.code, ctx.t_fn);
    rdna4_icbe_lbl(&ctx, b_entry);

    uint32_t gid_v = rdna4_icbe_id(&ctx), k = rdna4_icbe_id(&ctx);
    rdna4_icbe_op(&ctx.code, 61, 4); rdna4_icbe_push(&ctx.code, ctx.t_v3u32); rdna4_icbe_push(&ctx.code, gid_v); rdna4_icbe_push(&ctx.code, ctx.v_gid);
    rdna4_icbe_op(&ctx.code, 81, 5); rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, k); rdna4_icbe_push(&ctx.code, gid_v); rdna4_icbe_push(&ctx.code, 0u);

    uint32_t max_out = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 3u);
    uint32_t k_in = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, max_out);
    rdna4_icbe_smerge(&ctx, b_ret);
    rdna4_icbe_bcond(&ctx, k_in, b_act, b_ret);

    rdna4_icbe_lbl(&ctx, b_act);
    uint32_t dir_loc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 0u);
    uint32_t dir_len = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 1u);
    uint32_t use_ind = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 2u);
    uint32_t inh_pipe = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 4u);
    uint32_t inh_buf = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 5u);
    uint32_t num_bkt = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 6u);
    uint32_t tok_str = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 7u);
    uint32_t ptok_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 8u);
    uint32_t ptok_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 9u);
    uint32_t kbase_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 10u);
    uint32_t kbase_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 11u);
    uint32_t ies_off = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 12u);
    uint32_t pc_off = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 13u);
    uint32_t disp_off = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 14u);
    uint32_t has_pc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 15u);

    uint32_t ind_loc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[2], 0u);
    uint32_t ind_len = rdna4_icbe_ld_c(&ctx, ctx.v_buf[2], 1u);
    uint32_t u_ind_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, use_ind, c0);
    uint32_t loc = rdna4_icbe_sel(&ctx, ctx.t_u32, u_ind_b, ind_loc, dir_loc);
    uint32_t rlen = rdna4_icbe_sel(&ctx, ctx.t_u32, u_ind_b, ind_len, dir_len);
    uint32_t magic = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 0u);
    uint32_t max_cmd = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 1u);
    uint32_t cmd_types = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 2u);

    uint32_t mag_ok = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, magic, c_magic);
    uint32_t c_len = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, rlen);
    uint32_t c_loc = rdna4_icbe_op2(&ctx, 178, ctx.t_bool, loc, max_cmd);
    uint32_t rem_cmd = rdna4_icbe_op2(&ctx, 130, ctx.t_u32, max_cmd, loc);
    uint32_t c_rem = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, rem_cmd);
    uint32_t in_range = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, mag_ok, c_len),
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, c_loc, c_rem));

    rdna4_icbe_smerge(&ctx, b_act_end);
    rdna4_icbe_bcond(&ctx, in_range, b_slot, b_act_end);

    rdna4_icbe_lbl(&ctx, b_slot);
    uint32_t slot_idx = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, loc, k);
    uint32_t sbase = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c16, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, slot_idx, c_slot_dw));
    uint32_t kind = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sbase);
    uint32_t sflags = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c3));
    uint32_t stok_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c4));
    uint32_t stok_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c5));
    uint32_t gx = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 8u)));
    uint32_t gy = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 9u)));
    uint32_t gz = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 10u)));
    uint32_t tx = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 11u)));
    uint32_t ty = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 12u)));
    uint32_t tz = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 13u)));

    uint32_t is_tg = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, kind, c5);
    uint32_t is_th = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, kind, c6);
    uint32_t k_ok = rdna4_icbe_op2(&ctx, 166, ctx.t_bool, is_tg, is_th);
    uint32_t f_inv0 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, sflags, c2), c0);
    uint32_t inh_p_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, inh_pipe, c0);
    uint32_t f_ps1 = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, sflags, c1), c0);
    uint32_t pso_ok = rdna4_icbe_op2(&ctx, 166, ctx.t_bool, inh_p_b, f_ps1);
    uint32_t cbit = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th, c_64, c32);
    uint32_t c_perm1 = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, cmd_types, cbit), c0);
    uint32_t g_nz = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 171, ctx.t_bool, gx, c0), rdna4_icbe_op2(&ctx, 171, ctx.t_bool, gy, c0)),
        rdna4_icbe_op2(&ctx, 171, ctx.t_bool, gz, c0));
    uint32_t t_nz = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 171, ctx.t_bool, tx, c0), rdna4_icbe_op2(&ctx, 171, ctx.t_bool, ty, c0)),
        rdna4_icbe_op2(&ctx, 171, ctx.t_bool, tz, c0));
    uint32_t s_valid = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 167, ctx.t_bool, k_ok, f_inv0), rdna4_icbe_op2(&ctx, 167, ctx.t_bool, pso_ok, c_perm1)),
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, g_nz, t_nz));

    uint32_t s_tok_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_p_b, ptok_lo, stok_lo);
    uint32_t s_tok_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_p_b, ptok_hi, stok_hi);

    rdna4_icbe_smerge(&ctx, b_slot_end);
    rdna4_icbe_bcond(&ctx, s_valid, b_ml_h, b_slot_end);

    /* Single-pass scan over buckets[0..num_buckets-1] in buf[6] (8 dwords/bucket) */
    uint32_t bi = rdna4_icbe_id(&ctx), bi_next = rdna4_icbe_id(&ctx);
    uint32_t ex_i = rdna4_icbe_id(&ctx), ex_next = rdna4_icbe_id(&ctx);
    uint32_t fb_i = rdna4_icbe_id(&ctx), fb_next = rdna4_icbe_id(&ctx);
    rdna4_icbe_lbl(&ctx, b_ml_h);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, bi);
    rdna4_icbe_push(&ctx.code, c0); rdna4_icbe_push(&ctx.code, b_slot);
    rdna4_icbe_push(&ctx.code, bi_next); rdna4_icbe_push(&ctx.code, b_ml_c);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, ex_i);
    rdna4_icbe_push(&ctx.code, c_none); rdna4_icbe_push(&ctx.code, b_slot);
    rdna4_icbe_push(&ctx.code, ex_next); rdna4_icbe_push(&ctx.code, b_ml_c);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, fb_i);
    rdna4_icbe_push(&ctx.code, c_none); rdna4_icbe_push(&ctx.code, b_slot);
    rdna4_icbe_push(&ctx.code, fb_next); rdna4_icbe_push(&ctx.code, b_ml_c);
    uint32_t bi_lt = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, bi, num_bkt);
    rdna4_icbe_lmerge(&ctx, b_ml_d, b_ml_c);
    rdna4_icbe_bcond(&ctx, bi_lt, b_ml_b, b_ml_d);

    rdna4_icbe_lbl(&ctx, b_ml_b);
    uint32_t boff = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, bi, c3);
    uint32_t bt_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[6], boff);
    uint32_t bt_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c1));
    uint32_t blx = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c2));
    uint32_t bly = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c3));
    uint32_t blz = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c4));
    uint32_t bflg = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c5));

    uint32_t tok_eq = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 170, ctx.t_bool, s_tok_lo, bt_lo),
        rdna4_icbe_op2(&ctx, 170, ctx.t_bool, s_tok_hi, bt_hi));
    uint32_t tg_eq = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 170, ctx.t_bool, tx, blx), rdna4_icbe_op2(&ctx, 170, ctx.t_bool, ty, bly)),
        rdna4_icbe_op2(&ctx, 170, ctx.t_bool, tz, blz));
    uint32_t ex_empty = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, ex_i, c_none);
    uint32_t ex_hit = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, ex_empty, rdna4_icbe_op2(&ctx, 167, ctx.t_bool, tok_eq, tg_eq));
    rdna4_icbe_op(&ctx.code, 169, 6);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, ex_next);
    rdna4_icbe_push(&ctx.code, ex_hit); rdna4_icbe_push(&ctx.code, bi); rdna4_icbe_push(&ctx.code, ex_i);

    uint32_t fb_empty = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, fb_i, c_none);
    uint32_t fb_ok = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, bflg, c1), c0);
    uint32_t fb_hit = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, fb_empty, is_th),
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, tok_eq, fb_ok));
    rdna4_icbe_op(&ctx.code, 169, 6);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, fb_next);
    rdna4_icbe_push(&ctx.code, fb_hit); rdna4_icbe_push(&ctx.code, bi); rdna4_icbe_push(&ctx.code, fb_i);
    rdna4_icbe_br(&ctx, b_ml_c);

    rdna4_icbe_lbl(&ctx, b_ml_c);
    rdna4_icbe_op(&ctx.code, 128, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, bi_next); rdna4_icbe_push(&ctx.code, bi); rdna4_icbe_push(&ctx.code, c1);
    rdna4_icbe_br(&ctx, b_ml_h);

    rdna4_icbe_lbl(&ctx, b_ml_d);
    uint32_t has_ex = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, ex_i, c_none);
    uint32_t chosen = rdna4_icbe_sel(&ctx, ctx.t_u32, has_ex, ex_i, fb_i);
    uint32_t matched = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, chosen, c_none);
    rdna4_icbe_smerge(&ctx, b_pack_end);
    rdna4_icbe_bcond(&ctx, matched, b_pack, b_pack_end);

    /* b_pack: populate outKTable[k] and emit compacted DGC token entry */
    rdna4_icbe_lbl(&ctx, b_pack);
    uint32_t tbbase = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_tb_str);
    uint32_t inh_buf_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, inh_buf, c0);
    uint32_t s_var = rdna4_icbe_id(&ctx), s_next = rdna4_icbe_id(&ctx);
    rdna4_icbe_br(&ctx, b_kt_h);

    rdna4_icbe_lbl(&ctx, b_kt_h);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, s_var);
    rdna4_icbe_push(&ctx.code, c0); rdna4_icbe_push(&ctx.code, b_pack);
    rdna4_icbe_push(&ctx.code, s_next); rdna4_icbe_push(&ctx.code, b_kt_c);
    uint32_t s_lt31 = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, s_var, c31);
    rdna4_icbe_lmerge(&ctx, b_kt_d, b_kt_c);
    rdna4_icbe_bcond(&ctx, s_lt31, b_kt_b, b_kt_d);

    rdna4_icbe_lbl(&ctx, b_kt_b);
    uint32_t s2 = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, s_var, c1);
    uint32_t sk_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 24u), s2));
    uint32_t sk_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sk_off);
    uint32_t sk_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sk_off, c1));
    uint32_t pka_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c16, s2);
    uint32_t pkl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pka_off, c_64);
    uint32_t pkc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pka_off, c_128);
    uint32_t pk_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pka_off);
    uint32_t pk_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pka_off, c1));
    uint32_t pkl_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pkl_off);
    uint32_t pkl_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pkl_off, c1));
    uint32_t pkc_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pkc_off);
    uint32_t pkc_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pkc_off, c1));

    uint32_t sk_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, sk_lo, sk_hi), c0);
    uint32_t ta_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tbbase, s2);
    uint32_t tl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c_64);
    uint32_t tc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c_128);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], ta_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pk_lo, sk_lo));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pk_hi, sk_hi));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], tl_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pkl_lo, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tl_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pkl_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, sk_nz, c_64g_hi, c0)));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], tc_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pkc_lo, rdna4_icbe_sel(&ctx, ctx.t_u32, sk_nz, c3, c0)));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tc_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pkc_hi, c0));
    rdna4_icbe_br(&ctx, b_kt_c);

    rdna4_icbe_lbl(&ctx, b_kt_c);
    rdna4_icbe_op(&ctx.code, 128, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, s_next); rdna4_icbe_push(&ctx.code, s_var); rdna4_icbe_push(&ctx.code, c1);
    rdna4_icbe_br(&ctx, b_kt_h);

    rdna4_icbe_lbl(&ctx, b_kt_d);
    uint32_t atx = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th, gx, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, gx, tx));
    uint32_t aty = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th, gy, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, gy, ty));
    uint32_t atz = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th, gz, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, gz, tz));
    uint32_t t31_a = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tbbase, rdna4_icbe_const(&ctx, 62u));
    uint32_t t31_l = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c_64);
    uint32_t t31_c = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c_128);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], t31_a, atx);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c1), aty);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], t31_l, atz);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_l, c1), sflags);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], t31_c, c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_c, c1), c0);

    uint32_t c_boff = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, chosen, c3);
    uint32_t clx = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c_boff, c2));
    uint32_t cly = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c_boff, c3));
    uint32_t clz = rdna4_icbe_ld(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c_boff, c4));
    uint32_t slx = rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 171, ctx.t_bool, clx, c0), clx, c1);
    uint32_t sly = rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 171, ctx.t_bool, cly, c0), cly, c1);
    uint32_t slz = rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 171, ctx.t_bool, clz, c0), clz, c1);
    uint32_t ox = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th,
        rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_op2(&ctx, 134, ctx.t_u32, rdna4_icbe_op2(&ctx, 130, ctx.t_u32, gx, c1), slx), c1), gx);
    uint32_t oy = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th,
        rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_op2(&ctx, 134, ctx.t_u32, rdna4_icbe_op2(&ctx, 130, ctx.t_u32, gy, c1), sly), c1), gy);
    uint32_t oz = rdna4_icbe_sel(&ctx, ctx.t_u32, is_th,
        rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_op2(&ctx, 134, ctx.t_u32, rdna4_icbe_op2(&ctx, 130, ctx.t_u32, gz, c1), slz), c1), gz);

    uint32_t seq = rdna4_icbe_atomic_add(&ctx, ctx.v_buf[5], c0, c1);
    uint32_t dgc_base = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, seq, tok_str);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, ies_off), chosen);

    uint32_t has_pc_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, has_pc, c0);
    rdna4_icbe_smerge(&ctx, b_pc_end);
    rdna4_icbe_bcond(&ctx, has_pc_b, b_pc, b_pc_end);

    rdna4_icbe_lbl(&ctx, b_pc);
    uint32_t kb_off = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_tb_bytes);
    uint32_t kb_lo = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, kbase_lo, kb_off);
    uint32_t kb_cy = rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 176, ctx.t_bool, kb_lo, kbase_lo), c1, c0);
    uint32_t kb_hi = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, kbase_hi, kb_cy);
    uint32_t pc_dst = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, pc_off);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], pc_dst, kb_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pc_dst, c1), kb_hi);
    rdna4_icbe_br(&ctx, b_pc_end);

    rdna4_icbe_lbl(&ctx, b_pc_end);
    uint32_t dp_dst = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, disp_off);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], dp_dst, ox);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dp_dst, c1), oy);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dp_dst, c2), oz);
    rdna4_icbe_br(&ctx, b_pack_end);

    rdna4_icbe_lbl(&ctx, b_pack_end);
    rdna4_icbe_br(&ctx, b_slot_end);
    rdna4_icbe_lbl(&ctx, b_slot_end);
    rdna4_icbe_br(&ctx, b_act_end);
    rdna4_icbe_lbl(&ctx, b_act_end);
    rdna4_icbe_br(&ctx, b_ret);
    rdna4_icbe_lbl(&ctx, b_ret);
    rdna4_icbe_op(&ctx.code, 253, 1);
    rdna4_icbe_op(&ctx.code, 56, 1);

    rdna4_icbe_buf_t spv = {0};
    rdna4_icbe_push(&spv, 0x07230203u);
    rdna4_icbe_push(&spv, 0x00010500u);
    rdna4_icbe_push(&spv, 0u);
    rdna4_icbe_push(&spv, ctx.next_id);
    rdna4_icbe_push(&spv, 0u);
    rdna4_icbe_op(&spv, 17, 2); rdna4_icbe_push(&spv, 1u);
    rdna4_icbe_op(&spv, 14, 3); rdna4_icbe_push(&spv, 0u); rdna4_icbe_push(&spv, 1u);
    rdna4_icbe_op(&spv, 15, (uint16_t)(3u + 2u + 8u));
    rdna4_icbe_push(&spv, 5u);
    rdna4_icbe_push(&spv, fn_main);
    rdna4_icbe_str(&spv, "main");
    rdna4_icbe_push(&spv, ctx.v_gid);
    for (int i = 0; i < 7; i++) rdna4_icbe_push(&spv, ctx.v_buf[i]);
    rdna4_icbe_op(&spv, 16, 6);
    rdna4_icbe_push(&spv, fn_main); rdna4_icbe_push(&spv, 17u);
    rdna4_icbe_push(&spv, 64u); rdna4_icbe_push(&spv, 1u); rdna4_icbe_push(&spv, 1u);
    for (size_t i = 0; i < ctx.dec.len; i++) rdna4_icbe_push(&spv, ctx.dec.w[i]);
    for (size_t i = 0; i < ctx.types.len; i++) rdna4_icbe_push(&spv, ctx.types.w[i]);
    for (size_t i = 0; i < ctx.vars.len; i++) rdna4_icbe_push(&spv, ctx.vars.w[i]);
    for (size_t i = 0; i < ctx.code.len; i++) rdna4_icbe_push(&spv, ctx.code.w[i]);

    free(ctx.dec.w); free(ctx.types.w); free(ctx.vars.w); free(ctx.code.w);
    if (ctx.dec.oom || ctx.types.oom || ctx.vars.oom || ctx.code.oom || spv.oom) {
        free(spv.w); return 0;
    }
    *out_words = spv.w;
    *out_nwords = spv.len;
    return 1;
}

/* Render DGC compactor (set 0, 8 SSBOs):
 *  0: icbBacking (RO), 1: rdna4_icb_dgc_render_cfg_t (RO), 2: indirectRange (RO),
 *  3: outDgcStream (WO, num_buckets * max_output_slots * token_stride_dwords),
 *  4: outVsParams (WO), 5: outVTable (WO), 6: outFTable (WO),
 *  7: outBucketCounts[num_buckets] (RW, atomic per-bucket sequence count). */
static inline int rdna4_icb_emit_render_dgc_pack_spv(uint32_t **out_words, size_t *out_nwords) {
    if (!out_words || !out_nwords) return 0;
    rdna4_icbe_ctx_t ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.next_id = 1u;

    uint32_t fn_main = rdna4_icbe_id(&ctx);
    ctx.t_void = rdna4_icbe_id(&ctx);
    ctx.t_bool = rdna4_icbe_id(&ctx);
    ctx.t_u32 = rdna4_icbe_id(&ctx);
    ctx.t_v3u32 = rdna4_icbe_id(&ctx);
    ctx.t_fn = rdna4_icbe_id(&ctx);
    ctx.t_p_in_v3u32 = rdna4_icbe_id(&ctx);
    ctx.t_p_sb_u32 = rdna4_icbe_id(&ctx);
    ctx.t_rt_u32 = rdna4_icbe_id(&ctx);
    ctx.t_st_buf = rdna4_icbe_id(&ctx);
    ctx.t_p_sb_st = rdna4_icbe_id(&ctx);
    ctx.v_gid = rdna4_icbe_id(&ctx);
    for (int i = 0; i < 8; i++) ctx.v_buf[i] = rdna4_icbe_id(&ctx);

    rdna4_icbe_op(&ctx.types, 19, 2); rdna4_icbe_push(&ctx.types, ctx.t_void);
    rdna4_icbe_op(&ctx.types, 20, 2); rdna4_icbe_push(&ctx.types, ctx.t_bool);
    rdna4_icbe_op(&ctx.types, 21, 4); rdna4_icbe_push(&ctx.types, ctx.t_u32); rdna4_icbe_push(&ctx.types, 32u); rdna4_icbe_push(&ctx.types, 0u);
    rdna4_icbe_op(&ctx.types, 23, 4); rdna4_icbe_push(&ctx.types, ctx.t_v3u32); rdna4_icbe_push(&ctx.types, ctx.t_u32); rdna4_icbe_push(&ctx.types, 3u);
    rdna4_icbe_op(&ctx.types, 33, 3); rdna4_icbe_push(&ctx.types, ctx.t_fn); rdna4_icbe_push(&ctx.types, ctx.t_void);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_in_v3u32); rdna4_icbe_push(&ctx.types, 1u); rdna4_icbe_push(&ctx.types, ctx.t_v3u32);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_sb_u32); rdna4_icbe_push(&ctx.types, 12u); rdna4_icbe_push(&ctx.types, ctx.t_u32);
    rdna4_icbe_op(&ctx.types, 29, 3); rdna4_icbe_push(&ctx.types, ctx.t_rt_u32); rdna4_icbe_push(&ctx.types, ctx.t_u32);
    rdna4_icbe_op(&ctx.types, 30, 3); rdna4_icbe_push(&ctx.types, ctx.t_st_buf); rdna4_icbe_push(&ctx.types, ctx.t_rt_u32);
    rdna4_icbe_op(&ctx.types, 32, 4); rdna4_icbe_push(&ctx.types, ctx.t_p_sb_st); rdna4_icbe_push(&ctx.types, 12u); rdna4_icbe_push(&ctx.types, ctx.t_st_buf);

    rdna4_icbe_dec(&ctx.dec, ctx.v_gid, 11u, 1, 28u);
    rdna4_icbe_dec(&ctx.dec, ctx.t_rt_u32, 6u, 1, 4u);
    rdna4_icbe_mdec(&ctx.dec, ctx.t_st_buf, 0u, 35u, 0u);
    rdna4_icbe_dec(&ctx.dec, ctx.t_st_buf, 2u, 0, 0u);
    for (uint32_t i = 0; i < 8u; i++) {
        rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 34u, 1, 0u);
        rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 33u, 1, i);
        if (i < 3u) rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 24u, 0, 0u);
        else if (i < 7u) rdna4_icbe_dec(&ctx.dec, ctx.v_buf[i], 25u, 0, 0u);
    }

    rdna4_icbe_op(&ctx.vars, 59, 4); rdna4_icbe_push(&ctx.vars, ctx.t_p_in_v3u32); rdna4_icbe_push(&ctx.vars, ctx.v_gid); rdna4_icbe_push(&ctx.vars, 1u);
    for (int i = 0; i < 8; i++) {
        rdna4_icbe_op(&ctx.vars, 59, 4); rdna4_icbe_push(&ctx.vars, ctx.t_p_sb_st); rdna4_icbe_push(&ctx.vars, ctx.v_buf[i]); rdna4_icbe_push(&ctx.vars, 12u);
    }

    uint32_t c0 = rdna4_icbe_const(&ctx, 0u), c1 = rdna4_icbe_const(&ctx, 1u), c2 = rdna4_icbe_const(&ctx, 2u);
    uint32_t c3 = rdna4_icbe_const(&ctx, 3u), c4 = rdna4_icbe_const(&ctx, 4u), c16 = rdna4_icbe_const(&ctx, 16u);
    uint32_t c24 = rdna4_icbe_const(&ctx, 24u), c31 = rdna4_icbe_const(&ctx, 31u);
    uint32_t c_64 = rdna4_icbe_const(&ctx, 64u), c_128 = rdna4_icbe_const(&ctx, 128u);
    uint32_t c_64g_hi = rdna4_icbe_const(&ctx, 0x10u);
    uint32_t c_vs_str = rdna4_icbe_const(&ctx, RDNA4_ICB_VS_PARAMS_STRIDE / 4u);
    uint32_t c_vs_bytes = rdna4_icbe_const(&ctx, RDNA4_ICB_VS_PARAMS_STRIDE);
    uint32_t c_tb_str = rdna4_icbe_const(&ctx, RDNA4_ICB_TABLE_V2_STRIDE / 4u);
    uint32_t c_tb_bytes = rdna4_icbe_const(&ctx, RDNA4_ICB_TABLE_V2_STRIDE);
    uint32_t c_slot_dw = rdna4_icbe_const(&ctx, RDNA4_ICB_SLOT_DWORDS);
    uint32_t c_none = rdna4_icbe_const(&ctx, UINT32_MAX);
    uint32_t c_max_ib = rdna4_icbe_const(&ctx, 0x3FFFFFFFu);
    uint32_t c_sat_ib = rdna4_icbe_const(&ctx, 0xFFFFFFFCu);
    uint32_t c_false_id = rdna4_icbe_id(&ctx);
    rdna4_icbe_op(&ctx.types, 42, 3); rdna4_icbe_push(&ctx.types, ctx.t_bool); rdna4_icbe_push(&ctx.types, c_false_id);

    uint32_t b_entry = rdna4_icbe_id(&ctx), b_act = rdna4_icbe_id(&ctx);
    uint32_t b_oc = rdna4_icbe_id(&ctx), b_oc_end = rdna4_icbe_id(&ctx);
    uint32_t b_slot = rdna4_icbe_id(&ctx), b_ml_h = rdna4_icbe_id(&ctx), b_ml_b = rdna4_icbe_id(&ctx), b_ml_c = rdna4_icbe_id(&ctx), b_ml_d = rdna4_icbe_id(&ctx);
    uint32_t b_tbl = rdna4_icbe_id(&ctx), b_tl_h = rdna4_icbe_id(&ctx), b_tl_b = rdna4_icbe_id(&ctx), b_tl_c = rdna4_icbe_id(&ctx), b_tl_d = rdna4_icbe_id(&ctx), b_tbl_end = rdna4_icbe_id(&ctx);
    uint32_t b_emit = rdna4_icbe_id(&ctx), b_wr = rdna4_icbe_id(&ctx), b_wr_ord = rdna4_icbe_id(&ctx), b_wr_cmp = rdna4_icbe_id(&ctx), b_wr_go = rdna4_icbe_id(&ctx);
    uint32_t b_pc1 = rdna4_icbe_id(&ctx), b_pc1_end = rdna4_icbe_id(&ctx), b_pc2 = rdna4_icbe_id(&ctx), b_pc2_end = rdna4_icbe_id(&ctx);
    uint32_t b_ib = rdna4_icbe_id(&ctx), b_ib_end = rdna4_icbe_id(&ctx);
    uint32_t b_di = rdna4_icbe_id(&ctx), b_dr = rdna4_icbe_id(&ctx), b_dr_end = rdna4_icbe_id(&ctx), b_wr_end = rdna4_icbe_id(&ctx);
    uint32_t b_ret = rdna4_icbe_id(&ctx);

    rdna4_icbe_op(&ctx.code, 54, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_void); rdna4_icbe_push(&ctx.code, fn_main); rdna4_icbe_push(&ctx.code, 0u); rdna4_icbe_push(&ctx.code, ctx.t_fn);
    rdna4_icbe_lbl(&ctx, b_entry);

    uint32_t gid_v = rdna4_icbe_id(&ctx), k = rdna4_icbe_id(&ctx);
    rdna4_icbe_op(&ctx.code, 61, 4); rdna4_icbe_push(&ctx.code, ctx.t_v3u32); rdna4_icbe_push(&ctx.code, gid_v); rdna4_icbe_push(&ctx.code, ctx.v_gid);
    rdna4_icbe_op(&ctx.code, 81, 5); rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, k); rdna4_icbe_push(&ctx.code, gid_v); rdna4_icbe_push(&ctx.code, 0u);

    uint32_t max_out = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 3u);
    uint32_t k_in = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, max_out);
    rdna4_icbe_smerge(&ctx, b_ret);
    rdna4_icbe_bcond(&ctx, k_in, b_act, b_ret);

    rdna4_icbe_lbl(&ctx, b_act);
    uint32_t dir_loc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 0u);
    uint32_t dir_len = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 1u);
    uint32_t use_ind = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 2u);
    uint32_t inh_pipe = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 4u);
    uint32_t inh_buf = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 5u);
    uint32_t num_bkt = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 6u);
    uint32_t ord_mode = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 7u);
    uint32_t ptok_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 8u);
    uint32_t ptok_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 9u);
    uint32_t vt_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 10u);
    uint32_t vt_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 11u);
    uint32_t ft_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 12u);
    uint32_t ft_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 13u);
    uint32_t vp_lo = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 14u);
    uint32_t vp_hi = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 15u);
    uint32_t tok_str = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 16u);
    uint32_t draw_kind = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 17u);
    uint32_t has_pc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 18u);
    uint32_t has_ib = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 19u);
    uint32_t pc_off = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 20u);
    uint32_t ib_off = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 21u);
    uint32_t draw_off = rdna4_icbe_ld_c(&ctx, ctx.v_buf[1], 22u);

    uint32_t ind_loc = rdna4_icbe_ld_c(&ctx, ctx.v_buf[2], 0u);
    uint32_t ind_len = rdna4_icbe_ld_c(&ctx, ctx.v_buf[2], 1u);
    uint32_t u_ind_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, use_ind, c0);
    uint32_t loc = rdna4_icbe_sel(&ctx, ctx.t_u32, u_ind_b, ind_loc, dir_loc);
    uint32_t rlen = rdna4_icbe_sel(&ctx, ctx.t_u32, u_ind_b, ind_len, dir_len);
    uint32_t max_cmd = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 1u);
    uint32_t cmd_types = rdna4_icbe_ld_c(&ctx, ctx.v_buf[0], 2u);

    uint32_t c_loc = rdna4_icbe_op2(&ctx, 178, ctx.t_bool, loc, max_cmd);
    uint32_t rem_cmd = rdna4_icbe_sel(&ctx, ctx.t_u32, c_loc, rdna4_icbe_op2(&ctx, 130, ctx.t_u32, max_cmd, loc), c0);
    uint32_t ord_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, ord_mode, c0);
    uint32_t k_is0 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, k, c0);
    uint32_t set_oc = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, ord_b, k_is0);
    rdna4_icbe_smerge(&ctx, b_oc_end);
    rdna4_icbe_bcond(&ctx, set_oc, b_oc, b_oc_end);

    rdna4_icbe_lbl(&ctx, b_oc);
    uint32_t oc0 = rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 176, ctx.t_bool, rlen, rem_cmd), rlen, rem_cmd);
    uint32_t oc1 = rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 176, ctx.t_bool, oc0, max_out), oc0, max_out);
    rdna4_icbe_st(&ctx, ctx.v_buf[7], c0, oc1);
    rdna4_icbe_br(&ctx, b_oc_end);

    rdna4_icbe_lbl(&ctx, b_oc_end);
    uint32_t c_len = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, rlen);
    uint32_t c_rem = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, k, rem_cmd);
    uint32_t in_range = rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 167, ctx.t_bool, c_len, c_loc), c_rem);
    rdna4_icbe_smerge(&ctx, b_emit);
    rdna4_icbe_bcond(&ctx, in_range, b_slot, b_emit);

    rdna4_icbe_lbl(&ctx, b_slot);
    uint32_t slot_idx = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, loc, k);
    uint32_t sbase = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c16, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, slot_idx, c_slot_dw));
    uint32_t kind = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sbase);
    uint32_t prim = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c1));
    uint32_t itype = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c2));
    uint32_t sflags = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c3));
    uint32_t stok_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c4));
    uint32_t stok_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 5u)));
    uint32_t scnt = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 8u)));
    uint32_t sinst = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 9u)));
    uint32_t sfirst = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 10u)));
    uint32_t sbinst = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 11u)));
    uint32_t sbvert = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 12u)));
    uint32_t ibda_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, c16));
    uint32_t ibda_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_const(&ctx, 17u)));

    uint32_t is_d1 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, kind, c1);
    uint32_t is_d2 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, kind, c2);
    uint32_t want_idx = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, draw_kind, c1);
    uint32_t ib_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, ibda_lo, ibda_hi), c0);
    uint32_t k_ok = rdna4_icbe_sel(&ctx, ctx.t_bool, want_idx, rdna4_icbe_op2(&ctx, 167, ctx.t_bool, is_d2, ib_nz),
                                   rdna4_icbe_op2(&ctx, 166, ctx.t_bool, is_d1, is_d2));
    uint32_t f_inv0 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, sflags, c2), c0);
    uint32_t inh_p_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, inh_pipe, c0);
    uint32_t f_ps1 = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, sflags, c1), c0);
    uint32_t pso_ok = rdna4_icbe_op2(&ctx, 166, ctx.t_bool, inh_p_b, f_ps1);
    uint32_t kbit = rdna4_icbe_sel(&ctx, ctx.t_u32, is_d2, c2, c1);
    uint32_t c_perm1 = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 199, ctx.t_u32, cmd_types, kbit), c0);
    uint32_t nz_ci = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 171, ctx.t_bool, scnt, c0), rdna4_icbe_op2(&ctx, 171, ctx.t_bool, sinst, c0));
    uint32_t s_valid = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 167, ctx.t_bool, k_ok, f_inv0), rdna4_icbe_op2(&ctx, 167, ctx.t_bool, pso_ok, c_perm1)),
        nz_ci);
    uint32_t s_d2 = rdna4_icbe_sel(&ctx, ctx.t_u32, is_d2, c0, sfirst);
    uint32_t s_tok_lo = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_p_b, ptok_lo, stok_lo);
    uint32_t s_tok_hi = rdna4_icbe_sel(&ctx, ctx.t_u32, inh_p_b, ptok_hi, stok_hi);

    /* Match bucket in cfg.buckets[0..num_buckets-1] (at cfg dw 24, 4 dwords/bucket) */
    uint32_t bi = rdna4_icbe_id(&ctx), bi_next = rdna4_icbe_id(&ctx);
    uint32_t mb = rdna4_icbe_id(&ctx), mb_next = rdna4_icbe_id(&ctx);
    rdna4_icbe_br(&ctx, b_ml_h);

    rdna4_icbe_lbl(&ctx, b_ml_h);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, bi);
    rdna4_icbe_push(&ctx.code, c0); rdna4_icbe_push(&ctx.code, b_slot);
    rdna4_icbe_push(&ctx.code, bi_next); rdna4_icbe_push(&ctx.code, b_ml_c);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, mb);
    rdna4_icbe_push(&ctx.code, c_none); rdna4_icbe_push(&ctx.code, b_slot);
    rdna4_icbe_push(&ctx.code, mb_next); rdna4_icbe_push(&ctx.code, b_ml_c);
    uint32_t bi_lt = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, bi, num_bkt);
    rdna4_icbe_lmerge(&ctx, b_ml_d, b_ml_c);
    rdna4_icbe_bcond(&ctx, bi_lt, b_ml_b, b_ml_d);

    rdna4_icbe_lbl(&ctx, b_ml_b);
    uint32_t boff = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c24, rdna4_icbe_op2(&ctx, 196, ctx.t_u32, bi, c2));
    uint32_t bt_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], boff);
    uint32_t bt_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c1));
    uint32_t bt_tess = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c2));
    uint32_t bt_prim = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, boff, c3));
    uint32_t mb_empty = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, mb, c_none);
    uint32_t b_hit = rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool, mb_empty, s_valid),
        rdna4_icbe_op2(&ctx, 167, ctx.t_bool,
            rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 170, ctx.t_bool, s_tok_lo, bt_lo), rdna4_icbe_op2(&ctx, 170, ctx.t_bool, s_tok_hi, bt_hi)),
            rdna4_icbe_op2(&ctx, 167, ctx.t_bool, rdna4_icbe_op2(&ctx, 170, ctx.t_bool, bt_tess, c0), rdna4_icbe_op2(&ctx, 170, ctx.t_bool, prim, bt_prim))));
    rdna4_icbe_op(&ctx.code, 169, 6);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, mb_next);
    rdna4_icbe_push(&ctx.code, b_hit); rdna4_icbe_push(&ctx.code, bi); rdna4_icbe_push(&ctx.code, mb);
    rdna4_icbe_br(&ctx, b_ml_c);

    rdna4_icbe_lbl(&ctx, b_ml_c);
    rdna4_icbe_op(&ctx.code, 128, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, bi_next); rdna4_icbe_push(&ctx.code, bi); rdna4_icbe_push(&ctx.code, c1);
    rdna4_icbe_br(&ctx, b_ml_h);

    rdna4_icbe_lbl(&ctx, b_ml_d);
    uint32_t slot_matched = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, mb, c_none);
    rdna4_icbe_smerge(&ctx, b_tbl_end);
    rdna4_icbe_bcond(&ctx, slot_matched, b_tbl, b_tbl_end);

    /* b_tbl: populate outVsParams[k], outVTable[k], outFTable[k] for active draws */
    rdna4_icbe_lbl(&ctx, b_tbl);
    uint32_t vpbase = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_vs_str);
    uint32_t tbbase = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_tb_str);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], vpbase, kind);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c1), itype);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c2), sbvert);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c3), prim);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, c4), ibda_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 5u)), ibda_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 6u)), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 7u)), c0);

    uint32_t inh_buf_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, inh_buf, c0);
    uint32_t s_var = rdna4_icbe_id(&ctx), s_next = rdna4_icbe_id(&ctx);
    rdna4_icbe_br(&ctx, b_tl_h);

    rdna4_icbe_lbl(&ctx, b_tl_h);
    rdna4_icbe_op(&ctx.code, 245, 7);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, s_var);
    rdna4_icbe_push(&ctx.code, c0); rdna4_icbe_push(&ctx.code, b_tbl);
    rdna4_icbe_push(&ctx.code, s_next); rdna4_icbe_push(&ctx.code, b_tl_c);
    uint32_t s_lt31 = rdna4_icbe_op2(&ctx, 176, ctx.t_bool, s_var, c31);
    rdna4_icbe_lmerge(&ctx, b_tl_d, b_tl_c);
    rdna4_icbe_bcond(&ctx, s_lt31, b_tl_b, b_tl_d);

    rdna4_icbe_lbl(&ctx, b_tl_b);
    uint32_t s2 = rdna4_icbe_op2(&ctx, 196, ctx.t_u32, s_var, c1);
    uint32_t sv_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, c24, s2));
    uint32_t sf_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 88u), s2));
    uint32_t sv_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sv_off);
    uint32_t sv_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sv_off, c1));
    uint32_t sf_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[0], sf_off);
    uint32_t sf_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[0], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, sf_off, c1));

    uint32_t pva_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 664u), s2);
    uint32_t pvl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pva_off, c_64);
    uint32_t pvc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pva_off, c_128);
    uint32_t pfa_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 856u), s2);
    uint32_t pfl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfa_off, c_64);
    uint32_t pfc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfa_off, c_128);
    uint32_t pvb_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 1048u), s2);

    uint32_t pv_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pva_off);
    uint32_t pv_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pva_off, c1));
    uint32_t pvl_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvl_off);
    uint32_t pvl_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvl_off, c1));
    uint32_t pvc_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvc_off);
    uint32_t pvc_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvc_off, c1));
    uint32_t pf_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pfa_off);
    uint32_t pf_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfa_off, c1));
    uint32_t pfl_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pfl_off);
    uint32_t pfl_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfl_off, c1));
    uint32_t pfc_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pfc_off);
    uint32_t pfc_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pfc_off, c1));
    uint32_t pvb_lo = rdna4_icbe_ld(&ctx, ctx.v_buf[1], pvb_off);
    uint32_t pvb_hi = rdna4_icbe_ld(&ctx, ctx.v_buf[1], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pvb_off, c1));

    uint32_t sv_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, sv_lo, sv_hi), c0);
    uint32_t sf_nz = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, rdna4_icbe_op2(&ctx, 198, ctx.t_u32, sf_lo, sf_hi), c0);
    uint32_t ta_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tbbase, s2);
    uint32_t tl_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c_64);
    uint32_t tc_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c_128);
    rdna4_icbe_st(&ctx, ctx.v_buf[5], ta_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pv_lo, sv_lo));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pv_hi, sv_hi));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], tl_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvl_lo, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tl_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvl_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, sv_nz, c_64g_hi, c0)));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], tc_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvc_lo, rdna4_icbe_sel(&ctx, ctx.t_u32, sv_nz, c3, c0)));
    rdna4_icbe_st(&ctx, ctx.v_buf[5], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tc_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvc_hi, c0));

    rdna4_icbe_st(&ctx, ctx.v_buf[6], ta_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pf_lo, sf_lo));
    rdna4_icbe_st(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ta_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pf_hi, sf_hi));
    rdna4_icbe_st(&ctx, ctx.v_buf[6], tl_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfl_lo, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tl_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfl_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, sf_nz, c_64g_hi, c0)));
    rdna4_icbe_st(&ctx, ctx.v_buf[6], tc_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfc_lo, rdna4_icbe_sel(&ctx, ctx.t_u32, sf_nz, c3, c0)));
    rdna4_icbe_st(&ctx, ctx.v_buf[6], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tc_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pfc_hi, c0));

    uint32_t vpv_off = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_const(&ctx, 8u), s2));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], vpv_off, rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvb_lo, sv_lo));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpv_off, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, inh_buf_b, pvb_hi, sv_hi));
    rdna4_icbe_br(&ctx, b_tl_c);

    rdna4_icbe_lbl(&ctx, b_tl_c);
    rdna4_icbe_op(&ctx.code, 128, 5);
    rdna4_icbe_push(&ctx.code, ctx.t_u32); rdna4_icbe_push(&ctx.code, s_next); rdna4_icbe_push(&ctx.code, s_var); rdna4_icbe_push(&ctx.code, c1);
    rdna4_icbe_br(&ctx, b_tl_h);

    rdna4_icbe_lbl(&ctx, b_tl_d);
    uint32_t vp31 = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vpbase, rdna4_icbe_const(&ctx, 70u));
    rdna4_icbe_st(&ctx, ctx.v_buf[4], vp31, c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[4], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vp31, c1), c0);
    uint32_t t31_a = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, tbbase, rdna4_icbe_const(&ctx, 62u));
    uint32_t t31_l = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c_64);
    uint32_t t31_c = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c_128);
    for (int tv = 5; tv <= 6; tv++) {
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], t31_a, c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_a, c1), c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], t31_l, c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_l, c1), c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], t31_c, c0);
        rdna4_icbe_st(&ctx, ctx.v_buf[tv], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, t31_c, c1), c0);
    }
    rdna4_icbe_br(&ctx, b_tbl_end);

    rdna4_icbe_lbl(&ctx, b_tbl_end);
    rdna4_icbe_br(&ctx, b_emit);

    /* b_emit: merge [b_tbl_end, b_oc_end] and write DGC token entry */
    rdna4_icbe_lbl(&ctx, b_emit);
    uint32_t p_ok = rdna4_icbe_phi1(&ctx, ctx.t_bool, slot_matched, b_tbl_end, c_false_id, b_oc_end);
    uint32_t p_mb = rdna4_icbe_phi1(&ctx, ctx.t_u32, mb, b_tbl_end, c_none, b_oc_end);
    uint32_t p_cnt = rdna4_icbe_phi1(&ctx, ctx.t_u32, scnt, b_tbl_end, c0, b_oc_end);
    uint32_t p_inst = rdna4_icbe_phi1(&ctx, ctx.t_u32, sinst, b_tbl_end, c0, b_oc_end);
    uint32_t p_d2 = rdna4_icbe_phi1(&ctx, ctx.t_u32, s_d2, b_tbl_end, c0, b_oc_end);
    uint32_t p_binst = rdna4_icbe_phi1(&ctx, ctx.t_u32, sbinst, b_tbl_end, c0, b_oc_end);
    uint32_t p_bvert = rdna4_icbe_phi1(&ctx, ctx.t_u32, sbvert, b_tbl_end, c0, b_oc_end);
    uint32_t p_itype = rdna4_icbe_phi1(&ctx, ctx.t_u32, itype, b_tbl_end, c0, b_oc_end);
    uint32_t p_iblo = rdna4_icbe_phi1(&ctx, ctx.t_u32, ibda_lo, b_tbl_end, c0, b_oc_end);
    uint32_t p_ibhi = rdna4_icbe_phi1(&ctx, ctx.t_u32, ibda_hi, b_tbl_end, c0, b_oc_end);

    uint32_t should_wr = rdna4_icbe_op2(&ctx, 166, ctx.t_bool, ord_b, p_ok);
    rdna4_icbe_smerge(&ctx, b_wr_end);
    rdna4_icbe_bcond(&ctx, should_wr, b_wr, b_wr_end);

    rdna4_icbe_lbl(&ctx, b_wr);
    rdna4_icbe_smerge(&ctx, b_wr_go);
    rdna4_icbe_bcond(&ctx, ord_b, b_wr_ord, b_wr_cmp);

    rdna4_icbe_lbl(&ctx, b_wr_ord);
    uint32_t ord_base = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, tok_str);
    rdna4_icbe_br(&ctx, b_wr_go);

    rdna4_icbe_lbl(&ctx, b_wr_cmp);
    uint32_t local_seq = rdna4_icbe_atomic_add(&ctx, ctx.v_buf[7], p_mb, c1);
    uint32_t cmp_idx = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, rdna4_icbe_op2(&ctx, 132, ctx.t_u32, p_mb, max_out), local_seq);
    uint32_t cmp_base = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, cmp_idx, tok_str);
    rdna4_icbe_br(&ctx, b_wr_go);

    rdna4_icbe_lbl(&ctx, b_wr_go);
    uint32_t dgc_base = rdna4_icbe_phi1(&ctx, ctx.t_u32, ord_base, b_wr_ord, cmp_base, b_wr_cmp);

    /* Optional push constants: mode 1 = (vTableBDA, fTableBDA, vsParamsBDA), mode 2 = slotIdx */
    uint32_t is_pc1 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, has_pc, c1);
    rdna4_icbe_smerge(&ctx, b_pc1_end);
    rdna4_icbe_bcond(&ctx, is_pc1, b_pc1, b_pc1_end);

    rdna4_icbe_lbl(&ctx, b_pc1);
    uint32_t tb_off_b = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_tb_bytes);
    uint32_t vp_off_b = rdna4_icbe_op2(&ctx, 132, ctx.t_u32, k, c_vs_bytes);
    uint32_t vt_s_lo = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vt_lo, tb_off_b);
    uint32_t vt_s_hi = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vt_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 176, ctx.t_bool, vt_s_lo, vt_lo), c1, c0));
    uint32_t ft_s_lo = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ft_lo, tb_off_b);
    uint32_t ft_s_hi = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ft_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 176, ctx.t_bool, ft_s_lo, ft_lo), c1, c0));
    uint32_t vp_s_lo = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vp_lo, vp_off_b);
    uint32_t vp_s_hi = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, vp_hi, rdna4_icbe_sel(&ctx, ctx.t_u32, rdna4_icbe_op2(&ctx, 176, ctx.t_bool, vp_s_lo, vp_lo), c1, c0));
    uint32_t pc_dst1 = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, pc_off);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], pc_dst1, vt_s_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pc_dst1, c1), vt_s_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pc_dst1, c2), ft_s_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pc_dst1, c3), ft_s_hi);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pc_dst1, c4), vp_s_lo);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, pc_dst1, rdna4_icbe_const(&ctx, 5u)), vp_s_hi);
    rdna4_icbe_br(&ctx, b_pc1_end);

    rdna4_icbe_lbl(&ctx, b_pc1_end);
    uint32_t is_pc2 = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, has_pc, c2);
    rdna4_icbe_smerge(&ctx, b_pc2_end);
    rdna4_icbe_bcond(&ctx, is_pc2, b_pc2, b_pc2_end);

    rdna4_icbe_lbl(&ctx, b_pc2);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, pc_off), k);
    rdna4_icbe_br(&ctx, b_pc2_end);

    rdna4_icbe_lbl(&ctx, b_pc2_end);
    uint32_t has_ib_b = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, has_ib, c0);
    rdna4_icbe_smerge(&ctx, b_ib_end);
    rdna4_icbe_bcond(&ctx, has_ib_b, b_ib, b_ib_end);

    rdna4_icbe_lbl(&ctx, b_ib);
    uint32_t ib_dst = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, ib_off);
    uint32_t is_u32_idx = rdna4_icbe_op2(&ctx, 171, ctx.t_bool, p_itype, c0);
    uint32_t ib_sh = rdna4_icbe_sel(&ctx, ctx.t_u32, is_u32_idx, c2, c1);
    uint32_t ib_over = rdna4_icbe_op2(&ctx, 172, ctx.t_bool, p_cnt, c_max_ib);
    uint32_t ib_sz_raw = rdna4_icbe_sel(&ctx, ctx.t_u32, ib_over, c_sat_ib, rdna4_icbe_op2(&ctx, 196, ctx.t_u32, p_cnt, ib_sh));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], ib_dst, rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_iblo, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ib_dst, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_ibhi, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ib_dst, c2), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, ib_sz_raw, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, ib_dst, c3), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_itype, c0));
    rdna4_icbe_br(&ctx, b_ib_end);

    rdna4_icbe_lbl(&ctx, b_ib_end);
    uint32_t dr_dst = rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dgc_base, draw_off);
    uint32_t is_idx_out = rdna4_icbe_op2(&ctx, 170, ctx.t_bool, draw_kind, c1);
    rdna4_icbe_smerge(&ctx, b_dr_end);
    rdna4_icbe_bcond(&ctx, is_idx_out, b_di, b_dr);

    rdna4_icbe_lbl(&ctx, b_di);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], dr_dst, rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_cnt, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_inst, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c2), c0);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c3), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_bvert, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c4), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_binst, c0));
    rdna4_icbe_br(&ctx, b_dr_end);

    rdna4_icbe_lbl(&ctx, b_dr);
    rdna4_icbe_st(&ctx, ctx.v_buf[3], dr_dst, rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_cnt, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c1), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_inst, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c2), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_d2, c0));
    rdna4_icbe_st(&ctx, ctx.v_buf[3], rdna4_icbe_op2(&ctx, 128, ctx.t_u32, dr_dst, c3), rdna4_icbe_sel(&ctx, ctx.t_u32, p_ok, p_binst, c0));
    rdna4_icbe_br(&ctx, b_dr_end);

    rdna4_icbe_lbl(&ctx, b_dr_end);
    rdna4_icbe_br(&ctx, b_wr_end);

    rdna4_icbe_lbl(&ctx, b_wr_end);
    rdna4_icbe_br(&ctx, b_ret);
    rdna4_icbe_lbl(&ctx, b_ret);
    rdna4_icbe_op(&ctx.code, 253, 1);
    rdna4_icbe_op(&ctx.code, 56, 1);

    rdna4_icbe_buf_t spv = {0};
    rdna4_icbe_push(&spv, 0x07230203u);
    rdna4_icbe_push(&spv, 0x00010500u);
    rdna4_icbe_push(&spv, 0u);
    rdna4_icbe_push(&spv, ctx.next_id);
    rdna4_icbe_push(&spv, 0u);
    rdna4_icbe_op(&spv, 17, 2); rdna4_icbe_push(&spv, 1u);
    rdna4_icbe_op(&spv, 14, 3); rdna4_icbe_push(&spv, 0u); rdna4_icbe_push(&spv, 1u);
    rdna4_icbe_op(&spv, 15, (uint16_t)(3u + 2u + 9u));
    rdna4_icbe_push(&spv, 5u);
    rdna4_icbe_push(&spv, fn_main);
    rdna4_icbe_str(&spv, "main");
    rdna4_icbe_push(&spv, ctx.v_gid);
    for (int i = 0; i < 8; i++) rdna4_icbe_push(&spv, ctx.v_buf[i]);
    rdna4_icbe_op(&spv, 16, 6);
    rdna4_icbe_push(&spv, fn_main); rdna4_icbe_push(&spv, 17u);
    rdna4_icbe_push(&spv, 64u); rdna4_icbe_push(&spv, 1u); rdna4_icbe_push(&spv, 1u);
    for (size_t i = 0; i < ctx.dec.len; i++) rdna4_icbe_push(&spv, ctx.dec.w[i]);
    for (size_t i = 0; i < ctx.types.len; i++) rdna4_icbe_push(&spv, ctx.types.w[i]);
    for (size_t i = 0; i < ctx.vars.len; i++) rdna4_icbe_push(&spv, ctx.vars.w[i]);
    for (size_t i = 0; i < ctx.code.len; i++) rdna4_icbe_push(&spv, ctx.code.w[i]);

    free(ctx.dec.w); free(ctx.types.w); free(ctx.vars.w); free(ctx.code.w);
    if (ctx.dec.oom || ctx.types.oom || ctx.vars.oom || ctx.code.oom || spv.oom) {
        free(spv.w); return 0;
    }
    *out_words = spv.w;
    *out_nwords = spv.len;
    return 1;
}

#endif
