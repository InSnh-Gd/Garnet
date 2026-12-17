/*
 * garnet_spvcache.m - Production ObjC ABI shell over core/gm_shader_cache
 * Tier-1 persistent disk cache (with 24h throttled APFS mtime touch on hit),
 * Tier-2 in-memory cache, VkShaderModule creation, and WindowServer hot-swap watcher.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include "core/gm_shader_cache.h"
#import <os/lock.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t g_spvInitMu = PTHREAD_MUTEX_INITIALIZER;

#define GM_META_DICT_CACHE_CAP 256u
typedef struct {
    char      sha[65];
    CFTypeRef dict;
    uint64_t  lru;
} gm_meta_dict_slot_t;
static os_unfair_lock     g_metaDictMu = OS_UNFAIR_LOCK_INIT;
static gm_meta_dict_slot_t g_metaDictCache[GM_META_DICT_CACHE_CAP];
static uint64_t           g_metaDictSeq;

GARNET_INTERNAL NSDictionary *rdna4_meta_dict_for_sha(NSString *sha, NSData *metaJson) {
    if (!metaJson.length) return nil;
    const char *shaStr = (sha.length == 64u) ? sha.UTF8String : NULL;
    if (shaStr && gm_xlate_sha_valid(shaStr)) {
        NSDictionary *hit = nil;
        os_unfair_lock_lock(&g_metaDictMu);
        for (uint32_t i = 0u; i < GM_META_DICT_CACHE_CAP; ++i) {
            gm_meta_dict_slot_t *s = &g_metaDictCache[i];
            if (s->dict && memcmp(s->sha, shaStr, 64u) == 0) {
                s->lru = ++g_metaDictSeq;
                hit = (__bridge NSDictionary *)s->dict;
                break;
            }
        }
        os_unfair_lock_unlock(&g_metaDictMu);
        if (hit) return hit;
    }

    id parsed = [NSJSONSerialization JSONObjectWithData:metaJson options:0 error:NULL];
    if (![parsed isKindOfClass:NSDictionary.class]) return nil;
    NSDictionary *dict = (NSDictionary *)parsed;

    if (shaStr && gm_xlate_sha_valid(shaStr)) {
        CFTypeRef retained = CFBridgingRetain(dict);
        CFTypeRef evicted = NULL;
        os_unfair_lock_lock(&g_metaDictMu);
        uint32_t victim = 0u;
        uint64_t bestLru = UINT64_MAX;
        for (uint32_t i = 0u; i < GM_META_DICT_CACHE_CAP; ++i) {
            gm_meta_dict_slot_t *s = &g_metaDictCache[i];
            if (!s->dict) { victim = i; break; }
            if (memcmp(s->sha, shaStr, 64u) == 0) { victim = i; break; }
            if (s->lru < bestLru) { bestLru = s->lru; victim = i; }
        }
        gm_meta_dict_slot_t *slot = &g_metaDictCache[victim];
        evicted = slot->dict;
        memcpy(slot->sha, shaStr, 64u);
        slot->sha[64] = '\0';
        slot->dict = retained;
        slot->lru = ++g_metaDictSeq;
        os_unfair_lock_unlock(&g_metaDictMu);
        if (evicted) (void)CFBridgingRelease(evicted);
    }
    return dict;
}

static gm_xlate_memcache_t *gm_spvcache_memcache(void) {
    gm_xlate_memcache_t *mc = &RDNA4R.xlateCtx.memcache;
    if (!mc->cap_bytes) {
        pthread_mutex_lock(&g_spvInitMu);
        if (!mc->cap_bytes) gm_xlate_memcache_init(mc, GM_XLATE_MEMCACHE_CAP);
        pthread_mutex_unlock(&g_spvInitMu);
    }
    return mc;
}

static NSData *gm_read_nosym_file(const char *path) {
    if (!path || path[0] != '/') return nil;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return nil;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
        (size_t)st.st_size > RDNA4X_MAX_SPV) {
        close(fd);
        return nil;
    }
    NSMutableData *buf = [NSMutableData dataWithLength:(NSUInteger)st.st_size];
    ssize_t got = read(fd, buf.mutableBytes, (size_t)st.st_size);
    close(fd);
    if (got != st.st_size) return nil;
    return buf;
}

static BOOL gm_spv_magic_ok(NSData *data) {
    if (!data || data.length < 20u || (data.length & 3u) != 0u) return NO;
    uint32_t magic = 0u;
    memcpy(&magic, data.bytes, sizeof(magic));
    return magic == GM_SPV_MAGIC;
}

static NSData *gm_spv_lookup_in_dir(const char *dir, const char *shaStr,
                                    BOOL allowTouch, gm_xlate_memcache_t *mc,
                                    NSData **metaBytesOut) {
    if (!dir || dir[0] != '/' || !gm_xlate_sha_valid(shaStr)) return nil;
    char spvPath[GM_XLATE_PATH_MAX], metaPath[GM_XLATE_PATH_MAX];
    if (snprintf(spvPath, sizeof(spvPath), "%s/%s.spv", dir, shaStr) >= (int)sizeof(spvPath) ||
        snprintf(metaPath, sizeof(metaPath), "%s/%s.meta.json", dir, shaStr) >= (int)sizeof(metaPath)) {
        return nil;
    }
    NSData *diskSpv = gm_read_nosym_file(spvPath);
    if (!gm_spv_magic_ok(diskSpv)) return nil;
    NSData *diskMeta = gm_read_nosym_file(metaPath);
    if (allowTouch && RDNA4R.cachePlan.disk_writes_allowed) {
        (void)gm_cache_touch_render_pair(dir, shaStr, (uint64_t)time(NULL));
    }
    gm_xlate_memcache_put(mc, shaStr,
                          (const uint8_t *)diskSpv.bytes, diskSpv.length,
                          diskMeta ? (const uint8_t *)diskMeta.bytes : NULL,
                          diskMeta ? diskMeta.length : 0u);
    if (metaBytesOut) *metaBytesOut = diskMeta;
    return diskSpv;
}

static NSData *gm_spv_lookup_by_sha(NSString *sha, NSData **metaBytesOut) {
    if (metaBytesOut) *metaBytesOut = nil;
    if (!sha.length) return nil;
    const char *shaStr = sha.UTF8String;
    gm_xlate_memcache_t *mc = gm_spvcache_memcache();

    /* Tier-2 in-memory lookup first (shared with garnet_shaders.m xlateCtx.memcache). */
    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0u, metaLen = 0u;
    if (gm_xlate_memcache_get(mc, shaStr,
                              &spv, &spvLen, &meta, &metaLen, NULL, 0u) == 1) {
        NSData *s = [NSData dataWithBytesNoCopy:spv length:spvLen freeWhenDone:YES];
        if (metaBytesOut && meta && metaLen) {
            *metaBytesOut = [NSData dataWithBytesNoCopy:meta length:metaLen freeWhenDone:YES];
        } else {
            free(meta);
        }
        return s;
    }

    /* Tier-1 reboot-persistent disk lookup across active user dir and bundle seed dirs. */
    if (RDNA4R.cachePlan.xlate_dir[0] == '/') {
        NSData *hit = gm_spv_lookup_in_dir(RDNA4R.cachePlan.xlate_dir, shaStr, YES, mc, metaBytesOut);
        if (hit) return hit;
    }
    for (NSString *dir in rdna4_spv_dirs()) {
        if (!dir.length) continue;
        if (RDNA4R.cachePlan.xlate_dir[0] == '/' &&
            strcmp(dir.UTF8String, RDNA4R.cachePlan.xlate_dir) == 0) {
            continue;
        }
        NSData *hit = gm_spv_lookup_in_dir(dir.UTF8String, shaStr, NO, mc, metaBytesOut);
        if (hit) return hit;
    }
    return nil;
}

