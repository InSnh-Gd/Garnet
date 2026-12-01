// garnet_xlate.h - Shared in-process shader translation policy, cache key, trim, and file helpers.
// Pure C11 + POSIX (Mach-O LC_UUID helpers guarded by __APPLE__). ABI v4 (garnet_xlate_v4.h) is the
// sole shader translator across Garnet, including WindowServer — zero GPUCompiler/libLLVM dependency.
#ifndef RDNA4_XLATE_H
#define RDNA4_XLATE_H

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/types.h>
#ifdef __APPLE__
#include <mach-o/loader.h>
#endif
#include "garnet_dynlib_vft.h"
#include "garnet_gate.h"
#include "garnet_xlate_fallback.h"

// ---- constants ----
#define RDNA4X_MAX_DEPS      64u
#define RDNA4X_MAX_DEP_AIR   (16u * 1024u * 1024u)
#define RDNA4X_MAX_AIR       (16u * 1024u * 1024u)
#define RDNA4X_MAX_SPV       (64u * 1024u * 1024u)
#define RDNA4X_MAX_META      (8u * 1024u * 1024u)
#define RDNA4X_CACHE_CAP     (2048ull * 1024ull * 1024ull)
#define RDNA4X_WORKER_STACK  ((size_t)64u * 1024u * 1024u)
#define RDNA4X_KILL_FILE     "/private/tmp/garnet-noinproc"
#define RDNA4X_ENV_PREFIX    "METAL2VULKAN_"
#define RDNA4X_LIB_NAME      "libgarnetxlate.dylib"
#define RDNA4X_PATH_MAX      1024

// ---- result codes (shared with native-translate-pool.h) ----
#define RDNA4X_OK            0
#define RDNA4X_E_CAP         1
#define RDNA4X_E_SKIP_CRASH  2
#define RDNA4X_E_SKIP_FAIL   3
#define RDNA4X_E_SKIP_LIVE   4
#define RDNA4X_E_READER      5
#define RDNA4X_E_REFUSED     6
#define RDNA4X_E_IO          7
#define RDNA4X_E_UNAVAILABLE 8
#define RDNA4X_E_TIMEOUT     9

// =================================================================================================
// 1. In-process ABI v4 translation gate
// =================================================================================================
// ABI v4 links only libSystem.B.dylib (zero GPUCompiler/libLLVM), so WindowServer translates
// in-process too unless disabled by the kill file or METAL2VULKAN_* env vars.
static inline int rdna4x_applies(int isWs, int admitted, int rootAllow, int testInproc, int killed, int envDirty) {
    if (killed) return 0;
    if (envDirty) return 0;
    if (isWs) return 1;
    if (rootAllow) return testInproc ? 1 : 0;
    return admitted ? 1 : 0;
}

static inline int rdna4x_env_dirty(char *const *envp) {
    if (!envp) return 0;
    for (; *envp; envp++) if (strncmp(*envp, RDNA4X_ENV_PREFIX, sizeof RDNA4X_ENV_PREFIX - 1) == 0) return 1;
    return 0;
}

static inline int rdna4x_killed_from_stat(int statRc, int err) { return rdna4g_kill_state(statRc, err) != RDNA4G_KILL_ABSENT; }
static inline int rdna4x_skip_side_dir(int isWs, int sandboxed) { return !isWs && sandboxed; }

// =================================================================================================
// 2. Hex and cache-key derivation helpers
// =================================================================================================
static inline void rdna4x_hex(char *out, const uint8_t *p, size_t n) {
    static const char d[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[2 * i] = d[p[i] >> 4]; out[2 * i + 1] = d[p[i] & 15]; }
    out[2 * n] = 0;
}

typedef struct { const char *sym; const char *sha; } rdna4x_lkpair;
static inline int rdna4x_link_cmp(const void *a, const void *b) {
    const rdna4x_lkpair *x = (const rdna4x_lkpair *)a, *y = (const rdna4x_lkpair *)b;
    const int c = strcmp(x->sym, y->sym);
    return c ? c : strcmp(x->sha, y->sha);
}

