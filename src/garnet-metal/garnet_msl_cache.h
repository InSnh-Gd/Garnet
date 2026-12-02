#pragma once
/* garnet_msl_cache.h - Canonical Metal Shading Language compile-key hashing,
 * concurrent leader/follower coalescing, bounded in-memory library LRU, and
 * sandbox-safe optional AIR metallib disk cache helpers. */
#ifndef GARNET_MSL_CACHE_H
#define GARNET_MSL_CACHE_H

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <dirent.h>

#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_DIRECTORY
#define O_DIRECTORY 0
#endif

#define GARNET_MSL_MEM_CAP_DEFAULT 256u
#define GARNET_MSL_DISK_MAX_ENTRIES 1024u
#define GARNET_MSL_DISK_MAX_BYTES (32u * 1024u * 1024u)

typedef struct {
    const char *key;
    const char *value;
} garnet_msl_macro_t;

typedef struct {
    uint64_t language_version;
    uint32_t fast_math_enabled;
    uint32_t math_mode;
    uint32_t math_floating_point_functions;
    uint32_t preserve_invariance;
    uint32_t library_type;
    uint32_t optimization_level;
    uint32_t allow_referencing_undefined_symbols;
    uint32_t enable_logging;
    uint64_t max_total_threads_per_threadgroup;
    const char *install_name;
    const char *os_version;
    const char *arch_tag;
    const char *device_tag;
} garnet_msl_options_t;

/* Compact FIPS 180-4 SHA-256 used to build canonical MSL compile cache keys. */
typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t buf[64];
    size_t buflen;
} garnet_msl_sha256_t;