GARNET_INTERNAL NSData *rdna4_spv_lookup_raw(id fn, const char *role, uint32_t flags,
                                             NSError **err, NSString **fnameOut,
                                             NSData **metaDataOut, NSDictionary **metaOut) {
    (void)role; (void)flags;
    if (err) *err = nil;
    if (fnameOut) *fnameOut = nil;
    if (metaDataOut) *metaDataOut = nil;
    if (metaOut) *metaOut = nil;
    if (!fn) {
        if (err) *err = rdna4_err(41, @"missing MTLFunction for SPIR-V lookup");
        return nil;
    }
    NSString *sha = nil;
    if ([fn isKindOfClass:NSString.class]) {
        sha = (NSString *)fn;
    } else {
        RDNA4LinkCtx *lk = rdna4_lk_for(fn);
        if (lk && lk->linkageError) {
            if (err) *err = lk->linkageError;
            return nil;
        }
        sha = (lk && lk->lsha.length) ? lk->lsha : rdna4_fn_sha(fn);
        if (fnameOut && [fn respondsToSelector:@selector(name)]) {
            *fnameOut = [(id<MTLFunction>)fn name];
        }
    }
    NSData *mb = nil;
    NSData *spv = gm_spv_lookup_by_sha(sha, (metaDataOut || metaOut) ? &mb : NULL);
    if (!spv) {
        if (err) *err = rdna4_err(41, @"SPIR-V cache miss");
        return nil;
    }
    if (metaDataOut) *metaDataOut = mb;
    if (mb.length && metaOut) {
        *metaOut = rdna4_meta_dict_for_sha(sha, mb);
    }
    return spv;
}

GARNET_INTERNAL NSData *rdna4_spv_lookup(id fn, const char *role, NSError **err,
                                         NSString **fnameOut, NSDictionary **metaOut) {
    return rdna4_spv_lookup_raw(fn, role, 0u, err, fnameOut, NULL, metaOut);
}