static inline int rdna4x_link_sha(char out[65], const char *entrySha, size_t n, const char *const *syms, const char *const *shas) {
    out[0] = 0;
    if (!rdna4x_sha_ok(entrySha) || n > 4096) return -1;
    rdna4x_lkpair *v = (rdna4x_lkpair *)calloc(n ? n : 1, sizeof *v);
    if (!v) return -1;
    for (size_t i = 0; i < n; i++) {
        if (!syms[i] || !syms[i][0] || !rdna4x_sha_ok(shas[i])) { free(v); return -1; }
        v[i].sym = syms[i]; v[i].sha = shas[i];
    }
    qsort(v, n, sizeof *v, rdna4x_link_cmp);
    rdna4dl_sha256_ctx c;
    rdna4dl_sha256_init(&c);
    rdna4dl_sha256_update(&c, "rdna4x-link-1\n", 12);
    rdna4dl_sha256_update(&c, entrySha, 64);
    rdna4dl_sha256_update(&c, "\n", 1);
    for (size_t i = 0; i < n; i++) {
        if (i && !rdna4x_link_cmp(&v[i], &v[i - 1])) continue;
        rdna4dl_sha256_update(&c, v[i].sym, strlen(v[i].sym));
        rdna4dl_sha256_update(&c, "\0", 1);
        rdna4dl_sha256_update(&c, v[i].sha, 64);
        rdna4dl_sha256_update(&c, "\n", 1);
    }
    uint8_t d[32];
    rdna4dl_sha256_final(&c, d);
    rdna4x_hex(out, d, 32);
    free(v);
    return 0;
}

static inline int rdna4x_msaa_sha(char out[65], const char *baseSha, uint32_t samples) {
    out[0] = 0;
    if (!rdna4x_sha_ok(baseSha) || samples == 0u || samples > 64u || (samples & (samples - 1u)) != 0u) return -1;
    char buf[32];
    const int n = snprintf(buf, sizeof buf, "%u\n", samples);
    if (n <= 0 || (size_t)n >= sizeof buf) return -1;
    rdna4dl_sha256_ctx c;
    rdna4dl_sha256_init(&c);
    rdna4dl_sha256_update(&c, "rdna4x-msaa-1\n", 14);
    rdna4dl_sha256_update(&c, baseSha, 64);
    rdna4dl_sha256_update(&c, "\n", 1);
    rdna4dl_sha256_update(&c, buf, (size_t)n);
    uint8_t d[32];
    rdna4dl_sha256_final(&c, d);
    rdna4x_hex(out, d, 32);
    return 0;
}

// =================================================================================================
// 3. Size caps
// =================================================================================================
static inline int rdna4x_air_size_ok(size_t n)  { return n >= 4 && n <= RDNA4X_MAX_AIR; }
static inline int rdna4x_spv_size_ok(size_t n)  { return n >= 20 && (n & 3u) == 0 && n <= RDNA4X_MAX_SPV; }
static inline int rdna4x_meta_size_ok(size_t n) { return n >= 2 && n <= RDNA4X_MAX_META; }

// =================================================================================================
// 4. Least-recently-used cache directory trim (covers single-stage and ABI v4 render-pair entries)
// =================================================================================================
typedef struct { char sha[65]; int64_t mtime; uint64_t bytes; } rdna4x_ent;
typedef struct { int64_t mtime; size_t idx; } rdna4x_ord;
static inline int rdna4x_ord_cmp(const void *a, const void *b) {
    const rdna4x_ord *x = (const rdna4x_ord *)a, *y = (const rdna4x_ord *)b;
    if (x->mtime != y->mtime) return x->mtime < y->mtime ? -1 : 1;
    return x->idx < y->idx ? -1 : (x->idx > y->idx ? 1 : 0);
}

