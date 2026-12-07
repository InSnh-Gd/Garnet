/*
 * Host ASan+UBSan unit tests for garnet_airr_synth.h:
 * LLVM AIR bitcode !air.kernel metadata extraction and Apple AIRR (0.4.0)
 * flatbuffer synthesis (including OpenCL by-value 0x40003 / type=22 arguments).
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_airr_synth.h"

/* ---- Bounds-checked FlatBuffers reader for AIRR schema verification ---- */

static uint16_t rd_u16(const uint8_t *b, size_t len, size_t off) {
    assert(off + 2u <= len);
    uint16_t v = 0;
    memcpy(&v, b + off, 2u);
    return v;
}

static uint32_t rd_u32(const uint8_t *b, size_t len, size_t off) {
    assert(off + 4u <= len);
    uint32_t v = 0;
    memcpy(&v, b + off, 4u);
    return v;
}

static int32_t rd_i32(const uint8_t *b, size_t len, size_t off) {
    assert(off + 4u <= len);
    int32_t v = 0;
    memcpy(&v, b + off, 4u);
    return v;
}

static size_t fb_field_off(const uint8_t *b, size_t len, size_t tbl, uint32_t field_idx) {
    int32_t soff = rd_i32(b, len, tbl);
    assert((int64_t)tbl - (int64_t)soff >= 0);
    size_t vt = (size_t)((int64_t)tbl - (int64_t)soff);
    uint16_t vlen = rd_u16(b, len, vt);
    uint16_t tlen = rd_u16(b, len, vt + 2u);
    assert(vlen >= 4u && vt + vlen <= len);
    assert(tlen >= 4u && tbl + tlen <= len);
    size_t slot = 4u + (size_t)field_idx * 2u;
    if (slot + 2u > vlen) return 0u;
    uint16_t foff = rd_u16(b, len, vt + slot);
    if (foff == 0u) return 0u;
    assert(foff < tlen);
    return tbl + foff;
}

static const char *fb_read_str(const uint8_t *b, size_t len, size_t field_pos) {
    assert(field_pos != 0u);
    uint32_t rel = rd_u32(b, len, field_pos);
    assert(rel > 0u && field_pos + rel + 4u <= len);
    size_t spos = field_pos + rel;
    uint32_t slen = rd_u32(b, len, spos);
    assert(spos + 4u + slen + 1u <= len);
    assert(b[spos + 4u + slen] == 0u);
    return (const char *)(b + spos + 4u);
}

