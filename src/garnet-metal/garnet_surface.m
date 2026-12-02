/*
 * garnet_surface.m - Production ObjC ABI shell over core/gm_surface_display.
 * Manages WindowServer OPTIMAL hi-pool VRAM surface cache (with MUTABLE_FORMAT_BIT +
 * VkImageFormatListCreateInfo), linear VkImage reuse cache (2.0 s idle expiration),
 * baseless resource ledger tracking, and adaptive-hold IOSurface presentation.
 */
#include "garnet_metal_internal.h"
#include "core/gm_surface_display.h"
#include <IOSurface/IOSurface.h>
#include <execinfo.h>

static gm_vram_surf_pool_t g_vsPool;
static gm_imp_cache_t      g_linCache;
static gm_resource_ledger_t g_ledger;
static gm_dispflip_t       g_dispFlip;
static gm_present_hold_t   g_presentHold;
static pthread_mutex_t     g_surfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t      g_surfOnce = PTHREAD_ONCE_INIT;

static void gm_surf_init_once(void) {
    uint64_t cap = RDNA4R.coreDev.bar.vram_surf_cap ? RDNA4R.coreDev.bar.vram_surf_cap : GM_BAR_SMALL_CAP_BYTES;
    gm_vram_surf_pool_init(&g_vsPool, &RDNA4R.coreDev, &RDNA4P.core, cap);
    gm_imp_cache_init(&g_linCache, rdna4_is_ws() ? 64u : 32u);
    gm_ledger_init(&g_ledger);
    gm_dispflip_init(&g_dispFlip);
    gm_present_hold_init(&g_presentHold);
}

static BOOL gm_caller_is_capture(void) {
    void *bt[12];
    int n = backtrace(bt, 12);
    char **syms = backtrace_symbols(bt, n);
    if (!syms) return NO;
    const char *names[12];
    for (int i = 0; i < n; ++i) names[i] = syms[i];
    BOOL cap = gm_vs_caller_is_capture(names, (size_t)n) ? YES : NO;
    free(syms);
    return cap;
}

GARNET_INTERNAL BOOL rdna4_vs_try_bind(
    IOSurfaceRef s, void *base, size_t ialloc, size_t alloc, NSUInteger poff,
    NSUInteger w, NSUInteger h, size_t bpr, const RDNA4Fmt *fmt,
    NSUInteger mtlUsage, VkImageUsageFlags reqUse, VkFormatFeatureFlags offs,
    BOOL attOK, BOOL isDisp, BOOL hostReadOnly, const VkMemoryAllocateInfo *ma,
    VkImage *outImg, VkBuffer *outIbuf, uint64_t *outId) {
    (void)base; (void)ialloc; (void)alloc; (void)poff; (void)bpr;
    (void)mtlUsage; (void)offs; (void)ma;
    if (outImg) *outImg = VK_NULL_HANDLE;
    if (outIbuf) *outIbuf = VK_NULL_HANDLE;
    if (outId) *outId = 0ull;

    if (!s || !fmt || !rdna4_is_ws() || !attOK || isDisp || hostReadOnly) return NO;
    if (gm_caller_is_capture()) return NO;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_image) return NO;

    pthread_once(&g_surfOnce, gm_surf_init_once);
    uint32_t sid = IOSurfaceGetID(s);
    VkFormat viewFmts[2] = { fmt->vk, fmt->vk };
    uint32_t nFmts = 1u;
    if (fmt->vk == VK_FORMAT_B8G8R8A8_UNORM) {
        viewFmts[1] = VK_FORMAT_B8G8R8A8_SRGB;
        nFmts = 2u;
    } else if (fmt->vk == VK_FORMAT_R8G8B8A8_UNORM) {
        viewFmts[1] = VK_FORMAT_R8G8B8A8_SRGB;
        nFmts = 2u;
    }

    VkImageFormatListCreateInfo fmtList = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
        .viewFormatCount = nFmts,
        .pViewFormats = viewFmts,
    };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = (nFmts > 1u) ? &fmtList : NULL,
        .flags = (nFmts > 1u) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt->vk,
        .extent = { (uint32_t)w, (uint32_t)h, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = reqUse | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };

    VkImage img = VK_NULL_HANDLE;
    uint64_t id = 0ull;
    if (gm_vram_surf_pool_try_acquire(&g_vsPool, sid, (uint32_t)w, (uint32_t)h,
                                      fmt->vk, &ici, rdna4_now(), &img, &id) != VK_SUCCESS) {
        return NO;
    }
    if (outImg) *outImg = img;
    if (outId) *outId = id;
    return YES;
}

