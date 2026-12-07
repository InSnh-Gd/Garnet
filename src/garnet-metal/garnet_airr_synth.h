/*
 * garnet_airr_synth.h - Pure C11 LLVM AIR bitcode !air.kernel metadata extractor
 * and Apple AIRR (0.4.0) flatbuffer synthesizer.
 *
 * Used by RDNA4ReflectionCompiler when a Metal function (such as an OpenCL-on-Metal
 * kernel built via newLibraryWithData:) carries LLVM AIR bitcode without pre-built
 * reflectionData. Zero macOS-only headers so Linux ASan/UBSan tests exercise the
 * exact bitcode parser and flatbuffer encoder directly.
 */
#ifndef GARNET_AIRR_SYNTH_H
#define GARNET_AIRR_SYNTH_H

#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GM_AIRR_MAX_ARGS          256u
#define GM_AIRR_MAX_ABBREVS       128u
#define GM_AIRR_MAX_ABBREV_OPS    64u
#define GM_AIRR_MAX_RECORD_OPS    4096u
#define GM_AIRR_MAX_VALUES        16384u
#define GM_AIRR_MAX_MD_ENTRIES    32768u
#define GM_AIRR_MAX_BLOCKINFO     16u
#define GM_AIRR_MAX_OUT_BYTES     (1u << 20)

typedef enum {
    GM_AIRR_ARG_BUFFER_DEVICE      = 0, /* AIRR 0x40000, f5 omitted (ConstantBuffer=0) */
    GM_AIRR_ARG_BUFFER_CONSTANT    = 1, /* AIRR 0x40000, f5=2       (ConstantBuffer=1) */
    GM_AIRR_ARG_BUFFER_THREADGROUP = 2, /* AIRR 0x40000, f5=3       (ThreadgroupMemory) */
    GM_AIRR_ARG_CONSTANT_BYVAL     = 3, /* AIRR 0x40003, type=22    (OpenCL air.constant) */
    GM_AIRR_ARG_TEXTURE            = 4, /* AIRR 0x40002, type=2     (Texture) */
    GM_AIRR_ARG_SAMPLER            = 5, /* AIRR 0x40001, type=3     (Sampler) */
} gm_airr_arg_kind_t;

typedef enum {
    GM_AIRR_ACCESS_READ       = 1,
    GM_AIRR_ACCESS_WRITE      = 2,
    GM_AIRR_ACCESS_READ_WRITE = 3,
} gm_airr_access_t;

typedef struct {
    gm_airr_arg_kind_t kind;
    gm_airr_access_t   access;
    uint32_t           index;
    uint32_t           array_len;
    uint32_t           data_size;
    uint32_t           alignment;
    uint8_t            active;
    char               type_name[128];
    char               name[128];
} gm_airr_arg_t;

typedef struct {
    char           name[128];
    gm_airr_arg_t *args;
    uint32_t       arg_count;
} gm_airr_kernel_t;

static inline void gm_airr_kernel_destroy(gm_airr_kernel_t *k) {
    if (!k) return;
    free(k->args);
    k->args = NULL;
    k->arg_count = 0u;
    k->name[0] = '\0';
}

/* ---- Part 1: Bounds-checked LLVM Bitstream !air.kernel metadata reader ---- */

typedef struct {
    const uint8_t *buf;
    size_t         len;
    uint64_t       bitpos;
    uint64_t       bitlen;
    int            err;
} gm_bc_reader_t;

static inline uint32_t gm_bc_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t gm_bc_read(gm_bc_reader_t *r, uint32_t nbits) {
    if (r->err || nbits == 0u || nbits > 32u || r->bitpos + nbits > r->bitlen) {
        if (nbits != 0u) r->err = 1;
        return 0u;
    }
    uint32_t out = 0u;
    uint32_t got = 0u;
    while (got < nbits) {
        size_t byte_idx = (size_t)(r->bitpos >> 3);
        uint32_t bit_off = (uint32_t)(r->bitpos & 7u);
        uint32_t take = 8u - bit_off;
        if (take > nbits - got) take = nbits - got;
        uint32_t mask = (1u << take) - 1u;
        uint32_t chunk = ((uint32_t)r->buf[byte_idx] >> bit_off) & mask;
        out |= chunk << got;
        r->bitpos += take;
        got += take;
    }
    return out;
}

static inline uint64_t gm_bc_read_vbr(gm_bc_reader_t *r, uint32_t width) {
    if (r->err || width < 2u || width > 32u) { r->err = 1; return 0ull; }
    uint64_t val = 0ull;
    uint32_t shift = 0u;
    uint32_t cont_bit = 1u << (width - 1u);
    uint32_t mask = cont_bit - 1u;
    for (uint32_t iter = 0u; iter < 16u; ++iter) {
        uint32_t chunk = gm_bc_read(r, width);
        if (r->err) return 0ull;
        if (shift < 64u) val |= (uint64_t)(chunk & mask) << shift;
        if ((chunk & cont_bit) == 0u) return val;
        shift += (width - 1u);
    }
    r->err = 1;
    return 0ull;
}

static inline void gm_bc_align32(gm_bc_reader_t *r) {
    uint64_t rem = r->bitpos & 31ull;
    if (rem != 0ull) {
        uint64_t add = 32ull - rem;
        if (r->bitpos + add > r->bitlen) { r->err = 1; return; }
        r->bitpos += add;
    }
}

static inline int gm_bc_enter_subblock(gm_bc_reader_t *r, uint64_t parent_end_bit,
                                       uint32_t *new_abbrev_w, uint64_t *end_bit) {
    uint64_t aw = gm_bc_read_vbr(r, 4u);
    gm_bc_align32(r);
    uint32_t words = gm_bc_read(r, 32u);
    uint64_t limit = (parent_end_bit <= r->bitlen) ? parent_end_bit : r->bitlen;
    if (r->err || aw == 0ull || aw > 32ull || r->bitpos > limit) { r->err = 1; return 0; }
    uint64_t bits = (uint64_t)words * 32ull;
    if (bits > limit - r->bitpos) { r->err = 1; return 0; }
    if (new_abbrev_w) *new_abbrev_w = (uint32_t)aw;
    if (end_bit) *end_bit = r->bitpos + bits;
    return 1;
}

typedef struct {
    uint8_t  is_lit;
    uint8_t  enc; /* 1=fixed, 2=vbr, 3=array, 4=char6, 5=blob */
    uint64_t val;
} gm_bc_abbrev_op_t;

typedef struct {
    gm_bc_abbrev_op_t ops[GM_AIRR_MAX_ABBREV_OPS];
    uint32_t          nops;
} gm_bc_abbrev_t;

typedef struct {
    gm_bc_abbrev_t *items;
    uint32_t        count;
    uint32_t        cap;
} gm_bc_abbrev_list_t;

static inline void gm_bc_abbrev_list_destroy(gm_bc_abbrev_list_t *l) {
    free(l->items);
    l->items = NULL;
    l->count = 0u;
    l->cap = 0u;
}

static inline int gm_bc_abbrev_list_push(gm_bc_abbrev_list_t *l, const gm_bc_abbrev_t *a) {
    if (l->count >= GM_AIRR_MAX_ABBREVS) return 0;
    if (l->count == l->cap) {
        uint32_t nc = l->cap ? l->cap * 2u : 16u;
        if (nc > GM_AIRR_MAX_ABBREVS) nc = GM_AIRR_MAX_ABBREVS;
        gm_bc_abbrev_t *ni = (gm_bc_abbrev_t *)realloc(l->items, nc * sizeof(*ni));
        if (!ni) return 0;
        l->items = ni;
        l->cap = nc;
    }
    l->items[l->count++] = *a;
    return 1;
}