static void verify_airr_matches_kernel(const uint8_t *buf, size_t len, const gm_airr_kernel_t *k) {
    assert(buf && len >= 16u);
    assert(memcmp(buf + 4u, "AIRR", 4u) == 0);
    uint32_t root = rd_u32(buf, len, 0u);
    assert(root >= 8u && root < len);

    /* Root.f0 = {0, 4, 0} */
    size_t f0 = fb_field_off(buf, len, root, 0u);
    assert(f0 != 0u);
    assert(rd_u32(buf, len, f0) == 0u);
    assert(rd_u32(buf, len, f0 + 4u) == 4u);
    assert(rd_u32(buf, len, f0 + 8u) == 0u);

    /* Root.f4 = [0] */
    size_t f4 = fb_field_off(buf, len, root, 4u);
    assert(f4 != 0u);
    size_t kvec = f4 + rd_u32(buf, len, f4);
    assert(rd_u32(buf, len, kvec) == 1u);
    assert(rd_u32(buf, len, kvec + 4u) == 0u);

    /* Root.f1 = Nodes offset vector */
    size_t f1 = fb_field_off(buf, len, root, 1u);
    assert(f1 != 0u);
    size_t nvec = f1 + rd_u32(buf, len, f1);
    uint32_t ncount = rd_u32(buf, len, nvec);
    assert(ncount == 1u + k->arg_count);

    /* Node[0] = Kernel */
    size_t n0_slot = nvec + 4u;
    size_t n0 = n0_slot + rd_u32(buf, len, n0_slot);
    assert(rd_u32(buf, len, fb_field_off(buf, len, n0, 0u)) == 2u);
    size_t n0_f1 = fb_field_off(buf, len, n0, 1u);
    size_t kpay = n0_f1 + rd_u32(buf, len, n0_f1);
    const char *exp_kname = k->name[0] ? k->name : "kernel";
    assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, kpay, 0u)), exp_kname) == 0);
    size_t kargs_f = fb_field_off(buf, len, kpay, 2u);
    size_t kargs = kargs_f + rd_u32(buf, len, kargs_f);
    assert(rd_u32(buf, len, kargs) == k->arg_count);
    for (uint32_t i = 0u; i < k->arg_count; ++i) {
        assert(rd_u32(buf, len, kargs + 4u + (size_t)i * 4u) == i + 1u);
    }

    /* Node[1..N] = Arguments */
    for (uint32_t i = 0u; i < k->arg_count; ++i) {
        const gm_airr_arg_t *a = &k->args[i];
        size_t nslot = nvec + 4u + (size_t)(i + 1u) * 4u;
        size_t nt = nslot + rd_u32(buf, len, nslot);
        uint32_t tag = rd_u32(buf, len, fb_field_off(buf, len, nt, 0u));
        size_t nf1 = fb_field_off(buf, len, nt, 1u);
        size_t pay = nf1 + rd_u32(buf, len, nf1);
        uint32_t exp_arr = a->array_len ? a->array_len : 1u;

        if (a->kind == GM_AIRR_ARG_BUFFER_DEVICE ||
            a->kind == GM_AIRR_ARG_BUFFER_CONSTANT ||
            a->kind == GM_AIRR_ARG_BUFFER_THREADGROUP) {
            assert(tag == 0x40000u);
            uint32_t exp_sz = a->data_size ? a->data_size : 1u;
            uint32_t exp_al = a->alignment ? a->alignment : 1u;
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 2u)) == a->index);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 3u)) == exp_arr);
            assert(buf[fb_field_off(buf, len, pay, 4u)] == (uint8_t)a->access);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 8u)) == exp_sz);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 9u)) == exp_al);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 10u)), a->type_name) == 0);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 11u)), a->name) == 0);
            size_t pf1 = fb_field_off(buf, len, pay, 1u);
            size_t pf5 = fb_field_off(buf, len, pay, 5u);
            if (a->kind == GM_AIRR_ARG_BUFFER_CONSTANT) {
                assert(pf1 != 0u && rd_u32(buf, len, pf1) == exp_sz);
                assert(pf5 != 0u && buf[pf5] == 2u);
            } else if (a->kind == GM_AIRR_ARG_BUFFER_THREADGROUP) {
                assert(pf1 == 0u);
                assert(pf5 != 0u && buf[pf5] == 3u);
            } else {
                assert(pf1 == 0u && pf5 == 0u);
            }
        } else if (a->kind == GM_AIRR_ARG_CONSTANT_BYVAL) {
            assert(tag == 0x40003u);
            uint32_t exp_sz = a->data_size ? a->data_size : 4u;
            uint32_t exp_al = a->alignment ? a->alignment : exp_sz;
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 1u)) == a->index);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 4u)) == exp_sz);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 5u)) == exp_al);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 6u)), a->type_name) == 0);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 7u)), a->name) == 0);
            size_t pf8 = fb_field_off(buf, len, pay, 8u);
            if (a->active) assert(pf8 == 0u);
            else assert(pf8 != 0u && buf[pf8] == 1u);
        } else if (a->kind == GM_AIRR_ARG_TEXTURE) {
            assert(tag == 0x40002u);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 1u)) == a->index);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 2u)) == exp_arr);
            assert(buf[fb_field_off(buf, len, pay, 3u)] == (uint8_t)a->access);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 5u)), a->type_name) == 0);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 6u)), a->name) == 0);
        } else {
            assert(tag == 0x40001u);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 1u)) == a->index);
            assert(rd_u32(buf, len, fb_field_off(buf, len, pay, 2u)) == exp_arr);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 3u)), a->type_name) == 0);
            assert(strcmp(fb_read_str(buf, len, fb_field_off(buf, len, pay, 4u)), a->name) == 0);
            size_t pf5 = fb_field_off(buf, len, pay, 5u);
            if (a->active) assert(pf5 == 0u);
            else assert(pf5 != 0u && buf[pf5] == 1u);
        }
    }
}

/* ---- Minimal LLVM Bitstream writer for synthetic bitcode e2e tests ---- */

typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   bitpos;
} bc_writer_t;

static void bw_grow(bc_writer_t *w, size_t need_bits) {
    size_t need_bytes = (w->bitpos + need_bits + 7u) / 8u;
    if (need_bytes <= w->cap) return;
    size_t nc = w->cap ? w->cap * 2u : 256u;
    while (nc < need_bytes) nc *= 2u;
    uint8_t *nb = (uint8_t *)realloc(w->buf, nc);
    assert(nb != NULL);
    memset(nb + w->cap, 0, nc - w->cap);
    w->buf = nb;
    w->cap = nc;
}

static void bw_bits(bc_writer_t *w, uint32_t val, uint32_t nbits) {
    bw_grow(w, nbits);
    for (uint32_t i = 0u; i < nbits; ++i) {
        if ((val >> i) & 1u) w->buf[w->bitpos >> 3] |= (uint8_t)(1u << (w->bitpos & 7u));
        w->bitpos++;
    }
}

static void bw_vbr(bc_writer_t *w, uint64_t val, uint32_t width) {
    uint64_t mask = (1ull << (width - 1u)) - 1ull;
    uint32_t cont = 1u << (width - 1u);
    do {
        uint32_t chunk = (uint32_t)(val & mask);
        val >>= (width - 1u);
        if (val != 0ull) chunk |= cont;
        bw_bits(w, chunk, width);
    } while (val != 0ull);
}

static void bw_align32(bc_writer_t *w) {
    size_t rem = w->bitpos & 31u;
    if (rem) bw_bits(w, 0u, (uint32_t)(32u - rem));
}

static size_t bw_enter_block(bc_writer_t *w, uint32_t parent_aw, uint32_t bid, uint32_t new_aw) {
    bw_bits(w, 1u, parent_aw); /* ENTER_SUBBLOCK */
    bw_vbr(w, bid, 8u);
    bw_vbr(w, new_aw, 4u);
    bw_align32(w);
    size_t len_word_byte = w->bitpos >> 3;
    bw_bits(w, 0u, 32u); /* patched on exit */
    return len_word_byte;
}

