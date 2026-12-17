/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_pm4_shader_cache.c - Shared RADV/ACO GFX12 shader binary feeder,
 * single-BO VRAM code-heap suballocator, persistent SHA-256 disk cache,
 * and GARNET_NATIVE_PM4 runtime kill-switch.
 */
#include "gm_pm4_shader_cache.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- FIPS 180-4 SHA-256 ---- */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  buf[64];
    size_t   buf_len;
} gm_sha256_ctx_t;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t rotr32(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(gm_sha256_ctx_t *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u + 0u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8)  |
               ((uint32_t)block[i * 4u + 3u]);
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = rotr32(w[i - 15u], 7u) ^ rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = rotr32(w[i - 2u], 17u) ^ rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t s1 = rotr32(e, 6u) ^ rotr32(e, 11u) ^ rotr32(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + k_sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2u) ^ rotr32(a, 13u) ^ rotr32(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(gm_sha256_ctx_t *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0ull;
    ctx->buf_len = 0u;
}

static void sha256_update(gm_sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
    if (!data || len == 0u) return;
    size_t off = 0u;
    if (ctx->buf_len > 0u) {
        size_t need = 64u - ctx->buf_len;
        size_t take = len < need ? len : need;
        memcpy(ctx->buf + ctx->buf_len, data, take);
        ctx->buf_len += take;
        off += take;
        if (ctx->buf_len == 64u) {
            sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512ull;
            ctx->buf_len = 0u;
        }
    }
    while (off + 64u <= len) {
        sha256_transform(ctx, data + off);
        ctx->bitlen += 512ull;
        off += 64u;
    }
    if (off < len) {
        ctx->buf_len = len - off;
        memcpy(ctx->buf, data + off, ctx->buf_len);
    }
}

static void sha256_final(gm_sha256_ctx_t *ctx, uint8_t out[GM_PM4_SHA256_BYTES]) {
    uint64_t total_bits = ctx->bitlen + (uint64_t)ctx->buf_len * 8ull;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        memset(ctx->buf + ctx->buf_len, 0, 64u - ctx->buf_len);
        sha256_transform(ctx, ctx->buf);
        ctx->buf_len = 0u;
    }
    memset(ctx->buf + ctx->buf_len, 0, 56u - ctx->buf_len);
    for (int i = 0; i < 8; ++i) {
        ctx->buf[56 + i] = (uint8_t)(total_bits >> (56 - i * 8));
    }
    sha256_transform(ctx, ctx->buf);
    for (uint32_t i = 0u; i < 8u; ++i) {
        out[i * 4u + 0u] = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)(ctx->state[i]);
    }
}

void gm_pm4_sha256(const void *data, size_t len, uint8_t out_digest[GM_PM4_SHA256_BYTES]) {
    if (!out_digest) return;
    gm_sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, (const uint8_t *)data, len);
    sha256_final(&ctx, out_digest);
}

void gm_pm4_sha256_hex(const uint8_t digest[GM_PM4_SHA256_BYTES],
                       char out_hex[GM_PM4_SHA256_HEX_LEN + 1]) {
    static const char k_hex[] = "0123456789abcdef";
    if (!digest || !out_hex) return;
    for (uint32_t i = 0u; i < GM_PM4_SHA256_BYTES; ++i) {
        out_hex[i * 2u + 0u] = k_hex[(digest[i] >> 4) & 0xFu];
        out_hex[i * 2u + 1u] = k_hex[digest[i] & 0xFu];
    }
    out_hex[GM_PM4_SHA256_HEX_LEN] = '\0';
}

/* ---- Runtime kill-switch ---- */
static bool str_eq_nocase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool gm_pm4_runtime_enabled(const char *env_override) {
    const char *val = env_override ? env_override : getenv("GARNET_NATIVE_PM4");
    if (!val || val[0] == '\0') return false;
    return strcmp(val, "1") == 0 ||
           str_eq_nocase(val, "true") ||
           str_eq_nocase(val, "on") ||
           str_eq_nocase(val, "yes");
}

/* ---- Little-endian unaligned helpers ---- */
static inline uint16_t read_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline uint64_t read_u64_le(const uint8_t *p) {
    return (uint64_t)read_u32_le(p) | ((uint64_t)read_u32_le(p + 4) << 32);
}

static inline void write_u32_le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline size_t align_up_size(size_t v, size_t align) {
    size_t mask = align - 1u;
    if (v > SIZE_MAX - mask) return SIZE_MAX;
    return (v + mask) & ~mask;
}

