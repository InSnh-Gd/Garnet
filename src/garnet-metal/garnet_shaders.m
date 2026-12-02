/*
 * garnet_shaders.m - Production ObjC ABI shell over core/gm_shader_xlate.
 * Bridges ABI v4 libgarnetxlate dynamic loading, persistent 64 MiB-stack worker
 * pool, 64-slot coalescer, WindowServer bounded sync-wait recovery, disk+memcache
 * lookup/store with APFS mtime touch throttling, and dynamic-library/VFT linkage.
 */
#include "garnet_metal_internal.h"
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

GARNET_INTERNAL NSString *rdna4x_xlib_path(void) {
    const char *envPath = garnet_getenv("GARNET_XLATE_LIB");
    if (envPath && envPath[0]) return [NSString stringWithUTF8String:envPath];
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *p = [b.privateFrameworksPath stringByAppendingPathComponent:@GM_XLATE_V4_LIB_NAME];
    return p ?: @GM_XLATE_V4_LIB_NAME;
}

GARNET_INTERNAL BOOL rdna4x_v4_ensure_xlib(NSError **err) {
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
    if (!ok) rdna4x_translation_error(err, @"libgarnetxlate.dylib unavailable");
    return ok;
}

GARNET_INTERNAL BOOL rdna4x_active(void) {
    return rdna4x_v4_ensure_xlib(NULL);
}