static void bw_exit_block(bc_writer_t *w, uint32_t aw, size_t len_word_byte) {
    bw_bits(w, 0u, aw); /* END_BLOCK */
    bw_align32(w);
    size_t words = ((w->bitpos >> 3) - (len_word_byte + 4u)) / 4u;
    uint32_t w32 = (uint32_t)words;
    memcpy(w->buf + len_word_byte, &w32, 4u);
}

static void bw_unabbrev(bc_writer_t *w, uint32_t aw, uint32_t code, const uint64_t *ops, uint32_t nops) {
    bw_bits(w, 3u, aw); /* UNABBREV_RECORD */
    bw_vbr(w, code, 6u);
    bw_vbr(w, nops, 6u);
    for (uint32_t i = 0u; i < nops; ++i) bw_vbr(w, ops[i], 6u);
}

static void bw_define_blob_abbrev(bc_writer_t *w, uint32_t aw, uint32_t lit_code, uint32_t n_vbr_ops) {
    /* DEFINE_ABBREV: [lit(lit_code), n_vbr_ops x VBR(6), Blob] */
    bw_bits(w, 2u, aw);
    bw_vbr(w, 2u + n_vbr_ops, 5u);
    bw_bits(w, 1u, 1u); bw_vbr(w, lit_code, 8u);
    for (uint32_t i = 0u; i < n_vbr_ops; ++i) {
        bw_bits(w, 0u, 1u); bw_bits(w, 2u, 3u); bw_vbr(w, 6u, 5u);
    }
    bw_bits(w, 0u, 1u); bw_bits(w, 5u, 3u); /* Blob */
}

static void bw_emit_blob_record(bc_writer_t *w, uint32_t aw, uint32_t abbrev_id,
                                const uint64_t *vbr_ops, uint32_t n_vbr_ops,
                                const uint8_t *blob, size_t blen) {
    bw_bits(w, abbrev_id, aw);
    for (uint32_t i = 0u; i < n_vbr_ops; ++i) bw_vbr(w, vbr_ops[i], 6u);
    bw_vbr(w, blen, 6u);
    bw_align32(w);
    bw_grow(w, blen * 8u);
    memcpy(w->buf + (w->bitpos >> 3), blob, blen);
    w->bitpos += blen * 8u;
    bw_align32(w);
}

static void bw_emit_md_strings_blob(bc_writer_t *w, uint32_t aw, uint32_t abbrev_id,
                                    const char *const *strs, uint32_t nstr) {
    bc_writer_t lens = {0};
    size_t chars_len = 0u;
    for (uint32_t i = 0u; i < nstr; ++i) {
        size_t sl = strlen(strs[i]);
        bw_vbr(&lens, sl, 6u);
        chars_len += sl;
    }
    size_t len_bytes = (lens.bitpos + 7u) / 8u;
    uint8_t *blob = (uint8_t *)malloc(len_bytes + chars_len);
    assert(blob != NULL);
    memcpy(blob, lens.buf, len_bytes);
    size_t cur = len_bytes;
    for (uint32_t i = 0u; i < nstr; ++i) {
        size_t sl = strlen(strs[i]);
        memcpy(blob + cur, strs[i], sl);
        cur += sl;
    }
    uint64_t ops[2] = { nstr, len_bytes };
    bw_emit_blob_record(w, aw, abbrev_id, ops, 2u, blob, len_bytes + chars_len);
    free(blob);
    free(lens.buf);
}

static void bw_emit_str_unabbrev(bc_writer_t *w, uint32_t aw, uint32_t code, const char *s) {
    size_t n = strlen(s);
    uint64_t ops[64];
    assert(n <= 64u);
    for (size_t i = 0u; i < n; ++i) ops[i] = (uint8_t)s[i];
    bw_unabbrev(w, aw, code, ops, (uint32_t)n);
}

/* ---- Unit tests ---- */