/* ---- Metadata & ISA validation ---- */
gm_pm4_status_t gm_pm4_validate_shader_meta(const gm_pm4_shader_meta_t *meta,
                                            const uint8_t *code,
                                            size_t code_len,
                                            gm_pm4_fallback_reason_t *out_reason) {
    if (out_reason) *out_reason = GM_PM4_FB_NONE;
    if (!meta || !code) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_gc_is_gfx12(meta->gc_version)) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_GPU;
        return GM_PM4_FALLBACK_RADV;
    }
    if (meta->stage > GM_PM4_STAGE_PS) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (code_len < 4u || (code_len & 3u) != 0u ||
        code_len > GM_PM4_MAX_SHADER_BYTES ||
        meta->code_size != (uint32_t)code_len) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_CORRUPT;
    }
    if (meta->entry_offset >= code_len || (meta->entry_offset & (GM_GFX12_CODE_ALIGN_BYTES - 1u)) != 0u) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_CORRUPT;
    }
    if (meta->sgpr_count > 106u || meta->vgpr_count > 256u) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_CORRUPT;
    }
    uint32_t max_user_sgprs = (meta->stage == GM_PM4_STAGE_COMPUTE) ? 16u : 32u;
    if (meta->user_sgpr_count > max_user_sgprs) {
        if (out_reason) *out_reason = GM_PM4_FB_UNSUPPORTED_BINDING_COUNT;
        return GM_PM4_FALLBACK_RADV;
    }
    if ((uint64_t)meta->lds_blocks * 512ull > GM_GFX12_MAX_LDS_BYTES) {
        if (out_reason) *out_reason = GM_PM4_FB_THREADGROUP_MEM_OVERFLOW;
        return GM_PM4_FALLBACK_RADV;
    }
    if (meta->wave32 > 1u) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_CORRUPT;
    }
    /* Verify at least one GFX12 s_endpgm (0xBFB00000) exists at or after entry_offset. */
    bool found_endpgm = false;
    for (size_t off = meta->entry_offset; off + 4u <= code_len; off += 4u) {
        if (read_u32_le(code + off) == GM_GFX12_ISA_S_ENDPGM) {
            found_endpgm = true;
            break;
        }
    }
    if (!found_endpgm) {
        if (out_reason) *out_reason = GM_PM4_FB_INVALID_SHADER_META;
        return GM_PM4_ERR_CORRUPT;
    }
    return GM_PM4_OK;
}

/* ---- Cache lifecycle ---- */
gm_pm4_status_t gm_pm4_shader_cache_init(gm_pm4_shader_cache_t *cache,
                                         uint32_t gc_version,
                                         uint64_t heap_gpu_va,
                                         uint8_t *heap_cpu_ptr,
                                         size_t heap_size_bytes,
                                         uint32_t max_entries,
                                         const char *disk_cache_dir) {
    if (!cache || !heap_cpu_ptr || heap_size_bytes < GM_GFX12_CODE_ALIGN_BYTES) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (!gm_pm4_gc_is_gfx12(gc_version)) {
        return GM_PM4_FALLBACK_RADV;
    }
    if ((heap_gpu_va & (GM_GFX12_CODE_ALIGN_BYTES - 1u)) != 0ull) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    memset(cache, 0, sizeof(*cache));
    uint32_t cap = max_entries ? max_entries : GM_PM4_CACHE_DEFAULT_SLOTS;
    cache->entries = (gm_pm4_shader_entry_t *)calloc(cap, sizeof(gm_pm4_shader_entry_t));
    if (!cache->entries) {
        return GM_PM4_ERR_OOM;
    }
    if (disk_cache_dir && disk_cache_dir[0] != '\0') {
        size_t dlen = strlen(disk_cache_dir);
        cache->disk_dir = (char *)malloc(dlen + 1u);
        if (!cache->disk_dir) {
            free(cache->entries);
            cache->entries = NULL;
            return GM_PM4_ERR_OOM;
        }
        memcpy(cache->disk_dir, disk_cache_dir, dlen + 1u);
    }
    cache->gc_version = gc_version;
    cache->heap_gpu_va = heap_gpu_va;
    cache->heap_cpu_ptr = heap_cpu_ptr;
    cache->heap_size_bytes = heap_size_bytes;
    cache->heap_cursor = 0u;
    cache->entry_cap = cap;
    cache->entry_count = 0u;
    return GM_PM4_OK;
}

void gm_pm4_shader_cache_destroy(gm_pm4_shader_cache_t *cache) {
    if (!cache) return;
    free(cache->entries);
    free(cache->disk_dir);
    memset(cache, 0, sizeof(*cache));
}

static gm_pm4_shader_entry_t *find_entry_ram(gm_pm4_shader_cache_t *cache,
                                             const uint8_t key[GM_PM4_SHA256_BYTES]) {
    if (!cache || !cache->entries || !key) return NULL;
    for (uint32_t i = 0u; i < cache->entry_count; ++i) {
        if (cache->entries[i].valid &&
            memcmp(cache->entries[i].key, key, GM_PM4_SHA256_BYTES) == 0) {
            return &cache->entries[i];
        }
    }
    return NULL;
}

const gm_pm4_shader_entry_t *gm_pm4_shader_cache_lookup(gm_pm4_shader_cache_t *cache,
                                                        const uint8_t key[GM_PM4_SHA256_BYTES]) {
    if (!cache || !key) return NULL;
    gm_pm4_shader_entry_t *hit = find_entry_ram(cache, key);
    if (hit) {
        ++cache->hits;
        return hit;
    }
    if (cache->disk_dir) {
        const gm_pm4_shader_entry_t *disk_hit = NULL;
        if (gm_pm4_shader_cache_load_disk(cache, key, &disk_hit) == GM_PM4_OK && disk_hit) {
            ++cache->disk_hits;
            return disk_hit;
        }
    }
    ++cache->misses;
    return NULL;
}