static inline int gm_bc_read_abbrev_def(gm_bc_reader_t *r, gm_bc_abbrev_t *out) {
    memset(out, 0, sizeof(*out));
    uint64_t n = gm_bc_read_vbr(r, 5u);
    if (r->err || n == 0ull || n > GM_AIRR_MAX_ABBREV_OPS) { r->err = 1; return 0; }
    for (uint32_t i = 0u; i < (uint32_t)n; ++i) {
        uint32_t is_lit = gm_bc_read(r, 1u);
        if (r->err) return 0;
        out->ops[i].is_lit = (uint8_t)is_lit;
        if (is_lit) {
            out->ops[i].val = gm_bc_read_vbr(r, 8u);
        } else {
            uint32_t enc = gm_bc_read(r, 3u);
            out->ops[i].enc = (uint8_t)enc;
            if (enc == 1u || enc == 2u) {
                uint64_t w = gm_bc_read_vbr(r, 5u);
                if (r->err || w > 32ull || (enc == 2u && w < 2ull)) { r->err = 1; return 0; }
                out->ops[i].val = w;
            } else if (enc == 3u || enc == 4u || enc == 5u) {
                out->ops[i].val = 0ull;
            } else {
                r->err = 1;
                return 0;
            }
        }
        if (r->err) return 0;
    }
    out->nops = (uint32_t)n;
    return 1;
}

static inline uint64_t gm_bc_decode_char6(uint32_t c) {
    if (c <= 25u) return (uint64_t)('a' + c);
    if (c <= 51u) return (uint64_t)('A' + (c - 26u));
    if (c <= 61u) return (uint64_t)('0' + (c - 52u));
    if (c == 62u) return (uint64_t)'.';
    return (uint64_t)'_';
}

static inline int gm_bc_read_scalar_op(gm_bc_reader_t *r, const gm_bc_abbrev_op_t *op, uint64_t *val_out) {
    if (op->is_lit) { *val_out = op->val; return 1; }
    if (op->enc == 1u) {
        if (op->val > 32ull) { r->err = 1; return 0; }
        *val_out = (op->val == 0ull) ? 0ull : (uint64_t)gm_bc_read(r, (uint32_t)op->val);
        return !r->err;
    }
    if (op->enc == 2u) {
        if (op->val < 2ull || op->val > 32ull) { r->err = 1; return 0; }
        *val_out = gm_bc_read_vbr(r, (uint32_t)op->val);
        return !r->err;
    }
    if (op->enc == 4u) {
        *val_out = gm_bc_decode_char6(gm_bc_read(r, 6u));
        return !r->err;
    }
    r->err = 1;
    return 0;
}

static inline int gm_bc_read_record(gm_bc_reader_t *r, uint32_t abbrev_id,
                                    const gm_bc_abbrev_list_t *base_abbrevs,
                                    const gm_bc_abbrev_list_t *local_abbrevs,
                                    uint32_t *code_out,
                                    uint64_t *ops_out, uint32_t *nops_out,
                                    const uint8_t **blob_out, size_t *blob_len_out) {
    *code_out = 0u;
    *nops_out = 0u;
    *blob_out = NULL;
    *blob_len_out = 0u;
    if (abbrev_id == 3u) { /* UNABBREV_RECORD */
        uint64_t code = gm_bc_read_vbr(r, 6u);
        uint64_t n = gm_bc_read_vbr(r, 6u);
        if (r->err || n > GM_AIRR_MAX_RECORD_OPS) { r->err = 1; return 0; }
        *code_out = (uint32_t)code;
        for (uint32_t i = 0u; i < (uint32_t)n; ++i) {
            ops_out[i] = gm_bc_read_vbr(r, 6u);
            if (r->err) return 0;
        }
        *nops_out = (uint32_t)n;
        return 1;
    }
    uint32_t idx = abbrev_id - 4u;
    const gm_bc_abbrev_t *ab = NULL;
    uint32_t base_n = base_abbrevs ? base_abbrevs->count : 0u;
    if (idx < base_n) ab = &base_abbrevs->items[idx];
    else if (local_abbrevs && (idx - base_n) < local_abbrevs->count)
        ab = &local_abbrevs->items[idx - base_n];
    if (!ab || ab->nops == 0u) { r->err = 1; return 0; }

    uint64_t code64 = 0ull;
    if (!gm_bc_read_scalar_op(r, &ab->ops[0], &code64)) return 0;
    *code_out = (uint32_t)code64;
    uint32_t out_n = 0u;
    for (uint32_t i = 1u; i < ab->nops; ++i) {
        const gm_bc_abbrev_op_t *op = &ab->ops[i];
        if (!op->is_lit && op->enc == 3u) { /* Array */
            if (i + 1u >= ab->nops) { r->err = 1; return 0; }
            const gm_bc_abbrev_op_t *elem = &ab->ops[++i];
            uint64_t cnt = gm_bc_read_vbr(r, 6u);
            if (r->err || cnt > GM_AIRR_MAX_RECORD_OPS - out_n) { r->err = 1; return 0; }
            for (uint32_t j = 0u; j < (uint32_t)cnt; ++j) {
                uint64_t v = 0ull;
                if (!gm_bc_read_scalar_op(r, elem, &v)) return 0;
                ops_out[out_n++] = v;
            }
        } else if (!op->is_lit && op->enc == 5u) { /* Blob */
            uint64_t blen = gm_bc_read_vbr(r, 6u);
            gm_bc_align32(r);
            if (r->err) return 0;
            size_t byte_pos = (size_t)(r->bitpos >> 3);
            if (blen > r->len - byte_pos) { r->err = 1; return 0; }
            *blob_out = r->buf + byte_pos;
            *blob_len_out = (size_t)blen;
            r->bitpos += blen * 8ull;
            gm_bc_align32(r);
            if (r->err) return 0;
        } else {
            if (out_n >= GM_AIRR_MAX_RECORD_OPS) { r->err = 1; return 0; }
            uint64_t v = 0ull;
            if (!gm_bc_read_scalar_op(r, op, &v)) return 0;
            ops_out[out_n++] = v;
        }
    }
    *nops_out = out_n;
    return 1;
}

typedef enum {
    GM_MD_NONE   = 0,
    GM_MD_STRING = 1,
    GM_MD_VALUE  = 2,
    GM_MD_NODE   = 3,
} gm_md_kind_t;

typedef struct {
    gm_md_kind_t kind;
    char        *str;      /* GM_MD_STRING */
    uint32_t     val_id;   /* GM_MD_VALUE */
    uint32_t    *ops;      /* GM_MD_NODE (1-based metadata IDs; 0 = null) */
    uint32_t     nops;
} gm_md_entry_t;

typedef enum {
    GM_VAL_OTHER = 0,
    GM_VAL_FUNC  = 1,
    GM_VAL_INT   = 2,
} gm_val_kind_t;

typedef struct {
    gm_val_kind_t kind;
    int64_t       ival;
    uint32_t      strtab_off;
    uint32_t      strtab_len;
    char         *vst_name;
} gm_val_entry_t;

typedef struct {
    uint32_t            bid;
    gm_bc_abbrev_list_t abbrevs;
} gm_bc_blockinfo_t;

typedef struct {
    gm_bc_blockinfo_t bi[GM_AIRR_MAX_BLOCKINFO];
    uint32_t          bi_count;
    const uint8_t    *strtab;
    size_t            strtab_len;
    uint32_t          module_version;
    gm_val_entry_t   *vals;
    uint32_t          val_count;
    uint32_t          val_cap;
    gm_md_entry_t    *mds;
    uint32_t          md_count;
    uint32_t          md_cap;
    uint32_t         *kernel_md_ids;
    uint32_t          kernel_md_count;
    uint64_t          rec_ops[GM_AIRR_MAX_RECORD_OPS];
} gm_bc_state_t;

static inline void gm_bc_state_destroy(gm_bc_state_t *st) {
    for (uint32_t i = 0u; i < st->bi_count; ++i) gm_bc_abbrev_list_destroy(&st->bi[i].abbrevs);
    for (uint32_t i = 0u; i < st->val_count; ++i) free(st->vals[i].vst_name);
    free(st->vals);
    for (uint32_t i = 0u; i < st->md_count; ++i) {
        free(st->mds[i].str);
        free(st->mds[i].ops);
    }
    free(st->mds);
    free(st->kernel_md_ids);
    memset(st, 0, sizeof(*st));
}