static void test_all_arg_kinds_build(void) {
    gm_airr_arg_t args[8];
    memset(args, 0, sizeof(args));

    args[0] = (gm_airr_arg_t){ GM_AIRR_ARG_BUFFER_DEVICE, GM_AIRR_ACCESS_READ, 0u, 1u, 4u, 4u, 1u, "float", "g_ro" };
    args[1] = (gm_airr_arg_t){ GM_AIRR_ARG_BUFFER_DEVICE, GM_AIRR_ACCESS_READ_WRITE, 1u, 2u, 4u, 4u, 1u, "float", "g_rw" };
    args[2] = (gm_airr_arg_t){ GM_AIRR_ARG_BUFFER_CONSTANT, GM_AIRR_ACCESS_READ, 2u, 1u, 16u, 16u, 1u, "float4", "c_ptr" };
    args[3] = (gm_airr_arg_t){ GM_AIRR_ARG_BUFFER_THREADGROUP, GM_AIRR_ACCESS_READ_WRITE, 0u, 1u, 4u, 4u, 1u, "float", "l_mem" };
    args[4] = (gm_airr_arg_t){ GM_AIRR_ARG_CONSTANT_BYVAL, GM_AIRR_ACCESS_READ, 3u, 1u, 32u, 16u, 1u, "Params", "byval_s" };
    args[5] = (gm_airr_arg_t){ GM_AIRR_ARG_CONSTANT_BYVAL, GM_AIRR_ACCESS_READ, 4u, 1u, 4u, 4u, 0u, "int", "unused_n" };
    args[6] = (gm_airr_arg_t){ GM_AIRR_ARG_TEXTURE, GM_AIRR_ACCESS_WRITE, 0u, 1u, 0u, 0u, 1u, "texture2d<unknown, write>", "tex_w" };
    args[7] = (gm_airr_arg_t){ GM_AIRR_ARG_SAMPLER, GM_AIRR_ACCESS_READ, 0u, 1u, 0u, 0u, 0u, "sampler", "unused_smp" };

    gm_airr_kernel_t k;
    memset(&k, 0, sizeof(k));
    strcpy(k.name, "__entry_all_kinds");
    k.args = args;
    k.arg_count = 8u;

    uint8_t *airr = NULL;
    size_t alen = 0u;
    assert(gm_airr_build(&k, &airr, &alen) == 1);
    verify_airr_matches_kernel(airr, alen, &k);
    free(airr);
}

static void test_zero_args_and_growth(void) {
    gm_airr_kernel_t empty_k;
    memset(&empty_k, 0, sizeof(empty_k));
    strcpy(empty_k.name, "__entry_empty");
    uint8_t *airr = NULL;
    size_t alen = 0u;
    assert(gm_airr_build(&empty_k, &airr, &alen) == 1);
    verify_airr_matches_kernel(airr, alen, &empty_k);
    free(airr);

    /* 64 args forces multiple gm_airr_fb_reserve doublings past 1024 B. */
    gm_airr_arg_t many[64];
    memset(many, 0, sizeof(many));
    for (uint32_t i = 0u; i < 64u; ++i) {
        many[i].kind = (gm_airr_arg_kind_t)(i % 6u);
        many[i].access = (gm_airr_access_t)(1u + (i % 3u));
        many[i].index = i;
        many[i].array_len = 1u;
        many[i].data_size = 4u * (1u + (i % 4u));
        many[i].alignment = 4u;
        many[i].active = (i % 5u != 0u) ? 1u : 0u;
        snprintf(many[i].type_name, sizeof(many[i].type_name), "%s",
                 many[i].kind == GM_AIRR_ARG_SAMPLER ? "sampler" : "float4");
        snprintf(many[i].name, sizeof(many[i].name), "arg_%02u", i);
    }
    gm_airr_kernel_t big_k;
    memset(&big_k, 0, sizeof(big_k));
    strcpy(big_k.name, "__entry_many64");
    big_k.args = many;
    big_k.arg_count = 64u;

    assert(gm_airr_build(&big_k, &airr, &alen) == 1);
    assert(alen > 4096u);
    verify_airr_matches_kernel(airr, alen, &big_k);
    free(airr);
}