GARNET_INTERNAL NSData *rdna4_storage_alpha_shader(NSData *shader, NSError **err) {
    size_t count = shader.length / sizeof(uint32_t);
    uint32_t *patched = NULL;
    if ((shader.length & 3u) || !gm_spv_storage_alpha(shader.bytes, &count, &patched)) {
        if (err) *err = rdna4_err(81, @"invalid storage image shader");
        return nil;
    }
    return patched ? [NSData dataWithBytesNoCopy:patched length:count * sizeof(*patched) freeWhenDone:YES] : shader;
}

GARNET_INTERNAL NSData *rdna4_spv_set(NSData *spv, uint32_t setIdx) {
    if (!spv || spv.length < 20u || (spv.length & 3u) != 0u || setIdx == 0u) return spv;
    NSMutableData *mut = [spv mutableCopy];
    uint32_t *w = (uint32_t *)mut.mutableBytes;
    size_t nw = mut.length / 4u;
    if (w[0] != 0x07230203u) return spv;
    for (size_t i = 5u; i < nw; ) {
        uint32_t op = w[i] & 0xFFFFu;
        uint32_t wc = w[i] >> 16;
        if (wc == 0u || i + wc > nw) break;
        /* OpDecorate (71), Decoration DescriptorSet (34) */
        if (op == 71u && wc >= 4u && w[i + 2u] == 34u && w[i + 3u] == 0u) {
            w[i + 3u] = setIdx;
        }
        i += wc;
    }
    return mut;
}

GARNET_INTERNAL VkShaderModule rdna4_spv_module(const void *spvBytes, size_t spvLen,
                                                const char *label, NSError **err) {
    (void)label;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_shader_module ||
        !spvBytes || spvLen < 20u || (spvLen & 3u) != 0u) {
        if (err) *err = rdna4_err(81, @"invalid SPIR-V module buffer");
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spvLen,
        .pCode = (const uint32_t *)spvBytes,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = RDNA4R.coreDev.vk.create_shader_module(RDNA4R.dev, &ci, NULL, &mod);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(82, [NSString stringWithFormat:@"vkCreateShaderModule = %d", r]);
        return VK_NULL_HANDLE;
    }
    return mod;
}

GARNET_INTERNAL NSDictionary *rdna4_meta_for_spv(NSData *spv) {
    if (!spv.length) return nil;
    char sha[65];
    gm_sha256_hex(spv.bytes, spv.length, sha);
    NSDictionary *meta = nil;
    (void)rdna4_spv_lookup([NSString stringWithUTF8String:sha], NULL, NULL, NULL, &meta);
    return meta;
}

typedef struct {
    rdna4hs_entry st;
} RDNA4HSEntryBox;

static void rdna4hs_drop(void *entry) {
    free(entry);
}

static int64_t rdna4hs_wall_ns(void) {
    return (int64_t)rdna4_now();
}

__attribute__((unused)) GARNET_INTERNAL VkFormat rdna4_vkvfmt(NSUInteger mtlFmt) {
    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    return f ? f->vk : VK_FORMAT_UNDEFINED;
}

GARNET_INTERNAL BOOL rdna4_spv_bind_rt_prim_data_table(NSDictionary *meta, uint32_t *outBinding) {
    if (outBinding) *outBinding = 676u;
    if (!meta) return NO;
    id rtPrimDataTable = meta[@"RTPrimDataTable"];
    if (!rtPrimDataTable) return NO;
    if ([rtPrimDataTable respondsToSelector:@selector(unsignedIntValue)] && outBinding) {
        *outBinding = [rtPrimDataTable unsignedIntValue];
    }
    return YES;
}

__attribute__((unused)) static void rdna4hs_complete_rebuild(RDNA4HSEntryBox *e, BOOL ok) {
    if (rdna4hs_build_done(&e->st, ok, rdna4hs_wall_ns())) {
        rdna4_sync_note_async_success();
        rdna4hs_drop(e);
    }
    else if (e->st.st == RDNA4HS_GAVEUP) {
        rdna4hs_drop(e);
    }
}

GARNET_INTERNAL NSArray<NSString *> *rdna4_spv_dirs(void) {
    NSMutableArray<NSString *> *dirs = [NSMutableArray array];
    NSString *u = rdna4x_v4_user_dir();
    if ([u hasPrefix:@"/"]) [dirs addObject:u];
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    if (b.resourcePath.length) {
        [dirs addObject:[b.resourcePath stringByAppendingPathComponent:@"spvcache"]];
    }
    return dirs;
}

GARNET_INTERNAL void rdna4hs_register(id target, NSArray<NSString *> *shas, BOOL isCompute,
                                      NSString *label, BOOL (^rebuild)(id target)) {
    (void)target; (void)shas; (void)isCompute; (void)label; (void)rebuild;
}