GARNET_INTERNAL void rdna4_vs_put(uint64_t surfId) {
    if (!surfId) return;
    pthread_once(&g_surfOnce, gm_surf_init_once);
    gm_vram_surf_pool_release(&g_vsPool, surfId, rdna4_now());
}

GARNET_INTERNAL void rdna4_vs_wait_flush_done(uint64_t surfId) {
    (void)surfId;
    pthread_once(&g_surfOnce, gm_surf_init_once);
    gm_vram_surf_pool_flush_idle(&g_vsPool, rdna4_now());
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire(uint32_t w, uint32_t h, VkFormat fmt, uint32_t pitch,
                                          VkImage *outImg, VkDeviceMemory *outMem) {
    if (outImg) *outImg = VK_NULL_HANDLE;
    if (outMem) *outMem = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !w || !h) return NO;
    pthread_once(&g_surfOnce, gm_surf_init_once);
    pthread_mutex_lock(&g_surfMu);
    uint64_t now = rdna4_now();
    gm_imp_cache_expire(&g_linCache, now);
    uint64_t imgH = 0, memH = 0;
    bool hit = gm_imp_cache_acquire(&g_linCache, w, h, (uint32_t)fmt, pitch, now, &imgH, &memH);
    pthread_mutex_unlock(&g_surfMu);
    if (hit && imgH != 0) {
        if (outImg) *outImg = (VkImage)(uintptr_t)imgH;
        if (outMem) *outMem = (VkDeviceMemory)(uintptr_t)memH;
        return YES;
    }
    return NO;
}

GARNET_INTERNAL void rdna4_linimg_release(VkImage img, VkDeviceMemory mem,
                                          uint32_t w, uint32_t h, VkFormat fmt, uint32_t pitch) {
    if (img == VK_NULL_HANDLE) return;
    pthread_once(&g_surfOnce, gm_surf_init_once);
    pthread_mutex_lock(&g_surfMu);
    uint64_t evImg = 0, evMem = 0;
    gm_imp_cache_release(&g_linCache, w, h, (uint32_t)fmt, pitch,
                         (uint64_t)(uintptr_t)img, (uint64_t)(uintptr_t)mem,
                         rdna4_now(), &evImg, &evMem);
    pthread_mutex_unlock(&g_surfMu);
    if (evImg && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_image) {
        RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, (VkImage)(uintptr_t)evImg, NULL);
    }
    if (evMem && RDNA4R.ok && RDNA4R.coreDev.vk.free_memory) {
        RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, (VkDeviceMemory)(uintptr_t)evMem, NULL);
    }
}

GARNET_INTERNAL void rdna4_linimg_flush(void) {
    pthread_once(&g_surfOnce, gm_surf_init_once);
    pthread_mutex_lock(&g_surfMu);
    gm_imp_cache_expire(&g_linCache, rdna4_now() + UINT64_C(10000000000));
    pthread_mutex_unlock(&g_surfMu);
}

GARNET_INTERNAL void rdna4_baseless_note(id obj) {
    if (!obj || ![obj isKindOfClass:RDNA4Texture.class]) return;
    RDNA4Texture *t = (RDNA4Texture *)obj;
    pthread_once(&g_surfOnce, gm_surf_init_once);
    pthread_mutex_lock(&g_surfMu);
    gm_ledger_insert(&g_ledger, t->_resUid, (uint64_t)t->_w * (uint64_t)t->_h * 4ull,
                     t->_iosId ? t->_iosId : 1u);
    pthread_mutex_unlock(&g_surfMu);
}

GARNET_INTERNAL void rdna4_present_iosurface(IOSurfaceRef surf, uint64_t presentSerial) {
    if (!surf) return;
    pthread_once(&g_surfOnce, gm_surf_init_once);
    uint32_t sid = IOSurfaceGetID(surf);
    pthread_mutex_lock(&g_surfMu);
    gm_present_hold_note_frame(&g_presentHold, false, rdna4_now());
    int slot = gm_dispflip_acquire(&g_dispFlip, sid, presentSerial);
    if (slot >= 0) {
        gm_dispflip_complete(&g_dispFlip, (uint32_t)slot);
    }
    pthread_mutex_unlock(&g_surfMu);
}
