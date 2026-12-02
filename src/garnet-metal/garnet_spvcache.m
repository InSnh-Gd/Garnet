/*
 * garnet_spvcache.m - Thin ObjC ABI shell over core/gm_shader_xlate memcache,
 * disk cache, shader-module creation, and WindowServer hot-swap watcher.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include "garnet_hotswap.h"

static gm_xlate_memcache_t g_spvMemCache;
static pthread_once_t      g_spvCacheOnce = PTHREAD_ONCE_INIT;

static void gm_spvcache_init_once(void) {
    gm_xlate_memcache_init(&g_spvMemCache, GM_XLATE_MEMCACHE_CAP);
}

GARNET_INTERNAL NSData *rdna4_spv_lookup_raw(NSString *sha, NSData **metaBytesOut) {
    if (metaBytesOut) *metaBytesOut = nil;
    if (!sha.length) return nil;
    pthread_once(&g_spvCacheOnce, gm_spvcache_init_once);
    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0u, metaLen = 0u;
    if (gm_xlate_memcache_get(&g_spvMemCache, sha.UTF8String,
                              &spv, &spvLen, &meta, &metaLen, NULL, 0u) == 1) {
        NSData *s = [NSData dataWithBytesNoCopy:spv length:spvLen freeWhenDone:YES];
        if (metaBytesOut && meta && metaLen) {
            *metaBytesOut = [NSData dataWithBytesNoCopy:meta length:metaLen freeWhenDone:YES];
        } else {
            free(meta);
        }
        return s;
    }
    return nil;
}

GARNET_INTERNAL NSData *rdna4_spv_lookup(NSString *sha, NSDictionary **metaOut) {
    if (metaOut) *metaOut = nil;
    NSData *mb = nil;
    NSData *spv = rdna4_spv_lookup_raw(sha, &mb);
    if (spv && mb.length && metaOut) {
        id parsed = [NSJSONSerialization JSONObjectWithData:mb options:0 error:NULL];
        if ([parsed isKindOfClass:NSDictionary.class]) *metaOut = (NSDictionary *)parsed;
    }
    return spv;
}

GARNET_INTERNAL void rdna4_spv_set(NSString *sha, NSData *spv, NSData *meta) {
    if (!sha.length || !spv.length) return;
    pthread_once(&g_spvCacheOnce, gm_spvcache_init_once);
    gm_xlate_memcache_put(&g_spvMemCache, sha.UTF8String,
                          (const uint8_t *)spv.bytes, spv.length,
                          meta ? (const uint8_t *)meta.bytes : NULL, meta ? meta.length : 0u);
}

GARNET_INTERNAL VkShaderModule rdna4_spv_module(NSData *spv, NSError **err) {
    if (!RDNA4R.ok || !spv.length || (spv.length & 3u) != 0u) {
        if (err) *err = rdna4_err(81, @"invalid SPIR-V module buffer");
        return VK_NULL_HANDLE;
    }
    VkShaderModuleCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spv.length,
        .pCode = (const uint32_t *)spv.bytes,
    };
    VkShaderModule mod = VK_NULL_HANDLE;
    VkResult r = vkCreateShaderModule(RDNA4R.dev, &ci, NULL, &mod);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(82, [NSString stringWithFormat:@"vkCreateShaderModule = %d", r]);
        return VK_NULL_HANDLE;
    }
    return mod;
}

GARNET_INTERNAL NSDictionary *rdna4_meta_for_spv(NSData *spv) {
    (void)spv;
    return nil;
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
