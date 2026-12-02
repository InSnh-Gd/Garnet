/*
 * garnet_xlate.h - Clean-room compatibility shim delegating to core/gm_shader_xlate.h.
 */
#ifndef GARNET_XLATE_H
#define GARNET_XLATE_H

#include "core/gm_shader_xlate.h"

#define RDNA4X_PATH_MAX      GM_XLATE_PATH_MAX
#define RDNA4X_MAX_AIR       GM_XLATE_MAX_AIR
#define RDNA4X_MAX_SPV       (64u * 1024u * 1024u)
#define RDNA4X_MAX_META      GM_XLATE_MAX_META
#define RDNA4X_MEMCACHE_CAP  GM_XLATE_MEMCACHE_CAP
#define RDNA4X_MEMCACHE_DIR  GM_XLATE_MEMCACHE_DIR
#define RDNA4X_CACHE_CAP     (2048ull * 1024ull * 1024ull)
#define RDNA4X_EXT_SPV       ".spv"
#define RDNA4X_EXT_META      ".meta.json"
#define RDNA4X_OK            0
#define RDNA4X_E_REFUSED     1
#define RDNA4X_E_IO          2
#define RDNA4X_E_CAP         3
#define RDNA4X_C_PRESENT     1

typedef gm_xlate_memcache_t rdna4x_memcache_t;

static inline void rdna4x_memcache_init(rdna4x_memcache_t *mc, size_t cap) {
    gm_xlate_memcache_init(mc, cap);
}
static inline void rdna4x_memcache_destroy(rdna4x_memcache_t *mc) {
    gm_xlate_memcache_destroy(mc);
}
static inline int rdna4x_memcache_get(rdna4x_memcache_t *mc, const char *sha,
                                      uint8_t **spv, size_t *spv_len,
                                      uint8_t **meta, size_t *meta_len,
                                      char *err, size_t err_cap) {
    return gm_xlate_memcache_get(mc, sha, spv, spv_len, meta, meta_len, err, err_cap);
}
static inline int rdna4x_applies(int is_ws, int admitted, int root_allow,
                                 int test_inproc, int killed, int env_dirty) {
    if (killed || env_dirty) return 0;
    if (is_ws) return 1;
    if (admitted) return 1;
    if (root_allow && test_inproc) return 1;
    return 0;
}
static inline int rdna4x_key_ok(const char *key) { return gm_xlate_key_valid(key) ? 1 : 0; }
static inline int rdna4x_sha_ok(const char *sha) { return gm_xlate_sha_valid(sha) ? 1 : 0; }
static inline int rdna4x_air_size_ok(size_t n) { return (n >= 4u && n <= RDNA4X_MAX_AIR) ? 1 : 0; }
static inline int rdna4x_spv_size_ok(size_t n) { return (n >= 20u && (n & 3u) == 0u && n <= RDNA4X_MAX_SPV) ? 1 : 0; }
static inline int rdna4x_meta_size_ok(size_t n) { return (n >= 2u && n <= RDNA4X_MAX_META) ? 1 : 0; }
static inline int rdna4x_is_mem_dir(const char *dir) {
    return (!dir || strcmp(dir, RDNA4X_MEMCACHE_DIR) == 0) ? 1 : 0;
}
static inline int rdna4x_write_atomic(const char *path, const void *data, size_t len) {
    return gm_xlate_write_atomic(path, data, len);
}
static inline int rdna4x_select_disk_cache(const char *user_dir, const char *tmp_dir,
                                           const char *key, char *out_dir, size_t cap) {
    return gm_xlate_select_disk_cache(user_dir, tmp_dir, "org.garnet.xlate", key, out_dir, cap);
}
static inline uint32_t rdna4x_trim_dir(const char *dir, size_t max_bytes, uint64_t max_age_sec) {
    return gm_xlate_trim_dir(dir, max_bytes, max_age_sec);
}
static inline void rdna4x_hex(const uint8_t *in, size_t n, char *out) {
    gm_hex_encode(in, n, out);
}

#endif /* GARNET_XLATE_H */