static inline gm_bc_abbrev_list_t *gm_bc_find_blockinfo(gm_bc_state_t *st, uint32_t bid, int create) {
    for (uint32_t i = 0u; i < st->bi_count; ++i) {
        if (st->bi[i].bid == bid) return &st->bi[i].abbrevs;
    }
    if (!create || st->bi_count >= GM_AIRR_MAX_BLOCKINFO) return NULL;
    st->bi[st->bi_count].bid = bid;
    return &st->bi[st->bi_count++].abbrevs;
}

static inline int gm_bc_push_val(gm_bc_state_t *st, gm_val_entry_t v) {
    if (st->val_count >= GM_AIRR_MAX_VALUES) return 0;
    if (st->val_count == st->val_cap) {
        uint32_t nc = st->val_cap ? st->val_cap * 2u : 64u;
        if (nc > GM_AIRR_MAX_VALUES) nc = GM_AIRR_MAX_VALUES;
        gm_val_entry_t *nv = (gm_val_entry_t *)realloc(st->vals, nc * sizeof(*nv));
        if (!nv) return 0;
        st->vals = nv;
        st->val_cap = nc;
    }
    st->vals[st->val_count++] = v;
    return 1;
}

static inline int gm_bc_push_md(gm_bc_state_t *st, gm_md_entry_t m) {
    if (st->md_count >= GM_AIRR_MAX_MD_ENTRIES) {
        free(m.str);
        free(m.ops);
        return 0;
    }
    if (st->md_count == st->md_cap) {
        uint32_t nc = st->md_cap ? st->md_cap * 2u : 128u;
        if (nc > GM_AIRR_MAX_MD_ENTRIES) nc = GM_AIRR_MAX_MD_ENTRIES;
        gm_md_entry_t *nm = (gm_md_entry_t *)realloc(st->mds, nc * sizeof(*nm));
        if (!nm) { free(m.str); free(m.ops); return 0; }
        st->mds = nm;
        st->md_cap = nc;
    }
    st->mds[st->md_count++] = m;
    return 1;
}

static inline int gm_bc_parse_blockinfo(gm_bc_reader_t *r, gm_bc_state_t *st,
                                        uint32_t aw, uint64_t end_bit) {
    uint32_t cur_bid = 0u;
    while (!r->err && r->bitpos < end_bit) {
        uint32_t id = gm_bc_read(r, aw);
        if (r->err) return 0;
        if (id == 0u) { gm_bc_align32(r); break; }
        if (id == 1u) {
            uint32_t sub_aw = 0u; uint64_t sub_end = 0ull;
            (void)gm_bc_read_vbr(r, 8u);
            if (!gm_bc_enter_subblock(r, end_bit, &sub_aw, &sub_end)) return 0;
            r->bitpos = sub_end;
        } else if (id == 2u) {
            gm_bc_abbrev_t ab;
            if (!gm_bc_read_abbrev_def(r, &ab)) return 0;
            gm_bc_abbrev_list_t *bl = gm_bc_find_blockinfo(st, cur_bid, 1);
            if (bl && !gm_bc_abbrev_list_push(bl, &ab)) return 0;
        } else {
            uint32_t code = 0u, nops = 0u; const uint8_t *blob = NULL; size_t blen = 0u;
            if (!gm_bc_read_record(r, id, NULL, NULL, &code, st->rec_ops, &nops, &blob, &blen))
                return 0;
            if (code == 1u && nops >= 1u) cur_bid = (uint32_t)st->rec_ops[0];
        }
    }
    r->bitpos = end_bit;
    return !r->err;
}

static inline int gm_bc_parse_constants(gm_bc_reader_t *r, gm_bc_state_t *st,
                                        uint32_t aw, uint64_t end_bit) {
    gm_bc_abbrev_list_t local = {0};
    const gm_bc_abbrev_list_t *base = gm_bc_find_blockinfo(st, 11u, 0);
    while (!r->err && r->bitpos < end_bit) {
        uint32_t id = gm_bc_read(r, aw);
        if (r->err) break;
        if (id == 0u) { gm_bc_align32(r); break; }
        if (id == 1u) {
            uint32_t saw = 0u; uint64_t send = 0ull;
            (void)gm_bc_read_vbr(r, 8u);
            if (!gm_bc_enter_subblock(r, end_bit, &saw, &send)) break;
            r->bitpos = send;
        } else if (id == 2u) {
            gm_bc_abbrev_t ab;
            if (!gm_bc_read_abbrev_def(r, &ab) || !gm_bc_abbrev_list_push(&local, &ab)) { r->err = 1; break; }
        } else {
            uint32_t code = 0u, nops = 0u; const uint8_t *blob = NULL; size_t blen = 0u;
            if (!gm_bc_read_record(r, id, base, &local, &code, st->rec_ops, &nops, &blob, &blen)) break;
            if (code == 1u) continue; /* CST_CODE_SETTYPE does not define a value */
            gm_val_entry_t ve;
            memset(&ve, 0, sizeof(ve));
            if (code == 2u) { /* CST_CODE_NULL */
                ve.kind = GM_VAL_INT;
                ve.ival = 0;
            } else if (code == 4u && nops >= 1u) { /* CST_CODE_INTEGER */
                uint64_t raw = st->rec_ops[0];
                ve.kind = GM_VAL_INT;
                ve.ival = (raw & 1ull) ? -(int64_t)(raw >> 1) : (int64_t)(raw >> 1);
            } else {
                ve.kind = GM_VAL_OTHER;
            }
            if (!gm_bc_push_val(st, ve)) { r->err = 1; break; }
        }
    }
    gm_bc_abbrev_list_destroy(&local);
    r->bitpos = end_bit;
    return !r->err;
}

static inline int gm_bc_parse_vst(gm_bc_reader_t *r, gm_bc_state_t *st,
                                  uint32_t aw, uint64_t end_bit) {
    gm_bc_abbrev_list_t local = {0};
    const gm_bc_abbrev_list_t *base = gm_bc_find_blockinfo(st, 14u, 0);
    while (!r->err && r->bitpos < end_bit) {
        uint32_t id = gm_bc_read(r, aw);
        if (r->err) break;
        if (id == 0u) { gm_bc_align32(r); break; }
        if (id == 1u) {
            uint32_t saw = 0u; uint64_t send = 0ull;
            (void)gm_bc_read_vbr(r, 8u);
            if (!gm_bc_enter_subblock(r, end_bit, &saw, &send)) break;
            r->bitpos = send;
        } else if (id == 2u) {
            gm_bc_abbrev_t ab;
            if (!gm_bc_read_abbrev_def(r, &ab) || !gm_bc_abbrev_list_push(&local, &ab)) { r->err = 1; break; }
        } else {
            uint32_t code = 0u, nops = 0u; const uint8_t *blob = NULL; size_t blen = 0u;
            if (!gm_bc_read_record(r, id, base, &local, &code, st->rec_ops, &nops, &blob, &blen)) break;
            /* VST_CODE_ENTRY(1): [val_id, chars...]; VST_CODE_FNENTRY(3): [val_id, offset, chars...] */
            uint32_t start = (code == 1u) ? 1u : (code == 3u ? 2u : 0u);
            if (start != 0u && nops > start && st->rec_ops[0] < st->val_count) {
                uint32_t vid = (uint32_t)st->rec_ops[0];
                uint32_t slen = nops - start;
                if (slen < 256u && !st->vals[vid].vst_name) {
                    char *nm = (char *)malloc(slen + 1u);
                    if (nm) {
                        for (uint32_t i = 0u; i < slen; ++i) nm[i] = (char)(st->rec_ops[start + i] & 0xFFu);
                        nm[slen] = '\0';
                        st->vals[vid].vst_name = nm;
                    }
                }
            }
        }
    }
    gm_bc_abbrev_list_destroy(&local);
    r->bitpos = end_bit;
    return !r->err;
}

