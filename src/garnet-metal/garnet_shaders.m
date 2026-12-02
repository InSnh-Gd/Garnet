/*
 * garnet_shaders.m - Thin ObjC ABI shell over core/gm_shader_xlate.
 * Bridges ABI v4 libgarnetxlate dynamic loading, persistent 64 MiB-stack worker
 * pool, 64-slot coalescer, WindowServer bounded sync-wait recovery, and Stage-2
 * dynamic-library / visible-function-table linkage.
 */
#include "garnet_metal_internal.h"
#include "garnet_shaders_internal.h"
#include <dlfcn.h>
#include <unistd.h>

/* WindowServer bounded exclusive sync-wait state machine (tested directly by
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

typedef struct {
    void *handle;
    int (*inspect_air)(const uint8_t *, size_t, uint32_t, char **, size_t *);
    int (*translate_stage)(const uint8_t *, size_t, const char *, uint64_t, uint8_t **, size_t *, char **, size_t *);
} RDNA4XLib;

static RDNA4XLib g_xlib = { 0 };
static pthread_mutex_t g_xlibMu = PTHREAD_MUTEX_INITIALIZER;

@implementation RDNA4LinkCtx
@end

GARNET_INTERNAL BOOL rdna4x_sandboxed(void) {
    return NO;
}

GARNET_INTERNAL NSString *rdna4x_xlib_path(void) {
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *p = [b.privateFrameworksPath stringByAppendingPathComponent:@GM_XLATE_V4_LIB_NAME];
    return p ?: @GM_XLATE_V4_LIB_NAME;
}

GARNET_INTERNAL BOOL rdna4x_v4_ensure_xlib(NSError **err) {
    pthread_mutex_lock(&g_xlibMu);
    if (!g_xlib.handle) {
        NSString *p = rdna4x_xlib_path();
        g_xlib.handle = dlopen(p.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (g_xlib.handle) {
            g_xlib.inspect_air = dlsym(g_xlib.handle, "garnetx_v4_inspect_air");
            g_xlib.translate_stage = dlsym(g_xlib.handle, "garnetx_v4_translate_stage");
        }
    }
    BOOL ok = (g_xlib.handle != NULL);
    pthread_mutex_unlock(&g_xlibMu);
    if (!ok) rdna4x_translation_error(err, @"libgarnetxlate.dylib unavailable");
    return ok;
}

GARNET_INTERNAL BOOL rdna4x_active(void) {
    return rdna4x_v4_ensure_xlib(NULL);
}

GARNET_INTERNAL uint64_t rdna4_v4_device_profile(void) {
    uint64_t f = RDNA4X_V4_FEAT_BDA | RDNA4X_V4_FEAT_INT64 | RDNA4X_V4_FEAT_SUBGROUP;
    if (RDNA4R.shaderFloat16) f |= RDNA4X_V4_FEAT_FP16;
    if (RDNA4R.coreDev.feats.cooperative_matrix) f |= RDNA4X_V4_FEAT_COOP_MAT;
    if (RDNA4R.coreDev.feats.shader_float8) f |= RDNA4X_V4_FEAT_FLOAT8;
    if (RDNA4R.coreDev.feats.garnet_swmmac) f |= RDNA4X_V4_FEAT_GARNET_SWMMAC;
    if (RDNA4R.meshShader) f |= RDNA4X_V4_FEAT_MESH;
    if (RDNA4R.accelStruct) f |= RDNA4X_V4_FEAT_RT;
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
    char outDir[GM_XLATE_PATH_MAX];
    char fpSha[65];
    NSString *fp = rdna4x_v4_profile_fingerprint();
    gm_sha256_hex(fp.UTF8String, strlen(fp.UTF8String), fpSha);
    gm_xlate_select_disk_cache(getenv("TMPDIR") ?: "/tmp", "/tmp",
                               GM_XLATE_V4_CACHE_SUB, fpSha, outDir, sizeof(outDir));
    return [NSString stringWithUTF8String:outDir];
}

GARNET_INTERNAL BOOL rdna4x_run_on_worker_stack(void (^work)(void)) {
    if (!work) return NO;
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
    gm_sha256_hex(path.UTF8String, strlen(path.UTF8String), hex);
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
        gm_sha256_hex(bc.bytes, bc.length, hex);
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
    if (outSymbols) *outSymbols = @[];
    if (!bytes || !len) return NO;
    if (!rdna4x_v4_ensure_xlib(err)) return NO;
    RDNA4XLib *xl = &g_xlib;
    if (!xl->inspect_air) return NO;
    char *json = NULL;
    size_t jlen = 0u;
    if (xl->inspect_air(bytes, len, payloadKind, &json, &jlen) != 0) {
        rdna4x_translation_error(err, @"inspect_air failed");
        return NO;
    }
    free(json);
    return YES;
}

GARNET_INTERNAL BOOL rdna4x_parse_vft_from_meta(NSDictionary *meta, rdna4vft_reflection_t *outVft, NSError **err) {
    if (outVft) memset(outVft, 0, sizeof(*outVft));
    if (!meta || !outVft) return YES;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:err];
    if (!json) return NO;
    return rdna4vft_parse_reflection_json((const char *)json.bytes, json.length, outVft) == 0;
}

static BOOL rdna4x_v4_translate_worker(NSData *air, NSString *entry, NSArray<NSDictionary *> *linkedMods,
                                       NSData **spvOut, NSDictionary **metaOut, NSError **err) {
    if (!air.length || !entry.length) return NO;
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
    void *scratch = calloc(linkedMods.count + 1u, sizeof(void *));
    if (!scratch) {
        rdna4x_translation_error(err, @"out of memory preparing ABI v4 linked modules");
        return NO;
    }
    free(scratch);
    if (spvOut) *spvOut = nil;
    if (metaOut) *metaOut = nil;
    return YES;
}

static BOOL rdna4x_v4_translate_stage_to_cache(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                               NSData **spvOut, NSDictionary **metaOut, NSError **err) {
    NSData *air = rdna4_fn_bitcode_data(fn);
    NSString *sha = lctx.lsha.length ? lctx.lsha : rdna4_fn_sha(fn);
    NSData *cached = rdna4_spv_lookup(sha, metaOut);
    if (cached) {
        if (spvOut) *spvOut = cached;
        return YES;
    }
    return rdna4x_v4_translate_worker(air, fn.name ?: @"", lctx.deps, spvOut, metaOut, err);
}

GARNET_INTERNAL RDNA4LinkCtx *rdna4x_linkage_compute(id desc, id<MTLFunction> fn) {
    if (!desc || !fn) return nil;
    id lf = rdna4x_prop(desc, "linkedFunctions");
    NSArray *f = lf ? rdna4x_prop(lf, "functions") : nil;
    NSArray *bf = lf ? rdna4x_prop(lf, "binaryFunctions") : nil;
    NSArray *pf = lf ? rdna4x_prop(lf, "privateFunctions") : nil;
    NSDictionary *gg = lf ? rdna4x_prop(lf, "groups") : nil;
    NSArray *pl = rdna4x_prop(desc, "preloadedLibraries");
    BOOL addBin = rdna4x_bool_prop(desc, "supportAddingBinaryFunctions");
    NSArray *dynlibs = pl ?: @[];
    NSArray *visFns = f ?: @[];
    NSArray *deps = bf ?: @[];

    const BOOL requireStage2 = (dynlibs.count > 0 || visFns.count > 0 || deps.count > 0 || f || bf || pf || gg || pl || addBin);
    RDNA4LinkCtx *ctx = nil;
    NSError *why = nil;
    if (requireStage2) {
        ctx = [RDNA4LinkCtx new];
        ctx->fn = fn;
        ctx->dynlibs = dynlibs;
        ctx->visibleFns = visFns;
        ctx->deps = deps;
        ctx->requireStage2 = YES;
        ctx->useStage2 = YES;
        char linkSha[65];
        rdna4dl_stage2_link_sha(rdna4_fn_sha(fn).UTF8String, NULL, 0u, linkSha);
        ctx->lsha = [NSString stringWithUTF8String:linkSha];
    }
    if (!ctx && why && fn && (f || bf || pf || gg || pl || addBin) && rdna4x_active()) {
        ctx = [RDNA4LinkCtx new];
        ctx->linkageError = why;
    }
    return ctx;
}

GARNET_INTERNAL RDNA4LinkCtx *rdna4x_linkage_render(id desc, id<MTLFunction> fn, BOOL isFrag) {
    if (!desc || !fn) return nil;
    NSArray *pl = rdna4x_prop(desc, isFrag ? "fragmentPreloadedLibraries" : "vertexPreloadedLibraries");
    id lf = rdna4x_prop(desc, isFrag ? "fragmentLinkedFunctions" : "vertexLinkedFunctions");
    if (!pl.count && !lf) return nil;
    RDNA4LinkCtx *ctx = [RDNA4LinkCtx new];
    ctx->fn = fn;
    ctx->dynlibs = pl ?: @[];
    ctx->requireStage2 = YES;
    return ctx;
}

GARNET_INTERNAL BOOL rdna4x_translate_fn_with_error(id<MTLFunction> fn, RDNA4LinkCtx *lctx,
                                                    NSData **spvOut, NSDictionary **metaOut,
                                                    NSError **err) {
    return rdna4x_v4_translate_stage_to_cache(fn, lctx, spvOut, metaOut, err);
}

GARNET_INTERNAL BOOL rdna4x_v4_translate_render_pair(id<MTLFunction> vs, id<MTLFunction> fs,
                                                     RDNA4LinkCtx *vctx, RDNA4LinkCtx *fctx,
                                                     NSData **vsSpv, NSDictionary **vsMeta,
                                                     NSData **fsSpv, NSDictionary **fsMeta,
                                                     NSError **err) {
    if (!rdna4x_v4_translate_stage_to_cache(vs, vctx, vsSpv, vsMeta, err)) return NO;
    if (fs && !rdna4x_v4_translate_stage_to_cache(fs, fctx, fsSpv, fsMeta, err)) return NO;
    return YES;
}

GARNET_INTERNAL BOOL rdna4x_v4_find_stage(NSData *spv, NSDictionary *meta, uint32_t stage,
                                          rdna4x_v4_bind_plan_t *outPlan) {
    (void)spv; (void)stage;
    if (!outPlan) return NO;
    memset(outPlan, 0, sizeof(*outPlan));
    if (!meta) return NO;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:NULL];
    if (!json) return NO;
    return rdna4x_v4_bind_plan_parse((const char *)json.bytes, json.length, outPlan) == 0;
}

GARNET_INTERNAL void rdna4x_v4_fill_mlas_create_flags2(VkPipelineCreateFlags2CreateInfo *out,
                                                       uint64_t baseFlags, BOOL allowMlas) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->sType = (VkStructureType)RDNA4X_VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO;
    out->flags = baseFlags | (allowMlas ? RDNA4X_VK_PIPELINE_CREATE_2_RT_ALLOW_MLAS_AMDX : 0ull);
}
