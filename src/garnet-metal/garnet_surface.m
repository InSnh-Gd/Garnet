/*
 * garnet_surface.m - Thin ObjC ABI shell over core/gm_surface_display.
 * Bridges IOSurface import caching, linear VkImage reuse, WindowServer OPTIMAL
 * VRAM surface caching (GFX12 DCC format lists + capture exclusion + 50 ms idle
 * flush), byte-range alias detection, and multi-slot scanout flip / Present Hold.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"

static gm_impcache_t       g_impCache;
static gm_vram_surf_cache_t g_vsCache;
static gm_dispflip_t       g_dispFlip;
static pthread_once_t      g_surfOnce = PTHREAD_ONCE_INIT;

static void gm_surface_init_once(void) {
    BOOL ws = rdna4_is_ws();
    const char *faultEnv = garnet_getenv("GARNET_TEST_IMPORT_FAIL_EVERY");
    uint32_t faultEvery = faultEnv ? (uint32_t)strtoul(faultEnv, NULL, 10) : 0u;
    gm_impcache_init(&g_impCache, &RDNA4R.coreDev, ws ? true : false, faultEvery);

    const char *vsEnv = garnet_getenv("GARNET_TEST_VRAM_SURF");
    bool vsKill = (vsEnv && strcmp(vsEnv, "0") == 0) ||
                  (access("/private/tmp/garnet-no-vram-surf", F_OK) == 0);
    gm_vs_cache_init(&g_vsCache, &RDNA4R.coreDev, &RDNA4P.core, ws ? true : false, vsKill);
    gm_dispflip_init(&g_dispFlip, 4u);
}

GARNET_INTERNAL VkResult rdna4_imp_get(IOSurfaceRef s, void *base, size_t ialloc,
                                       const VkMemoryAllocateInfo *ma,
                                       VkDeviceMemory *out, BOOL *hit) {
    (void)base;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    if (hit) *hit = NO;
    if (out) *out = VK_NULL_HANDLE;
    if (!s || !ma || !out) return VK_ERROR_INITIALIZATION_FAILED;

    gm_imp_key_t k = {
        .iosurface_id = IOSurfaceGetID(s),
        .width = (uint32_t)IOSurfaceGetWidth(s),
        .height = (uint32_t)IOSurfaceGetHeight(s),
        .bytes_per_row = (uint32_t)IOSurfaceGetBytesPerRow(s),
        .mtl_fmt = (uint32_t)ialloc,
    };
    VkImage img = VK_NULL_HANDLE;
    bool inited = false;
    if (gm_impcache_lookup(&g_impCache, &k, rdna4_now(), out, &img, &inited)) {
        if (hit) *hit = YES;
        return VK_SUCCESS;
    }
    VkResult r = rdna4_import_alloc(ma, out);
    if (r == VK_SUCCESS) {
        gm_impcache_insert(&g_impCache, &k, *out, VK_NULL_HANDLE, rdna4_now());
    }
    return r;
}

GARNET_INTERNAL void rdna4_imp_put(VkDeviceMemory mem) {
    pthread_once(&g_surfOnce, gm_surface_init_once);
    gm_impcache_unref(&g_impCache, mem, rdna4_now());
}

GARNET_INTERNAL BOOL rdna4_linimg_get(const rdna4li_key *k, VkImage *outImg, int *outInited) {
    (void)k;
    if (outImg) *outImg = VK_NULL_HANDLE;
    if (outInited) *outInited = 0;
    return NO;
}

GARNET_INTERNAL VkImage rdna4_linimg_add(const rdna4li_key *k, VkImage freshImg, int *outInited) {
    (void)k;
    if (outInited) *outInited = 0;
    return freshImg;
}

GARNET_INTERNAL void rdna4_linimg_mark_inited(VkImage img) { (void)img; }
GARNET_INTERNAL BOOL rdna4_linimg_is_inited(VkImage img) { (void)img; return NO; }
GARNET_INTERNAL void rdna4_linimg_put(VkImage img) { (void)img; }
GARNET_INTERNAL void rdna4_baseless_note(uint32_t id) { (void)id; }
GARNET_INTERNAL void rdna4_vs_wait_flush_done(uint64_t vsId) { (void)vsId; }
GARNET_INTERNAL void rdna4_vs_put(uint64_t vsId) { (void)vsId; }

GARNET_INTERNAL BOOL rdna4_vs_try_bind(IOSurfaceRef s, void *base, size_t ialloc, size_t alloc, NSUInteger poff,
                                       NSUInteger w, NSUInteger h, size_t bpr, const RDNA4Fmt *fmt,
                                       NSUInteger mtlUsage, VkImageUsageFlags reqUse, VkFormatFeatureFlags offs,
                                       BOOL attOK, BOOL isDisp, BOOL hostReadOnly, const VkMemoryAllocateInfo *ma,
                                       VkImage *outImg, VkBuffer *outIbuf, uint64_t *outId) {
    (void)base; (void)ialloc; (void)alloc; (void)poff; (void)bpr;
    (void)mtlUsage; (void)reqUse; (void)offs; (void)attOK; (void)isDisp; (void)ma;
    if (outImg) *outImg = VK_NULL_HANDLE;
    if (outIbuf) *outIbuf = VK_NULL_HANDLE;
    if (outId) *outId = 0ull;
    if (!s || !fmt || hostReadOnly) return NO;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    VkResult r = gm_vs_cache_observe_and_bind(&g_vsCache, IOSurfaceGetID(s),
                                              (uint32_t)w, (uint32_t)h, fmt->mtl,
                                              NULL, rdna4_now(), outImg, outId);
    return (r == VK_SUCCESS && outImg && *outImg != VK_NULL_HANDLE) ? YES : NO;
}