static inline size_t rdna4x_trim_select(const rdna4x_ent *e, size_t n, uint64_t capBytes, unsigned char *del) {
    uint64_t total = 0;
    for (size_t i = 0; i < n; i++) { del[i] = 0; total += e[i].bytes; }
    if (total <= capBytes) return 0;
    const uint64_t target = capBytes / 10u * 8u;
    rdna4x_ord *o = (rdna4x_ord *)malloc((n ? n : 1) * sizeof *o);
    if (!o) return 0;
    for (size_t i = 0; i < n; i++) { o[i].mtime = e[i].mtime; o[i].idx = i; }
    qsort(o, n, sizeof *o, rdna4x_ord_cmp);
    size_t k = 0;
    for (size_t j = 0; j < n && total > target; j++) { del[o[j].idx] = 1; total -= e[o[j].idx].bytes; k++; }
    free(o);
    return k;
}

static int rdna4x_ent_sha_cmp(const void *a, const void *b) {
    return strcmp(((const rdna4x_ent *)a)->sha, ((const rdna4x_ent *)b)->sha);
}

static inline size_t rdna4x_trim_dir(const char *dir, uint64_t capBytes) {
    static pthread_mutex_t trimMu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&trimMu);
    DIR *d = opendir(dir);
    if (!d) { pthread_mutex_unlock(&trimMu); return 0; }
    size_t cap = 256, rawN = 0; rdna4x_ent *e = (rdna4x_ent *)malloc(cap * sizeof *e);
    if (!e) { closedir(d); pthread_mutex_unlock(&trimMu); return 0; }
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *nm = de->d_name; const size_t l = strlen(nm);
        if (l < 65 || nm[64] != '.') continue;
        const char *ext = nm + 64;
        const int isSpv = (!strcmp(ext, RDNA4X_EXT_SPV) || !strcmp(ext, ".v.spv") || !strcmp(ext, ".f.spv"));
        if (!isSpv && strcmp(ext, RDNA4X_EXT_META) && strcmp(ext, RDNA4X_EXT_FAIL)) continue;
        char sha[65]; memcpy(sha, nm, 64); sha[64] = 0;
        if (!rdna4x_sha_ok(sha)) continue;
        char p[RDNA4X_PATH_MAX]; struct stat st;
        if (snprintf(p, sizeof p, "%s/%s", dir, nm) >= (int)sizeof p || lstat(p, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (rawN == cap) { rdna4x_ent *g = (rdna4x_ent *)realloc(e, cap * 2 * sizeof *e); if (!g) break; e = g; cap *= 2; }
        memcpy(e[rawN].sha, sha, 65);
#ifdef __APPLE__
        const int64_t modified = (int64_t)st.st_mtimespec.tv_sec;
        const int64_t accessed = (int64_t)st.st_atimespec.tv_sec;
#else
        const int64_t modified = (int64_t)st.st_mtim.tv_sec;
        const int64_t accessed = (int64_t)st.st_atim.tv_sec;
#endif
        e[rawN].mtime = (isSpv && accessed > modified) ? accessed : modified;
        e[rawN].bytes = (uint64_t)st.st_size;
        rawN++;
    }
    closedir(d);
    /* Sort by SHA and coalesce in O(n log n) instead of O(n^2) linear probing. */
    size_t n = 0;
    if (rawN > 0) {
        qsort(e, rawN, sizeof *e, rdna4x_ent_sha_cmp);
        n = 1;
        for (size_t i = 1; i < rawN; i++) {
            if (strcmp(e[i].sha, e[n - 1].sha) == 0) {
                if (e[i].mtime > e[n - 1].mtime) e[n - 1].mtime = e[i].mtime;
                e[n - 1].bytes += e[i].bytes;
            } else {
                e[n++] = e[i];
            }
        }
    }
    unsigned char *del = (unsigned char *)calloc(n ? n : 1, 1);
    size_t removed = 0;
    if (del && rdna4x_trim_select(e, n, capBytes, del)) {
        /* Unlink SPIR-V payloads BEFORE metadata so concurrent readers never see a live .spv without .meta.json. */
        static const char *const exts[] = { RDNA4X_EXT_SPV, ".v.spv", ".f.spv", RDNA4X_EXT_META, RDNA4X_EXT_FAIL };
        for (size_t i = 0; i < n; i++) if (del[i]) {
            for (size_t x = 0; x < 5; x++) {
                char p[RDNA4X_PATH_MAX]; struct stat st;
                if (rdna4x_file_path(p, sizeof p, dir, e[i].sha, exts[x]) && lstat(p, &st) == 0 && S_ISREG(st.st_mode))
                    (void)unlink(p);
            }
            removed++;
        }
    }
    free(del); free(e);
    pthread_mutex_unlock(&trimMu);
    return removed;
}