/* Builds a complete v2 LLVM bitcode stream with two kernels in !air.kernel. */
static uint8_t *build_synthetic_v2_bitcode(size_t *out_len) {
    bc_writer_t w = {0};
    bw_bits(&w, 0xDEC04342u, 32u); /* BC\xc0\xde */

    /* MODULE_BLOCK (bid=8, aw=3) */
    size_t mod_l = bw_enter_block(&w, 2u, 8u, 3u);
    uint64_t ver = 2u;
    bw_unabbrev(&w, 3u, 1u, &ver, 1u); /* MODULE_CODE_VERSION = 2 */

    /* BLOCKINFO_BLOCK (bid=0, aw=3): define abbrev 4 for METADATA_BLOCK(15) STRINGS(35) */
    size_t bi_l = bw_enter_block(&w, 3u, 0u, 3u);
    uint64_t setbid = 15u;
    bw_unabbrev(&w, 3u, 1u, &setbid, 1u); /* SETBID = 15 */
    bw_define_blob_abbrev(&w, 3u, 35u, 2u); /* abbrev 4 = METADATA_STRINGS */
    bw_exit_block(&w, 3u, bi_l);

    /* Two functions in STRTAB: "__entry_k1" (0,10), "__entry_k2" (10,10) */
    const char *strtab = "__entry_k1__entry_k2";
    uint64_t fn0[2] = { 0u, 10u };
    uint64_t fn1[2] = { 10u, 10u };
    bw_unabbrev(&w, 3u, 8u, fn0, 2u); /* val 0: __entry_k1 */
    bw_unabbrev(&w, 3u, 8u, fn1, 2u); /* val 1: __entry_k2 */

    /* CONSTANTS_BLOCK (bid=11, aw=3) -> vals 2..8 = ints 0,1,2,3,4,16,32 */
    size_t cst_l = bw_enter_block(&w, 3u, 11u, 3u);
    uint64_t ty = 0u;
    bw_unabbrev(&w, 3u, 1u, &ty, 1u); /* SETTYPE (does not add value) */
    bw_unabbrev(&w, 3u, 2u, NULL, 0u); /* val 2: CST_CODE_NULL -> 0 */
    const uint64_t ints[6] = { 1u, 2u, 3u, 4u, 16u, 32u };
    for (uint32_t i = 0u; i < 6u; ++i) {
        uint64_t svbr = ints[i] << 1; /* positive zigzag */
        bw_unabbrev(&w, 3u, 4u, &svbr, 1u); /* CST_CODE_INTEGER */
    }
    bw_exit_block(&w, 3u, cst_l);

    /* METADATA_BLOCK (bid=15, aw=4) */
    size_t md_l = bw_enter_block(&w, 3u, 15u, 4u);
    const char *strs[] = {
        "air.buffer",              /* 1 */
        "air.location_index",      /* 2 */
        "air.read_write",          /* 3 */
        "air.address_space",       /* 4 */
        "air.arg_type_size",       /* 5 */
        "air.arg_type_align_size", /* 6 */
        "air.arg_type_name",       /* 7 */
        "float",                   /* 8 */
        "air.arg_name",            /* 9 */
        "buf_a",                   /* 10 */
        "air.constant",            /* 11 */
        "Params",                  /* 12 */
        "cfg",                     /* 13 */
        "air.texture",             /* 14 */
        "air.write",               /* 15 */
        "texture2d<float, write>", /* 16 */
        "out_tex",                 /* 17 */
        "air.sampler",             /* 18 */
        "smp",                     /* 19 */
        "air.arg_unused",          /* 20 */
        "air.read",                /* 21 */
        "c_buf",                   /* 22 */
        "l_buf",                   /* 23 */
    };
    /* MD indices 0..22 (1-based ops: 1..23) */
    bw_emit_md_strings_blob(&w, 4u, 4u, strs, 23u);

    /* MD values: 1-based ops 24..32 -> val_ids 0..8 */
    for (uint32_t vid = 0u; vid <= 8u; ++vid) {
        uint64_t mv[2] = { 0u, vid };
        bw_unabbrev(&w, 4u, 2u, mv, 2u);
    }
    /* val_id mapping (1-based MD op):
     * 24=fn0, 25=fn1, 26=int(0), 27=int(1), 28=int(2), 29=int(3), 30=int(4), 31=int(16), 32=int(32) */

    /* MD 32 (op 33): arg0 = device buffer rw idx=0 arr=1 as=1 sz=4 al=4 float buf_a */
    uint64_t a0[] = { 26, 1, 2, 26, 27, 3, 4, 27, 5, 30, 6, 30, 7, 8, 9, 10 };
    bw_unabbrev(&w, 4u, 3u, a0, 16u);
    /* MD 33 (op 34): arg1 = constant ptr buffer ro idx=1 arr=1 as=2 sz=4 al=4 float c_buf */
    uint64_t a1[] = { 27, 1, 2, 27, 27, 21, 4, 28, 5, 30, 6, 30, 7, 8, 9, 22 };
    bw_unabbrev(&w, 4u, 3u, a1, 16u);
    /* MD 34 (op 35): arg2 = threadgroup buffer rw idx=0 arr=1 as=3 sz=4 al=4 float l_buf */
    uint64_t a2[] = { 28, 1, 2, 26, 27, 3, 4, 29, 5, 30, 6, 30, 7, 8, 9, 23 };
    bw_unabbrev(&w, 4u, 3u, a2, 16u);
    /* MD 35 (op 36): arg3 = air.constant byval idx=2 arr=1 sz=32 al=16 Params cfg */
    uint64_t a3[] = { 29, 11, 2, 28, 27, 5, 32, 6, 31, 7, 12, 9, 13 };
    bw_unabbrev(&w, 4u, 3u, a3, 13u);
    /* MD 36 (op 37): arg4 = texture write idx=0 arr=1 texture2d<float, write> out_tex */
    uint64_t a4[] = { 30, 14, 2, 26, 27, 15, 7, 16, 9, 17 };
    bw_unabbrev(&w, 4u, 3u, a4, 10u);
    /* MD 37 (op 38): arg5 = sampler unused idx=0 arr=1 smp */
    uint64_t a5[] = { 31, 18, 2, 26, 27, 9, 19, 20 };
    bw_unabbrev(&w, 4u, 3u, a5, 8u);

    /* MD 38 (op 39): inputs tuple for k1 = {op 33..38} */
    uint64_t in1[] = { 33, 34, 35, 36, 37, 38 };
    bw_unabbrev(&w, 4u, 3u, in1, 6u);
    /* MD 39 (op 40): empty outputs tuple {} */
    bw_unabbrev(&w, 4u, 3u, NULL, 0u);
    /* MD 40 (op 41): kernel1 node = {fn0(24), outputs(40), inputs(39)} */
    uint64_t kn1[] = { 24, 40, 39 };
    bw_unabbrev(&w, 4u, 5u, kn1, 3u); /* METADATA_DISTINCT_NODE (code=5) */

    /* MD 41 (op 42): inputs tuple for k2 = {op 36} (single byval struct arg) */
    uint64_t in2[] = { 36 };
    bw_unabbrev(&w, 4u, 3u, in2, 1u);
    /* MD 42 (op 43): kernel2 node = {fn1(25), outputs(40), inputs(42)} */
    uint64_t kn2[] = { 25, 40, 42 };
    bw_unabbrev(&w, 4u, 3u, kn2, 3u);

    /* !air.kernel = !{40, 42} (0-based MD indices) */
    bw_emit_str_unabbrev(&w, 4u, 4u, "air.kernel");
    uint64_t klist[2] = { 40u, 42u };
    bw_unabbrev(&w, 4u, 10u, klist, 2u);
    bw_exit_block(&w, 4u, md_l);

    bw_exit_block(&w, 3u, mod_l);

    /* STRTAB_BLOCK (bid=23, aw=3) */
    size_t st_l = bw_enter_block(&w, 2u, 23u, 3u);
    bw_define_blob_abbrev(&w, 3u, 1u, 0u); /* abbrev 4 = STRTAB_BLOB */
    bw_emit_blob_record(&w, 3u, 4u, NULL, 0u, (const uint8_t *)strtab, strlen(strtab));
    bw_exit_block(&w, 3u, st_l);

    *out_len = w.bitpos >> 3;
    return w.buf;
}