static inline uint32_t garnet_msl_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline void garnet_msl_sha256_transform(garnet_msl_sha256_t *ctx, const uint8_t block[64]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t w[64];
    for (unsigned i = 0u; i < 16u; i++) {
        w[i] = ((uint32_t)block[i * 4u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) |
               ((uint32_t)block[i * 4u + 3u]);
    }
    for (unsigned i = 16u; i < 64u; i++) {
        const uint32_t s0 = garnet_msl_rotr32(w[i - 15u], 7u) ^ garnet_msl_rotr32(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        const uint32_t s1 = garnet_msl_rotr32(w[i - 2u], 17u) ^ garnet_msl_rotr32(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (unsigned i = 0u; i < 64u; i++) {
        const uint32_t S1 = garnet_msl_rotr32(e, 6u) ^ garnet_msl_rotr32(e, 11u) ^ garnet_msl_rotr32(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t t1 = h + S1 + ch + k[i] + w[i];
        const uint32_t S0 = garnet_msl_rotr32(a, 2u) ^ garnet_msl_rotr32(a, 13u) ^ garnet_msl_rotr32(a, 22u);
        const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        const uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void garnet_msl_sha256_init(garnet_msl_sha256_t *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitlen = 0ull;
    ctx->buflen = 0u;
}

static inline void garnet_msl_sha256_update(garnet_msl_sha256_t *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    while (len > 0u) {
        if (ctx->buflen == 0u && len >= 64u) {
            garnet_msl_sha256_transform(ctx, p);
            ctx->bitlen += 512ull;
            p += 64u;
            len -= 64u;
            continue;
        }
        size_t take = 64u - ctx->buflen;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buflen, p, take);
        ctx->buflen += take;
        p += take;
        len -= take;
        if (ctx->buflen == 64u) {
            garnet_msl_sha256_transform(ctx, ctx->buf);
            ctx->bitlen += 512ull;
            ctx->buflen = 0u;
        }
    }
}

static inline void garnet_msl_sha256_final(garnet_msl_sha256_t *ctx, uint8_t out[32]) {
    ctx->bitlen += (uint64_t)ctx->buflen * 8ull;
    ctx->buf[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56u) {
        memset(ctx->buf + ctx->buflen, 0, 64u - ctx->buflen);
        garnet_msl_sha256_transform(ctx, ctx->buf);
        ctx->buflen = 0u;
    }
    memset(ctx->buf + ctx->buflen, 0, 56u - ctx->buflen);
    for (unsigned i = 0u; i < 8u; i++) {
        ctx->buf[56u + i] = (uint8_t)(ctx->bitlen >> (56u - i * 8u));
    }
    garnet_msl_sha256_transform(ctx, ctx->buf);
    for (unsigned i = 0u; i < 8u; i++) {
        out[i * 4u + 0u] = (uint8_t)(ctx->state[i] >> 24);
        out[i * 4u + 1u] = (uint8_t)(ctx->state[i] >> 16);
        out[i * 4u + 2u] = (uint8_t)(ctx->state[i] >> 8);
        out[i * 4u + 3u] = (uint8_t)(ctx->state[i]);
    }
}

static inline void garnet_msl_sha_u64(garnet_msl_sha256_t *ctx, uint64_t v) {
    uint8_t b[8];
    for (unsigned i = 0u; i < 8u; i++) b[i] = (uint8_t)(v >> (i * 8u));
    garnet_msl_sha256_update(ctx, b, sizeof(b));
}

static inline void garnet_msl_sha_u32(garnet_msl_sha256_t *ctx, uint32_t v) {
    uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
    garnet_msl_sha256_update(ctx, b, sizeof(b));
}

static inline void garnet_msl_sha_str(garnet_msl_sha256_t *ctx, const char *s) {
    if (!s) {
        garnet_msl_sha_u64(ctx, UINT64_MAX);
        return;
    }
    const size_t n = strlen(s);
    garnet_msl_sha_u64(ctx, (uint64_t)n);
    if (n) garnet_msl_sha256_update(ctx, s, n);
}

static inline int garnet_msl_macro_cmp(const void *a, const void *b) {
    const garnet_msl_macro_t *ma = (const garnet_msl_macro_t *)a;
    const garnet_msl_macro_t *mb = (const garnet_msl_macro_t *)b;
    const char *ka = ma->key ? ma->key : "";
    const char *kb = mb->key ? mb->key : "";
    const int kc = strcmp(ka, kb);
    if (kc != 0) return kc;
    const char *va = ma->value ? ma->value : "";
    const char *vb = mb->value ? mb->value : "";
    return strcmp(va, vb);
}

/* Computes a deterministic 64-hex-char SHA-256 key covering source bytes,
 * every behavior-affecting compile option, sorted preprocessor macros,
 * OS build version, target architecture, and device identity. */
static inline int garnet_msl_compute_key(const char *source, size_t source_len,
                                         const garnet_msl_options_t *opts,
                                         const garnet_msl_macro_t *macros, size_t nmacros,
                                         char out_hex[65]) {
    if (!out_hex) return 0;
    static const char tag[] = "garnet-msl-air-v1";
    garnet_msl_sha256_t ctx;
    garnet_msl_sha256_init(&ctx);
    garnet_msl_sha256_update(&ctx, tag, sizeof(tag));

    garnet_msl_sha_u64(&ctx, (uint64_t)source_len);
    if (source && source_len) garnet_msl_sha256_update(&ctx, source, source_len);

    garnet_msl_options_t z;
    memset(&z, 0, sizeof(z));
    const garnet_msl_options_t *o = opts ? opts : &z;
    garnet_msl_sha_u64(&ctx, o->language_version);
    garnet_msl_sha_u32(&ctx, o->fast_math_enabled);
    garnet_msl_sha_u32(&ctx, o->math_mode);
    garnet_msl_sha_u32(&ctx, o->math_floating_point_functions);
    garnet_msl_sha_u32(&ctx, o->preserve_invariance);
    garnet_msl_sha_u32(&ctx, o->library_type);
    garnet_msl_sha_u32(&ctx, o->optimization_level);
    garnet_msl_sha_u32(&ctx, o->allow_referencing_undefined_symbols);
    garnet_msl_sha_u32(&ctx, o->enable_logging);
    garnet_msl_sha_u64(&ctx, o->max_total_threads_per_threadgroup);
    garnet_msl_sha_str(&ctx, o->install_name);
    garnet_msl_sha_str(&ctx, o->os_version);
    garnet_msl_sha_str(&ctx, o->arch_tag);
    garnet_msl_sha_str(&ctx, o->device_tag);

    garnet_msl_sha_u64(&ctx, (uint64_t)nmacros);
    if (macros && nmacros > 0u) {
        garnet_msl_macro_t stack_buf[32];
        garnet_msl_macro_t *sorted = stack_buf;
        if (nmacros > 32u) {
            sorted = (garnet_msl_macro_t *)malloc(nmacros * sizeof(*sorted));
            if (!sorted) return 0;
        }
        memcpy(sorted, macros, nmacros * sizeof(*sorted));
        qsort(sorted, nmacros, sizeof(*sorted), garnet_msl_macro_cmp);
        for (size_t i = 0u; i < nmacros; i++) {
            garnet_msl_sha_str(&ctx, sorted[i].key);
            garnet_msl_sha_str(&ctx, sorted[i].value);
        }
        if (sorted != stack_buf) free(sorted);
    }

    uint8_t digest[32];
    garnet_msl_sha256_final(&ctx, digest);
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0u; i < 32u; i++) {
        out_hex[i * 2u] = hex[(digest[i] >> 4) & 0xFu];
        out_hex[i * 2u + 1u] = hex[digest[i] & 0xFu];
    }
    out_hex[64] = '\0';
    return 1;
}

typedef enum {
    GARNET_MSL_ACQUIRE_HIT = 0,
    GARNET_MSL_ACQUIRE_COMPILE_LEADER = 1,
    GARNET_MSL_ACQUIRE_FAILED = 2,
} garnet_msl_acquire_t;

typedef void (*garnet_msl_handle_fn)(uintptr_t handle, void *ctx);

typedef struct {
    char key[65];
    uintptr_t handle;
    uint64_t lru_tick;
    int occupied;
    int in_flight;
} garnet_msl_slot_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    garnet_msl_slot_t *slots;
    uint32_t capacity;
    uint32_t count;
    uint64_t clock;
    garnet_msl_handle_fn retain_fn;
    garnet_msl_handle_fn release_fn;
    void *cb_ctx;
    uint64_t hits;
    uint64_t misses;
    uint64_t coalesced;
    uint64_t evictions;
} garnet_msl_cache_t;

static inline int garnet_msl_cache_init(garnet_msl_cache_t *c, uint32_t capacity,
                                        garnet_msl_handle_fn retain_fn,
                                        garnet_msl_handle_fn release_fn,
                                        void *cb_ctx) {
    if (!c) return 0;
    if (capacity == 0u) capacity = GARNET_MSL_MEM_CAP_DEFAULT;
    memset(c, 0, sizeof(*c));
    c->slots = (garnet_msl_slot_t *)calloc(capacity, sizeof(*c->slots));
    if (!c->slots) return 0;
    if (pthread_mutex_init(&c->mu, NULL) != 0) {
        free(c->slots);
        c->slots = NULL;
        return 0;
    }
    if (pthread_cond_init(&c->cv, NULL) != 0) {
        pthread_mutex_destroy(&c->mu);
        free(c->slots);
        c->slots = NULL;
        return 0;
    }
    c->capacity = capacity;
    c->retain_fn = retain_fn;
    c->release_fn = release_fn;
    c->cb_ctx = cb_ctx;
    return 1;
}

static inline void garnet_msl_cache_destroy(garnet_msl_cache_t *c) {
    if (!c || !c->slots) return;
    pthread_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->capacity; i++) {
        if (c->slots[i].occupied && !c->slots[i].in_flight && c->slots[i].handle) {
            if (c->release_fn) c->release_fn(c->slots[i].handle, c->cb_ctx);
        }
    }
    free(c->slots);
    c->slots = NULL;
    c->capacity = 0u;
    c->count = 0u;
    pthread_mutex_unlock(&c->mu);
    pthread_cond_destroy(&c->cv);
    pthread_mutex_destroy(&c->mu);
}

static inline int garnet_msl_cache_find_locked(const garnet_msl_cache_t *c, const char key[65]) {
    for (uint32_t i = 0u; i < c->capacity; i++) {
        if (c->slots[i].occupied && memcmp(c->slots[i].key, key, 64u) == 0)
            return (int)i;
    }
    return -1;
}

/* Looks up key in the bounded LRU cache.
 * - HIT: populates *out_handle (already retained via retain_fn).
 * - COMPILE_LEADER: caller owns compilation of key and MUST call garnet_msl_cache_complete.
 * - FAILED: another leader failed or all slots are busy in-flight; caller may compile directly. */
static inline garnet_msl_acquire_t garnet_msl_cache_acquire(garnet_msl_cache_t *c,
                                                            const char key[65],
                                                            uintptr_t *out_handle) {
    if (out_handle) *out_handle = 0;
    if (!c || !c->slots || !key) return GARNET_MSL_ACQUIRE_FAILED;

    uintptr_t evicted = 0;
    garnet_msl_acquire_t result = GARNET_MSL_ACQUIRE_FAILED;

    pthread_mutex_lock(&c->mu);
    for (;;) {
        int idx = garnet_msl_cache_find_locked(c, key);
        if (idx >= 0) {
            if (c->slots[idx].in_flight) {
                pthread_cond_wait(&c->cv, &c->mu);
                /* After wake-up, re-check: if leader succeeded we hit and count as coalesced. */
                int after = garnet_msl_cache_find_locked(c, key);
                if (after >= 0 && !c->slots[after].in_flight && c->slots[after].handle) {
                    c->slots[after].lru_tick = ++c->clock;
                    c->hits++;
                    c->coalesced++;
                    if (out_handle) *out_handle = c->slots[after].handle;
                    if (c->retain_fn) c->retain_fn(c->slots[after].handle, c->cb_ctx);
                    result = GARNET_MSL_ACQUIRE_HIT;
                    break;
                }
                if (after < 0) {
                    /* Leader failed and cleared the in-flight slot. Return FAILED so
                     * caller can compile directly and receive the exact compiler error. */
                    result = GARNET_MSL_ACQUIRE_FAILED;
                    break;
                }
                continue;
            }
            c->slots[idx].lru_tick = ++c->clock;
            c->hits++;
            if (out_handle) *out_handle = c->slots[idx].handle;
            if (c->retain_fn) c->retain_fn(c->slots[idx].handle, c->cb_ctx);
            result = GARNET_MSL_ACQUIRE_HIT;
            break;
        }

        /* Find a free slot or evict the oldest non-in-flight slot. */
        int slot = -1;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < c->capacity; i++) {
            if (!c->slots[i].occupied) {
                slot = (int)i;
                break;
            }
            if (!c->slots[i].in_flight && c->slots[i].lru_tick < oldest) {
                oldest = c->slots[i].lru_tick;
                slot = (int)i;
            }
        }
        if (slot < 0) {
            /* All slots are currently in-flight; bypass caching for this call. */
            result = GARNET_MSL_ACQUIRE_FAILED;
            break;
        }
        if (c->slots[slot].occupied) {
            evicted = c->slots[slot].handle;
            c->evictions++;
        } else {
            c->count++;
        }
        memcpy(c->slots[slot].key, key, 65u);
        c->slots[slot].handle = 0;
        c->slots[slot].lru_tick = ++c->clock;
        c->slots[slot].occupied = 1;
        c->slots[slot].in_flight = 1;
        c->misses++;
        result = GARNET_MSL_ACQUIRE_COMPILE_LEADER;
        break;
    }
    pthread_mutex_unlock(&c->mu);

    if (evicted && c->release_fn) c->release_fn(evicted, c->cb_ctx);
    return result;
}

/* Publishes the leader's result (ok != 0 && handle != 0) or clears the in-flight
 * placeholder on compile failure, waking any coalesced followers. */
static inline void garnet_msl_cache_complete(garnet_msl_cache_t *c,
                                             const char key[65],
                                             uintptr_t handle,
                                             int ok) {
    if (!c || !c->slots || !key) return;
    pthread_mutex_lock(&c->mu);
    int idx = garnet_msl_cache_find_locked(c, key);
    if (idx >= 0 && c->slots[idx].in_flight) {
        if (ok && handle) {
            if (c->retain_fn) c->retain_fn(handle, c->cb_ctx);
            c->slots[idx].handle = handle;
            c->slots[idx].lru_tick = ++c->clock;
            c->slots[idx].in_flight = 0;
        } else {
            memset(&c->slots[idx], 0, sizeof(c->slots[idx]));
            if (c->count > 0u) c->count--;
        }
    }
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static inline int garnet_msl_disk_cache_disabled(const char *no_disk_env) {
    return (no_disk_env && no_disk_env[0] == '1' && no_disk_env[1] == '\0') ? 1 : 0;
}

static inline int garnet_msl_valid_hex_key(const char *key) {
    if (!key) return 0;
    for (unsigned i = 0u; i < 64u; i++) {
        const char ch = key[i];
        const int is_hex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!is_hex) return 0;
    }
    return key[64] == '\0';
}

static inline int garnet_msl_sanitize_osver(const char *osver, char *out, size_t cap) {
    if (!out || cap < 2u) return 0;
    const char *src = (osver && osver[0]) ? osver : "unknown";
    size_t j = 0u;
    for (size_t i = 0u; src[i] != '\0' && j + 1u < cap; i++) {
        const char ch = src[i];
        if ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= 'a' && ch <= 'z') || ch == '.' || ch == '_' || ch == '-') {
            out[j++] = ch;
        }
    }
    if (j == 0u) return 0;
    out[j] = '\0';
    return 1;
}

