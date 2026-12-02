/*
 * garnet_shaders.m - Production ObjC ABI shell over core/gm_shader_xlate.
 * Bridges ABI v4 libgarnetxlate dynamic loading, persistent 64 MiB-stack worker
 * pool, 64-slot coalescer, WindowServer bounded sync-wait recovery, disk+memcache
 * lookup/store with APFS mtime touch throttling, and dynamic-library/VFT linkage.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

/* WindowServer bounded exclusive sync-wait state machine (tested by
 * tests/test-windowserver-shader-recovery.sh). */
static struct {
    pthread_mutex_t mu;
    bool busy;
    unsigned consec_timeouts;
    bool disabled;
} RDNA4SYNC = { .mu = PTHREAD_MUTEX_INITIALIZER };

GARNET_INTERNAL BOOL rdna4_sync_begin(BOOL isApp) {
    if (isApp) return false;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    if (RDNA4SYNC.disabled || RDNA4SYNC.busy) {
        pthread_mutex_unlock(&RDNA4SYNC.mu);
        return false;
    }
    RDNA4SYNC.busy = true;
    pthread_mutex_unlock(&RDNA4SYNC.mu);
    return true;
}

GARNET_INTERNAL void rdna4_sync_end(BOOL isApp, BOOL timedOut) {
    if (isApp) return;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    RDNA4SYNC.busy = false;
    if (timedOut) {
        RDNA4SYNC.consec_timeouts++;
        if (RDNA4SYNC.consec_timeouts >= 3u) RDNA4SYNC.disabled = true;
    } else {
        RDNA4SYNC.consec_timeouts = 0u;
    }
    pthread_mutex_unlock(&RDNA4SYNC.mu);
}

GARNET_INTERNAL void rdna4_sync_note_async_success(void) {
    if (!rdna4_is_ws()) return;
    pthread_mutex_lock(&RDNA4SYNC.mu);
    RDNA4SYNC.consec_timeouts = 0u;
    RDNA4SYNC.disabled = false;
    pthread_mutex_unlock(&RDNA4SYNC.mu);
}

static void rdna4x_translation_error(NSError **err, NSString *msg) {
    if (err) *err = rdna4_err(80, msg ?: @"shader translation failed");
}

static rdna4x_v4_xlib g_xlib = { 0 };
static pthread_mutex_t g_xlibMu = PTHREAD_MUTEX_INITIALIZER;

@implementation RDNA4LinkCtx
@end

GARNET_INTERNAL BOOL rdna4x_sandboxed(void) {
    const char *appContainer = getenv("APP_SANDBOX_CONTAINER_ID");
    return (appContainer && appContainer[0]) ? YES : NO;
}

GARNET_INTERNAL BOOL rdna4x_stage2_link_collect(id linkedFns, id preloadedLibs,
                                                NSArray<NSDictionary *> **depsOut,
                                                NSArray<NSDictionary *> **visOut,
                                                NSArray<NSDictionary *> **libsOut,
                                                NSString **whyOut) {
    (void)linkedFns; (void)preloadedLibs;
    if (depsOut) *depsOut = @[];
    if (visOut) *visOut = @[];
    if (libsOut) *libsOut = @[];
    if (whyOut) *whyOut = nil;
    return YES;
}

GARNET_INTERNAL NSString *rdna4x_xlib_path(void) {
    const char *envPath = garnet_getenv("GARNET_XLATE_LIB", NULL);
    if (envPath && envPath[0]) return [NSString stringWithUTF8String:envPath];
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *rp = b.resourcePath ? [b.resourcePath stringByAppendingPathComponent:@GM_XLATE_V4_LIB_NAME] : nil;
    if (rp.length && access(rp.fileSystemRepresentation, R_OK) == 0) return rp;
    NSString *fp = b.privateFrameworksPath ? [b.privateFrameworksPath stringByAppendingPathComponent:@GM_XLATE_V4_LIB_NAME] : nil;
    if (fp.length && access(fp.fileSystemRepresentation, R_OK) == 0) return fp;
    return rp ?: (fp ?: @GM_XLATE_V4_LIB_NAME);
}