static inline int gm_bc_parse_metadata(gm_bc_reader_t *r, gm_bc_state_t *st,
                                       uint32_t aw, uint64_t end_bit) {
    gm_bc_abbrev_list_t local = {0};
    const gm_bc_abbrev_list_t *base = gm_bc_find_blockinfo(st, 15u, 0);
    int pending_air_kernel = 0;
    while (!r->err && r->bitpos < end_bit) {
        uint32_t id = gm_bc_read(r, aw);
        if (r->err) break;
        if (id == 0u) { gm_bc_align32(r); break; }
        if (id == 1u) {
            uint32_t saw = 0u; uint64_t send = 0ull;
            (void)gm_bc_read_vbr(r, 8u);
            if (!gm_bc_enter_subblock(r, end_bit, &saw, &send)) break;
            r->bitpos = send;
        } else if (id == 2u) {
            gm_bc_abbrev_t ab;
            if (!gm_bc_read_abbrev_def(r, &ab) || !gm_bc_abbrev_list_push(&local, &ab)) { r->err = 1; break; }
        } else {
            uint32_t code = 0u, nops = 0u; const uint8_t *blob = NULL; size_t blen = 0u;
            if (!gm_bc_read_record(r, id, base, &local, &code, st->rec_ops, &nops, &blob, &blen)) break;
            if (code == 35u && nops >= 2u && blob) { /* METADATA_STRINGS */
                uint64_t nstr = st->rec_ops[0];
                uint64_t data_off = st->rec_ops[1];
                if (data_off > blen || nstr > GM_AIRR_MAX_MD_ENTRIES) { r->err = 1; break; }
                gm_bc_reader_t lr = { blob, (size_t)data_off, 0ull, data_off * 8ull, 0 };
                size_t cur = (size_t)data_off;
                for (uint64_t i = 0ull; i < nstr; ++i) {
                    uint64_t slen = gm_bc_read_vbr(&lr, 6u);
                    if (lr.err || slen > blen - cur) { r->err = 1; break; }
                    gm_md_entry_t me; memset(&me, 0, sizeof(me));
                    me.kind = GM_MD_STRING;
                    me.str = (char *)malloc((size_t)slen + 1u);
                    if (!me.str) { r->err = 1; break; }
                    memcpy(me.str, blob + cur, (size_t)slen);
                    me.str[slen] = '\0';
                    cur += (size_t)slen;
                    if (!gm_bc_push_md(st, me)) { r->err = 1; break; }
                }
            } else if (code == 1u) { /* METADATA_STRING_OLD */
                gm_md_entry_t me; memset(&me, 0, sizeof(me));
                me.kind = GM_MD_STRING;
                me.str = (char *)malloc(nops + 1u);
                if (!me.str) { r->err = 1; break; }
                for (uint32_t i = 0u; i < nops; ++i) me.str[i] = (char)(st->rec_ops[i] & 0xFFu);
                me.str[nops] = '\0';
                if (!gm_bc_push_md(st, me)) { r->err = 1; break; }
            } else if (code == 2u && nops >= 2u) { /* METADATA_VALUE: [type_id, val_id] */
                gm_md_entry_t me; memset(&me, 0, sizeof(me));
                me.kind = GM_MD_VALUE;
                me.val_id = (uint32_t)st->rec_ops[1];
                if (!gm_bc_push_md(st, me)) { r->err = 1; break; }
            } else if (code == 3u || code == 5u) { /* METADATA_NODE / METADATA_DISTINCT_NODE */
                gm_md_entry_t me; memset(&me, 0, sizeof(me));
                me.kind = GM_MD_NODE;
                me.nops = nops;
                if (nops > 0u) {
                    me.ops = (uint32_t *)malloc(nops * sizeof(uint32_t));
                    if (!me.ops) { r->err = 1; break; }
                    for (uint32_t i = 0u; i < nops; ++i) me.ops[i] = (uint32_t)st->rec_ops[i];
                }
                if (!gm_bc_push_md(st, me)) { r->err = 1; break; }
            } else if (code == 4u) { /* METADATA_NAME */
                char nm[64];
                size_t len = (nops < sizeof(nm) - 1u) ? nops : (sizeof(nm) - 1u);
                for (size_t i = 0u; i < len; ++i) nm[i] = (char)(st->rec_ops[i] & 0xFFu);
                nm[len] = '\0';
                pending_air_kernel = (nops == 10u && strcmp(nm, "air.kernel") == 0);
            } else if (code == 10u) { /* METADATA_NAMED_NODE (0-based metadata IDs) */
                if (pending_air_kernel && nops > 0u && !st->kernel_md_ids) {
                    st->kernel_md_ids = (uint32_t *)malloc(nops * sizeof(uint32_t));
                    if (st->kernel_md_ids) {
                        for (uint32_t i = 0u; i < nops; ++i) st->kernel_md_ids[i] = (uint32_t)st->rec_ops[i];
                        st->kernel_md_count = nops;
                    }
                }
                pending_air_kernel = 0;
            } else if (code == 6u || code == 11u || code == 36u || code == 38u || code == 39u) {
                /* KIND(6), ATTACHMENT(11), GLOBAL_DECL_ATTACHMENT(36), INDEX_OFFSET(38), INDEX(39):
                 * do not add a metadata table entry. */
            } else if (code == 7u || code == 8u || code == 9u ||
                       (code >= 12u && code <= 34u) || code == 37u ||
                       code == 40u || code == 41u || (code >= 44u && code <= 49u)) {
                /* Debug info / location / generic metadata records occupy one slot in the metadata table. */
                gm_md_entry_t me; memset(&me, 0, sizeof(me));
                me.kind = GM_MD_NONE;
                if (!gm_bc_push_md(st, me)) { r->err = 1; break; }
            }
        }
    }
    gm_bc_abbrev_list_destroy(&local);
    r->bitpos = end_bit;
    return !r->err;
}

static inline int gm_bc_parse_module(gm_bc_reader_t *r, gm_bc_state_t *st,
                                     uint32_t aw, uint64_t end_bit) {
    gm_bc_abbrev_list_t local = {0};
    const gm_bc_abbrev_list_t *base = gm_bc_find_blockinfo(st, 8u, 0);
    while (!r->err && r->bitpos < end_bit) {
        uint32_t id = gm_bc_read(r, aw);
        if (r->err) break;
        if (id == 0u) { gm_bc_align32(r); break; }
        if (id == 1u) {
            uint64_t sub_id = gm_bc_read_vbr(r, 8u);
            uint32_t saw = 0u; uint64_t send = 0ull;
            if (!gm_bc_enter_subblock(r, end_bit, &saw, &send)) break;
            if (sub_id == 0ull) {
                if (!gm_bc_parse_blockinfo(r, st, saw, send)) break;
            } else if (sub_id == 11ull) {
                if (!gm_bc_parse_constants(r, st, saw, send)) break;
            } else if (sub_id == 14ull) {
                if (!gm_bc_parse_vst(r, st, saw, send)) break;
            } else if (sub_id == 15ull) {
                if (!gm_bc_parse_metadata(r, st, saw, send)) break;
            } else {
                r->bitpos = send;
            }
        } else if (id == 2u) {
            gm_bc_abbrev_t ab;
            if (!gm_bc_read_abbrev_def(r, &ab) || !gm_bc_abbrev_list_push(&local, &ab)) { r->err = 1; break; }
        } else {
            uint32_t code = 0u, nops = 0u; const uint8_t *blob = NULL; size_t blen = 0u;
            if (!gm_bc_read_record(r, id, base, &local, &code, st->rec_ops, &nops, &blob, &blen)) break;
            if (code == 1u && nops >= 1u) { /* MODULE_CODE_VERSION */
                st->module_version = (uint32_t)st->rec_ops[0];
            } else if (code == 8u) { /* MODULE_CODE_FUNCTION */
                gm_val_entry_t ve; memset(&ve, 0, sizeof(ve));
                ve.kind = GM_VAL_FUNC;
                if (st->module_version >= 2u && nops >= 2u) {
                    ve.strtab_off = (uint32_t)st->rec_ops[0];
                    ve.strtab_len = (uint32_t)st->rec_ops[1];
                }
                if (!gm_bc_push_val(st, ve)) { r->err = 1; break; }
            } else if (code == 7u || code == 9u || code == 14u || code == 18u) {
                /* GLOBALVAR (7), ALIAS_OLD (9), ALIAS (14), IFUNC (18) occupy a global value slot. */
                gm_val_entry_t ve; memset(&ve, 0, sizeof(ve));
                ve.kind = GM_VAL_OTHER;
                if (!gm_bc_push_val(st, ve)) { r->err = 1; break; }
            }
        }
    }
    gm_bc_abbrev_list_destroy(&local);
    r->bitpos = end_bit;
    return !r->err;
}