/* Builds <user_cache_dir>/org.garnet.msl-air/<osver> while rejecting empty,
 * relative, traversal, or world-shared /tmp paths. */
static inline int garnet_msl_disk_dir(char *out, size_t cap,
                                      const char *user_cache_dir,
                                      const char *os_version) {
    if (!out || cap < 32u || !user_cache_dir || user_cache_dir[0] != '/') return 0;
    if (strstr(user_cache_dir, "..") != NULL) return 0;
    if (strcmp(user_cache_dir, "/tmp") == 0 || strncmp(user_cache_dir, "/tmp/", 5) == 0 ||
        strcmp(user_cache_dir, "/private/tmp") == 0 || strncmp(user_cache_dir, "/private/tmp/", 13) == 0 ||
        strcmp(user_cache_dir, "/var/tmp") == 0 || strncmp(user_cache_dir, "/var/tmp/", 9) == 0) {
        return 0;
    }
    size_t blen = strlen(user_cache_dir);
    while (blen > 1u && user_cache_dir[blen - 1u] == '/') blen--;
    char os_clean[48];
    if (!garnet_msl_sanitize_osver(os_version, os_clean, sizeof(os_clean))) return 0;
    int n = snprintf(out, cap, "%.*s/org.garnet.msl-air/%s", (int)blen, user_cache_dir, os_clean);
    return (n > 0 && (size_t)n < cap) ? 1 : 0;
}