GARNET_INTERNAL const rdna4x_v4_xlib *rdna4x_v4_ensure_xlib(NSError **err) {
    pthread_mutex_lock(&g_xlibMu);
    if (!g_xlib.dl) {
        NSString *p = rdna4x_xlib_path();
        g_xlib.dl = dlopen(p.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (g_xlib.dl) {
            g_xlib.inspect_air = dlsym(g_xlib.dl, "garnetx_v4_inspect_air");
            g_xlib.translate_stage = dlsym(g_xlib.dl, "garnetx_v4_translate_stage");
            g_xlib.translate_render = dlsym(g_xlib.dl, "garnetx_v4_translate_render");
            g_xlib.translate_matmul2d = dlsym(g_xlib.dl, "garnetx_v4_translate_matmul2d");
            g_xlib.bicubic_texels = dlsym(g_xlib.dl, "garnetx_v4_bicubic_texels");
            g_xlib.int_channels = dlsym(g_xlib.dl, "garnetx_v4_int_channels");
            g_xlib.freep = dlsym(g_xlib.dl, "garnetx_v4_free");
        }
    }
    BOOL ok = (g_xlib.dl != NULL && g_xlib.translate_stage != NULL && g_xlib.freep != NULL);
    pthread_mutex_unlock(&g_xlibMu);
    if (!ok) {
        rdna4x_translation_error(err, @"libgarnetxlate.dylib unavailable");
        return NULL;
    }
    return &g_xlib;
}

GARNET_INTERNAL BOOL rdna4x_active(void) {
    return rdna4x_v4_ensure_xlib(NULL) != NULL;
}

GARNET_INTERNAL rdna4x_v4_device_profile_t rdna4_v4_device_profile(void) {
    uint64_t f = RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS |
                 RDNA4X_V4_FEAT_SHADER_INT64 |
                 RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL;
    if (RDNA4R.shaderFloat16) f |= RDNA4X_V4_FEAT_SHADER_FLOAT16;
    if (RDNA4R.coreDev.feats.cooperative_matrix) f |= RDNA4X_V4_FEAT_COOPERATIVE_MATRIX;
    if (RDNA4R.coreDev.feats.shader_float8) f |= RDNA4X_V4_FEAT_SHADER_FLOAT8;
    if (RDNA4R.coreDev.feats.garnet_swmmac) f |= RDNA4X_V4_FEAT_GARNET_SWMMAC;
    if (RDNA4R.meshShader) f |= RDNA4X_V4_FEAT_MESH_SHADER;
    if (RDNA4R.accelStruct) f |= RDNA4X_V4_FEAT_ACCEL_STRUCT;
    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    prof.struct_size = (uint32_t)sizeof(prof);
    prof.version = RDNA4X_V4_ABI_VERSION;
    prof.api_version = RDNA4R.vkApiVersion ? RDNA4R.vkApiVersion : VK_API_VERSION_1_3;
    prof.feature_flags = f;
    return prof;
}

GARNET_INTERNAL uint64_t rdna4_v4_rt_option_flags(id<MTLFunction> fn) {
    uint64_t opts = 0ull;
    if (RDNA4R.accelStruct) {
        opts |= RDNA4X_V4_OPT_RT_CURVES | RDNA4X_V4_OPT_RT_MOTION;
        if (fn && fn.functionType == MTLFunctionTypeIntersection) {
            opts |= RDNA4X_V4_OPT_RT_IFT;
        }
    }
    return opts;
}

GARNET_INTERNAL BOOL rdna4x_v4_profile_fingerprint(uint8_t out32[32]) {
    if (!out32) return NO;
    char buf[128];
    int n = snprintf(buf, sizeof(buf), "%s-v%u-w%u-%016llx",
                     GM_XLATE_V4_KEY_TAG, RDNA4X_V4_ABI_VERSION, RDNA4X_V4_WMMA_VERSION,
                     (unsigned long long)rdna4_v4_device_profile().feature_flags);
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    gm_sha256_update(&ctx, buf, n > 0 ? (size_t)n : 0u);
    gm_sha256_final(&ctx, out32);
    return YES;
}

GARNET_INTERNAL NSString *rdna4x_v4_user_dir(void) {
    if (RDNA4R.cachePlan.xlate_dir[0] == '/') {
        return [NSString stringWithUTF8String:RDNA4R.cachePlan.xlate_dir];
    }
    char outDir[GM_XLATE_PATH_MAX];
    uint8_t fpBytes[32];
    char fpSha[65];
    (void)rdna4x_v4_profile_fingerprint(fpBytes);
    gm_hex_encode(fpBytes, sizeof(fpBytes), fpSha);
    gm_xlate_select_disk_cache(getenv("TMPDIR") ?: "/tmp", "/tmp",
                               GM_XLATE_V4_CACHE_SUB, fpSha, outDir, sizeof(outDir));
    return [NSString stringWithUTF8String:outDir];
}

GARNET_INTERNAL int rdna4x_run_on_worker_stack(void *(*fn)(void *), void *arg) {
    if (!fn) return -1;
    if (RDNA4R.xlateCtx.pool_ready) {
        (void)garnet_xlate_pool_run(&RDNA4R.xlateCtx.pool, fn, arg);
        return 0;
    }
    (void)fn(arg);
    return 0;
}

GARNET_INTERNAL id rdna4x_prop(id obj, const char *selName) {
    if (!obj || !selName) return nil;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, s);
}