static inline int gm_bc_parse_strtab(gm_bc_reader_t *r, gm_bc_state_t *st,
                                     uint32_t aw, uint64_t end_bit) {
    gm_bc_abbrev_list_t local = {0};
    const gm_bc_abbrev_list_t *base = gm_bc_find_blockinfo(st, 23u, 0);
    while (!r->err && r->bitpos < end_bit) {
        uint32_t id = gm_bc_read(r, aw);
        if (r->err) break;
        if (id == 0u) { gm_bc_align32(r); break; }
        if (id == 1u) {
            uint32_t saw = 0u; uint64_t send = 0ull;
            (void)gm_bc_read_vbr(r, 8u);
            if (!gm_bc_enter_subblock(r, end_bit, &saw, &send)) break;
            r->bitpos = send;
        } else if (id == 2u) {
            gm_bc_abbrev_t ab;
            if (!gm_bc_read_abbrev_def(r, &ab) || !gm_bc_abbrev_list_push(&local, &ab)) { r->err = 1; break; }
        } else {
            uint32_t code = 0u, nops = 0u; const uint8_t *blob = NULL; size_t blen = 0u;
            if (!gm_bc_read_record(r, id, base, &local, &code, st->rec_ops, &nops, &blob, &blen)) break;
            if (code == 1u && blob && blen > 0u) {
                st->strtab = blob;
                st->strtab_len = blen;
            }
        }
    }
    gm_bc_abbrev_list_destroy(&local);
    r->bitpos = end_bit;
    return !r->err;
}

static inline const char *gm_bc_md_str(const gm_bc_state_t *st, uint32_t op1) {
    if (op1 == 0u || op1 > st->md_count) return NULL;
    const gm_md_entry_t *e = &st->mds[op1 - 1u];
    return (e->kind == GM_MD_STRING) ? e->str : NULL;
}

static inline int gm_bc_md_int(const gm_bc_state_t *st, uint32_t op1, int64_t *out) {
    if (op1 == 0u || op1 > st->md_count) return 0;
    const gm_md_entry_t *e = &st->mds[op1 - 1u];
    if (e->kind != GM_MD_VALUE || e->val_id >= st->val_count) return 0;
    if (st->vals[e->val_id].kind != GM_VAL_INT) return 0;
    *out = st->vals[e->val_id].ival;
    return 1;
}

static inline int gm_bc_md_func_name(const gm_bc_state_t *st, uint32_t op1, char *out, size_t cap) {
    out[0] = '\0';
    if (op1 == 0u || op1 > st->md_count) return 0;
    const gm_md_entry_t *e = &st->mds[op1 - 1u];
    if (e->kind != GM_MD_VALUE || e->val_id >= st->val_count) return 0;
    const gm_val_entry_t *v = &st->vals[e->val_id];
    if (v->kind != GM_VAL_FUNC) return 0;
    if (st->strtab && v->strtab_len > 0u &&
        (size_t)v->strtab_off <= st->strtab_len &&
        (size_t)v->strtab_len <= st->strtab_len - (size_t)v->strtab_off) {
        size_t n = v->strtab_len < (cap - 1u) ? (size_t)v->strtab_len : (cap - 1u);
        memcpy(out, st->strtab + v->strtab_off, n);
        out[n] = '\0';
        return 1;
    }
    if (v->vst_name && v->vst_name[0]) {
        size_t n = strlen(v->vst_name);
        if (n >= cap) n = cap - 1u;
        memcpy(out, v->vst_name, n);
        out[n] = '\0';
        return 1;
    }
    return 0;
}