static inline void rdna4x_touch(const char *path) { (void)utimes(path, NULL); }

// =================================================================================================
// 5. Mach-O UUID & POSIX worker/file helpers
// =================================================================================================
#ifdef __APPLE__
static inline int rdna4x_macho_uuid(const void *mh, size_t avail, uint8_t out[16]) {
    if (!mh || avail < sizeof(struct mach_header_64)) return 0;
    const struct mach_header_64 *h = (const struct mach_header_64 *)mh;
    if (h->magic != MH_MAGIC_64) return 0;
    const uint8_t *p = (const uint8_t *)mh + sizeof *h;
    size_t left = avail - sizeof *h; if (left > h->sizeofcmds) left = h->sizeofcmds;
    for (uint32_t i = 0; i < h->ncmds; i++) {
        if (left < sizeof(struct load_command)) return 0;
        const struct load_command *lc = (const struct load_command *)p;
        if (lc->cmdsize < sizeof *lc || lc->cmdsize > left) return 0;
        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
            memcpy(out, ((const struct uuid_command *)lc)->uuid, 16);
            return 1;
        }
        p += lc->cmdsize; left -= lc->cmdsize;
    }
    return 0;
}

static inline int rdna4x_file_uuid(const char *path, uint8_t out[16]) {
    const int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    uint8_t *b = (uint8_t *)malloc(65536);
    if (!b) { close(fd); return 0; }
    const ssize_t n = pread(fd, b, 65536, 0);
    close(fd);
    const int ok = n > 0 && rdna4x_macho_uuid(b, (size_t)n, out);
    free(b);
    return ok;
}
#endif

static inline int rdna4x_spawn(pthread_t *t, void *(*fn)(void *), void *arg, size_t stackBytes) {
    pthread_attr_t a;
    if (pthread_attr_init(&a) != 0) return -1;
    int rc = pthread_attr_setstacksize(&a, stackBytes);
    if (rc == 0) { (void)pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED); rc = pthread_create(t, &a, fn, arg); }
    pthread_attr_destroy(&a);
    return rc;
}

static inline int rdna4x_write_atomic(const char *path, const void *data, size_t n) {
    static _Atomic uint64_t seq;
    char tmp[RDNA4X_PATH_MAX + 64];
    const unsigned long long nseq = (unsigned long long)atomic_fetch_add_explicit(&seq, 1ull, memory_order_relaxed);
    if (snprintf(tmp, sizeof tmp, "%s.tmp%d.%llu", path, (int)getpid(), nseq) >= (int)sizeof tmp) return -1;
    const int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -1;
    const char *p = (const char *)data; size_t left = n; int ok = 1;
    while (left) { const ssize_t w = write(fd, p, left); if (w <= 0) { ok = 0; break; } p += w; left -= (size_t)w; }
    if (ok && fchmod(fd, 0644) != 0 && errno != EPERM && errno != EACCES) ok = 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) { (void)unlink(tmp); return -1; }
    return 0;
}

__attribute__((format(printf, 3, 0))) static inline void rdna4x_set_err(char *err, size_t n, const char *fmt, const char *a) {
    if (err && n) snprintf(err, n, fmt, a ? a : "");
}

#endif /* RDNA4_XLATE_H */