/* Builds a v1 LLVM bitcode using VALUE_SYMTAB + METADATA_STRING_OLD. */
static uint8_t *build_synthetic_v1_bitcode(size_t *out_len) {
    bc_writer_t w = {0};
    bw_bits(&w, 0xDEC04342u, 32u);
    size_t mod_l = bw_enter_block(&w, 2u, 8u, 3u);
    uint64_t ver = 1u;
    bw_unabbrev(&w, 3u, 1u, &ver, 1u); /* MODULE_CODE_VERSION = 1 */
    uint64_t fn0[1] = { 0u };
    bw_unabbrev(&w, 3u, 8u, fn0, 1u); /* val 0: func */

    /* VALUE_SYMTAB (bid=14, aw=3) */
    size_t vst_l = bw_enter_block(&w, 3u, 14u, 3u);
    const char *fnm = "__entry_v1";
    uint64_t vops[16];
    vops[0] = 0u;
    for (size_t i = 0u; i < strlen(fnm); ++i) vops[1u + i] = (uint8_t)fnm[i];
    bw_unabbrev(&w, 3u, 1u, vops, (uint32_t)(1u + strlen(fnm))); /* VST_CODE_ENTRY */
    bw_exit_block(&w, 3u, vst_l);

    /* CONSTANTS_BLOCK -> val 1 = int(4) */
    size_t cst_l = bw_enter_block(&w, 3u, 11u, 3u);
    uint64_t four = 4u << 1;
    bw_unabbrev(&w, 3u, 4u, &four, 1u);
    bw_exit_block(&w, 3u, cst_l);

    /* METADATA_BLOCK using METADATA_STRING_OLD (code=1) */
    size_t md_l = bw_enter_block(&w, 3u, 15u, 3u);
    bw_emit_str_unabbrev(&w, 3u, 1u, "air.constant");      /* op 1 */
    bw_emit_str_unabbrev(&w, 3u, 1u, "air.arg_type_size"); /* op 2 */
    bw_emit_str_unabbrev(&w, 3u, 1u, "air.arg_type_name"); /* op 3 */
    bw_emit_str_unabbrev(&w, 3u, 1u, "int");               /* op 4 */
    bw_emit_str_unabbrev(&w, 3u, 1u, "air.arg_name");      /* op 5 */
    bw_emit_str_unabbrev(&w, 3u, 1u, "n");                 /* op 6 */
    uint64_t mv0[2] = { 0u, 0u }; bw_unabbrev(&w, 3u, 2u, mv0, 2u); /* op 7: fn0 */
    uint64_t mv1[2] = { 0u, 1u }; bw_unabbrev(&w, 3u, 2u, mv1, 2u); /* op 8: int(4) */
    uint64_t a0[] = { 8, 1, 2, 8, 3, 4, 5, 6 };
    bw_unabbrev(&w, 3u, 3u, a0, 8u);   /* op 9 */
    uint64_t ins[] = { 9 };
    bw_unabbrev(&w, 3u, 3u, ins, 1u);  /* op 10 */
    uint64_t kn[] = { 7, 0, 10 };
    bw_unabbrev(&w, 3u, 3u, kn, 3u);   /* op 11 (idx 10) */
    bw_emit_str_unabbrev(&w, 3u, 4u, "air.kernel");
    uint64_t klist[1] = { 10u };
    bw_unabbrev(&w, 3u, 10u, klist, 1u);
    bw_exit_block(&w, 3u, md_l);

    bw_exit_block(&w, 3u, mod_l);
    *out_len = w.bitpos >> 3;
    return w.buf;
}