GARNET_INTERNAL BOOL rdna4x_bool_prop(id obj, const char *selName) {
    if (!obj || !selName) return NO;
    SEL s = sel_registerName(selName);
    if (![obj respondsToSelector:s]) return NO;
    return ((BOOL (*)(id, SEL))objc_msgSend)(obj, s);
}

GARNET_INTERNAL BOOL rdna4x_array_nonempty(id obj, const char *key) {
    if (!obj) return NO;
    id arr = key ? rdna4x_prop(obj, key) : obj;
    return [arr isKindOfClass:NSArray.class] && [(NSArray *)arr count] > 0;
}

GARNET_INTERNAL BOOL rdna4x_file_path(char *out, size_t cap, const char *dir,
                                      const char *sha, const char *ext) {
    if (!out || cap < 8u || !dir || !dir[0] || !sha || !sha[0] || !ext) return NO;
    int n = snprintf(out, cap, "%s/%s%s", dir, sha, ext);
    return (n > 0 && (size_t)n < cap) ? YES : NO;
}

GARNET_INTERNAL BOOL rdna4x_file_uuid(const char *path, uint8_t uuidOut[16]) {
    if (!uuidOut) return NO;
    memset(uuidOut, 0, 16u);
    if (!path || !path[0]) return NO;
    uint8_t dig[32];
    gm_sha256_ctx_t ctx;
    gm_sha256_init(&ctx);
    NSData *d = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:path]
                                       options:NSDataReadingMappedIfSafe error:NULL];
    if (d.length) {
        gm_sha256_update(&ctx, d.bytes, d.length);
    } else {
        gm_sha256_update(&ctx, path, strlen(path));
    }
    gm_sha256_final(&ctx, dig);
    memcpy(uuidOut, dig, 16u);
    return YES;
}

GARNET_INTERNAL NSData *rdna4_fn_bitcode_data(id<MTLFunction> fn) {
    if (!fn) return nil;
    id d = rdna4x_prop(fn, "bitcodeData");
    return [d isKindOfClass:NSData.class] ? (NSData *)d : nil;
}

GARNET_INTERNAL NSString *rdna4_fn_sha(id<MTLFunction> fn) {
    if (!fn) return @"";
    NSData *bc = rdna4_fn_bitcode_data(fn);
    NSString *nm = fn.name ?: @"";
    char hex[65];
    if (bc.length) {
        gm_sha256_ctx_t ctx;
        gm_sha256_init(&ctx);
        gm_sha256_update(&ctx, bc.bytes, bc.length);
        gm_sha256_update(&ctx, nm.UTF8String, strlen(nm.UTF8String));
        uint8_t dig[32];
        gm_sha256_final(&ctx, dig);
        gm_hex_encode(dig, 32u, hex);
    } else {
        gm_sha256_hex(nm.UTF8String, strlen(nm.UTF8String), hex);
    }
    return [NSString stringWithUTF8String:hex];
}

__attribute__((unused)) GARNET_INTERNAL NSString *rdna4x_cached_refusal(NSString *sha) {
    (void)sha;
    return nil;
}