static gm_pm4_status_t insert_internal(gm_pm4_shader_cache_t *cache,
                                       const uint8_t key[GM_PM4_SHA256_BYTES],
                                       const gm_pm4_shader_meta_t *meta,
                                       const uint8_t *code,
                                       size_t code_len,
                                       bool persist_to_disk,
                                       const gm_pm4_shader_entry_t **out_entry) {
    if (out_entry) *out_entry = NULL;
    if (!cache || !cache->entries || !cache->heap_cpu_ptr || !key || !meta || !code) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (meta->gc_version != cache->gc_version) {
        return GM_PM4_ERR_CORRUPT;
    }
    gm_pm4_fallback_reason_t reason = GM_PM4_FB_NONE;
    gm_pm4_status_t vst = gm_pm4_validate_shader_meta(meta, code, code_len, &reason);
    if (vst != GM_PM4_OK) return vst;

    gm_pm4_shader_entry_t *existing = find_entry_ram(cache, key);
    if (existing) {
        if (out_entry) *out_entry = existing;
        return GM_PM4_OK;
    }
    if (cache->entry_count >= cache->entry_cap) {
        return GM_PM4_ERR_OOM;
    }

    size_t aligned_off = align_up_size(cache->heap_cursor, GM_GFX12_CODE_ALIGN_BYTES);
    size_t raw_need = code_len + GM_GFX12_CODE_GUARD_BYTES;
    if (raw_need < code_len) return GM_PM4_ERR_OOM;
    size_t alloc_bytes = align_up_size(raw_need, GM_GFX12_CODE_ALIGN_BYTES);
    if (aligned_off == SIZE_MAX || alloc_bytes == SIZE_MAX ||
        aligned_off > cache->heap_size_bytes ||
        alloc_bytes > cache->heap_size_bytes - aligned_off) {
        return GM_PM4_ERR_OOM;
    }

    uint8_t *dst = cache->heap_cpu_ptr + aligned_off;
    memcpy(dst, code, code_len);
    /* Fill trailing prefetch guard & alignment padding with GFX12 s_code_end (0xBF9F0000). */
    for (size_t off = code_len; off + 4u <= alloc_bytes; off += 4u) {
        write_u32_le(dst + off, GM_GFX12_ISA_S_CODE_END);
    }

    gm_pm4_shader_entry_t *slot = &cache->entries[cache->entry_count++];
    memcpy(slot->key, key, GM_PM4_SHA256_BYTES);
    slot->meta = *meta;
    slot->heap_offset = (uint64_t)aligned_off;
    slot->code_gpu_va = cache->heap_gpu_va + (uint64_t)aligned_off;
    slot->entry_gpu_va = slot->code_gpu_va + (uint64_t)meta->entry_offset;
    slot->alloc_bytes = (uint32_t)alloc_bytes;
    slot->valid = true;

    cache->heap_cursor = aligned_off + alloc_bytes;

    if (persist_to_disk && cache->disk_dir) {
        (void)gm_pm4_shader_cache_save_disk(cache, slot);
    }
    if (out_entry) *out_entry = slot;
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_shader_cache_insert(gm_pm4_shader_cache_t *cache,
                                           const uint8_t key[GM_PM4_SHA256_BYTES],
                                           const gm_pm4_shader_meta_t *meta,
                                           const uint8_t *code,
                                           size_t code_len,
                                           const gm_pm4_shader_entry_t **out_entry) {
    return insert_internal(cache, key, meta, code, code_len, true, out_entry);
}

/* ---- AMDGPU GFX12 ELF64 parser ---- */
gm_pm4_status_t gm_pm4_shader_cache_ingest_elf(gm_pm4_shader_cache_t *cache,
                                               const uint8_t key[GM_PM4_SHA256_BYTES],
                                               const uint8_t *elf_bytes,
                                               size_t elf_len,
                                               const gm_pm4_shader_meta_t *meta_override,
                                               const gm_pm4_shader_entry_t **out_entry) {
    if (out_entry) *out_entry = NULL;
    if (!cache || !key || !elf_bytes || elf_len < 64u) {
        return GM_PM4_ERR_CORRUPT;
    }

    /* Validate ELF64 little-endian EM_AMDGPU header. */
    if (elf_bytes[0] != 0x7Fu || elf_bytes[1] != 'E' ||
        elf_bytes[2] != 'L'   || elf_bytes[3] != 'F') {
        return GM_PM4_ERR_CORRUPT;
    }
    if (elf_bytes[4] != 2u || elf_bytes[5] != 1u) { /* ELFCLASS64, ELFDATA2LSB */
        return GM_PM4_ERR_CORRUPT;
    }
    uint16_t e_machine = read_u16_le(elf_bytes + 18u);
    if (e_machine != GM_PM4_ELF_MACHINE_AMDGPU) {
        return GM_PM4_ERR_CORRUPT;
    }

    /* Validate ELF64 e_flags EF_AMDGPU_MACH against target GC IP (GFX1200=0x48, GFX1201=0x4E). */
    uint32_t e_flags = read_u32_le(elf_bytes + 48u);
    uint32_t elf_mach = e_flags & GM_PM4_EF_AMDGPU_MACH_MASK;
    uint32_t want_mach = gm_pm4_elf_mach_for_gc(cache->gc_version);
    if (want_mach == 0u || elf_mach != want_mach) {
        return GM_PM4_ERR_CORRUPT;
    }

    uint64_t e_shoff     = read_u64_le(elf_bytes + 40u);
    uint16_t e_shentsize = read_u16_le(elf_bytes + 58u);
    uint16_t e_shnum     = read_u16_le(elf_bytes + 60u);
    uint16_t e_shstrndx  = read_u16_le(elf_bytes + 62u);

    if (e_shentsize < 64u || e_shnum == 0u || e_shstrndx >= e_shnum) {
        return GM_PM4_ERR_CORRUPT;
    }
    uint64_t sh_table_bytes = (uint64_t)e_shentsize * (uint64_t)e_shnum;
    if (e_shoff > elf_len || sh_table_bytes > elf_len - e_shoff) {
        return GM_PM4_ERR_CORRUPT;
    }

    /* Locate section header string table. */
    const uint8_t *shstr_hdr = elf_bytes + e_shoff + (size_t)e_shstrndx * (size_t)e_shentsize;
    uint64_t shstr_off  = read_u64_le(shstr_hdr + 24u);
    uint64_t shstr_size = read_u64_le(shstr_hdr + 32u);
    if (shstr_off > elf_len || shstr_size > elf_len - shstr_off) {
        return GM_PM4_ERR_CORRUPT;
    }
    const char *shstrtab = (const char *)(elf_bytes + shstr_off);

    const uint8_t *text_ptr = NULL;
    size_t text_len = 0u;
    const uint8_t *rodata_ptr = NULL;
    size_t rodata_len = 0u;

    for (uint16_t i = 0u; i < e_shnum; ++i) {
        const uint8_t *sh = elf_bytes + e_shoff + (size_t)i * (size_t)e_shentsize;
        uint32_t sh_name = read_u32_le(sh + 0u);
        uint32_t sh_type = read_u32_le(sh + 4u);
        uint64_t sh_off  = read_u64_le(sh + 24u);
        uint64_t sh_size = read_u64_le(sh + 32u);
        if (sh_type == 0u || sh_type == 8u) continue; /* SHT_NULL / SHT_NOBITS */
        if (sh_off > elf_len || sh_size > elf_len - sh_off) {
            return GM_PM4_ERR_CORRUPT;
        }
        if (sh_name >= shstr_size) continue;
        size_t max_name = (size_t)(shstr_size - sh_name);
        const char *name = shstrtab + sh_name;
        if (strnlen(name, max_name) == max_name) continue;

        if (strcmp(name, ".text") == 0) {
            text_ptr = elf_bytes + sh_off;
            text_len = (size_t)sh_size;
        } else if (strcmp(name, ".rodata") == 0) {
            rodata_ptr = elf_bytes + sh_off;
            rodata_len = (size_t)sh_size;
        }
    }

    if (!text_ptr || text_len < 4u || (text_len & 3u) != 0u || text_len > GM_PM4_MAX_SHADER_BYTES) {
        return GM_PM4_ERR_CORRUPT;
    }

    gm_pm4_shader_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    if (meta_override) {
        meta = *meta_override;
        meta.code_size = (uint32_t)text_len;
    } else if (rodata_ptr && rodata_len >= 64u) {
        /* Standard AMDHSA GFX12 64-byte kernel descriptor (matches build-shader.sh). */
        uint32_t group_seg_bytes = read_u32_le(rodata_ptr + 0u);
        uint64_t entry_off_raw   = read_u64_le(rodata_ptr + 16u);
        uint32_t rsrc3           = read_u32_le(rodata_ptr + 44u);
        uint32_t rsrc1           = read_u32_le(rodata_ptr + 48u);
        uint32_t rsrc2           = read_u32_le(rodata_ptr + 52u);
        uint16_t kd_props        = read_u16_le(rodata_ptr + 56u);

        if (entry_off_raw >= text_len) return GM_PM4_ERR_CORRUPT;
        meta.gc_version      = cache->gc_version;
        meta.stage           = GM_PM4_STAGE_COMPUTE;
        meta.rsrc1           = rsrc1;
        meta.rsrc2           = rsrc2;
        meta.rsrc3           = rsrc3;
        meta.lds_blocks      = (group_seg_bytes + 511u) / 512u;
        meta.vgpr_count      = (uint16_t)(((rsrc1 & GM_GFX12_RSRC1_VGPRS_MASK) + 1u) * 8u);
        meta.sgpr_count      = (uint16_t)((((rsrc1 >> GM_GFX12_RSRC1_SGPRS_SHIFT) & 0xFu) + 1u) * 8u);
        if (meta.sgpr_count > 106u) meta.sgpr_count = 106u;
        meta.user_sgpr_count = (uint8_t)((rsrc2 & GM_GFX12_RSRC2_USER_SGPR_MASK) >> GM_GFX12_RSRC2_USER_SGPR_SHIFT);
        /* AMDHSA kernel_code_properties bit 10 = ENABLE_WAVEFRONT_SIZE32 */
        meta.wave32          = (kd_props & (1u << 10)) ? 1u : 0u;
        meta.entry_offset    = (uint32_t)entry_off_raw;
        meta.code_size       = (uint32_t)text_len;
    } else {
        return GM_PM4_ERR_CORRUPT;
    }

    return insert_internal(cache, key, &meta, text_ptr, text_len, true, out_entry);
}

/* ---- Graphics VS/PS AMDGPU GFX12 ELF64 parser (.text + .AMDGPU.config) ---- */
void gm_pm4_shader_cache_derive_stage_key(const uint8_t pipeline_key[GM_PM4_SHA256_BYTES],
                                          gm_pm4_shader_stage_t stage,
                                          uint8_t out_stage_key[GM_PM4_SHA256_BYTES]) {
    if (!pipeline_key || !out_stage_key) return;
    uint8_t buf[GM_PM4_SHA256_BYTES + 4u];
    memcpy(buf, pipeline_key, GM_PM4_SHA256_BYTES);
    buf[GM_PM4_SHA256_BYTES + 0u] = 'G';
    buf[GM_PM4_SHA256_BYTES + 1u] = 'S';
    buf[GM_PM4_SHA256_BYTES + 2u] = 'T';
    buf[GM_PM4_SHA256_BYTES + 3u] = (uint8_t)stage;
    gm_pm4_sha256(buf, sizeof(buf), out_stage_key);
}

gm_pm4_status_t gm_pm4_shader_cache_ingest_gfx_elf(gm_pm4_shader_cache_t *cache,
                                                   const uint8_t key[GM_PM4_SHA256_BYTES],
                                                   gm_pm4_shader_stage_t stage,
                                                   const uint8_t *elf_bytes,
                                                   size_t elf_len,
                                                   const gm_pm4_shader_meta_t *meta_override,
                                                   const gm_pm4_shader_entry_t **out_entry) {
    if (out_entry) *out_entry = NULL;
    if (!cache || !key || !elf_bytes || elf_len < 64u) {
        return GM_PM4_ERR_CORRUPT;
    }
    if (stage != GM_PM4_STAGE_VS && stage != GM_PM4_STAGE_PS) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    if (elf_bytes[0] != 0x7Fu || elf_bytes[1] != 'E' ||
        elf_bytes[2] != 'L'   || elf_bytes[3] != 'F') {
        return GM_PM4_ERR_CORRUPT;
    }
    if (elf_bytes[4] != 2u || elf_bytes[5] != 1u) {
        return GM_PM4_ERR_CORRUPT;
    }
    if (read_u16_le(elf_bytes + 18u) != GM_PM4_ELF_MACHINE_AMDGPU) {
        return GM_PM4_ERR_CORRUPT;
    }

    uint32_t e_flags = read_u32_le(elf_bytes + 48u);
    uint32_t elf_mach = e_flags & GM_PM4_EF_AMDGPU_MACH_MASK;
    uint32_t want_mach = gm_pm4_elf_mach_for_gc(cache->gc_version);
    if (want_mach == 0u || elf_mach != want_mach) {
        return GM_PM4_ERR_CORRUPT;
    }

    uint64_t e_shoff     = read_u64_le(elf_bytes + 40u);
    uint16_t e_shentsize = read_u16_le(elf_bytes + 58u);
    uint16_t e_shnum     = read_u16_le(elf_bytes + 60u);
    uint16_t e_shstrndx  = read_u16_le(elf_bytes + 62u);

    if (e_shentsize < 64u || e_shnum == 0u || e_shstrndx >= e_shnum) {
        return GM_PM4_ERR_CORRUPT;
    }
    uint64_t sh_table_bytes = (uint64_t)e_shentsize * (uint64_t)e_shnum;
    if (e_shoff > elf_len || sh_table_bytes > elf_len - e_shoff) {
        return GM_PM4_ERR_CORRUPT;
    }

    const uint8_t *shstr_hdr = elf_bytes + e_shoff + (size_t)e_shstrndx * (size_t)e_shentsize;
    uint64_t shstr_off  = read_u64_le(shstr_hdr + 24u);
    uint64_t shstr_size = read_u64_le(shstr_hdr + 32u);
    if (shstr_off > elf_len || shstr_size > elf_len - shstr_off) {
        return GM_PM4_ERR_CORRUPT;
    }
    const char *shstrtab = (const char *)(elf_bytes + shstr_off);

    const uint8_t *text_ptr = NULL;
    size_t text_len = 0u;
    const uint8_t *cfg_ptr = NULL;
    size_t cfg_len = 0u;

    for (uint16_t i = 0u; i < e_shnum; ++i) {
        const uint8_t *sh = elf_bytes + e_shoff + (size_t)i * (size_t)e_shentsize;
        uint32_t sh_name = read_u32_le(sh + 0u);
        uint32_t sh_type = read_u32_le(sh + 4u);
        uint64_t sh_off  = read_u64_le(sh + 24u);
        uint64_t sh_size = read_u64_le(sh + 32u);
        if (sh_type == 0u || sh_type == 8u) continue;
        if (sh_off > elf_len || sh_size > elf_len - sh_off) {
            return GM_PM4_ERR_CORRUPT;
        }
        if (sh_name >= shstr_size) continue;
        size_t max_name = (size_t)(shstr_size - sh_name);
        const char *name = shstrtab + sh_name;
        if (strnlen(name, max_name) == max_name) continue;

        if (strcmp(name, ".text") == 0) {
            text_ptr = elf_bytes + sh_off;
            text_len = (size_t)sh_size;
        } else if (strcmp(name, ".AMDGPU.config") == 0) {
            cfg_ptr = elf_bytes + sh_off;
            cfg_len = (size_t)sh_size;
        }
    }

    if (!text_ptr || text_len < 4u || (text_len & 3u) != 0u || text_len > GM_PM4_MAX_SHADER_BYTES) {
        return GM_PM4_ERR_CORRUPT;
    }

    gm_pm4_shader_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    if (meta_override) {
        if (meta_override->stage != (uint32_t)stage) {
            return GM_PM4_ERR_INVALID_ARG;
        }
        meta = *meta_override;
        meta.code_size = (uint32_t)text_len;
    } else if (cfg_ptr && cfg_len >= 16u && (cfg_len & 7u) == 0u) {
        const uint32_t want_rsrc1 = (stage == GM_PM4_STAGE_VS)
            ? GM_R_00B228_SPI_SHADER_PGM_RSRC1_GS
            : GM_R_00B028_SPI_SHADER_PGM_RSRC1_PS;
        const uint32_t want_rsrc2 = (stage == GM_PM4_STAGE_VS)
            ? GM_R_00B22C_SPI_SHADER_PGM_RSRC2_GS
            : GM_R_00B02C_SPI_SHADER_PGM_RSRC2_PS;
        const uint32_t want_rsrc4 = (stage == GM_PM4_STAGE_VS)
            ? GM_R_00B220_SPI_SHADER_PGM_RSRC4_GS
            : GM_R_00B01C_SPI_SHADER_PGM_RSRC4_PS;
        bool found_rsrc1 = false;
        bool found_rsrc2 = false;
        uint32_t rsrc1 = 0u, rsrc2 = 0u, rsrc4 = 0u;
        uint32_t wave32 = 1u;

        for (size_t off = 0u; off + 8u <= cfg_len; off += 8u) {
            uint32_t reg = read_u32_le(cfg_ptr + off);
            uint32_t val = read_u32_le(cfg_ptr + off + 4u);
            if (reg == want_rsrc1) {
                rsrc1 = val;
                found_rsrc1 = true;
            } else if (reg == want_rsrc2) {
                rsrc2 = val;
                found_rsrc2 = true;
            } else if (reg == want_rsrc4) {
                rsrc4 = val;
            } else if (stage == GM_PM4_STAGE_VS && reg == GM_R_028A98_VGT_SHADER_STAGES_EN) {
                wave32 = (val & GM_VGT_STAGES_GS_W32_EN) ? 1u : 0u;
            } else if (stage == GM_PM4_STAGE_PS && reg == GM_R_028640_SPI_PS_IN_CONTROL) {
                wave32 = (val & (1u << 29)) ? 1u : 0u;
            }
        }
        if (!found_rsrc1 || !found_rsrc2) {
            return GM_PM4_ERR_CORRUPT;
        }
        if ((rsrc2 & GM_GFX12_RSRC2_SCRATCH_EN) != 0u) {
            return GM_PM4_FALLBACK_RADV;
        }
        /* GFX12 SPI_SHADER_PGM_RSRC2_{GS,PS}: USER_SGPR=[1:5], USER_SGPR_MSB=[27:27]. */
        uint32_t user_sgprs = ((rsrc2 >> 1) & 0x1Fu) | (((rsrc2 >> 27) & 0x1u) << 5);
        meta.gc_version      = cache->gc_version;
        meta.stage           = (uint32_t)stage;
        meta.rsrc1           = rsrc1;
        meta.rsrc2           = rsrc2;
        meta.rsrc3           = rsrc4;
        meta.lds_blocks      = (stage == GM_PM4_STAGE_VS) ? ((rsrc2 >> 19) & 0xFFu) : ((rsrc2 >> 8) & 0xFFu);
        meta.vgpr_count      = (uint16_t)(((rsrc1 & GM_GFX12_RSRC1_VGPRS_MASK) + 1u) * 8u);
        meta.sgpr_count      = (uint16_t)((((rsrc1 >> GM_GFX12_RSRC1_SGPRS_SHIFT) & 0xFu) + 1u) * 8u);
        if (meta.sgpr_count > 106u) meta.sgpr_count = 106u;
        meta.user_sgpr_count = (uint8_t)user_sgprs;
        meta.wave32          = (uint8_t)wave32;
        meta.entry_offset    = 0u;
        meta.code_size       = (uint32_t)text_len;
    } else {
        return GM_PM4_ERR_CORRUPT;
    }

    return insert_internal(cache, key, &meta, text_ptr, text_len, true, out_entry);
}

bool gm_pm4_shader_cache_lookup_gfx_pair(gm_pm4_shader_cache_t *cache,
                                         const uint8_t pipeline_key[GM_PM4_SHA256_BYTES],
                                         const gm_pm4_shader_entry_t **out_vs,
                                         const gm_pm4_shader_entry_t **out_ps) {
    if (out_vs) *out_vs = NULL;
    if (out_ps) *out_ps = NULL;
    if (!cache || !pipeline_key) return false;

    uint8_t vs_key[GM_PM4_SHA256_BYTES];
    uint8_t ps_key[GM_PM4_SHA256_BYTES];
    gm_pm4_shader_cache_derive_stage_key(pipeline_key, GM_PM4_STAGE_VS, vs_key);
    gm_pm4_shader_cache_derive_stage_key(pipeline_key, GM_PM4_STAGE_PS, ps_key);

    const gm_pm4_shader_entry_t *vs = gm_pm4_shader_cache_lookup(cache, vs_key);
    const gm_pm4_shader_entry_t *ps = gm_pm4_shader_cache_lookup(cache, ps_key);
    if (!vs || !ps || vs->meta.stage != GM_PM4_STAGE_VS || ps->meta.stage != GM_PM4_STAGE_PS) {
        return false;
    }
    if (out_vs) *out_vs = vs;
    if (out_ps) *out_ps = ps;
    return true;
}

gm_pm4_status_t gm_pm4_shader_cache_ingest_gfx_pair(gm_pm4_shader_cache_t *cache,
                                                    const uint8_t pipeline_key[GM_PM4_SHA256_BYTES],
                                                    const uint8_t *vs_elf,
                                                    size_t vs_elf_len,
                                                    const gm_pm4_shader_meta_t *vs_meta_override,
                                                    const uint8_t *ps_elf,
                                                    size_t ps_elf_len,
                                                    const gm_pm4_shader_meta_t *ps_meta_override,
                                                    const gm_pm4_shader_entry_t **out_vs,
                                                    const gm_pm4_shader_entry_t **out_ps) {
    if (out_vs) *out_vs = NULL;
    if (out_ps) *out_ps = NULL;
    if (!cache || !pipeline_key || !vs_elf || !ps_elf) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    uint8_t vs_key[GM_PM4_SHA256_BYTES];
    uint8_t ps_key[GM_PM4_SHA256_BYTES];
    gm_pm4_shader_cache_derive_stage_key(pipeline_key, GM_PM4_STAGE_VS, vs_key);
    gm_pm4_shader_cache_derive_stage_key(pipeline_key, GM_PM4_STAGE_PS, ps_key);

    const gm_pm4_shader_entry_t *vs = NULL;
    const gm_pm4_shader_entry_t *ps = NULL;
    gm_pm4_status_t st = gm_pm4_shader_cache_ingest_gfx_elf(
        cache, vs_key, GM_PM4_STAGE_VS, vs_elf, vs_elf_len, vs_meta_override, &vs);
    if (st != GM_PM4_OK) return st;

    st = gm_pm4_shader_cache_ingest_gfx_elf(
        cache, ps_key, GM_PM4_STAGE_PS, ps_elf, ps_elf_len, ps_meta_override, &ps);
    if (st != GM_PM4_OK) return st;

    if (out_vs) *out_vs = vs;
    if (out_ps) *out_ps = ps;
    return GM_PM4_OK;
}

/* ---- VK_KHR_pipeline_binary container parser ---- */
gm_pm4_status_t gm_pm4_shader_cache_ingest_vk_binary(gm_pm4_shader_cache_t *cache,
                                                     const uint8_t key[GM_PM4_SHA256_BYTES],
                                                     const uint8_t *vk_bin,
                                                     size_t vk_bin_len,
                                                     const gm_pm4_shader_entry_t **out_entry) {
    if (out_entry) *out_entry = NULL;
    if (!cache || !key || !vk_bin || vk_bin_len < sizeof(gm_pm4_vk_binary_hdr_t) + 4u) {
        return GM_PM4_ERR_CORRUPT;
    }
    gm_pm4_vk_binary_hdr_t hdr;
    memcpy(&hdr, vk_bin, sizeof(hdr));
    if (hdr.magic != GM_PM4_VKBIN_MAGIC || hdr.version != GM_PM4_VKBIN_VERSION) {
        return GM_PM4_ERR_CORRUPT;
    }
    size_t code_len = vk_bin_len - sizeof(hdr);
    if (hdr.meta.code_size != code_len) {
        return GM_PM4_ERR_CORRUPT;
    }
    const uint8_t *code = vk_bin + sizeof(hdr);
    uint8_t digest[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256(code, code_len, digest);
    if (memcmp(digest, hdr.code_sha256, GM_PM4_SHA256_BYTES) != 0) {
        return GM_PM4_ERR_CORRUPT;
    }
    return insert_internal(cache, key, &hdr.meta, code, code_len, true, out_entry);
}

/* ---- Persistent SHA-256 disk cache ---- */
static bool build_disk_path(const char *dir,
                            const uint8_t key[GM_PM4_SHA256_BYTES],
                            const char *suffix,
                            char *out_buf,
                            size_t out_cap) {
    char hex[GM_PM4_SHA256_HEX_LEN + 1];
    gm_pm4_sha256_hex(key, hex);
    int n = snprintf(out_buf, out_cap, "%s/%s.gmpm4%s", dir, hex, suffix ? suffix : "");
    return n > 0 && (size_t)n < out_cap;
}

gm_pm4_status_t gm_pm4_shader_cache_save_disk(const gm_pm4_shader_cache_t *cache,
                                              const gm_pm4_shader_entry_t *entry) {
    if (!cache || !cache->disk_dir || !entry || !entry->valid) {
        return GM_PM4_ERR_INVALID_ARG;
    }
    if (entry->heap_offset > cache->heap_size_bytes ||
        entry->meta.code_size > cache->heap_size_bytes - entry->heap_offset) {
        return GM_PM4_ERR_CORRUPT;
    }

    char final_path[1024];
    char tmp_path[1024];
    char tmp_suffix[64];
    snprintf(tmp_suffix, sizeof(tmp_suffix), ".tmp.%lu", (unsigned long)getpid());
    if (!build_disk_path(cache->disk_dir, entry->key, "", final_path, sizeof(final_path)) ||
        !build_disk_path(cache->disk_dir, entry->key, tmp_suffix, tmp_path, sizeof(tmp_path))) {
        return GM_PM4_ERR_IO;
    }

    gm_pm4_disk_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GM_PM4_DISK_MAGIC;
    hdr.version = GM_PM4_DISK_VERSION;
    memcpy(hdr.key, entry->key, GM_PM4_SHA256_BYTES);
    hdr.meta = entry->meta;

    const uint8_t *code = cache->heap_cpu_ptr + entry->heap_offset;
    gm_sha256_ctx_t sha;
    uint8_t digest[GM_PM4_SHA256_BYTES];
    sha256_init(&sha);
    sha256_update(&sha, (const uint8_t *)&hdr, sizeof(hdr));
    sha256_update(&sha, code, entry->meta.code_size);
    sha256_final(&sha, digest);

    /* Refuse symlinks/pre-existing temp files via O_CREAT | O_EXCL | O_NOFOLLOW. */
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return GM_PM4_ERR_IO;
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
        close(fd);
        (void)unlink(tmp_path);
        return GM_PM4_ERR_IO;
    }
    bool ok = (fwrite(&hdr, 1u, sizeof(hdr), fp) == sizeof(hdr)) &&
              (fwrite(code, 1u, entry->meta.code_size, fp) == entry->meta.code_size) &&
              (fwrite(digest, 1u, sizeof(digest), fp) == sizeof(digest)) &&
              (fflush(fp) == 0);
    if (fclose(fp) != 0) ok = false;
    if (!ok) {
        (void)unlink(tmp_path);
        return GM_PM4_ERR_IO;
    }
    if (rename(tmp_path, final_path) != 0) {
        (void)unlink(tmp_path);
        return GM_PM4_ERR_IO;
    }
    return GM_PM4_OK;
}

gm_pm4_status_t gm_pm4_shader_cache_load_disk(gm_pm4_shader_cache_t *cache,
                                              const uint8_t key[GM_PM4_SHA256_BYTES],
                                              const gm_pm4_shader_entry_t **out_entry) {
    if (out_entry) *out_entry = NULL;
    if (!cache || !cache->disk_dir || !key) {
        return GM_PM4_ERR_INVALID_ARG;
    }

    char path[1024];
    if (!build_disk_path(cache->disk_dir, key, "", path, sizeof(path))) {
        return GM_PM4_ERR_IO;
    }

    /* Refuse symlinks (O_NOFOLLOW) and non-regular files (FIFOs, devices, dirs). */
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ELOOP) {
            ++cache->disk_corrupt_rejects;
            return GM_PM4_ERR_CORRUPT;
        }
        return GM_PM4_ERR_IO;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 ||
        !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)(sizeof(gm_pm4_disk_hdr_t) + GM_PM4_SHA256_BYTES + 4u) ||
        (uint64_t)st.st_size > sizeof(gm_pm4_disk_hdr_t) + GM_PM4_MAX_SHADER_BYTES + GM_PM4_SHA256_BYTES) {
        close(fd);
        ++cache->disk_corrupt_rejects;
        return GM_PM4_ERR_CORRUPT;
    }

    FILE *fp = fdopen(fd, "rb");
    if (!fp) {
        close(fd);
        return GM_PM4_ERR_IO;
    }

    size_t file_size = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(file_size);
    if (!buf) {
        fclose(fp);
        return GM_PM4_ERR_OOM;
    }
    size_t got = fread(buf, 1u, file_size, fp);
    fclose(fp);
    if (got != file_size) {
        free(buf);
        ++cache->disk_corrupt_rejects;
        return GM_PM4_ERR_CORRUPT;
    }

    gm_pm4_disk_hdr_t hdr;
    memcpy(&hdr, buf, sizeof(hdr));
    size_t payload_len = file_size - sizeof(hdr) - GM_PM4_SHA256_BYTES;
    const uint8_t *code = buf + sizeof(hdr);
    const uint8_t *file_digest = buf + sizeof(hdr) + payload_len;

    if (hdr.magic != GM_PM4_DISK_MAGIC ||
        hdr.version != GM_PM4_DISK_VERSION ||
        hdr.meta.gc_version != cache->gc_version ||
        hdr.meta.code_size != payload_len ||
        memcmp(hdr.key, key, GM_PM4_SHA256_BYTES) != 0) {
        free(buf);
        ++cache->disk_corrupt_rejects;
        return GM_PM4_ERR_CORRUPT;
    }

    uint8_t calc_digest[GM_PM4_SHA256_BYTES];
    gm_pm4_sha256(buf, sizeof(hdr) + payload_len, calc_digest);
    if (memcmp(calc_digest, file_digest, GM_PM4_SHA256_BYTES) != 0) {
        free(buf);
        ++cache->disk_corrupt_rejects;
        return GM_PM4_ERR_CORRUPT;
    }

    gm_pm4_status_t st_ins = insert_internal(cache, key, &hdr.meta, code, payload_len, false, out_entry);
    free(buf);
    if (st_ins == GM_PM4_ERR_CORRUPT) {
        ++cache->disk_corrupt_rejects;
    }
    return st_ins;
}