static void test_synthetic_bitcode_e2e(void) {
    size_t raw_len = 0u;
    uint8_t *raw = build_synthetic_v2_bitcode(&raw_len);

    /* Wrap in 20-byte LLVM Bitcode Wrapper (0x0B17C0DE), matching cl2Metal output. */
    size_t wrap_len = 20u + raw_len;
    uint8_t *wrap = (uint8_t *)malloc(wrap_len);
    assert(wrap != NULL);
    uint32_t hdr[5] = { 0x0B17C0DEu, 0u, 20u, (uint32_t)raw_len, 0xFFFFFFFFu };
    memcpy(wrap, hdr, 20u);
    memcpy(wrap + 20u, raw, raw_len);

    /* Extract kernel 1 (__entry_k1) with all 6 argument kinds from wrapper. */
    gm_airr_kernel_t k1;
    assert(gm_airr_extract_kernel(wrap, wrap_len, "__entry_k1", &k1) == 1);
    assert(strcmp(k1.name, "__entry_k1") == 0);
    assert(k1.arg_count == 6u);
    assert(k1.args[0].kind == GM_AIRR_ARG_BUFFER_DEVICE && k1.args[0].index == 0u && k1.args[0].access == GM_AIRR_ACCESS_READ_WRITE);
    assert(k1.args[1].kind == GM_AIRR_ARG_BUFFER_CONSTANT && k1.args[1].index == 1u && k1.args[1].access == GM_AIRR_ACCESS_READ);
    assert(k1.args[2].kind == GM_AIRR_ARG_BUFFER_THREADGROUP && k1.args[2].index == 0u && k1.args[2].access == GM_AIRR_ACCESS_READ_WRITE);
    assert(k1.args[3].kind == GM_AIRR_ARG_CONSTANT_BYVAL && k1.args[3].index == 2u && k1.args[3].data_size == 32u && k1.args[3].alignment == 16u);
    assert(strcmp(k1.args[3].type_name, "Params") == 0 && strcmp(k1.args[3].name, "cfg") == 0);
    assert(k1.args[4].kind == GM_AIRR_ARG_TEXTURE && k1.args[4].access == GM_AIRR_ACCESS_WRITE);
    assert(k1.args[5].kind == GM_AIRR_ARG_SAMPLER && k1.args[5].active == 0u);

    uint8_t *airr = NULL;
    size_t alen = 0u;
    assert(gm_airr_synthesize_from_bitcode(wrap, wrap_len, "__entry_k1", &airr, &alen) == 1);
    verify_airr_matches_kernel(airr, alen, &k1);
    free(airr);
    gm_airr_kernel_destroy(&k1);

    /* Extract kernel 2 (__entry_k2) from raw unwrapped bitcode. */
    gm_airr_kernel_t k2;
    assert(gm_airr_extract_kernel(raw, raw_len, "__entry_k2", &k2) == 1);
    assert(strcmp(k2.name, "__entry_k2") == 0 && k2.arg_count == 1u);
    assert(k2.args[0].kind == GM_AIRR_ARG_CONSTANT_BYVAL && k2.args[0].data_size == 32u);
    assert(gm_airr_synthesize_from_bitcode(raw, raw_len, "__entry_k2", &airr, &alen) == 1);
    verify_airr_matches_kernel(airr, alen, &k2);
    free(airr);
    gm_airr_kernel_destroy(&k2);

    /* Multi-kernel bitcode with unknown name must fail closed. */
    assert(gm_airr_synthesize_from_bitcode(wrap, wrap_len, "__missing", &airr, &alen) == 0);
    assert(airr == NULL && alen == 0u);

    /* Byte-by-byte truncation fuzz of wrapper bitcode: every truncated prefix must fail cleanly. */
    for (size_t cut = 0u; cut < wrap_len; ++cut) {
        uint8_t *out = (uint8_t *)0x1;
        size_t olen = 99u;
        int rc = gm_airr_synthesize_from_bitcode(wrap, cut, "__entry_k1", &out, &olen);
        if (rc) {
            /* Only possible if cut trimmed trailing padding after STRTAB_BLOCK. */
            assert(out != NULL && olen >= 16u);
            free(out);
        } else {
            assert(out == NULL && olen == 0u);
        }
    }

    free(wrap);
    free(raw);

    /* Legacy v1 bitcode with VALUE_SYMTAB + METADATA_STRING_OLD. */
    size_t v1_len = 0u;
    uint8_t *v1 = build_synthetic_v1_bitcode(&v1_len);
    gm_airr_kernel_t kv1;
    assert(gm_airr_extract_kernel(v1, v1_len, NULL, &kv1) == 1);
    assert(strcmp(kv1.name, "__entry_v1") == 0 && kv1.arg_count == 1u);
    assert(kv1.args[0].kind == GM_AIRR_ARG_CONSTANT_BYVAL && kv1.args[0].data_size == 4u &&
           strcmp(kv1.args[0].type_name, "int") == 0 && strcmp(kv1.args[0].name, "n") == 0);
    assert(gm_airr_synthesize_from_bitcode(v1, v1_len, NULL, &airr, &alen) == 1);
    verify_airr_matches_kernel(airr, alen, &kv1);
    free(airr);
    gm_airr_kernel_destroy(&kv1);
    free(v1);
}