static inline void gm_bc_copy_str(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1u;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static inline int gm_bc_parse_arg_md(const gm_bc_state_t *st, uint32_t op1, gm_airr_arg_t *out) {
    memset(out, 0, sizeof(*out));
    if (op1 == 0u || op1 > st->md_count) return 0;
    const gm_md_entry_t *node = &st->mds[op1 - 1u];
    if (node->kind != GM_MD_NODE || node->nops < 2u) return 0;

    const char *tag = gm_bc_md_str(st, node->ops[1]);
    if (!tag) return 0;
    int is_buf = (strcmp(tag, "air.buffer") == 0);
    int is_cst = (strcmp(tag, "air.constant") == 0);
    int is_tex = (strcmp(tag, "air.texture") == 0);
    int is_smp = (strcmp(tag, "air.sampler") == 0);
    if (!is_buf && !is_cst && !is_tex && !is_smp) return 0;

    out->array_len = 1u;
    out->access = GM_AIRR_ACCESS_READ;
    out->active = 1u;
    int64_t addr_space = 1;

    for (uint32_t i = 2u; i < node->nops; ++i) {
        const char *k = gm_bc_md_str(st, node->ops[i]);
        if (!k) continue;
        if (strcmp(k, "air.location_index") == 0) {
            int64_t v = 0;
            if (i + 1u < node->nops && gm_bc_md_int(st, node->ops[i + 1u], &v) && v >= 0) {
                out->index = (uint32_t)v;
                i++;
                int64_t al = 1;
                if (i + 1u < node->nops && gm_bc_md_int(st, node->ops[i + 1u], &al) && al >= 1) {
                    out->array_len = (uint32_t)al;
                    i++;
                }
            }
        } else if (strcmp(k, "air.read") == 0 || strcmp(k, "air.sample") == 0) {
            out->access = GM_AIRR_ACCESS_READ;
        } else if (strcmp(k, "air.write") == 0) {
            out->access = GM_AIRR_ACCESS_WRITE;
        } else if (strcmp(k, "air.read_write") == 0) {
            out->access = GM_AIRR_ACCESS_READ_WRITE;
        } else if (strcmp(k, "air.address_space") == 0) {
            int64_t v = 1;
            if (i + 1u < node->nops && gm_bc_md_int(st, node->ops[i + 1u], &v)) {
                addr_space = v;
                i++;
            }
        } else if (strcmp(k, "air.arg_type_size") == 0) {
            int64_t v = 0;
            if (i + 1u < node->nops && gm_bc_md_int(st, node->ops[i + 1u], &v) && v > 0) {
                out->data_size = (uint32_t)v;
                i++;
            }
        } else if (strcmp(k, "air.arg_type_align_size") == 0) {
            int64_t v = 0;
            if (i + 1u < node->nops && gm_bc_md_int(st, node->ops[i + 1u], &v) && v > 0) {
                out->alignment = (uint32_t)v;
                i++;
            }
        } else if (strcmp(k, "air.arg_type_name") == 0) {
            const char *s = (i + 1u < node->nops) ? gm_bc_md_str(st, node->ops[i + 1u]) : NULL;
            if (s) { gm_bc_copy_str(out->type_name, sizeof(out->type_name), s); i++; }
        } else if (strcmp(k, "air.arg_name") == 0) {
            const char *s = (i + 1u < node->nops) ? gm_bc_md_str(st, node->ops[i + 1u]) : NULL;
            if (s) { gm_bc_copy_str(out->name, sizeof(out->name), s); i++; }
        } else if (strcmp(k, "air.arg_unused") == 0) {
            out->active = 0u;
        }
    }

    if (is_buf) {
        if (addr_space == 2) out->kind = GM_AIRR_ARG_BUFFER_CONSTANT;
        else if (addr_space == 3) out->kind = GM_AIRR_ARG_BUFFER_THREADGROUP;
        else out->kind = GM_AIRR_ARG_BUFFER_DEVICE;
        if (out->data_size == 0u) out->data_size = 1u;
        if (out->alignment == 0u) out->alignment = 1u;
        if (!out->type_name[0]) gm_bc_copy_str(out->type_name, sizeof(out->type_name), "uchar");
    } else if (is_cst) {
        out->kind = GM_AIRR_ARG_CONSTANT_BYVAL;
        out->access = GM_AIRR_ACCESS_READ;
        if (out->data_size == 0u) out->data_size = 4u;
        if (out->alignment == 0u) out->alignment = out->data_size;
        if (!out->type_name[0]) gm_bc_copy_str(out->type_name, sizeof(out->type_name), "uchar");
    } else if (is_tex) {
        out->kind = GM_AIRR_ARG_TEXTURE;
        if (!out->type_name[0]) gm_bc_copy_str(out->type_name, sizeof(out->type_name), "texture2d<float, read>");
    } else {
        out->kind = GM_AIRR_ARG_SAMPLER;
        out->access = GM_AIRR_ACCESS_READ;
        gm_bc_copy_str(out->type_name, sizeof(out->type_name), "sampler");
    }
    return 1;
}

static inline int gm_airr_extract_kernel(const uint8_t *raw, size_t raw_len,
                                         const char *want_name,
                                         gm_airr_kernel_t *out) {
    memset(out, 0, sizeof(*out));
    if (!raw || raw_len < 8u) return 0;

    const uint8_t *bc = raw;
    size_t bc_len = raw_len;
    uint32_t magic = gm_bc_le32(bc);
    if (magic == 0x0B17C0DEu) { /* LLVM Bitcode Wrapper */
        if (raw_len < 20u) return 0;
        uint32_t off = gm_bc_le32(raw + 8u);
        uint32_t sz  = gm_bc_le32(raw + 12u);
        if (off > raw_len || sz < 8u || sz > raw_len - off) return 0;
        bc = raw + off;
        bc_len = sz;
        magic = gm_bc_le32(bc);
    }
    if (magic != 0xDEC04342u) return 0; /* 'B','C',0xc0,0xde */

    gm_bc_state_t *st = (gm_bc_state_t *)calloc(1u, sizeof(*st));
    if (!st) return 0;
    gm_bc_reader_t r = { bc, bc_len, 32ull, (uint64_t)bc_len * 8ull, 0 };

    while (!r.err && r.bitpos + 2ull <= r.bitlen) {
        uint32_t id = gm_bc_read(&r, 2u);
        if (r.err || id == 0u) break;
        if (id != 1u) { r.err = 1; break; }
        uint64_t bid = gm_bc_read_vbr(&r, 8u);
        uint32_t saw = 0u; uint64_t send = 0ull;
        if (!gm_bc_enter_subblock(&r, r.bitlen, &saw, &send)) break;
        if (bid == 8ull) {
            if (!gm_bc_parse_module(&r, st, saw, send)) break;
        } else if (bid == 23ull) {
            if (!gm_bc_parse_strtab(&r, st, saw, send)) break;
        } else {
            r.bitpos = send;
        }
    }

    int found = 0;
    if (!r.err && st->kernel_md_count > 0u) {
        uint32_t chosen_idx = UINT32_MAX;
        char chosen_name[128] = {0};
        for (uint32_t ki = 0u; ki < st->kernel_md_count; ++ki) {
            uint32_t kid = st->kernel_md_ids[ki];
            if (kid >= st->md_count || st->mds[kid].kind != GM_MD_NODE || st->mds[kid].nops < 3u)
                continue;
            char nm[128] = {0};
            if (!gm_bc_md_func_name(st, st->mds[kid].ops[0], nm, sizeof(nm))) continue;
            if (want_name && want_name[0]) {
                if (strcmp(nm, want_name) == 0) {
                    chosen_idx = kid;
                    gm_bc_copy_str(chosen_name, sizeof(chosen_name), nm);
                    break;
                }
            }
            if (chosen_idx == UINT32_MAX && st->kernel_md_count == 1u) {
                chosen_idx = kid;
                gm_bc_copy_str(chosen_name, sizeof(chosen_name), nm);
            }
        }
        if (chosen_idx != UINT32_MAX) {
            const gm_md_entry_t *knode = &st->mds[chosen_idx];
            gm_bc_copy_str(out->name, sizeof(out->name), chosen_name);
            uint32_t in_op1 = knode->ops[2];
            if (in_op1 > 0u && in_op1 <= st->md_count && st->mds[in_op1 - 1u].kind == GM_MD_NODE) {
                const gm_md_entry_t *inputs = &st->mds[in_op1 - 1u];
                uint32_t cap = inputs->nops < GM_AIRR_MAX_ARGS ? inputs->nops : GM_AIRR_MAX_ARGS;
                if (cap > 0u) {
                    out->args = (gm_airr_arg_t *)calloc(cap, sizeof(*out->args));
                    if (out->args) {
                        for (uint32_t ai = 0u; ai < cap; ++ai) {
                            gm_airr_arg_t parsed;
                            if (gm_bc_parse_arg_md(st, inputs->ops[ai], &parsed)) {
                                out->args[out->arg_count++] = parsed;
                            }
                        }
                        found = 1;
                    }
                } else {
                    found = 1;
                }
            } else {
                found = 1;
            }
        }
    }

    gm_bc_state_destroy(st);
    free(st);
    if (!found) gm_airr_kernel_destroy(out);
    return found;
}

/* ---- Part 2: Back-to-front Apple AIRR (0.4.0) flatbuffer serializer ---- */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   pos;
    int      err;
} gm_airr_fb_t;

static inline int gm_airr_fb_init(gm_airr_fb_t *f, size_t init_cap) {
    memset(f, 0, sizeof(*f));
    if (init_cap < 512u) init_cap = 512u;
    f->buf = (uint8_t *)malloc(init_cap);
    if (!f->buf) { f->err = 1; return 0; }
    f->cap = init_cap;
    f->pos = init_cap;
    return 1;
}

static inline void gm_airr_fb_destroy(gm_airr_fb_t *f) {
    free(f->buf);
    memset(f, 0, sizeof(*f));
}

static inline int gm_airr_fb_reserve(gm_airr_fb_t *f, size_t need) {
    if (f->err) return 0;
    if (need <= f->pos) return 1;
    size_t used = f->cap - f->pos;
    size_t ncap = f->cap;
    while (ncap - used < need) {
        if (ncap > GM_AIRR_MAX_OUT_BYTES / 2u) { f->err = 1; return 0; }
        ncap *= 2u;
    }
    uint8_t *nb = (uint8_t *)malloc(ncap);
    if (!nb) { f->err = 1; return 0; }
    memcpy(nb + (ncap - used), f->buf + f->pos, used);
    free(f->buf);
    f->buf = nb;
    f->pos = ncap - used;
    f->cap = ncap;
    return 1;
}

static inline uint32_t gm_airr_fb_offset(const gm_airr_fb_t *f) {
    return (uint32_t)(f->cap - f->pos); /* distance from end (stable across realloc!) */
}

static inline uint8_t *gm_airr_fb_ptr(gm_airr_fb_t *f, uint32_t dist_from_end) {
    return f->buf + (f->cap - dist_from_end);
}

static inline void gm_airr_fb_align(gm_airr_fb_t *f, size_t align) {
    if (f->err || align <= 1u) return;
    size_t used = f->cap - f->pos;
    size_t rem = used % align;
    if (rem == 0u) return;
    size_t pad = align - rem;
    if (!gm_airr_fb_reserve(f, pad)) return;
    f->pos -= pad;
    memset(f->buf + f->pos, 0, pad);
}

static inline uint32_t gm_airr_fb_push_bytes(gm_airr_fb_t *f, const void *data, size_t n, size_t align) {
    gm_airr_fb_align(f, align);
    size_t pad = (align > 1u) ? ((align - (n % align)) % align) : 0u;
    if (!gm_airr_fb_reserve(f, n + pad)) return 0u;
    if (pad) { f->pos -= pad; memset(f->buf + f->pos, 0, pad); }
    f->pos -= n;
    if (data && n) memcpy(f->buf + f->pos, data, n);
    else if (n) memset(f->buf + f->pos, 0, n);
    return gm_airr_fb_offset(f);
}