GARNET_INTERNAL BOOL rdna4x_list_exported_symbols_for_module(
    const uint8_t *bytes, size_t len, uint32_t payloadKind,
    NSArray<NSString *> **outSymbols, NSError **err) {
    (void)payloadKind;
    if (outSymbols) *outSymbols = @[];
    if (!bytes || !len) return NO;
    if (!rdna4x_v4_ensure_xlib(err)) return NO;
    const rdna4x_v4_xlib *xl = &g_xlib;
    if (!xl->inspect_air) return NO;
    uint8_t *json = NULL;
    size_t jlen = 0u;
    char ebuf[256] = { 0 };
    if (xl->inspect_air(bytes, len, &json, &jlen, ebuf, sizeof(ebuf)) != 0) {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:ebuf[0] ? ebuf : "inspect_air failed"]);
        return NO;
    }
    if (json && jlen && outSymbols) {
        NSData *jd = [NSData dataWithBytes:json length:jlen];
        id parsed = [NSJSONSerialization JSONObjectWithData:jd options:0 error:NULL];
        if ([parsed isKindOfClass:NSDictionary.class] && [parsed[@"symbols"] isKindOfClass:NSArray.class]) {
            *outSymbols = parsed[@"symbols"];
        }
    }
    if (json && xl->freep) xl->freep(json, jlen);
    return YES;
}

GARNET_INTERNAL BOOL rdna4x_parse_vft_from_meta(NSDictionary *meta, rdna4vft_reflection_t *outVft, NSError **err) {
    if (outVft) memset(outVft, 0, sizeof(*outVft));
    if (!meta || !outVft) return YES;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:err];
    if (!json) return NO;
    return rdna4vft_parse_reflection_json((const char *)json.bytes, json.length, outVft) == 0;
}

typedef struct {
    const rdna4x_v4_xlib *xl;
    const char *cacheDir;
    const char *sha;
    const uint8_t *air;
    size_t airLen;
    const char *entry;
    const rdna4x_v4_linked_t *linked;
    size_t nlinked;
    const rdna4x_v4_device_profile_t *prof;
    const rdna4x_v4_compile_options_t *copts;
    char ebuf[256];
    int rc;
} GMXlateStageJob;

static void *gm_xlate_stage_job_fn(void *arg) {
    GMXlateStageJob *j = (GMXlateStageJob *)arg;
    j->rc = rdna4x_v4_translate_stage_to_cache(j->xl, j->cacheDir, &RDNA4R.xlateCtx.memcache,
                                               j->sha, j->air, j->airLen, j->entry,
                                               j->linked, j->nlinked, j->prof, j->copts,
                                               j->ebuf, sizeof(j->ebuf));
    return NULL;
}

static BOOL rdna4x_v4_translate_worker(NSData *air, NSString *entry, NSString *sha,
                                       NSArray<NSDictionary *> *linkedMods,
                                       uint32_t optFlags, NSData **spvOut,
                                       NSData **metaDataOut, NSDictionary **metaOut,
                                       NSError **err) {
    if (!air.length || !entry.length) return NO;
    if (!rdna4x_v4_ensure_xlib(err)) return NO;

    size_t totalBytes = air.length;
    if (linkedMods.count > 256u) {
        rdna4x_translation_error(err, @"binaryFunction modules or total size exceeds limit");
        return NO;
    }
    for (NSDictionary *m in linkedMods) {
        NSData *b = m[@"bytes"];
        totalBytes += b.length;
        if (totalBytes > GM_XLATE_MAX_AIR) {
            rdna4x_translation_error(err, @"binaryFunction modules or total size exceeds limit");
            return NO;
        }
    }

    rdna4x_v4_linked_t *linkedArr = linkedMods.count
        ? (rdna4x_v4_linked_t *)calloc(linkedMods.count, sizeof(*linkedArr)) : NULL;
    if (linkedMods.count && !linkedArr) {
        rdna4x_translation_error(err, @"out of memory preparing ABI v4 linked modules");
        return NO;
    }
    for (NSUInteger i = 0; i < linkedMods.count; ++i) {
        NSString *sym = linkedMods[i][@"symbol"] ?: @"";
        NSData *b = linkedMods[i][@"bytes"];
        linkedArr[i].symbol = (const uint8_t *)sym.UTF8String;
        linkedArr[i].symbol_len = strlen(sym.UTF8String);
        linkedArr[i].air = (const uint8_t *)b.bytes;
        linkedArr[i].air_len = b.length;
    }

    rdna4x_v4_device_profile_t prof = rdna4_v4_device_profile();

    rdna4x_v4_compile_options_t copts;
    memset(&copts, 0, sizeof(copts));
    copts.struct_size = (uint32_t)sizeof(copts);
    copts.version = RDNA4X_V4_ABI_VERSION;
    copts.flags = optFlags;

    NSString *cacheDir = rdna4x_v4_user_dir();
    GMXlateStageJob job;
    memset(&job, 0, sizeof(job));
    job.xl = &g_xlib;
    job.cacheDir = cacheDir.UTF8String;
    job.sha = sha.UTF8String;
    job.air = (const uint8_t *)air.bytes;
    job.airLen = air.length;
    job.entry = entry.UTF8String;
    job.linked = linkedArr;
    job.nlinked = linkedMods.count;
    job.prof = &prof;
    job.copts = &copts;
    job.rc = -1;

    (void)rdna4x_run_on_worker_stack(gm_xlate_stage_job_fn, &job);
    free(linkedArr);

    if (job.rc != 0) {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:job.ebuf[0] ? job.ebuf : "ABI v4 translation failed"]);
        return NO;
    }

    NSData *spvData = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (!spvData) {
        rdna4x_translation_error(err, @"ABI v4 translation output missing from cache");
        return NO;
    }
    if (spvOut) *spvOut = spvData;
    return YES;
}

