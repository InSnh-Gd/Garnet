#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#ifdef __APPLE__
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE
#endif
#endif

#include "garnet_plugin_host.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

/* =========================================================================
 * Process-wide atomic mutual exclusion (MetalFX <-> VK_LAYER_GARNET_afmf)
 * ========================================================================= */

#define GARNET_FG_OWNER_SHIFT 30u
#define GARNET_FG_COUNT_MASK  ((1u << GARNET_FG_OWNER_SHIFT) - 1u)

/* Exported with default visibility so GarnetMetal.bundle and libgarnet_afmf_layer
 * share a single process-wide atomic owner slot without link-time coupling. */
GARNET_PLUGIN_EXPORT _Atomic uint32_t garnet_fg_process_owner_word = 0u;

static _Atomic uint32_t *g_fg_owner_slot = NULL;
static pthread_once_t g_fg_owner_once = PTHREAD_ONCE_INIT;

static void garnet_fg_owner_init_once(void) {
#ifdef __APPLE__
    /* Scan loaded images in deterministic load order so even RTLD_LOCAL bundles
     * converge on the first loaded Garnet image's exported atomic slot. */
    const uint32_t count = _dyld_image_count();
    for (uint32_t i = 0u; i < count; ++i) {
        const char *name = _dyld_get_image_name(i);
        if (!name) continue;
        if (!strstr(name, "GarnetMetal") && !strstr(name, "garnet_afmf")) continue;
        void *h = dlopen(name, RTLD_NOLOAD | RTLD_LAZY);
        if (!h) continue;
        void *sym = dlsym(h, "garnet_fg_process_owner_word");
        if (sym) {
            g_fg_owner_slot = (_Atomic uint32_t *)sym;
            return;
        }
    }
#endif
    void *sym = dlsym(RTLD_DEFAULT, "garnet_fg_process_owner_word");
    g_fg_owner_slot = sym ? (_Atomic uint32_t *)sym : &garnet_fg_process_owner_word;
}

static inline _Atomic uint32_t *garnet_fg_owner_slot_ptr(void) {
    pthread_once(&g_fg_owner_once, garnet_fg_owner_init_once);
    return g_fg_owner_slot;
}

bool garnet_fg_owner_acquire(garnet_fg_owner_kind_t owner) {
    if (owner != GARNET_FG_OWNER_METALFX && owner != GARNET_FG_OWNER_AFMF)
        return false;
    _Atomic uint32_t *slot = garnet_fg_owner_slot_ptr();
    uint32_t cur = atomic_load_explicit(slot, memory_order_acquire);
    for (;;) {
        const uint32_t cur_owner = cur >> GARNET_FG_OWNER_SHIFT;
        const uint32_t cur_count = cur & GARNET_FG_COUNT_MASK;
        if (cur_owner != GARNET_FG_OWNER_NONE && cur_owner != (uint32_t)owner)
            return false;
        if (cur_count >= GARNET_FG_COUNT_MASK)
            return false;
        const uint32_t next = ((uint32_t)owner << GARNET_FG_OWNER_SHIFT) | (cur_count + 1u);
        if (atomic_compare_exchange_weak_explicit(slot, &cur, next,
                                                  memory_order_acq_rel, memory_order_acquire))
            return true;
    }
}

void garnet_fg_owner_release(garnet_fg_owner_kind_t owner) {
    if (owner != GARNET_FG_OWNER_METALFX && owner != GARNET_FG_OWNER_AFMF)
        return;
    _Atomic uint32_t *slot = garnet_fg_owner_slot_ptr();
    uint32_t cur = atomic_load_explicit(slot, memory_order_acquire);
    for (;;) {
        const uint32_t cur_owner = cur >> GARNET_FG_OWNER_SHIFT;
        const uint32_t cur_count = cur & GARNET_FG_COUNT_MASK;
        if (cur_owner != (uint32_t)owner || cur_count == 0u)
            return;
        const uint32_t next = (cur_count == 1u)
            ? 0u
            : (((uint32_t)owner << GARNET_FG_OWNER_SHIFT) | (cur_count - 1u));
        if (atomic_compare_exchange_weak_explicit(slot, &cur, next,
                                                  memory_order_acq_rel, memory_order_acquire))
            return;
    }
}

garnet_fg_owner_kind_t garnet_fg_owner_current(void) {
    _Atomic uint32_t *slot = garnet_fg_owner_slot_ptr();
    const uint32_t cur = atomic_load_explicit(slot, memory_order_acquire);
    return (garnet_fg_owner_kind_t)(cur >> GARNET_FG_OWNER_SHIFT);
}

void garnet_fg_owner_reset_for_test(void) {
    _Atomic uint32_t *slot = garnet_fg_owner_slot_ptr();
    atomic_store_explicit(slot, 0u, memory_order_release);
}

/* =========================================================================
 * Built-in FIPS 180-4 SHA-256 (verified once at plugin load time)
 * ========================================================================= */