static inline int garnet_msl_open_safe_dir(const char *path, int create_mode) {
    if (!path || path[0] != '/') return -1;
    if (create_mode) (void)mkdir(path, 0700);
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & (S_IWGRP | S_IWOTH)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline int garnet_msl_ensure_cache_dir(const char *user_cache_dir, const char *os_version,
                                              char *out_dir, size_t out_cap) {
    if (!garnet_msl_disk_dir(out_dir, out_cap, user_cache_dir, os_version)) return -1;
    size_t blen = strlen(user_cache_dir);
    while (blen > 1u && user_cache_dir[blen - 1u] == '/') blen--;
    char parent[1024];
    int pn = snprintf(parent, sizeof(parent), "%.*s/org.garnet.msl-air", (int)blen, user_cache_dir);
    if (pn <= 0 || (size_t)pn >= sizeof(parent)) return -1;
    int pfd = garnet_msl_open_safe_dir(parent, 1);
    if (pfd < 0) return -1;
    close(pfd);
    return garnet_msl_open_safe_dir(out_dir, 1);
}

static inline int garnet_msl_disk_read_entry(const char *dir, const char *key_hex,
                                             uint8_t **out_data, size_t *out_len,
                                             size_t max_bytes) {
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0u;
    if (!dir || !garnet_msl_valid_hex_key(key_hex) || !out_data || !out_len) return 0;
    if (max_bytes == 0u) max_bytes = GARNET_MSL_DISK_MAX_BYTES;
    int dfd = garnet_msl_open_safe_dir(dir, 0);
    if (dfd < 0) return 0;
    char fname[80];
    snprintf(fname, sizeof(fname), "%s.metallib", key_hex);
    int fd = openat(dfd, fname, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    close(dfd);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > (uint64_t)max_bytes) {
        close(fd);
        return 0;
    }
    const size_t total = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(total);
    if (!buf) {
        close(fd);
        return 0;
    }
    size_t off = 0u;
    while (off < total) {
        ssize_t n = read(fd, buf + off, total - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            free(buf);
            close(fd);
            return 0;
        }
        if (n == 0) {
            free(buf);
            close(fd);
            return 0;
        }
        off += (size_t)n;
    }
    close(fd);
    *out_data = buf;
    *out_len = total;
    return 1;
}

static inline int garnet_msl_disk_write_entry(const char *user_cache_dir, const char *os_version,
                                              const char *key_hex, const void *data, size_t len) {
    if (!garnet_msl_valid_hex_key(key_hex) || !data || len == 0u || len > GARNET_MSL_DISK_MAX_BYTES)
        return 0;
    char dir[1024];
    int dfd = garnet_msl_ensure_cache_dir(user_cache_dir, os_version, dir, sizeof(dir));
    if (dfd < 0) return 0;
    static _Atomic uint32_t seq;
    const uint32_t s = atomic_fetch_add_explicit(&seq, 1u, memory_order_relaxed);
    char tmpname[112];
    char finalname[80];
    snprintf(tmpname, sizeof(tmpname), ".%s.tmp.%ld.%u", key_hex, (long)getpid(), s);
    snprintf(finalname, sizeof(finalname), "%s.metallib", key_hex);
    int fd = openat(dfd, tmpname, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        close(dfd);
        return 0;
    }
    const uint8_t *p = (const uint8_t *)data;
    size_t off = 0u;
    int ok = 1;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = 0;
            break;
        }
        if (n == 0) {
            ok = 0;
            break;
        }
        off += (size_t)n;
    }
    if (close(fd) != 0) ok = 0;
    if (ok) {
        if (renameat(dfd, tmpname, dfd, finalname) != 0) {
            (void)unlinkat(dfd, tmpname, 0);
            ok = 0;
        }
    } else {
        (void)unlinkat(dfd, tmpname, 0);
    }
    close(dfd);
    return ok;
}

#endif /* GARNET_MSL_CACHE_H */