static inline uint32_t gm_airr_fb_push_str(gm_airr_fb_t *f, const char *s) {
    if (!s) s = "";
    size_t n = strlen(s);
    gm_airr_fb_align(f, 4u);
    size_t pad = (4u - ((n + 1u) % 4u)) % 4u;
    if (!gm_airr_fb_reserve(f, 4u + n + 1u + pad)) return 0u;
    if (pad) { f->pos -= pad; memset(f->buf + f->pos, 0, pad); }
    f->pos -= (n + 1u);
    memcpy(f->buf + f->pos, s, n + 1u);
    f->pos -= 4u;
    uint32_t len32 = (uint32_t)n;
    memcpy(f->buf + f->pos, &len32, 4u);
    return gm_airr_fb_offset(f);
}

static inline uint32_t gm_airr_fb_push_u32vec(gm_airr_fb_t *f, const uint32_t *vals, uint32_t count) {
    gm_airr_fb_align(f, 4u);
    size_t bytes = (size_t)count * 4u;
    if (!gm_airr_fb_reserve(f, 4u + bytes)) return 0u;
    if (bytes) { f->pos -= bytes; memcpy(f->buf + f->pos, vals, bytes); }
    f->pos -= 4u;
    memcpy(f->buf + f->pos, &count, 4u);
    return gm_airr_fb_offset(f);
}

/* Relative forward uoffset from field_dist (distance from end) to target_dist (closer to end). */
static inline void gm_airr_fb_write_uoff(gm_airr_fb_t *f, uint32_t field_dist, uint32_t target_dist) {
    if (f->err || field_dist < target_dist) { f->err = 1; return; }
    uint32_t rel = field_dist - target_dist;
    memcpy(gm_airr_fb_ptr(f, field_dist), &rel, 4u);
}

static inline void gm_airr_fb_write_soff(gm_airr_fb_t *f, uint32_t table_dist, uint32_t vtable_dist) {
    if (f->err) return;
    /* vtable_pos = cap - vtable_dist; table_pos = cap - table_dist; soff = table_pos - vtable_pos = vtable_dist - table_dist */
    int32_t soff = (int32_t)((int64_t)vtable_dist - (int64_t)table_dist);
    memcpy(gm_airr_fb_ptr(f, table_dist), &soff, 4u);
}