typedef struct {
    uint32_t state[8];
    uint64_t total_bits;
    uint8_t buf[64];
    size_t buf_len;
} garnet_sha256_ctx_t;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t sha_rotr(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_init(garnet_sha256_ctx_t *c) {
    c->state[0] = 0x6a09e667u; c->state[1] = 0xbb67ae85u;
    c->state[2] = 0x3c6ef372u; c->state[3] = 0xa54ff53au;
    c->state[4] = 0x510e527fu; c->state[5] = 0x9b05688cu;
    c->state[6] = 0x1f83d9abu; c->state[7] = 0x5be0cd19u;
    c->total_bits = 0u;
    c->buf_len = 0u;
}

static void sha256_block(garnet_sha256_ctx_t *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; ++i) {
        w[i] = ((uint32_t)b[i * 4 + 0] << 24) | ((uint32_t)b[i * 4 + 1] << 16) |
               ((uint32_t)b[i * 4 + 2] << 8)  | ((uint32_t)b[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = sha_rotr(w[i - 15], 7u) ^ sha_rotr(w[i - 15], 18u) ^ (w[i - 15] >> 3);
        const uint32_t s1 = sha_rotr(w[i - 2], 17u) ^ sha_rotr(w[i - 2], 19u) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->state[0], bb = c->state[1], cc = c->state[2], d = c->state[3];
    uint32_t e = c->state[4], f = c->state[5], g = c->state[6], h = c->state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t S1 = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
        const uint32_t ch = (e & f) ^ ((~e) & g);
        const uint32_t temp1 = h + S1 + ch + k_sha256_k[i] + w[i];
        const uint32_t S0 = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^ sha_rotr(a, 22u);
        const uint32_t maj = (a & bb) ^ (a & cc) ^ (bb & cc);
        const uint32_t temp2 = S0 + maj;
        h = g; g = f; f = e; e = d + temp1;
        d = cc; cc = bb; bb = a; a = temp1 + temp2;
    }
    c->state[0] += a; c->state[1] += bb; c->state[2] += cc; c->state[3] += d;
    c->state[4] += e; c->state[5] += f; c->state[6] += g; c->state[7] += h;
}

static void sha256_update(garnet_sha256_ctx_t *c, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    c->total_bits += (uint64_t)len * 8u;
    if (c->buf_len > 0u) {
        const size_t take = (64u - c->buf_len < len) ? (64u - c->buf_len) : len;
        memcpy(c->buf + c->buf_len, p, take);
        c->buf_len += take;
        p += take;
        len -= take;
        if (c->buf_len == 64u) {
            sha256_block(c, c->buf);
            c->buf_len = 0u;
        }
    }
    while (len >= 64u) {
        sha256_block(c, p);
        p += 64u;
        len -= 64u;
    }
    if (len > 0u) {
        memcpy(c->buf, p, len);
        c->buf_len = len;
    }
}

static void sha256_final_hex(garnet_sha256_ctx_t *c, char out_hex[65]) {
    const uint64_t total_bits = c->total_bits;
    c->buf[c->buf_len++] = 0x80u;
    if (c->buf_len > 56u) {
        memset(c->buf + c->buf_len, 0, 64u - c->buf_len);
        sha256_block(c, c->buf);
        c->buf_len = 0u;
    }
    memset(c->buf + c->buf_len, 0, 56u - c->buf_len);
    for (int i = 0; i < 8; ++i) {
        c->buf[56 + i] = (uint8_t)(total_bits >> (56 - i * 8));
    }
    sha256_block(c, c->buf);

    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 8; ++i) {
        for (int b = 3; b >= 0; --b) {
            const uint8_t byte = (uint8_t)(c->state[i] >> (b * 8));
            const int idx = (i * 4 + (3 - b)) * 2;
            out_hex[idx + 0] = hex[byte >> 4];
            out_hex[idx + 1] = hex[byte & 0xFu];
        }
    }
    out_hex[64] = '\0';
}

void garnet_plugin_sha256_hex(const void *data, size_t len, char out_hex[65]) {
    garnet_sha256_ctx_t ctx;
    sha256_init(&ctx);
    if (data && len > 0u) sha256_update(&ctx, data, len);
    sha256_final_hex(&ctx, out_hex);
}

static bool ct_hex_equal_64(const char *a, const char *b) {
    if (!a || !b) return false;
    unsigned diff = 0u;
    for (size_t i = 0u; i < 64u; ++i) {
        const unsigned char ca = (unsigned char)tolower((unsigned char)a[i]);
        const unsigned char cb = (unsigned char)tolower((unsigned char)b[i]);
        if (!ca || !cb) return false;
        diff |= (unsigned)(ca ^ cb);
    }
    return diff == 0u && a[64] == '\0' && b[64] == '\0';
}

/* =========================================================================
 * Quarantine check, manifest parser, and O_NOFOLLOW loader
 * ========================================================================= */

static bool default_has_quarantine_xattr(const char *path) {
    if (!path || !path[0]) return false;
#ifdef __APPLE__
    ssize_t n = getxattr(path, "com.apple.quarantine", NULL, 0u, 0u, XATTR_NOFOLLOW);
    return n >= 0;
#else
    ssize_t n = lgetxattr(path, "user.com.apple.quarantine", NULL, 0u);
    if (n >= 0) return true;
    n = lgetxattr(path, "com.apple.quarantine", NULL, 0u);
    return n >= 0;
#endif
}

typedef struct {
    char plugin_id[GARNET_FX_PLUGIN_ID_MAX];
    char library[512];
    char sha256[65];
    uint32_t abi_version;
    bool has_abi;
} garnet_manifest_parsed_t;

static bool parse_plugin_manifest_json(const char *json, size_t len, garnet_manifest_parsed_t *out) {
    memset(out, 0, sizeof(*out));
    garnet_fx_json_t j = { json, json + len, 0u };
    garnet_fx_json_ws(&j);
    if (j.p >= j.end || *j.p != '{') return false;
    ++j.p;
    garnet_fx_json_ws(&j);
    if (j.p < j.end && *j.p == '}') return false;

    char key[64];
    char val[512];
    for (;;) {
        if (!garnet_fx_json_read_string(&j, key, sizeof(key))) return false;
        garnet_fx_json_ws(&j);
        if (j.p >= j.end || *j.p != ':') return false;
        ++j.p;
        garnet_fx_json_ws(&j);
        if (j.p < j.end && *j.p == '"') {
            if (!garnet_fx_json_read_string(&j, val, sizeof(val))) return false;
            if (strcmp(key, "plugin_id") == 0) {
                snprintf(out->plugin_id, sizeof(out->plugin_id), "%s", val);
            } else if (strcmp(key, "library") == 0) {
                snprintf(out->library, sizeof(out->library), "%s", val);
            } else if (strcmp(key, "sha256") == 0) {
                if (strlen(val) == 64u) memcpy(out->sha256, val, 65u);
            }
        } else if (strcmp(key, "abi_version") == 0 && j.p < j.end && isdigit((unsigned char)*j.p)) {
            unsigned long v = 0ul;
            while (j.p < j.end && isdigit((unsigned char)*j.p)) {
                v = v * 10ul + (unsigned long)(*j.p - '0');
                ++j.p;
            }
            out->abi_version = (uint32_t)v;
            out->has_abi = true;
        } else {
            if (!garnet_fx_json_skip_value(&j)) return false;
        }
        garnet_fx_json_ws(&j);
        if (j.p >= j.end) return false;
        if (*j.p == '}') break;
        if (*j.p != ',') return false;
        ++j.p;
    }

    if (!out->has_abi || out->abi_version != GARNET_PLUGIN_ABI_V1) return false;
    if (!garnet_fx_plugin_id_valid(out->plugin_id)) return false;
    if (!out->library[0] || out->library[0] == '/' || strstr(out->library, "..") != NULL) return false;
    if (strlen(out->sha256) != 64u) return false;
    for (size_t i = 0u; i < 64u; ++i) {
        if (!isxdigit((unsigned char)out->sha256[i])) return false;
    }
    return true;
}

/* Walk a safe relative path from root_fd using O_NOFOLLOW at every segment. */
static int open_rel_regular_nofollow(int root_fd, const char *rel_path, bool *was_symlink_out) {
    *was_symlink_out = false;
    int cur_fd = dup(root_fd);
    if (cur_fd < 0) return -1;

    const char *p = rel_path;
    while (*p) {
        const char *slash = strchr(p, '/');
        char seg[256];
        size_t slen = slash ? (size_t)(slash - p) : strlen(p);
        if (slen == 0u || slen >= sizeof(seg) || (slen == 1u && p[0] == '.') ||
            (slen == 2u && p[0] == '.' && p[1] == '.')) {
            close(cur_fd);
            return -1;
        }
        memcpy(seg, p, slen);
        seg[slen] = '\0';

        const int flags = slash
            ? (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
            : (O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        int next_fd = openat(cur_fd, seg, flags);
        if (next_fd < 0) {
            if (errno == ELOOP || errno == ENOTDIR) *was_symlink_out = true;
            close(cur_fd);
            return -1;
        }
        close(cur_fd);
        cur_fd = next_fd;
        if (!slash) break;
        p = slash + 1;
    }
    return cur_fd;
}

static bool sha256_fd_regular(int fd, char out_hex[65]) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (uint64_t)st.st_size > (128ull * 1024ull * 1024ull)) {
        return false;
    }
    garnet_sha256_ctx_t ctx;
    sha256_init(&ctx);
    uint8_t buf[16384];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            sha256_update(&ctx, buf, (size_t)n);
        } else if (n == 0) {
            break;
        } else if (errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    sha256_final_hex(&ctx, out_hex);
    return true;
}

static void set_load_err(garnet_loaded_fg_plugin_t *out, const char *msg) {
    if (out && msg) snprintf(out->last_error, sizeof(out->last_error), "%s", msg);
}

garnet_plugin_load_status_t garnet_plugin_fg_load(
    const char *plugin_id,
    const garnet_plugin_load_opts_t *opts,
    garnet_loaded_fg_plugin_t *out_loaded
) {
    if (!out_loaded || !opts || !garnet_fx_plugin_id_valid(plugin_id))
        return GARNET_PLUGIN_LOAD_ERR_INVALID_ARG;
    memset(out_loaded, 0, sizeof(*out_loaded));

    if (!geteuid() || getuid() != geteuid() || getgid() != getegid()) {
        set_load_err(out_loaded, "refused in privileged or setuid process");
        return GARNET_PLUGIN_LOAD_ERR_PRIVILEGE;
    }
#ifdef __APPLE__
    if (issetugid()) {
        set_load_err(out_loaded, "refused in tainted process");
        return GARNET_PLUGIN_LOAD_ERR_PRIVILEGE;
    }
#endif

    char default_dir[1024];
    const char *plugins_dir = opts->plugins_dir;
    if (!plugins_dir || !plugins_dir[0]) {
        if (!garnet_fx_default_user_path("Plugins", default_dir, sizeof(default_dir))) {
            set_load_err(out_loaded, "cannot resolve user Plugins directory");
            return GARNET_PLUGIN_LOAD_ERR_INVALID_ARG;
        }
        plugins_dir = default_dir;
    }

    char bundle_name[GARNET_FX_PLUGIN_ID_MAX + 16u];
    char bundle_path[1024];
    snprintf(bundle_name, sizeof(bundle_name), "%s.garnetfx", plugin_id);
    int bn = snprintf(bundle_path, sizeof(bundle_path), "%s/%s", plugins_dir, bundle_name);
    if (bn <= 0 || (size_t)bn >= sizeof(bundle_path)) {
        set_load_err(out_loaded, "plugin bundle path too long");
        return GARNET_PLUGIN_LOAD_ERR_INVALID_ARG;
    }

    const bool can_read_bundle = opts->sb_can_read
        ? opts->sb_can_read(opts->hook_ctx, bundle_path)
        : rdna4_sb_can_read(bundle_path);
    if (!can_read_bundle) {
        set_load_err(out_loaded, "sandbox denied plugin read");
        return GARNET_PLUGIN_LOAD_ERR_SANDBOX;
    }

    int plugins_fd = open(plugins_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (plugins_fd < 0) {
        set_load_err(out_loaded, (errno == ELOOP || errno == ENOTDIR) ? "plugins dir is symlink" : "plugins dir missing");
        return (errno == ELOOP || errno == ENOTDIR) ? GARNET_PLUGIN_LOAD_ERR_SYMLINK : GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    int bundle_fd = openat(plugins_fd, bundle_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(plugins_fd);
    if (bundle_fd < 0) {
        const bool is_link = (errno == ELOOP || errno == ENOTDIR);
        set_load_err(out_loaded, is_link ? "plugin bundle is symlink" : "plugin bundle missing");
        return is_link ? GARNET_PLUGIN_LOAD_ERR_SYMLINK : GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    /* Reject quarantined bundles before opening or executing anything inside. */
    const bool bundle_quarantined = opts->has_quarantine
        ? opts->has_quarantine(opts->hook_ctx, bundle_path)
        : default_has_quarantine_xattr(bundle_path);
    if (bundle_quarantined) {
        close(bundle_fd);
        set_load_err(out_loaded, "plugin bundle carries com.apple.quarantine");
        return GARNET_PLUGIN_LOAD_ERR_QUARANTINE;
    }

    /* Read Contents/manifest.json via O_NOFOLLOW. */
    bool was_symlink = false;
    int manifest_fd = open_rel_regular_nofollow(bundle_fd, "Contents/manifest.json", &was_symlink);
    if (manifest_fd < 0) {
        close(bundle_fd);
        set_load_err(out_loaded, was_symlink ? "manifest path contains symlink" : "manifest.json missing");
        return was_symlink ? GARNET_PLUGIN_LOAD_ERR_SYMLINK : GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    struct stat mst;
    if (fstat(manifest_fd, &mst) != 0 || !S_ISREG(mst.st_mode) || mst.st_size <= 0 ||
        (uint64_t)mst.st_size > GARNET_FX_CONFIG_MAX_BYTES) {
        close(manifest_fd);
        close(bundle_fd);
        set_load_err(out_loaded, "manifest.json invalid size or type");
        return GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    size_t mlen = (size_t)mst.st_size;
    char *mbuf = (char *)malloc(mlen + 1u);
    if (!mbuf) {
        close(manifest_fd);
        close(bundle_fd);
        return GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }
    size_t mread = 0u;
    while (mread < mlen) {
        ssize_t r = read(manifest_fd, mbuf + mread, mlen - mread);
        if (r > 0) mread += (size_t)r;
        else if (r == 0) break;
        else if (errno != EINTR) { mread = 0u; break; }
    }
    close(manifest_fd);
    mbuf[mread] = '\0';

    garnet_manifest_parsed_t manifest;
    const bool manifest_ok = mread > 0u && parse_plugin_manifest_json(mbuf, mread, &manifest);
    free(mbuf);
    if (!manifest_ok || strcmp(manifest.plugin_id, plugin_id) != 0) {
        close(bundle_fd);
        set_load_err(out_loaded, "manifest.json invalid or plugin_id mismatch");
        return GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    char lib_full_path[1024];
    int ln = snprintf(lib_full_path, sizeof(lib_full_path), "%s/%s", bundle_path, manifest.library);
    if (ln <= 0 || (size_t)ln >= sizeof(lib_full_path)) {
        close(bundle_fd);
        set_load_err(out_loaded, "library path too long");
        return GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    /* Check quarantine on the binary itself before verifying or dlopening. */
    const bool lib_quarantined = opts->has_quarantine
        ? opts->has_quarantine(opts->hook_ctx, lib_full_path)
        : default_has_quarantine_xattr(lib_full_path);
    if (lib_quarantined) {
        close(bundle_fd);
        set_load_err(out_loaded, "plugin binary carries com.apple.quarantine");
        return GARNET_PLUGIN_LOAD_ERR_QUARANTINE;
    }

    /* Open plugin binary via O_NOFOLLOW and verify SHA-256 ONCE at load time. */
    int lib_fd = open_rel_regular_nofollow(bundle_fd, manifest.library, &was_symlink);
    close(bundle_fd);
    if (lib_fd < 0) {
        set_load_err(out_loaded, was_symlink ? "plugin binary path contains symlink" : "plugin binary missing");
        return was_symlink ? GARNET_PLUGIN_LOAD_ERR_SYMLINK : GARNET_PLUGIN_LOAD_ERR_MANIFEST;
    }

    char computed_sha[65];
    const bool hashed = sha256_fd_regular(lib_fd, computed_sha);
    close(lib_fd);
    if (!hashed || !ct_hex_equal_64(computed_sha, manifest.sha256)) {
        set_load_err(out_loaded, "plugin binary SHA-256 mismatch");
        return GARNET_PLUGIN_LOAD_ERR_SHA256;
    }

    const bool can_map = opts->sb_can_map_exec
        ? opts->sb_can_map_exec(opts->hook_ctx, lib_full_path)
        : rdna4_sb_can_map_executable(lib_full_path);
    if (!can_map) {
        set_load_err(out_loaded, "sandbox denied file-map-executable");
        return GARNET_PLUGIN_LOAD_ERR_SANDBOX;
    }

    int dl_flags = RTLD_NOW | RTLD_LOCAL;
#ifdef RTLD_FIRST
    dl_flags |= RTLD_FIRST;
#endif
    void *handle = dlopen(lib_full_path, dl_flags);
    if (!handle) {
        const char *err = dlerror();
        set_load_err(out_loaded, err ? err : "dlopen failed");
        return GARNET_PLUGIN_LOAD_ERR_DLOPEN;
    }

    garnet_plugin_get_entry_v1_fn get_entry =
        (garnet_plugin_get_entry_v1_fn)dlsym(handle, "garnet_plugin_get_entry_v1");
    if (!get_entry) {
        dlclose(handle);
        set_load_err(out_loaded, "missing garnet_plugin_get_entry_v1 symbol");
        return GARNET_PLUGIN_LOAD_ERR_ABI;
    }

    const garnet_plugin_entry_v1_t *entry = get_entry();
    if (!entry || entry->struct_size < sizeof(garnet_plugin_entry_v1_t) ||
        entry->abi_version != GARNET_PLUGIN_ABI_V1 ||
        !entry->describe || !entry->query_interface) {
        dlclose(handle);
        set_load_err(out_loaded, "invalid garnet_plugin_entry_v1_t");
        return GARNET_PLUGIN_LOAD_ERR_ABI;
    }

    garnet_plugin_descriptor_v1_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.struct_size = (uint32_t)sizeof(desc);
    if (entry->describe(&desc) != GARNET_PLUGIN_OK ||
        desc.abi_version != GARNET_PLUGIN_ABI_V1 ||
        !desc.plugin_id || strcmp(desc.plugin_id, plugin_id) != 0) {
        dlclose(handle);
        set_load_err(out_loaded, "plugin describe() failed or plugin_id mismatch");
        return GARNET_PLUGIN_LOAD_ERR_ABI;
    }

    const garnet_framegen_v1_t *vtable = (const garnet_framegen_v1_t *)entry->query_interface(
        GARNET_FRAMEGEN_INTERFACE_ID, GARNET_FRAMEGEN_ABI_V1, GARNET_FRAMEGEN_ABI_V1);
    if (!vtable || vtable->struct_size < sizeof(garnet_framegen_v1_t) ||
        vtable->abi_version != GARNET_FRAMEGEN_ABI_V1 ||
        !vtable->create || !vtable->encode || !vtable->destroy) {
        dlclose(handle);
        set_load_err(out_loaded, "plugin does not expose valid garnet.framegen.v1");
        return GARNET_PLUGIN_LOAD_ERR_ABI;
    }

    /* Dynamic host feature gate (replaces hardcoded FP8 gate). */
    if ((vtable->required_host_features & ~opts->host_features) != 0ull) {
        dlclose(handle);
        set_load_err(out_loaded, "host missing required_host_features");
        return GARNET_PLUGIN_LOAD_ERR_HOST_FEATURES;
    }

    if ((vtable->capabilities & opts->required_capabilities) != opts->required_capabilities) {
        dlclose(handle);
        set_load_err(out_loaded, "plugin missing required capability bits");
        return GARNET_PLUGIN_LOAD_ERR_CAPABILITIES;
    }

    out_loaded->dl_handle = handle;
    out_loaded->entry = entry;
    out_loaded->vtable = vtable;
    out_loaded->descriptor = desc;
    snprintf(out_loaded->plugin_id, sizeof(out_loaded->plugin_id), "%s", plugin_id);
    snprintf(out_loaded->library_path, sizeof(out_loaded->library_path), "%s", lib_full_path);
    snprintf(out_loaded->resource_dir, sizeof(out_loaded->resource_dir), "%s/Contents/Resources", bundle_path);
    memcpy(out_loaded->sha256_hex, computed_sha, 65u);
    return GARNET_PLUGIN_LOAD_OK;
}

#if GARNET_PLUGIN_HOST_HAS_VULKAN
static void garnet_plugin_afmf_detach_borrowed(void *dl_handle);
static void garnet_plugin_metalfx_detach(const garnet_loaded_fg_plugin_t *loaded);
#endif

void garnet_plugin_fg_unload(garnet_loaded_fg_plugin_t *loaded) {
    if (!loaded) return;
#if GARNET_PLUGIN_HOST_HAS_VULKAN
    garnet_plugin_metalfx_detach(loaded);
    if (loaded->dl_handle) garnet_plugin_afmf_detach_borrowed(loaded->dl_handle);
#endif
    if (loaded->dl_handle) dlclose(loaded->dl_handle);
    memset(loaded, 0, sizeof(*loaded));
}

/* =========================================================================
 * Zero-hot-path-overhead adapters for GarnetMetal and VK_LAYER_GARNET_afmf
 * ========================================================================= */

#if GARNET_PLUGIN_HOST_HAS_VULKAN

struct garnet_afmf_plugin_slot {
    _Atomic uint32_t refs;
    bool owns_dl_handle;
    garnet_loaded_fg_plugin_t loaded;
};

static const garnet_loaded_fg_plugin_t *g_active_metalfx_plugin = NULL;
static pthread_mutex_t g_afmf_slot_mu = PTHREAD_MUTEX_INITIALIZER;
static garnet_afmf_plugin_slot_t *g_active_afmf_slot = NULL;

typedef struct {
    const garnet_framegen_v1_t *vtable;
    void *plugin_instance;
    float interp_t;
    uint32_t multiplier;
    bool owns_mutex;
    garnet_afmf_plugin_slot_t *afmf_slot;
    garnet_fg_submission_v1_t pending_sub;
} garnet_fg_adapter_inst_t;

static void garnet_plugin_afmf_slot_ref(garnet_afmf_plugin_slot_t *slot) {
    if (slot) atomic_fetch_add_explicit(&slot->refs, 1u, memory_order_relaxed);
}

static void garnet_plugin_afmf_slot_unref(garnet_afmf_plugin_slot_t *slot) {
    if (!slot) return;
    if (atomic_fetch_sub_explicit(&slot->refs, 1u, memory_order_acq_rel) == 1u) {
        if (slot->owns_dl_handle) {
            garnet_plugin_fg_unload(&slot->loaded);
        }
        free(slot);
    }
}

static void garnet_plugin_afmf_detach_borrowed(void *dl_handle) {
    garnet_afmf_plugin_slot_t *detach = NULL;
    pthread_mutex_lock(&g_afmf_slot_mu);
    if (g_active_afmf_slot && !g_active_afmf_slot->owns_dl_handle &&
        g_active_afmf_slot->loaded.dl_handle == dl_handle) {
        detach = g_active_afmf_slot;
        g_active_afmf_slot = NULL;
    }
    pthread_mutex_unlock(&g_afmf_slot_mu);
    garnet_plugin_afmf_slot_unref(detach);
}

static inline garnet_fg_image_v1_t fg_img_from_fx(const garnet_fx_image_t *src) {
    garnet_fg_image_v1_t dst;
    dst.native_image = (uint64_t)(uintptr_t)src->image;
    dst.native_view  = (uint64_t)(uintptr_t)src->view;
    dst.vk_format    = (uint32_t)src->format;
    dst.vk_layout    = (uint32_t)src->layout;
    dst.width        = src->extent.width;
    dst.height       = src->extent.height;
    return dst;
}

static void fill_vk_borrow_from_fx_host(
    const garnet_fx_vk_host_t *fx_host,
    garnet_vk_device_borrow_v1_t *vk_out
) {
    memset(vk_out, 0, sizeof(*vk_out));
    vk_out->struct_size            = (uint32_t)sizeof(*vk_out);
    vk_out->vk_api_version         = fx_host->vk_api_version ? fx_host->vk_api_version : VK_API_VERSION_1_4;
    vk_out->instance               = (void *)fx_host->instance;
    vk_out->physical_device        = (void *)fx_host->physical_device;
    vk_out->device                 = (void *)fx_host->device;
    vk_out->queue                  = (void *)fx_host->queue;
    vk_out->queue_family           = fx_host->queue_family;
    vk_out->queue_index            = fx_host->queue_index;
    vk_out->get_instance_proc_addr = (void *)fx_host->get_instance_proc_addr;
    vk_out->get_device_proc_addr   = (void *)fx_host->get_device_proc_addr;
    vk_out->host_features          = fx_host->host_features;
    vk_out->subgroup_size          = fx_host->subgroup_size;
    vk_out->min_subgroup_size      = fx_host->min_subgroup_size;
    vk_out->max_subgroup_size      = fx_host->max_subgroup_size;
    vk_out->max_push_descriptors   = fx_host->max_push_descriptors;
    vk_out->matrix_count           = fx_host->matrix_count;
    vk_out->matrix_rows            = (const void *)fx_host->matrix_rows;
}

static void garnet_plugin_metalfx_detach(const garnet_loaded_fg_plugin_t *loaded) {
    pthread_mutex_lock(&g_afmf_slot_mu);
    if (g_active_metalfx_plugin == loaded) {
        g_active_metalfx_plugin = NULL;
    }
    pthread_mutex_unlock(&g_afmf_slot_mu);
}

static void *metalfx_adapter_create(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    if (!host || !desc) return NULL;
    const garnet_framegen_v1_t *vtable = NULL;
    char resource_dir[sizeof(((garnet_loaded_fg_plugin_t *)0)->resource_dir)];
    char plugin_id[sizeof(((garnet_loaded_fg_plugin_t *)0)->plugin_id)];
    resource_dir[0] = '\0';
    plugin_id[0] = '\0';
    pthread_mutex_lock(&g_afmf_slot_mu);
    const garnet_loaded_fg_plugin_t *loaded = g_active_metalfx_plugin;
    if (loaded && loaded->vtable) {
        vtable = loaded->vtable;
        snprintf(resource_dir, sizeof(resource_dir), "%s", loaded->resource_dir);
        snprintf(plugin_id, sizeof(plugin_id), "%s", loaded->plugin_id);
    }
    pthread_mutex_unlock(&g_afmf_slot_mu);
    if (!vtable) return NULL;
    if (!garnet_fg_owner_acquire(GARNET_FG_OWNER_METALFX)) return NULL;

    garnet_vk_device_borrow_v1_t vk_borrow;
    fill_vk_borrow_from_fx_host(host, &vk_borrow);
    garnet_fg_host_v1_t fg_host = {
        .struct_size = (uint32_t)sizeof(fg_host),
        .backend_kind = GARNET_GPU_BACKEND_VULKAN_1_4,
        .vk = &vk_borrow,
        .bundle_resource_dir = resource_dir,
        .log_message = (garnet_fg_log_fn)host->log_message,
        .log_context = host->log_context,
    };

    garnet_fg_create_desc_v1_t fg_desc;
    memset(&fg_desc, 0, sizeof(fg_desc));
    fg_desc.struct_size = (uint32_t)sizeof(fg_desc);
    if (desc->hdr) fg_desc.flags |= GARNET_FG_CREATE_HDR;
    if (desc->reversed_depth) fg_desc.flags |= GARNET_FG_CREATE_REVERSED_DEPTH;
    if (desc->effect_flags & GARNET_FX_EFFECT_DEPTH_INFINITE) fg_desc.flags |= GARNET_FG_CREATE_DEPTH_INFINITE;
    if (desc->effect_flags & GARNET_FX_EFFECT_DISPLAY_RES_MOTION_VECTORS) fg_desc.flags |= GARNET_FG_CREATE_DISPLAY_RES_MV;
    if (desc->effect_flags & GARNET_FX_EFFECT_METAL4_TIMELINE) fg_desc.flags |= GARNET_FG_CREATE_METAL4_TIMELINE;
    if (desc->paired_upscaler_effect) {
        fg_desc.flags |= GARNET_FG_CREATE_PAIRED_UPSCALER;
        fg_desc.paired_upscaler_handle = desc->paired_upscaler_effect;
        fg_desc.paired_upscaler_plugin_id = plugin_id;
    }
    fg_desc.input_width          = desc->input_extent.width;
    fg_desc.input_height         = desc->input_extent.height;
    fg_desc.output_width         = desc->output_extent.width;
    fg_desc.output_height        = desc->output_extent.height;
    fg_desc.color_vk_format      = (uint32_t)desc->color_format;
    fg_desc.depth_vk_format      = (uint32_t)desc->depth_format;
    fg_desc.motion_vk_format     = (uint32_t)desc->motion_format;
    fg_desc.output_vk_format     = (uint32_t)desc->output_format;
    fg_desc.reactive_vk_format   = (uint32_t)desc->reactive_mask_format;
    fg_desc.ui_vk_format         = (uint32_t)desc->ui_format;
    fg_desc.color_transfer       = desc->color_transfer;
    fg_desc.max_generated_frames = 1u;

    void *plug_inst = vtable->create(&fg_host, &fg_desc);
    if (!plug_inst) {
        garnet_fg_owner_release(GARNET_FG_OWNER_METALFX);
        return NULL;
    }

    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)calloc(1u, sizeof(*inst));
    if (!inst) {
        vtable->destroy(plug_inst);
        garnet_fg_owner_release(GARNET_FG_OWNER_METALFX);
        return NULL;
    }
    inst->vtable = vtable;
    inst->plugin_instance = plug_inst;
    inst->interp_t = 0.5f;
    inst->multiplier = 2u;
    inst->owns_mutex = true;
    return inst;
}

/* Hot path: pure stack POD translation + single indirect call, zero mallocs, zero locks. */
static VkResult metalfx_adapter_encode(
    void *effect, VkCommandBuffer command,
    const garnet_fx_frame_t *frame, garnet_fx_submission_t *submission
) {
    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)effect;
    garnet_fg_frame_v1_t fg;
    fg.struct_size = (uint32_t)sizeof(fg);
    fg.flags = 0u;
    if (frame->reset) fg.flags |= GARNET_FG_FRAME_RESET;
    if (frame->ui_already_composited) fg.flags |= GARNET_FG_FRAME_UI_COMPOSITED;
    if (frame->dispatch_flags & GARNET_FX_DISPATCH_NON_LINEAR_SRGB) fg.flags |= GARNET_FG_FRAME_NON_LINEAR_SRGB;
    if (frame->dispatch_flags & GARNET_FX_DISPATCH_NON_LINEAR_PQ) fg.flags |= GARNET_FG_FRAME_NON_LINEAR_PQ;
    if (frame->dispatch_flags & GARNET_FX_DISPATCH_DEBUG_VIEW) fg.flags |= GARNET_FG_FRAME_DEBUG_VIEW;

    fg.frame_id = frame->frame_id;
    fg.prev_color = fg_img_from_fx(&frame->previous_color);
    fg.curr_color = fg_img_from_fx(&frame->color);
    fg.depth      = fg_img_from_fx(&frame->depth);
    fg.motion     = fg_img_from_fx(&frame->motion);
    fg.reactive   = fg_img_from_fx(&frame->reactive_mask);
    fg.ui         = fg_img_from_fx(&frame->ui);
    fg.output     = fg_img_from_fx(&frame->output);
    fg.input_content_width  = frame->input_content_extent.width;
    fg.input_content_height = frame->input_content_extent.height;
    fg.interpolation_rect.x      = frame->interpolation_rect.offset.x;
    fg.interpolation_rect.y      = frame->interpolation_rect.offset.y;
    fg.interpolation_rect.width  = frame->interpolation_rect.extent.width;
    fg.interpolation_rect.height = frame->interpolation_rect.extent.height;
    fg.interp_t              = inst->interp_t;
    fg.generated_frame_index = 0u;
    fg.generated_frame_count = (inst->multiplier > 1u) ? (inst->multiplier - 1u) : 1u;
    fg.delta_time_seconds    = frame->delta_time_seconds;
    fg.jitter_x              = frame->jitter_x;
    fg.jitter_y              = frame->jitter_y;
    fg.motion_scale_x        = frame->motion_scale_x;
    fg.motion_scale_y        = frame->motion_scale_y;
    fg.pre_exposure          = frame->pre_exposure;
    fg.near_plane            = frame->near_plane;
    fg.far_plane             = frame->far_plane;
    fg.vertical_fov_radians  = frame->vertical_fov_radians;
    fg.aspect_ratio          = frame->aspect_ratio;
    fg.view_space_to_meters  = frame->view_space_to_meters;
    memcpy(fg.view_to_clip, frame->view_to_clip, sizeof(fg.view_to_clip));
    memcpy(fg.world_to_view, frame->world_to_view, sizeof(fg.world_to_view));

    garnet_fg_submission_v1_t sub = { NULL, NULL };
    const int32_t rc = inst->vtable->encode(inst->plugin_instance, (void *)command, &fg, &sub);
    if (submission) {
        submission->context = sub.context;
        submission->release = sub.release;
    } else if (sub.release) {
        sub.release(sub.context);
    }
    return (rc == GARNET_PLUGIN_OK) ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

static VkResult metalfx_adapter_configure(void *effect, uint64_t key, uint64_t u64, const void *ptr) {
    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)effect;
    if (!inst) return VK_ERROR_INITIALIZATION_FAILED;
    if (key == GARNET_FX_CFG_KEY_INTERP_T_F32) {
        float t = 0.5f;
        if (ptr) memcpy(&t, ptr, sizeof(t));
        else { uint32_t bits = (uint32_t)u64; memcpy(&t, &bits, sizeof(t)); }
        if (!(t > 0.0f && t < 1.0f)) return VK_ERROR_INITIALIZATION_FAILED;
        inst->interp_t = t;
    } else if (key == GARNET_FX_CFG_KEY_MULTIPLIER_U32) {
        if (u64 < 2u || u64 > 4u) return VK_ERROR_INITIALIZATION_FAILED;
        inst->multiplier = (uint32_t)u64;
    }
    if (inst->vtable->configure) {
        return inst->vtable->configure(inst->plugin_instance, key, u64, ptr) == GARNET_PLUGIN_OK
            ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    }
    return VK_SUCCESS;
}

static void metalfx_adapter_destroy(void *effect) {
    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)effect;
    if (!inst) return;
    if (inst->vtable && inst->plugin_instance)
        inst->vtable->destroy(inst->plugin_instance);
    if (inst->owns_mutex)
        garnet_fg_owner_release(GARNET_FG_OWNER_METALFX);
    free(inst);
}

bool garnet_plugin_fg_init_provider(
    const garnet_loaded_fg_plugin_t *loaded,
    garnet_fx_provider_t *out_provider
) {
    if (!loaded || !loaded->vtable || !out_provider) return false;
    if (!(loaded->vtable->capabilities & GARNET_FG_CAP_ENGINE_ASSISTED)) return false;
    pthread_mutex_lock(&g_afmf_slot_mu);
    g_active_metalfx_plugin = loaded;
    pthread_mutex_unlock(&g_afmf_slot_mu);
    memset(out_provider, 0, sizeof(*out_provider));
    out_provider->abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    out_provider->struct_size = (uint32_t)sizeof(*out_provider);
    out_provider->create_frame_interpolator = metalfx_adapter_create;
    out_provider->encode_frame_interpolator = metalfx_adapter_encode;
    out_provider->destroy = metalfx_adapter_destroy;
    out_provider->configure = metalfx_adapter_configure;
    out_provider->provider_name = loaded->descriptor.display_name ? loaded->descriptor.display_name : loaded->plugin_id;
    out_provider->provider_version_id = 0x80010000u; /* external plugin v1 */
    if (loaded->vtable->capabilities & GARNET_FG_CAP_MULTI_FRAME)
        out_provider->provider_capabilities |= GARNET_FX_PROV_CAP_MULTI_FRAME_GEN;
    if (loaded->vtable->capabilities & GARNET_FG_CAP_COLOR_ONLY)
        out_provider->provider_capabilities |= GARNET_FX_PROV_CAP_COLOR_ONLY_FG;
    out_provider->provider_capabilities |= GARNET_FX_PROV_CAP_METAL4_FX;
    return true;
}

static void *afmf_adapter_create(
    const garnet_fx_vk_host_t *host,
    uint32_t width, uint32_t height,
    VkFormat color_format, uint32_t multiplier
) {
    if (!host || width == 0u || height == 0u) return NULL;
    pthread_mutex_lock(&g_afmf_slot_mu);
    garnet_afmf_plugin_slot_t *slot = g_active_afmf_slot;
    if (slot) garnet_plugin_afmf_slot_ref(slot);
    pthread_mutex_unlock(&g_afmf_slot_mu);

    if (!slot || !slot->loaded.vtable) {
        garnet_plugin_afmf_slot_unref(slot);
        return NULL;
    }
    if (!garnet_fg_owner_acquire(GARNET_FG_OWNER_AFMF)) {
        garnet_plugin_afmf_slot_unref(slot);
        return NULL;
    }

    const garnet_loaded_fg_plugin_t *loaded = &slot->loaded;
    garnet_vk_device_borrow_v1_t vk_borrow;
    fill_vk_borrow_from_fx_host(host, &vk_borrow);
    garnet_fg_host_v1_t fg_host = {
        .struct_size = (uint32_t)sizeof(fg_host),
        .backend_kind = GARNET_GPU_BACKEND_VULKAN_1_4,
        .vk = &vk_borrow,
        .bundle_resource_dir = loaded->resource_dir,
        .log_message = (garnet_fg_log_fn)host->log_message,
        .log_context = host->log_context,
    };

    garnet_fg_create_desc_v1_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.struct_size          = (uint32_t)sizeof(desc);
    desc.flags                = GARNET_FG_CREATE_COLOR_ONLY;
    desc.input_width          = width;
    desc.input_height         = height;
    desc.output_width         = width;
    desc.output_height        = height;
    desc.color_vk_format      = (uint32_t)color_format;
    desc.output_vk_format     = (uint32_t)color_format;
    desc.max_generated_frames = (multiplier > 1u) ? (multiplier - 1u) : 1u;

    void *plug_inst = loaded->vtable->create(&fg_host, &desc);
    if (!plug_inst) {
        garnet_fg_owner_release(GARNET_FG_OWNER_AFMF);
        garnet_plugin_afmf_slot_unref(slot);
        return NULL;
    }

    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)calloc(1u, sizeof(*inst));
    if (!inst) {
        loaded->vtable->destroy(plug_inst);
        garnet_fg_owner_release(GARNET_FG_OWNER_AFMF);
        garnet_plugin_afmf_slot_unref(slot);
        return NULL;
    }
    inst->vtable = loaded->vtable;
    inst->plugin_instance = plug_inst;
    inst->interp_t = 0.5f;
    inst->multiplier = (multiplier >= 2u && multiplier <= 4u) ? multiplier : 2u;
    inst->owns_mutex = true;
    inst->afmf_slot = slot;
    return inst;
}

static VkResult afmf_adapter_dispatch(
    void *ctx,
    VkCommandBuffer command_buffer,
    const garnet_fx_image_t *prev_color,
    const garnet_fx_image_t *curr_color,
    const garnet_fx_image_t *out_color,
    uint32_t width, uint32_t height,
    float phase_t,
    float delta_time_seconds,
    garnet_afmf_ml_confidence_t *confidence_out
) {
    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)ctx;
    if (inst->pending_sub.release) {
        inst->pending_sub.release(inst->pending_sub.context);
        inst->pending_sub.release = NULL;
        inst->pending_sub.context = NULL;
    }

    garnet_fg_frame_v1_t fg;
    memset(&fg, 0, sizeof(fg));
    fg.struct_size           = (uint32_t)sizeof(fg);
    fg.prev_color            = fg_img_from_fx(prev_color);
    fg.curr_color            = fg_img_from_fx(curr_color);
    fg.output                = fg_img_from_fx(out_color);
    fg.input_content_width   = width;
    fg.input_content_height  = height;
    fg.interpolation_rect.width  = width;
    fg.interpolation_rect.height = height;
    fg.interp_t              = (phase_t > 0.0f && phase_t < 1.0f) ? phase_t : 0.5f;
    fg.generated_frame_count = (inst->multiplier > 1u) ? (inst->multiplier - 1u) : 1u;
    fg.delta_time_seconds    = delta_time_seconds;

    garnet_fg_submission_v1_t sub = { NULL, NULL };
    const int32_t rc = inst->vtable->encode(inst->plugin_instance, (void *)command_buffer, &fg, &sub);
    if (sub.release) {
        inst->pending_sub = sub;
    }
    if (confidence_out) {
        confidence_out->confidence = (rc == GARNET_PLUGIN_OK) ? 1.0f : 0.0f;
        confidence_out->mean_motion_px = 0.0f;
        confidence_out->scene_cut_score = 0.0f;
        confidence_out->scene_cut = 0u;
    }
    return (rc == GARNET_PLUGIN_OK) ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
}

static void afmf_adapter_destroy(void *ctx) {
    garnet_fg_adapter_inst_t *inst = (garnet_fg_adapter_inst_t *)ctx;
    if (!inst) return;
    if (inst->pending_sub.release) {
        inst->pending_sub.release(inst->pending_sub.context);
        inst->pending_sub.release = NULL;
    }
    if (inst->vtable && inst->plugin_instance)
        inst->vtable->destroy(inst->plugin_instance);
    if (inst->owns_mutex)
        garnet_fg_owner_release(GARNET_FG_OWNER_AFMF);
    garnet_plugin_afmf_slot_unref(inst->afmf_slot);
    free(inst);
}

bool garnet_plugin_fg_init_afmf_backend(
    const garnet_loaded_fg_plugin_t *loaded,
    garnet_afmf_ml_backend_t *out_backend
) {
    if (!loaded || !loaded->vtable || !out_backend) return false;
    if (!(loaded->vtable->capabilities & GARNET_FG_CAP_COLOR_ONLY)) return false;
    garnet_afmf_plugin_slot_t *slot = (garnet_afmf_plugin_slot_t *)calloc(1u, sizeof(*slot));
    if (!slot) return false;
    atomic_init(&slot->refs, 1u);
    slot->owns_dl_handle = false;
    slot->loaded = *loaded;

    pthread_mutex_lock(&g_afmf_slot_mu);
    garnet_afmf_plugin_slot_t *old = g_active_afmf_slot;
    g_active_afmf_slot = slot;
    pthread_mutex_unlock(&g_afmf_slot_mu);
    garnet_plugin_afmf_slot_unref(old);

    out_backend->create   = afmf_adapter_create;
    out_backend->destroy  = afmf_adapter_destroy;
    out_backend->dispatch = afmf_adapter_dispatch;
    return true;
}

garnet_plugin_load_status_t garnet_plugin_afmf_acquire_backend(
    const char *plugin_id,
    const garnet_plugin_load_opts_t *opts,
    garnet_afmf_ml_backend_t *out_backend,
    garnet_afmf_plugin_slot_t **out_slot
) {
    if (!plugin_id || !opts || !out_backend || !out_slot)
        return GARNET_PLUGIN_LOAD_ERR_INVALID_ARG;
    *out_slot = NULL;

    /* Fast path: reuse already-loaded active slot for the same plugin_id across swapchain resizes. */
    pthread_mutex_lock(&g_afmf_slot_mu);
    if (g_active_afmf_slot && g_active_afmf_slot->owns_dl_handle &&
        strcmp(g_active_afmf_slot->loaded.plugin_id, plugin_id) == 0 &&
        g_active_afmf_slot->loaded.vtable &&
        (g_active_afmf_slot->loaded.vtable->required_host_features & ~opts->host_features) == 0ull &&
        (g_active_afmf_slot->loaded.vtable->capabilities & opts->required_capabilities) == opts->required_capabilities) {
        garnet_afmf_plugin_slot_t *reuse = g_active_afmf_slot;
        garnet_plugin_afmf_slot_ref(reuse);
        pthread_mutex_unlock(&g_afmf_slot_mu);
        out_backend->create   = afmf_adapter_create;
        out_backend->destroy  = afmf_adapter_destroy;
        out_backend->dispatch = afmf_adapter_dispatch;
        *out_slot = reuse;
        return GARNET_PLUGIN_LOAD_OK;
    }
    pthread_mutex_unlock(&g_afmf_slot_mu);

    garnet_afmf_plugin_slot_t *slot = (garnet_afmf_plugin_slot_t *)calloc(1u, sizeof(*slot));
    if (!slot) return GARNET_PLUGIN_LOAD_ERR_INVALID_ARG;
    garnet_plugin_load_status_t st = garnet_plugin_fg_load(plugin_id, opts, &slot->loaded);
    if (st != GARNET_PLUGIN_LOAD_OK) {
        free(slot);
        return st;
    }
    /* One ref for g_active_afmf_slot, one ref returned to the caller (*out_slot). */
    atomic_init(&slot->refs, 2u);
    slot->owns_dl_handle = true;

    pthread_mutex_lock(&g_afmf_slot_mu);
    garnet_afmf_plugin_slot_t *old = g_active_afmf_slot;
    g_active_afmf_slot = slot;
    pthread_mutex_unlock(&g_afmf_slot_mu);
    garnet_plugin_afmf_slot_unref(old);

    out_backend->create   = afmf_adapter_create;
    out_backend->destroy  = afmf_adapter_destroy;
    out_backend->dispatch = afmf_adapter_dispatch;
    *out_slot = slot;
    return GARNET_PLUGIN_LOAD_OK;
}

void garnet_plugin_afmf_release_slot(garnet_afmf_plugin_slot_t *slot) {
    if (!slot) return;
    pthread_mutex_lock(&g_afmf_slot_mu);
    /* Drop global cache ref if this was the last external holder (refs == 2: global + caller). */
    bool detach_global = false;
    if (g_active_afmf_slot == slot &&
        atomic_load_explicit(&slot->refs, memory_order_acquire) == 2u) {
        g_active_afmf_slot = NULL;
        detach_global = true;
    }
    pthread_mutex_unlock(&g_afmf_slot_mu);
    if (detach_global) garnet_plugin_afmf_slot_unref(slot);
    garnet_plugin_afmf_slot_unref(slot);
}

#endif /* GARNET_PLUGIN_HOST_HAS_VULKAN */