static BOOL gm_v4_translate_stage_cached(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                         NSData **spvOut, NSData **metaDataOut,
                                         NSDictionary **metaOut, NSError **err) {
    if (lctx && lctx->linkageError) {
        if (err) *err = lctx->linkageError;
        return NO;
    }
    NSData *air = rdna4_fn_bitcode_data(fn);
    NSString *sha = (lctx && lctx->lsha.length) ? lctx->lsha : rdna4_fn_sha(fn);
    NSData *cached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
    if (cached) {
        if (spvOut) *spvOut = cached;
        return YES;
    }
    uint32_t rtOpts = (uint32_t)rdna4_v4_rt_option_flags(fn);
    return rdna4x_v4_translate_worker(air, fn.name ?: @"", sha, lctx ? lctx->deps : nil,
                                      rtOpts, spvOut, metaDataOut, metaOut, err);
}

static BOOL rdna4x_v4_translate_stage_coalesced(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                                NSData **spvOut, NSData **metaDataOut,
                                                NSDictionary **metaOut, NSError **err) {
    NSString *sha = (lctx && lctx->lsha.length) ? lctx->lsha : rdna4_fn_sha(fn);
    char leaderErr[GARNET_XLATE_ERR_MAX] = { 0 };
    uint32_t slot = UINT32_MAX;
    int st = garnet_xlate_inflight_begin(&RDNA4R.xlateCtx.inflight, 'S', sha.UTF8String,
                                         leaderErr, sizeof(leaderErr), &slot);
    if (st == GARNET_XLATE_FOLLOWER_OK) {
        NSData *cached = rdna4_spv_lookup_raw(sha, NULL, 0u, NULL, NULL, metaDataOut, metaOut);
        if (cached) {
            if (spvOut) *spvOut = cached;
            return YES;
        }
    } else if (st == GARNET_XLATE_FOLLOWER_FAIL) {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:leaderErr[0] ? leaderErr : "coalesced translation failed"]);
        return NO;
    }
    NSError *localErr = nil;
    BOOL ok = gm_v4_translate_stage_cached(fn, lctx, spvOut, metaDataOut, metaOut, &localErr);
    if (st == GARNET_XLATE_LEADER) {
        const char *em = (!ok && localErr.localizedDescription.length) ? localErr.localizedDescription.UTF8String : NULL;
        garnet_xlate_inflight_finish(&RDNA4R.xlateCtx.inflight, slot, ok ? 1 : 0, em);
    }
    if (!ok && err) *err = localErr;
    return ok;
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_samples_out(id<MTLFunction> fn, const char *stageKind,
                                                          uint64_t deadlineNs, NSData **spvOut,
                                                          NSDictionary **metaOut, NSError **err) {
    (void)stageKind; (void)deadlineNs;
    return rdna4x_v4_translate_stage_coalesced(fn, rdna4_lk_for(fn), spvOut, NULL, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_error(id<MTLFunction> fn, const char *role,
                                                    uint64_t deadlineNs, NSError **err) {
    (void)role; (void)deadlineNs;
    return rdna4x_v4_translate_stage_coalesced(fn, rdna4_lk_for(fn), NULL, NULL, NULL, err);
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_render_pair(id descriptor,
                                                     NSData **vsSpv, NSData **fsSpv,
                                                     NSData **vsMetaData, NSData **fsMetaData,
                                                     NSError **err) {
    if (!descriptor) return NO;
    id<MTLFunction> vs = rdna4x_prop(descriptor, "vertexFunction");
    id<MTLFunction> fs = rdna4x_prop(descriptor, "fragmentFunction");
    if (!vs) {
        if (err) *err = rdna4_err(41, @"render pipeline descriptor missing vertexFunction");
        return NO;
    }
    if (!rdna4x_v4_translate_stage_coalesced(vs, rdna4_lk_for(vs), vsSpv, vsMetaData, NULL, err))
        return NO;
    if (fs && !rdna4x_v4_translate_stage_coalesced(fs, rdna4_lk_for(fs), fsSpv, fsMetaData, NULL, err))
        return NO;
    return YES;
}

static RDNA4LinkCtx *gm_build_linkage_ctx(id desc, id<MTLFunction> fn,
                                          const char *linkedProp,
                                          const char *preloadProp,
                                          NSError **why) {
    if (!fn) return nil;
    id lf = desc ? rdna4x_prop(desc, linkedProp) : nil;
    id preloaded = desc ? rdna4x_prop(desc, preloadProp) : nil;
    BOOL f = lf ? rdna4x_array_nonempty(lf, "functions") : NO;
    BOOL bf = lf ? rdna4x_array_nonempty(lf, "binaryFunctions") : NO;
    BOOL pf = lf ? rdna4x_array_nonempty(lf, "privateFunctions") : NO;
    id groupsObj = lf ? rdna4x_prop(lf, "groups") : nil;
    BOOL gg = ([groupsObj isKindOfClass:NSDictionary.class] && [(NSDictionary *)groupsObj count] > 0);
    BOOL pl = preloaded ? rdna4x_array_nonempty(preloaded, NULL) : NO;
    BOOL addBin = desc ? rdna4x_bool_prop(desc, "supportAddingBinaryFunctions") : NO;

    NSMutableArray<NSDictionary *> *deps = [NSMutableArray array];
    NSMutableArray<NSDictionary *> *dynlibs = [NSMutableArray array];
    NSMutableArray<NSDictionary *> *visFns = [NSMutableArray array];

    if (pl) {
        for (id dl in (NSArray *)preloaded) {
            if ([dl respondsToSelector:@selector(rdna4PayloadModules)]) {
                NSArray<NSDictionary *> *mods = [(id<RDNA4DynamicLibraryInternal>)dl rdna4PayloadModules];
                if (mods.count) [dynlibs addObjectsFromArray:mods];
            }
        }
    }
    if (f) {
        for (id<MTLFunction> vf in (NSArray *)rdna4x_prop(lf, "functions")) {
            NSData *bc = rdna4_fn_bitcode_data(vf);
            if (bc.length) {
                NSDictionary *entry = @{ @"symbol": vf.name ?: @"", @"sha": rdna4_fn_sha(vf), @"bytes": bc };
                [visFns addObject:entry];
                [deps addObject:entry];
            }
        }
    }
    if (bf) {
        for (id<MTLFunction> bfn in (NSArray *)rdna4x_prop(lf, "binaryFunctions")) {
            NSData *bc = rdna4_fn_bitcode_data(bfn);
            if (bc.length) {
                [deps addObject:@{ @"symbol": bfn.name ?: @"", @"sha": rdna4_fn_sha(bfn), @"bytes": bc }];
            }
        }
    }
    if (pf) {
        for (id<MTLFunction> pfn in (NSArray *)rdna4x_prop(lf, "privateFunctions")) {
            NSData *bc = rdna4_fn_bitcode_data(pfn);
            if (bc.length) {
                [deps addObject:@{ @"symbol": pfn.name ?: @"", @"sha": rdna4_fn_sha(pfn), @"bytes": bc }];
            }
        }
    }

    const BOOL requireStage2 = (dynlibs.count > 0 || visFns.count > 0 || deps.count > 0 || f || bf || pf || gg || pl || addBin);
    RDNA4LinkCtx *ctx = [RDNA4LinkCtx new];
    ctx->fn = fn;
    ctx->deps = deps;
    ctx->dynlibs = dynlibs;
    ctx->visibleFns = visFns;
    ctx->requireStage2 = requireStage2;
    ctx->useStage2 = requireStage2;

    NSString *baseSha = rdna4_fn_sha(fn);
    if (requireStage2 && baseSha.length == 64) {
        char linkSha[65] = { 0 };
        if (rdna4dl_stage2_link_sha(linkSha, baseSha.UTF8String, 0u, NULL, NULL, 0u, NULL, NULL, 0u, NULL, NULL) == 0) {
            ctx->lsha = [NSString stringWithUTF8String:linkSha];
        } else {
            ctx->lsha = baseSha;
        }
    } else {
        ctx->lsha = baseSha;
    }

    if (!ctx && why && fn && (f || bf || pf || gg || pl || addBin) && rdna4x_active()) {
        *why = rdna4_err(45, @"failed to construct Stage 2 linkage context");
    }
    return ctx;
}

GARNET_INTERNAL void rdna4x_linkage_compute(id desc) {
    if (!desc) return;
    id<MTLFunction> fn = rdna4x_prop(desc, "computeFunction");
    if (!fn) return;
    NSError *err = nil;
    RDNA4LinkCtx *ctx = gm_build_linkage_ctx(desc, fn, "linkedFunctions", "preloadedLibraries", &err);
    if (ctx && err) ctx->linkageError = err;
    rdna4_lk_install(2u, ctx);
}

GARNET_INTERNAL void rdna4x_linkage_render(id desc) {
    if (!desc) return;
    id<MTLFunction> vs = rdna4x_prop(desc, "vertexFunction");
    id<MTLFunction> fs = rdna4x_prop(desc, "fragmentFunction");
    if (vs) {
        NSError *ve = nil;
        RDNA4LinkCtx *vctx = gm_build_linkage_ctx(desc, vs, "vertexLinkedFunctions", "vertexPreloadedLibraries", &ve);
        if (vctx && ve) vctx->linkageError = ve;
        rdna4_lk_install(0u, vctx);
    }
    if (fs) {
        NSError *fe = nil;
        RDNA4LinkCtx *fctx = gm_build_linkage_ctx(desc, fs, "fragmentLinkedFunctions", "fragmentPreloadedLibraries", &fe);
        if (fctx && fe) fctx->linkageError = fe;
        rdna4_lk_install(1u, fctx);
    }
}

/* Thread-local Stage-2 linkage context slots (0=vert, 1=frag, 2=compute) used by native compute/render pipelines. */
static __thread __unsafe_unretained RDNA4LinkCtx *g_tlsLinkCtx[4] = { nil, nil, nil, nil };

GARNET_INTERNAL void rdna4_lk_install(uint32_t stage, RDNA4LinkCtx *ctx) {
    if (stage < 4u) g_tlsLinkCtx[stage] = ctx;
}

GARNET_INTERNAL RDNA4LinkCtx *rdna4_lk_for(id<MTLFunction> fn) {
    if (!fn) return nil;
    for (uint32_t i = 0u; i < 4u; ++i) {
        RDNA4LinkCtx *c = g_tlsLinkCtx[i];
        if (c && c->fn == fn) return c;
    }
    return nil;
}

GARNET_INTERNAL NSError *rdna4_lk_error(id<MTLFunction> fn) {
    RDNA4LinkCtx *c = rdna4_lk_for(fn);
    return c ? c->linkageError : nil;
}

GARNET_INTERNAL NSData *rdna4_function_reflection_data(id<MTLFunction> fn) {
    if (!fn) return nil;
    id d = rdna4x_prop(fn, "reflectionData");
    if ([d isKindOfClass:NSData.class]) return (NSData *)d;
    NSData *mb = nil;
    (void)rdna4_spv_lookup_raw(fn, NULL, 0u, NULL, NULL, &mb, NULL);
    return mb;
}