static inline int gm_airr_build(const gm_airr_kernel_t *k, uint8_t **out_bytes, size_t *out_len) {
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    if (!k || !out_bytes || !out_len || k->arg_count > GM_AIRR_MAX_ARGS ||
        (k->arg_count > 0u && !k->args)) return 0;

    gm_airr_fb_t f;
    if (!gm_airr_fb_init(&f, 1024u)) return 0;

    uint32_t arg_node_dists[GM_AIRR_MAX_ARGS];
    uint32_t arg_indices[GM_AIRR_MAX_ARGS];

    /* Emit argument nodes back-to-front (higher node indices first, matching Apple flatbuffers). */
    for (uint32_t rev = k->arg_count; rev > 0u; --rev) {
        uint32_t i = rev - 1u;
        const gm_airr_arg_t *a = &k->args[i];
        arg_indices[i] = i + 1u;

        uint32_t s_name = gm_airr_fb_push_str(&f, a->name);
        uint32_t s_type = gm_airr_fb_push_str(&f, a->type_name);
        uint32_t pay_dist = 0u;
        uint32_t node_tag = 0x40000u;
        uint32_t arr_len = a->array_len ? a->array_len : 1u;

        if (a->kind == GM_AIRR_ARG_BUFFER_DEVICE ||
            a->kind == GM_AIRR_ARG_BUFFER_CONSTANT ||
            a->kind == GM_AIRR_ARG_BUFFER_THREADGROUP) {
            node_tag = 0x40000u;
            uint32_t sz = a->data_size ? a->data_size : 1u;
            uint32_t al = a->alignment ? a->alignment : 1u;
            if (a->kind == GM_AIRR_ARG_BUFFER_CONSTANT) {
                /* tlen=36: f1=+8(sz), f2=+12(idx), f3=+16(arr), f4=+6(acc), f5=+7(2), f8=+20(sz), f9=+24(al), f10=+28(type), f11=+32(name) */
                pay_dist = gm_airr_fb_push_bytes(&f, NULL, 36u, 4u);
                if (f.err) { gm_airr_fb_destroy(&f); return 0; }
                uint8_t *p = gm_airr_fb_ptr(&f, pay_dist);
                p[6] = (uint8_t)a->access;
                p[7] = 2u;
                memcpy(p + 8u,  &sz, 4u);
                memcpy(p + 12u, &a->index, 4u);
                memcpy(p + 16u, &arr_len, 4u);
                memcpy(p + 20u, &sz, 4u);
                memcpy(p + 24u, &al, 4u);
                gm_airr_fb_write_uoff(&f, pay_dist - 28u, s_type);
                gm_airr_fb_write_uoff(&f, pay_dist - 32u, s_name);
                uint16_t vt[14] = { 28u, 36u, 0u, 8u, 12u, 16u, 6u, 7u, 0u, 0u, 20u, 24u, 28u, 32u };
                uint32_t vtd = gm_airr_fb_push_bytes(&f, vt, sizeof(vt), 2u);
                gm_airr_fb_write_soff(&f, pay_dist, vtd);
            } else {
                /* tlen=32: f2=+8(idx), f3=+12(arr), f4=+6(acc), f5=+7(optional 3 for tg), f8=+16(sz), f9=+20(al), f10=+24(type), f11=+28(name) */
                pay_dist = gm_airr_fb_push_bytes(&f, NULL, 32u, 4u);
                if (f.err) { gm_airr_fb_destroy(&f); return 0; }
                uint8_t *p = gm_airr_fb_ptr(&f, pay_dist);
                p[6] = (uint8_t)a->access;
                p[7] = (a->kind == GM_AIRR_ARG_BUFFER_THREADGROUP) ? 3u : 0u;
                memcpy(p + 8u,  &a->index, 4u);
                memcpy(p + 12u, &arr_len, 4u);
                memcpy(p + 16u, &sz, 4u);
                memcpy(p + 20u, &al, 4u);
                gm_airr_fb_write_uoff(&f, pay_dist - 24u, s_type);
                gm_airr_fb_write_uoff(&f, pay_dist - 28u, s_name);
                uint16_t f5_off = (a->kind == GM_AIRR_ARG_BUFFER_THREADGROUP) ? 7u : 0u;
                uint16_t vt[14] = { 28u, 32u, 0u, 0u, 8u, 12u, 6u, f5_off, 0u, 0u, 16u, 20u, 24u, 28u };
                uint32_t vtd = gm_airr_fb_push_bytes(&f, vt, sizeof(vt), 2u);
                gm_airr_fb_write_soff(&f, pay_dist, vtd);
            }
        } else if (a->kind == GM_AIRR_ARG_CONSTANT_BYVAL) {
            node_tag = 0x40003u;
            uint32_t sz = a->data_size ? a->data_size : 4u;
            uint32_t al = a->alignment ? a->alignment : sz;
            /* tlen=28: f1=+8(idx), f4=+12(sz), f5=+16(al), f6=+20(type), f7=+24(name), f8=+7(unused=1 if !active) */
            pay_dist = gm_airr_fb_push_bytes(&f, NULL, 28u, 4u);
            if (f.err) { gm_airr_fb_destroy(&f); return 0; }
            uint8_t *p = gm_airr_fb_ptr(&f, pay_dist);
            p[7] = a->active ? 0u : 1u;
            memcpy(p + 8u,  &a->index, 4u);
            memcpy(p + 12u, &sz, 4u);
            memcpy(p + 16u, &al, 4u);
            gm_airr_fb_write_uoff(&f, pay_dist - 20u, s_type);
            gm_airr_fb_write_uoff(&f, pay_dist - 24u, s_name);
            uint16_t f8_off = a->active ? 0u : 7u;
            uint16_t vt[11] = { 22u, 28u, 0u, 8u, 0u, 0u, 12u, 16u, 20u, 24u, f8_off };
            uint32_t vtd = gm_airr_fb_push_bytes(&f, vt, sizeof(vt), 2u);
            gm_airr_fb_write_soff(&f, pay_dist, vtd);
        } else if (a->kind == GM_AIRR_ARG_TEXTURE) {
            node_tag = 0x40002u;
            /* tlen=24: f1=+8(idx), f2=+12(arr), f3=+7(access), f5=+16(type), f6=+20(name) */
            pay_dist = gm_airr_fb_push_bytes(&f, NULL, 24u, 4u);
            if (f.err) { gm_airr_fb_destroy(&f); return 0; }
            uint8_t *p = gm_airr_fb_ptr(&f, pay_dist);
            p[7] = (uint8_t)a->access;
            memcpy(p + 8u,  &a->index, 4u);
            memcpy(p + 12u, &arr_len, 4u);
            gm_airr_fb_write_uoff(&f, pay_dist - 16u, s_type);
            gm_airr_fb_write_uoff(&f, pay_dist - 20u, s_name);
            uint16_t vt[9] = { 18u, 24u, 0u, 8u, 12u, 7u, 0u, 16u, 20u };
            uint32_t vtd = gm_airr_fb_push_bytes(&f, vt, sizeof(vt), 2u);
            gm_airr_fb_write_soff(&f, pay_dist, vtd);
        } else { /* GM_AIRR_ARG_SAMPLER */
            node_tag = 0x40001u;
            /* tlen=24: f1=+8(idx), f2=+12(arr), f3=+16(type), f4=+20(name), f5=+7(unused=1 if !active) */
            pay_dist = gm_airr_fb_push_bytes(&f, NULL, 24u, 4u);
            if (f.err) { gm_airr_fb_destroy(&f); return 0; }
            uint8_t *p = gm_airr_fb_ptr(&f, pay_dist);
            p[7] = a->active ? 0u : 1u;
            memcpy(p + 8u,  &a->index, 4u);
            memcpy(p + 12u, &arr_len, 4u);
            gm_airr_fb_write_uoff(&f, pay_dist - 16u, s_type);
            gm_airr_fb_write_uoff(&f, pay_dist - 20u, s_name);
            uint16_t f5_off = a->active ? 0u : 7u;
            uint16_t vt[8] = { 16u, 24u, 0u, 8u, 12u, 16u, 20u, f5_off };
            uint32_t vtd = gm_airr_fb_push_bytes(&f, vt, sizeof(vt), 2u);
            gm_airr_fb_write_soff(&f, pay_dist, vtd);
        }

        /* Node table (12 bytes): soff(+0), f0=node_tag(+4), f1=uoff(pay)(+8) */
        uint32_t nd = gm_airr_fb_push_bytes(&f, NULL, 12u, 4u);
        if (f.err) { gm_airr_fb_destroy(&f); return 0; }
        memcpy(gm_airr_fb_ptr(&f, nd) + 4u, &node_tag, 4u);
        gm_airr_fb_write_uoff(&f, nd - 8u, pay_dist);
        arg_node_dists[i] = nd;
    }

    /* Kernel payload + Node[0] */
    uint32_t s_kname = gm_airr_fb_push_str(&f, k->name[0] ? k->name : "kernel");
    uint32_t kargs_vec = gm_airr_fb_push_u32vec(&f, arg_indices, k->arg_count);
    uint32_t kpay_dist = gm_airr_fb_push_bytes(&f, NULL, 12u, 4u);
    if (f.err) { gm_airr_fb_destroy(&f); return 0; }
    gm_airr_fb_write_uoff(&f, kpay_dist - 4u, s_kname);
    gm_airr_fb_write_uoff(&f, kpay_dist - 8u, kargs_vec);
    uint16_t kpv[5] = { 10u, 12u, 4u, 0u, 8u };
    uint32_t kpvd = gm_airr_fb_push_bytes(&f, kpv, sizeof(kpv), 2u);
    gm_airr_fb_write_soff(&f, kpay_dist, kpvd);

    uint32_t n0_dist = gm_airr_fb_push_bytes(&f, NULL, 12u, 4u);
    if (f.err) { gm_airr_fb_destroy(&f); return 0; }
    uint32_t ktag = 2u;
    memcpy(gm_airr_fb_ptr(&f, n0_dist) + 4u, &ktag, 4u);
    gm_airr_fb_write_uoff(&f, n0_dist - 8u, kpay_dist);

    /* Shared Node vtable */
    uint16_t nv[4] = { 8u, 12u, 4u, 8u };
    uint32_t nvd = gm_airr_fb_push_bytes(&f, nv, sizeof(nv), 2u);
    gm_airr_fb_write_soff(&f, n0_dist, nvd);
    for (uint32_t i = 0u; i < k->arg_count; ++i) {
        gm_airr_fb_write_soff(&f, arg_node_dists[i], nvd);
    }

    /* Nodes offset vector: [Node[0], Node[1], ..., Node[N]] */
    uint32_t total_nodes = 1u + k->arg_count;
    uint32_t nvec_dist = gm_airr_fb_push_bytes(&f, NULL, 4u + (size_t)total_nodes * 4u, 4u);
    if (f.err) { gm_airr_fb_destroy(&f); return 0; }
    memcpy(gm_airr_fb_ptr(&f, nvec_dist), &total_nodes, 4u);
    gm_airr_fb_write_uoff(&f, nvec_dist - 4u, n0_dist);
    for (uint32_t i = 0u; i < k->arg_count; ++i) {
        gm_airr_fb_write_uoff(&f, nvec_dist - (8u + i * 4u), arg_node_dists[i]);
    }

    /* Root.f4 kernel index vector: [0] */
    uint32_t zero = 0u;
    uint32_t kvec_dist = gm_airr_fb_push_u32vec(&f, &zero, 1u);

    /* Root table (24 bytes): soff(+0), f0={0,4,0}(+4..+15), f1=uoff(nvec)(+16), f4=uoff(kvec)(+20) */
    uint32_t root_dist = gm_airr_fb_push_bytes(&f, NULL, 24u, 4u);
    if (f.err) { gm_airr_fb_destroy(&f); return 0; }
    uint32_t ver[3] = { 0u, 4u, 0u };
    memcpy(gm_airr_fb_ptr(&f, root_dist) + 4u, ver, sizeof(ver));
    gm_airr_fb_write_uoff(&f, root_dist - 16u, nvec_dist);
    gm_airr_fb_write_uoff(&f, root_dist - 20u, kvec_dist);
    uint16_t rv[7] = { 14u, 24u, 4u, 16u, 0u, 0u, 20u };
    uint32_t rvd = gm_airr_fb_push_bytes(&f, rv, sizeof(rv), 2u);
    gm_airr_fb_write_soff(&f, root_dist, rvd);

    /* File header (8 bytes): u32 root_offset(+0), "AIRR"(+4) */
    gm_airr_fb_align(&f, 4u);
    uint32_t hdr_dist = gm_airr_fb_push_bytes(&f, NULL, 8u, 4u);
    if (f.err) { gm_airr_fb_destroy(&f); return 0; }
    uint32_t root_off = hdr_dist - root_dist;
    memcpy(gm_airr_fb_ptr(&f, hdr_dist), &root_off, 4u);
    memcpy(gm_airr_fb_ptr(&f, hdr_dist) + 4u, "AIRR", 4u);

    size_t final_len = (size_t)hdr_dist;
    uint8_t *copy = (uint8_t *)malloc(final_len);
    if (!copy) { gm_airr_fb_destroy(&f); return 0; }
    memcpy(copy, f.buf + f.pos, final_len);
    gm_airr_fb_destroy(&f);
    *out_bytes = copy;
    *out_len = final_len;
    return 1;
}

static inline int gm_airr_synthesize_from_bitcode(const uint8_t *bc, size_t bc_len,
                                                  const char *fn_name,
                                                  uint8_t **out_bytes, size_t *out_len) {
    if (out_bytes) *out_bytes = NULL;
    if (out_len) *out_len = 0u;
    gm_airr_kernel_t k;
    if (!gm_airr_extract_kernel(bc, bc_len, fn_name, &k)) return 0;
    int ok = gm_airr_build(&k, out_bytes, out_len);
    gm_airr_kernel_destroy(&k);
    return ok;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_AIRR_SYNTH_H */