static void test_fail_closed_malformed(void) {
    uint8_t *out = NULL;
    size_t olen = 0u;

    /* Null, empty, metallib header, invalid wrapper bounds. */
    assert(gm_airr_synthesize_from_bitcode(NULL, 0u, NULL, &out, &olen) == 0 && !out);
    const uint8_t mtlb[16] = { 'M','T','L','B', 0,0,0,0, 0,0,0,0, 0,0,0,0 };
    assert(gm_airr_synthesize_from_bitcode(mtlb, sizeof(mtlb), NULL, &out, &olen) == 0 && !out);

    uint32_t bad_wrap[5] = { 0x0B17C0DEu, 0u, 20u, 0xFFFF0000u, 0u };
    assert(gm_airr_synthesize_from_bitcode((const uint8_t *)bad_wrap, sizeof(bad_wrap), NULL, &out, &olen) == 0 && !out);

    /* Invalid gm_airr_build inputs. */
    gm_airr_kernel_t bad_k;
    memset(&bad_k, 0, sizeof(bad_k));
    bad_k.arg_count = 1u;
    bad_k.args = NULL;
    assert(gm_airr_build(&bad_k, &out, &olen) == 0 && !out);
    bad_k.arg_count = GM_AIRR_MAX_ARGS + 1u;
    assert(gm_airr_build(&bad_k, &out, &olen) == 0 && !out);

    /* Runaway VBR / bogus subblock width in raw BC header. */
    uint8_t junk[32];
    memset(junk, 0xFF, sizeof(junk));
    uint32_t bc_magic = 0xDEC04342u;
    memcpy(junk, &bc_magic, 4u);
    assert(gm_airr_synthesize_from_bitcode(junk, sizeof(junk), NULL, &out, &olen) == 0 && !out);

    /* Adversarial abbrev width > 32 (including (1ull << 32) + k truncation trap) must fail closed. */
    const struct { uint32_t enc; uint64_t width; } bad_abbrevs[3] = {
        { 1u, (1ull << 32) + 4ull }, /* Fixed width truncating to 4 if unchecked */
        { 2u, (1ull << 32) + 6ull }, /* VBR width truncating to 6 if unchecked */
        { 2u, 1ull },                /* VBR width < 2 */
    };
    for (size_t i = 0u; i < 3u; ++i) {
        bc_writer_t w = {0};
        bw_bits(&w, 0xDEC04342u, 32u);
        size_t mod_l = bw_enter_block(&w, 2u, 8u, 3u);
        bw_bits(&w, 2u, 3u); /* DEFINE_ABBREV */
        bw_vbr(&w, 1u, 5u);  /* n = 1 op */
        bw_bits(&w, 0u, 1u); /* not literal */
        bw_bits(&w, bad_abbrevs[i].enc, 3u);
        bw_vbr(&w, bad_abbrevs[i].width, 5u);
        bw_exit_block(&w, 3u, mod_l);
        gm_bc_reader_t r = { w.buf, w.bitpos >> 3, 32ull, (uint64_t)w.bitpos, 0 };
        gm_bc_state_t *st = (gm_bc_state_t *)calloc(1u, sizeof(*st));
        assert(st != NULL);
        assert(gm_bc_read(&r, 2u) == 1u);
        (void)gm_bc_read_vbr(&r, 8u);
        uint32_t saw = 0u; uint64_t send = 0ull;
        assert(gm_bc_enter_subblock(&r, r.bitlen, &saw, &send) == 1);
        assert(gm_bc_parse_module(&r, st, saw, send) == 0 && r.err == 1);
        gm_bc_state_destroy(st);
        free(st);
        free(w.buf);
    }

    /* Inner subblock extending past its parent block end_bit (while inside file bitlen) must fail closed. */
    {
        bc_writer_t w = {0};
        bw_bits(&w, 0xDEC04342u, 32u);
        size_t mod_l = bw_enter_block(&w, 2u, 8u, 3u);
        bw_bits(&w, 1u, 3u); /* ENTER_SUBBLOCK inside MODULE_BLOCK */
        bw_vbr(&w, 11u, 8u); /* CONSTANTS_BLOCK */
        bw_vbr(&w, 3u, 4u);  /* inner abbrev width = 3 */
        bw_align32(&w);
        bw_bits(&w, 4u, 32u); /* claim 4 words (128 bits), exceeding parent's 2-word body */
        bw_bits(&w, 0u, 32u); /* only 1 word inside parent */
        bw_exit_block(&w, 3u, mod_l);
        /* Pad trailing words outside MODULE_BLOCK so inner subblock fits within r.bitlen. */
        for (int pad = 0; pad < 8; ++pad) bw_bits(&w, 0u, 32u);
        gm_bc_reader_t r = { w.buf, w.bitpos >> 3, 32ull, (uint64_t)(w.bitpos), 0 };
        gm_bc_state_t *st = (gm_bc_state_t *)calloc(1u, sizeof(*st));
        assert(st != NULL);
        uint32_t id = gm_bc_read(&r, 2u);
        assert(id == 1u);
        (void)gm_bc_read_vbr(&r, 8u);
        uint32_t saw = 0u; uint64_t send = 0ull;
        assert(gm_bc_enter_subblock(&r, r.bitlen, &saw, &send) == 1);
        assert(gm_bc_parse_module(&r, st, saw, send) == 0);
        assert(r.err == 1);
        gm_bc_state_destroy(st);
        free(st);
        free(w.buf);
    }
}

int main(void) {
    test_all_arg_kinds_build();
    test_zero_args_and_growth();
    test_synthetic_bitcode_e2e();
    test_fail_closed_malformed();
    printf("PASS: test-airr-synth\n");
    return 0;
}