GARNET_INTERNAL uint64_t rdna4_v4_device_profile(void) {
    uint64_t f = RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS |
                 RDNA4X_V4_FEAT_SHADER_INT64 |
                 RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL;
    if (RDNA4R.shaderFloat16) f |= RDNA4X_V4_FEAT_SHADER_FLOAT16;
    if (RDNA4R.coreDev.feats.cooperative_matrix) f |= RDNA4X_V4_FEAT_COOPERATIVE_MATRIX;
    if (RDNA4R.coreDev.feats.shader_float8) f |= RDNA4X_V4_FEAT_SHADER_FLOAT8;
    if (RDNA4R.coreDev.feats.garnet_swmmac) f |= RDNA4X_V4_FEAT_GARNET_SWMMAC;
    if (RDNA4R.meshShader) f |= RDNA4X_V4_FEAT_MESH_SHADER;
    if (RDNA4R.accelStruct) f |= RDNA4X_V4_FEAT_ACCEL_STRUCT;
    return f;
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

GARNET_INTERNAL NSString *rdna4x_v4_profile_fingerprint(void) {
    return [NSString stringWithFormat:@"%s-v%u-w%u-%016llx",
            GM_XLATE_V4_KEY_TAG, RDNA4X_V4_ABI_VERSION, RDNA4X_V4_WMMA_VERSION,
            (unsigned long long)rdna4_v4_device_profile()];
}

GARNET_INTERNAL NSString *rdna4x_v4_user_dir(void) {
    if (RDNA4R.cachePlan.xlate_dir[0] == '/') {
        return [NSString stringWithUTF8String:RDNA4R.cachePlan.xlate_dir];
    }
    char outDir[GM_XLATE_PATH_MAX];
    char fpSha[65];
    NSString *fp = rdna4x_v4_profile_fingerprint();
    gm_sha256_hex(fp.UTF8String, strlen(fp.UTF8String), fpSha);
    gm_xlate_select_disk_cache(getenv("TMPDIR") ?: "/tmp", "/tmp",
                               GM_XLATE_V4_CACHE_SUB, fpSha, outDir, sizeof(outDir));
    return [NSString stringWithUTF8String:outDir];
}

typedef struct {
    void (^work)(void);
} GMWorkerWorkCtx;

static void gm_worker_trampoline(void *arg) {
    GMWorkerWorkCtx *ctx = (GMWorkerWorkCtx *)arg;
    @autoreleasepool {
        if (ctx && ctx->work) ctx->work();
    }
}

GARNET_INTERNAL BOOL rdna4x_run_on_worker_stack(void (^work)(void)) {
    if (!work) return NO;
    if (RDNA4R.xlateCtx.pool_ready) {
        GMWorkerWorkCtx ctx = { .work = work };
        if (garnet_xlate_pool_run_sync(&RDNA4R.xlateCtx.pool, gm_worker_trampoline, &ctx) == 0) {
            return YES;
        }
    }
    work();
    return YES;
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

GARNET_INTERNAL BOOL rdna4x_array_nonempty(id obj) {
    return [obj isKindOfClass:NSArray.class] && [(NSArray *)obj count] > 0;
}

GARNET_INTERNAL NSString *rdna4x_file_path(NSURL *url) {
    return url.isFileURL ? url.path : nil;
}

GARNET_INTERNAL NSString *rdna4x_file_uuid(NSString *path) {
    if (!path.length) return @"";
    char hex[65];
    NSData *d = [NSData dataWithContentsOfFile:path options:NSDataReadingMappedIfSafe error:NULL];
    if (d.length) {
        gm_sha256_hex(d.bytes, d.length, hex);
    } else {
        gm_sha256_hex(path.UTF8String, strlen(path.UTF8String), hex);
    }
    return [NSString stringWithUTF8String:hex];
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

static BOOL rdna4x_v4_translate_worker(NSData *air, NSString *entry, NSString *sha,
                                       NSArray<NSDictionary *> *linkedMods,
                                       uint32_t optFlags, NSData **spvOut, NSDictionary **metaOut,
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

    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof(prof));
    prof.struct_size = (uint32_t)sizeof(prof);
    prof.version = RDNA4X_V4_ABI_VERSION;
    prof.api_version = RDNA4R.vkApiVersion ? RDNA4R.vkApiVersion : VK_API_VERSION_1_3;
    prof.feature_flags = rdna4_v4_device_profile();

    rdna4x_v4_compile_options_t copts;
    memset(&copts, 0, sizeof(copts));
    copts.struct_size = (uint32_t)sizeof(copts);
    copts.version = RDNA4X_V4_ABI_VERSION;
    copts.flags = optFlags;

    NSString *cacheDir = rdna4x_v4_user_dir();
    __block int rc = -1;
    __block char ebuf[256] = { 0 };

    rdna4x_run_on_worker_stack(^{
        rc = rdna4x_v4_translate_stage_to_cache(&g_xlib, cacheDir.UTF8String, &RDNA4R.xlateCtx.memcache,
                                                sha.UTF8String,
                                                (const uint8_t *)air.bytes, air.length,
                                                entry.UTF8String, linkedArr, linkedMods.count,
                                                &prof, &copts, ebuf, sizeof(ebuf));
    });
    free(linkedArr);

    if (rc != 0) {
        rdna4x_translation_error(err, [NSString stringWithUTF8String:ebuf[0] ? ebuf : "ABI v4 translation failed"]);
        return NO;
    }

    NSData *spvData = rdna4_spv_lookup(sha, metaOut);
    if (!spvData) {
        rdna4x_translation_error(err, @"ABI v4 translation output missing from cache");
        return NO;
    }
    if (spvOut) *spvOut = spvData;
    return YES;
}

static BOOL gm_v4_translate_stage_cached(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                         NSData **spvOut, NSDictionary **metaOut, NSError **err) {
    if (lctx && lctx->linkageError) {
        if (err) *err = lctx->linkageError;
        return NO;
    }
    NSData *air = rdna4_fn_bitcode_data(fn);
    NSString *sha = (lctx && lctx->lsha.length) ? lctx->lsha : rdna4_fn_sha(fn);
    NSData *cached = rdna4_spv_lookup(sha, metaOut);
    if (cached) {
        if (spvOut) *spvOut = cached;
        return YES;
    }
    uint32_t rtOpts = (uint32_t)rdna4_v4_rt_option_flags(fn);
    return rdna4x_v4_translate_worker(air, fn.name ?: @"", sha, lctx ? lctx->deps : nil,
                                      rtOpts, spvOut, metaOut, err);
}

static BOOL rdna4x_v4_translate_stage_coalesced(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                                NSData **spvOut, NSDictionary **metaOut, NSError **err) {
    NSString *sha = (lctx && lctx->lsha.length) ? lctx->lsha : rdna4_fn_sha(fn);
    garnet_xlate_inflight_res_t ir = garnet_xlate_inflight_enter(&RDNA4R.xlateCtx.inflight, sha.UTF8String);
    if (ir == GARNET_XLATE_INFLIGHT_WAITED) {
        NSData *cached = rdna4_spv_lookup(sha, metaOut);
        if (cached) {
            if (spvOut) *spvOut = cached;
            return YES;
        }
    }
    BOOL ok = gm_v4_translate_stage_cached(fn, lctx, spvOut, metaOut, err);
    if (ir == GARNET_XLATE_INFLIGHT_LEADER) {
        garnet_xlate_inflight_leave(&RDNA4R.xlateCtx.inflight, sha.UTF8String);
    }
    return ok;
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_samples_out(id<MTLFunction> fn, const char *stageKind,
                                                          uint64_t deadlineNs, NSData **spvOut,
                                                          NSDictionary **metaOut, NSError **err) {
    (void)stageKind; (void)deadlineNs;
    return rdna4x_v4_translate_stage_coalesced(fn, nil, spvOut, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_error(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                                    NSData **spvOut, NSDictionary **metaOut,
                                                    NSError **err) {
    return rdna4x_v4_translate_stage_coalesced(fn, lctx, spvOut, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_render_pair(id<MTLFunction> vs, id<MTLFunction> fs,
                                                     RDNA4LinkCtx *vctx, RDNA4LinkCtx *fctx,
                                                     NSData **vsSpv, NSDictionary **vsMeta,
                                                     NSData **fsSpv, NSDictionary **fsMeta,
                                                     NSError **err) {
    if (!rdna4x_v4_translate_stage_coalesced(vs, vctx, vsSpv, vsMeta, err)) return NO;
    if (fs && !rdna4x_v4_translate_stage_coalesced(fs, fctx, fsSpv, fsMeta, err)) return NO;
    return YES;
}

static RDNA4LinkCtx *gm_build_linkage_ctx(id desc, id<MTLFunction> fn,
                                          const char *linkedProp,
                                          const char *preloadProp,
                                          NSError **why) {
    if (!fn) return nil;
    id lf = desc ? rdna4x_prop(desc, linkedProp) : nil;
    id preloaded = desc ? rdna4x_prop(desc, preloadProp) : nil;
    BOOL f = lf ? rdna4x_array_nonempty(rdna4x_prop(lf, "functions")) : NO;
    BOOL bf = lf ? rdna4x_array_nonempty(rdna4x_prop(lf, "binaryFunctions")) : NO;
    BOOL pf = lf ? rdna4x_array_nonempty(rdna4x_prop(lf, "privateFunctions")) : NO;
    id groupsObj = lf ? rdna4x_prop(lf, "groups") : nil;
    BOOL gg = ([groupsObj isKindOfClass:NSDictionary.class] && [(NSDictionary *)groupsObj count] > 0);
    BOOL pl = rdna4x_array_nonempty(preloaded);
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

GARNET_INTERNAL RDNA4LinkCtx *rdna4x_linkage_compute(id desc, id<MTLFunction> fn) {
    NSError *err = nil;
    return gm_build_linkage_ctx(desc, fn, "linkedFunctions", "preloadedLibraries", &err);
}

GARNET_INTERNAL RDNA4LinkCtx *rdna4x_linkage_render(id desc, id<MTLFunction> fn, BOOL isFrag) {
    NSError *err = nil;
    return gm_build_linkage_ctx(desc, fn,
                                isFrag ? "fragmentLinkedFunctions" : "vertexLinkedFunctions",
                                isFrag ? "fragmentPreloadedLibraries" : "vertexPreloadedLibraries",
                                &err);
}
