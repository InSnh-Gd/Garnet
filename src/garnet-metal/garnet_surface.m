/*
 * garnet_surface.m - Production ObjC ABI shell over core/gm_surface_display:
 * WindowServer OPTIMAL VRAM surface pool (gm_vram_surf_cache_t), IOSurface import
 * & linear VkImage cache (gm_impcache_t), resource ledger (gm_ledger_t),
 * multi-slot display flip state machine (gm_dispflip_t), and adaptive Present Hold.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include <IOSurface/IOSurface.h>
#include <pthread.h>

static gm_vram_surf_cache_t g_vsCache;
static gm_impcache_t        g_impCache;
static gm_ledger_t          g_ledger;
static gm_dispflip_t        g_dispFlip;
static pthread_mutex_t      g_surfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t       g_surfOnce = PTHREAD_ONCE_INIT;

static void gm_surface_init_once(void) {
    bool isWs = rdna4_is_ws() ? true : false;
    bool vsKill = (access("/private/tmp/garnet-no-vram-surf", F_OK) == 0);
    gm_vs_cache_init(&g_vsCache, &RDNA4R.coreDev, &RDNA4P.core, isWs, vsKill);
    gm_impcache_init(&g_impCache, &RDNA4R.coreDev, isWs, 0u);
    gm_ledger_init(&g_ledger);
    gm_dispflip_init(&g_dispFlip, 4u);
}

static void gm_surface_flush_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    (void)ctx;
    (void)e;
}

GARNET_INTERNAL BOOL rdna4_vs_try_bind(RDNA4Texture *tex, const char *callerSym) {
    if (!tex || !tex->_ios || !RDNA4R.ok) return NO;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    if (gm_vs_caller_is_capture(callerSym)) return NO;

    VkImage optImg = VK_NULL_HANDLE;
    uint64_t vsId = 0ull;
    VkResult r = gm_vs_cache_observe_and_bind(&g_vsCache, tex->_iosId,
                                              (uint32_t)tex->_w, (uint32_t)tex->_h,
                                              (uint32_t)tex->_pf, callerSym,
                                              rdna4_now(), &optImg, &vsId);
    if (r != VK_SUCCESS || vsId == 0ull) return NO;

    tex->_vsId = vsId;
    if (optImg != VK_NULL_HANDLE) {
        const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
        if (f) {
            tex->_img = optImg;
            if (tex->_view != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_image_view) {
                RDNA4R.coreDev.vk.destroy_image_view(RDNA4R.dev, tex->_view, NULL);
            }
            VkImageViewCreateInfo vci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = optImg,
                .viewType = VK_IMAGE_VIEW_TYPE_2D,
                .format = f->vk,
                .subresourceRange = {
                    .aspectMask = f->viewAspect,
                    .baseMipLevel = 0u,
                    .levelCount = 1u,
                    .baseArrayLayer = 0u,
                    .layerCount = 1u,
                },
            };
            (void)rdna4_create_image_view(&vci, 0u, 0u, f, &tex->_view);
        }
    }
    return YES;
}

GARNET_INTERNAL void rdna4_vs_put(uint64_t vsId) {
    if (!vsId) return;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    gm_vs_cache_mark_dirty(&g_vsCache, vsId, rdna4_now());
}

GARNET_INTERNAL void rdna4_vs_wait_flush_done(uint64_t vsId) {
    (void)vsId;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    (void)gm_vs_cache_flush_idle(&g_vsCache, rdna4_now() + GM_VS_IDLE_FLUSH_NS,
                                 gm_surface_flush_cb, NULL);
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire(uint32_t sid, uint32_t w, uint32_t h,
                                          uint32_t mtlFmt, uint32_t bpr,
                                          VkImage *imgOut, VkDeviceMemory *memOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !sid) return NO;
    pthread_once(&g_surfOnce, gm_surface_init_once);

    gm_imp_key_t key = {
        .iosurface_id = sid,
        .width = w,
        .height = h,
        .mtl_fmt = mtlFmt,
        .bytes_per_row = bpr,
        .plane = 0u,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    bool inited = false;
    if (gm_impcache_lookup(&g_impCache, &key, rdna4_now(), &mem, &img, &inited)) {
        if (imgOut) *imgOut = img;
        if (memOut) *memOut = mem;
        return YES;
    }

    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    if (!f || !RDNA4R.coreDev.vk.create_image) return NO;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = { w ? w : 1u, h ? h : 1u, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED,
    };
    if (RDNA4R.coreDev.vk.create_image(RDNA4R.dev, &ici, NULL, &img) != VK_SUCCESS)
        return NO;
    if (!gm_impcache_insert(&g_impCache, &key, mem, img, rdna4_now())) {
        if (RDNA4R.coreDev.vk.destroy_image) RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    if (imgOut) *imgOut = img;
    if (memOut) *memOut = mem;
    return YES;
}

GARNET_INTERNAL void rdna4_linimg_release(VkDeviceMemory mem) {
    if (mem == VK_NULL_HANDLE) return;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    gm_impcache_unref(&g_impCache, mem, rdna4_now());
}

GARNET_INTERNAL void rdna4_linimg_flush(void) {
    pthread_once(&g_surfOnce, gm_surface_init_once);
    (void)gm_impcache_evict_idle(&g_impCache, rdna4_now() + GM_IMPCACHE_IDLE_NS);
}

GARNET_INTERNAL void rdna4_baseless_note(RDNA4Texture *tex) {
    if (!tex) return;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    pthread_mutex_lock(&g_surfMu);
    if (!gm_ledger_touch(&g_ledger, tex->_resUid)) {
        (void)gm_ledger_insert(&g_ledger, tex->_resUid, 1u, (uint64_t)(tex->_w * tex->_h * 4u));
    }
    pthread_mutex_unlock(&g_surfMu);
}

GARNET_INTERNAL BOOL rdna4_ios_touch(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                     BOOL inEnc, BOOL writable, void (^endPass)(void)) {
    (void)inEnc;
    if (!cb || !t) return YES;
    if (writable && t->_hostReadOnly) {
        [cb rdna4Fail:rdna4_err(61, @"read-only NoCopy IOSurface write rejected")];
        return NO;
    }
    if (writable) {
        if (endPass) endPass();
        [cb rdna4IOWritten:t];
        if (t->_vsId) rdna4_vs_put(t->_vsId);
    }
    return YES;
}

GARNET_INTERNAL void rdna4_ios_usek(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                    BOOL inEnc, BOOL writable, uint32_t workBits) {
    (void)workBits;
    (void)rdna4_ios_touch(cb, t, inEnc, writable, nil);
}

GARNET_INTERNAL void rdna4_present_iosurface(IOSurfaceRef surf, uint64_t presentSerial) {
    if (!surf) return;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    uint32_t sid = IOSurfaceGetID(surf);
    uint64_t nowNs = rdna4_now();
    gm_rect_t dmg = { 0, 0, (int32_t)IOSurfaceGetWidth(surf), (int32_t)IOSurfaceGetHeight(surf) };
    int slot = gm_dispflip_acquire_slot(&g_dispFlip, sid, presentSerial, &dmg);
    gm_dispflip_note_frame(&g_dispFlip, false, nowNs);
    if (slot >= 0) {
        if (g_dispFlip.hold_armed) {
            (void)gm_dispflip_present_hold_wait(&g_dispFlip, slot, g_dispFlip.hold_window_ns);
        }
        gm_dispflip_complete_slot(&g_dispFlip, slot);
    }
}
