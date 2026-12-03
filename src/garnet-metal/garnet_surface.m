/*
 * garnet_surface.m - Production ObjC ABI shell over core/gm_surface_display:
 * WindowServer OPTIMAL VRAM surface pool (gm_vram_surf_cache_t), Tier 2 opt-in
 * Shared VRAM Shadow consumer (selectors 44/45 with 50 ms quiescence & capture
 * exclusion fallback), IOSurface import & linear VkImage cache (gm_impcache_t),
 * resource ledger (gm_ledger_t), multi-slot display flip state machine
 * (gm_dispflip_t), and adaptive Present Hold.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_resources_internal.h"
#include "GarnetNativeABI.h"
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <pthread.h>

typedef VkResult (*gm_radv_import_shadow_bo_fn)(VkDevice device,
                                                uint32_t bo_handle,
                                                uint64_t bo_size,
                                                VkDeviceMemory *out_mem);

typedef struct {
    bool           occupied;
    uint32_t       bo_handle;
    VkImage        img;
    VkDeviceMemory mem;
} gm_shadow_import_slot_t;

static gm_vram_surf_cache_t    g_vsCache;
static gm_impcache_t           g_impCache;
static gm_ledger_t             g_ledger;
static gm_dispflip_t           g_dispFlip;
static pthread_mutex_t         g_surfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t         g_shadowIoMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t          g_surfOnce = PTHREAD_ONCE_INIT;
static io_connect_t            g_shadowConn = IO_OBJECT_NULL;
static bool                    g_shadowConnTried = false;
static uint32_t                g_shadowInfoFlags = 0u;
static uint32_t                g_shadowVramPressure = 0u;
static gm_radv_import_shadow_bo_fn g_radvImportShadowBo = NULL;
static gm_shadow_import_slot_t g_shadowImports[GM_VS_CACHE_CAP];

static io_connect_t gm_shadow_ensure_conn_locked(void) {
    if (g_shadowConn != IO_OBJECT_NULL) return g_shadowConn;
    if (g_shadowConnTried) return IO_OBJECT_NULL;
    g_shadowConnTried = true;

    static const char *const kServices[] = { "GarnetDriver", "GarnetAccelerator" };
    io_connect_t conn = IO_OBJECT_NULL;
    for (size_t i = 0u; i < 2u && conn == IO_OBJECT_NULL; ++i) {
        io_service_t svc = IOServiceGetMatchingService(0, IOServiceMatching(kServices[i]));
        if (svc == IO_OBJECT_NULL) continue;
        io_connect_t cand = IO_OBJECT_NULL;
        kern_return_t kr = IOServiceOpen(svc, mach_task_self(), GARNETN_UC_TYPE, &cand);
        IOObjectRelease(svc);
        if (kr == KERN_SUCCESS && cand != IO_OBJECT_NULL) {
            conn = cand;
        }
    }
    if (conn == IO_OBJECT_NULL) return IO_OBJECT_NULL;

    uint64_t helloIn[2] = { RDNA4N_ABI_VERSION, RDNA4N_HELLO_F_MINOR };
    uint64_t helloOut[4] = { 0, 0, 0, 0 };
    uint32_t helloOutCnt = 4u;
    kern_return_t kr = IOConnectCallScalarMethod(conn, RDNA4N_SEL_HELLO,
                                                 helloIn, 2u, helloOut, &helloOutCnt);
    if (kr != KERN_SUCCESS || helloOutCnt < 4u ||
        (uint32_t)(helloOut[0] & 0xFFFFu) != RDNA4N_ABI_VERSION ||
        helloOut[3] > 15ull) {
        IOServiceClose(conn);
        return IO_OBJECT_NULL;
    }

    struct rdna4n_info info;
    memset(&info, 0, sizeof(info));
    size_t infoSz = sizeof(info);
    kr = IOConnectCallStructMethod(conn, RDNA4N_SEL_QUERYINFO,
                                   NULL, 0u, &info, &infoSz);
    if (kr != KERN_SUCCESS || infoSz != sizeof(info) ||
        (info.flags & RDNA4N_CAP_IOSURF_SHADOW) == 0u) {
        IOServiceClose(conn);
        return IO_OBJECT_NULL;
    }
    g_shadowInfoFlags = info.flags;
    g_shadowVramPressure = (info.flags & RDNA4N_CAP_VRAM_PRESSURE)
                               ? info.vram_pressure_level
                               : RDNA4N_VRAM_PRESSURE_NORMAL;

    g_shadowConn = conn;
    return g_shadowConn;
}

static int gm_shadow_io_seed(void *ctx,
                             const struct garnet_iosurf_shadow_seed_in *in,
                             struct garnet_iosurf_shadow_seed_out *out) {
    (void)ctx;
    if (!in || !out) return (int)kIOReturnBadArgument;
    pthread_mutex_lock(&g_shadowIoMu);
    io_connect_t conn = gm_shadow_ensure_conn_locked();
    if (conn == IO_OBJECT_NULL) {
        pthread_mutex_unlock(&g_shadowIoMu);
        return (int)kIOReturnNotReady;
    }
    size_t outSz = sizeof(*out);
    kern_return_t kr = IOConnectCallStructMethod(conn, RDNA4N_SEL_IOSURF_SHADOW_SEED,
                                                 in, sizeof(*in), out, &outSz);
    pthread_mutex_unlock(&g_shadowIoMu);
    if (kr != KERN_SUCCESS) return (int)kr;
    return (outSz == sizeof(*out)) ? 0 : (int)kIOReturnIPCError;
}

static int gm_shadow_io_bind(void *ctx,
                             const struct garnet_iosurf_shadow_bind_in *in,
                             struct garnet_iosurf_shadow_bind_out *out) {
    (void)ctx;
    if (!in || !out) return (int)kIOReturnBadArgument;
    pthread_mutex_lock(&g_shadowIoMu);
    io_connect_t conn = gm_shadow_ensure_conn_locked();
    if (conn == IO_OBJECT_NULL) {
        pthread_mutex_unlock(&g_shadowIoMu);
        return (int)kIOReturnNotReady;
    }
    size_t outSz = sizeof(*out);
    kern_return_t kr = IOConnectCallStructMethod(conn, RDNA4N_SEL_IOSURF_SHADOW_BIND,
                                                 in, sizeof(*in), out, &outSz);
    pthread_mutex_unlock(&g_shadowIoMu);
    if (kr != KERN_SUCCESS) return (int)kr;
    return (outSz == sizeof(*out)) ? 0 : (int)kIOReturnIPCError;
}

static VkResult gm_shadow_import_bo(void *ctx,
                                    uint32_t bo_handle,
                                    uint64_t bo_size,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t mtl_fmt,
                                    VkImage *out_img) {
    (void)ctx;
    if (out_img) *out_img = VK_NULL_HANDLE;
    if (!RDNA4R.ok || bo_handle == 0u || bo_size == 0u || !out_img) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    if (!g_radvImportShadowBo) {
        g_radvImportShadowBo = (gm_radv_import_shadow_bo_fn)dlsym(
            RTLD_DEFAULT, "radv_darwin_import_shadow_bo");
    }
    if (!g_radvImportShadowBo || !RDNA4R.coreDev.vk.create_image ||
        !RDNA4R.coreDev.vk.bind_image_memory) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    const RDNA4Fmt *fmt = rdna4_fmt(mtl_fmt);
    if (!fmt || fmt->blockDim != 1u || gm_fmt_is_depth_stencil(mtl_fmt)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = g_radvImportShadowBo(RDNA4R.dev, bo_handle, bo_size, &mem);
    if (r != VK_SUCCESS || mem == VK_NULL_HANDLE) {
        return (r != VK_SUCCESS) ? r : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt->vk,
        .extent = { width, height, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    r = RDNA4R.coreDev.vk.create_image(RDNA4R.dev, &ici, NULL, &img);
    if (r != VK_SUCCESS) {
        if (RDNA4R.coreDev.vk.free_memory) {
            RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, mem, NULL);
        }
        return r;
    }
    r = RDNA4R.coreDev.vk.bind_image_memory(RDNA4R.dev, img, mem, 0u);
    if (r != VK_SUCCESS) {
        if (RDNA4R.coreDev.vk.destroy_image) {
            RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, img, NULL);
        }
        if (RDNA4R.coreDev.vk.free_memory) {
            RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, mem, NULL);
        }
        return r;
    }

    pthread_mutex_lock(&g_surfMu);
    bool stored = false;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (!g_shadowImports[i].occupied) {
            g_shadowImports[i].occupied = true;
            g_shadowImports[i].bo_handle = bo_handle;
            g_shadowImports[i].img = img;
            g_shadowImports[i].mem = mem;
            stored = true;
            break;
        }
    }
    pthread_mutex_unlock(&g_surfMu);
    if (!stored) {
        if (RDNA4R.coreDev.vk.destroy_image) {
            RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, img, NULL);
        }
        if (RDNA4R.coreDev.vk.free_memory) {
            RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, mem, NULL);
        }
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    *out_img = img;
    return VK_SUCCESS;
}

static void gm_shadow_release_img(void *ctx, uint32_t bo_handle, VkImage img) {
    (void)ctx;
    if (img == VK_NULL_HANDLE) return;

    VkDeviceMemory mem = VK_NULL_HANDLE;
    pthread_mutex_lock(&g_surfMu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (g_shadowImports[i].occupied && g_shadowImports[i].img == img &&
            (bo_handle == 0u || g_shadowImports[i].bo_handle == bo_handle)) {
            mem = g_shadowImports[i].mem;
            memset(&g_shadowImports[i], 0, sizeof(g_shadowImports[i]));
            break;
        }
    }
    pthread_mutex_unlock(&g_surfMu);

    if (RDNA4R.ok) {
        if (RDNA4R.coreDev.vk.destroy_image) {
            RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, img, NULL);
        }
        if (mem != VK_NULL_HANDLE && RDNA4R.coreDev.vk.free_memory) {
            RDNA4R.coreDev.vk.free_memory(RDNA4R.dev, mem, NULL);
        }
    }
}

static void gm_surface_init_once(void) {
    bool isWs = rdna4_is_ws() ? true : false;
    bool vsKill = (access("/private/tmp/garnet-no-vram-surf", F_OK) == 0);
    gm_vs_cache_init(&g_vsCache, &RDNA4R.coreDev, &RDNA4P.core, isWs, vsKill);

    /* Tier 2 Shared VRAM Shadow consumer: strictly opt-in (default OFF; ABI 2.0 multi-consumer). */
    const char *presentModeEnv = getenv("GARNET_WSI_PRESENT_MODE");
    const char *consumerEnv = getenv("GARNET_WSI_VRAM_SHADOW_CONSUMER");
    const char *forceDramEnv = getenv("GARNET_WSI_FORCE_DRAM_SYNC");
    const bool forceDram = gm_vs_force_dram_sync_active(forceDramEnv);
    const bool multiConsCap = RDNA4R.grntProbe.has_iosurf_multi_cons ||
                              ((g_shadowInfoFlags & RDNA4N_CAP_IOSURF_MULTI_CONS) != 0u);
    const bool explicitOptIn = (presentModeEnv && strcmp(presentModeEnv, "vram-shadow") == 0) ||
                               (consumerEnv && strcmp(consumerEnv, "1") == 0);
    const bool shadowOn = gm_vs_shadow_consumer_enabled(isWs, vsKill, presentModeEnv,
                                                        consumerEnv, forceDramEnv) ||
                          (!isWs && !vsKill && multiConsCap && !forceDram && explicitOptIn);
    gm_vs_shadow_ops_t shadowOps = {
        .ctx = NULL,
        .shadow_seed = gm_shadow_io_seed,
        .shadow_bind = gm_shadow_io_bind,
        .import_shadow_bo = gm_shadow_import_bo,
        .release_shadow_img = gm_shadow_release_img,
    };
    gm_vs_cache_configure_shadow_v2(&g_vsCache, shadowOn, multiConsCap, forceDram, &shadowOps);
    gm_vs_cache_set_vram_pressure(&g_vsCache,
                                  RDNA4R.vramPressure.supported
                                      ? RDNA4R.vramPressure.level
                                      : g_shadowVramPressure);

    gm_impcache_init(&g_impCache, &RDNA4R.coreDev, isWs, 0u);
    gm_ledger_init(&g_ledger);
    gm_dispflip_init(&g_dispFlip, 4u);
}

static bool gm_surface_readback_opt_to_ios(const gm_vram_surf_entry_t *e) {
    if (!e || !e->iosurface_id || e->opt_img == VK_NULL_HANDLE || !RDNA4R.ok) return false;
    IOSurfaceRef surf = IOSurfaceLookup(e->iosurface_id);
    if (!surf) return false;
    const RDNA4Fmt *f = rdna4_fmt(e->mtl_fmt);
    if (!f) { CFRelease(surf); return false; }

    const size_t np = IOSurfaceGetPlaneCount(surf);
    const BOOL multi = (np > 0u);
    const size_t surfW = multi ? IOSurfaceGetWidthOfPlane(surf, 0u) : IOSurfaceGetWidth(surf);
    const size_t surfH = multi ? IOSurfaceGetHeightOfPlane(surf, 0u) : IOSurfaceGetHeight(surf);
    const size_t bpr = multi ? IOSurfaceGetBytesPerRowOfPlane(surf, 0u) : IOSurfaceGetBytesPerRow(surf);
    const size_t w = e->width ? (size_t)e->width : surfW;
    const size_t h = e->height ? (size_t)e->height : surfH;
    const size_t tightRow = w * (size_t)f->bpp;
    const BOOL alignedRow = (f->bpp > 0u && bpr >= tightRow && (bpr % f->bpp) == 0u);
    const size_t stgBpr = alignedRow ? bpr : tightRow;
    const size_t total = stgBpr * h;
    if (!total || !f->bpp || !w || !h || bpr < tightRow || h > surfH) { CFRelease(surf); return false; }

    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:nil length:total
                                                   options:MTLResourceStorageModeShared
                                                     bytes:NULL noCopy:NO readOnly:NO heap:nil];
    if (!stg || stg->_buf == VK_NULL_HANDLE || !stg->_ptr) {
        CFRelease(surf);
        return false;
    }

    const uint32_t rowPixels = (uint32_t)(stgBpr / f->bpp);
    BOOL copied = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e->opt_img,
            .subresourceRange = {
                .aspectMask = f->barrierAspect,
                .baseMipLevel = 0u, .levelCount = 1u,
                .baseArrayLayer = 0u, .layerCount = 1u,
            },
        };
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0u, 0u, NULL, 0u, NULL, 1u, &toSrc);
        }
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = rowPixels,
            .bufferImageHeight = (uint32_t)h,
            .imageSubresource = {
                .aspectMask = f->barrierAspect,
                .mipLevel = 0u, .baseArrayLayer = 0u, .layerCount = 1u,
            },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { (uint32_t)w, (uint32_t)h, 1u },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, e->opt_img,
                                                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                       stg->_buf, 1u, &bic);
        }
        VkImageMemoryBarrier toGen = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = e->opt_img,
            .subresourceRange = {
                .aspectMask = f->barrierAspect,
                .baseMipLevel = 0u, .levelCount = 1u,
                .baseArrayLayer = 0u, .layerCount = 1u,
            },
        };
        if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
            RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                0u, 0u, NULL, 0u, NULL, 1u, &toGen);
        }
        rdna4_host_visibility_barrier(cmd);
    }, NULL);

    bool ok = false;
    if (copied && IOSurfaceLock(surf, 0, NULL) == kIOReturnSuccess) {
        void *dst = multi ? IOSurfaceGetBaseAddressOfPlane(surf, 0u) : IOSurfaceGetBaseAddress(surf);
        if (dst) {
            if (alignedRow) {
                memcpy(dst, stg->_ptr, total);
            } else {
                const uint8_t *srcRows = (const uint8_t *)stg->_ptr;
                uint8_t *dstRows = (uint8_t *)dst;
                for (size_t y = 0u; y < h; ++y) {
                    memcpy(dstRows + y * bpr, srcRows + y * stgBpr, tightRow);
                }
            }
            ok = true;
        }
        IOSurfaceUnlock(surf, 0, NULL);
    }
    CFRelease(surf);
    return ok;
}

static void gm_surface_flush_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    (void)ctx;
    if (e && e->dirty_for_ios) {
        (void)gm_surface_readback_opt_to_ios(e);
    }
}

/* Honest shadow writeback callback: returns true ONLY when VRAM->DRAM copy actually completed
 * so gm_vs_cache_flush_shadow_idle() never falsely reports DRAM_SYNCED to the kernel. */
static bool gm_surface_shadow_flush_cb(void *ctx, const gm_vram_surf_entry_t *e) {
    (void)ctx;
    return gm_surface_readback_opt_to_ios(e);
}

static void gm_surface_attach_opt_img(RDNA4Texture *tex, VkImage optImg, uint64_t vsId) {
    tex->_vsId = vsId;
    if (optImg == VK_NULL_HANDLE) return;
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    if (!f) return;

    tex->_img = optImg;
    tex->_vsOwned = YES;
    if (tex->_view != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_image_view) {
        RDNA4R.coreDev.vk.destroy_image_view(RDNA4R.dev, tex->_view, NULL);
        tex->_view = VK_NULL_HANDLE;
    }
    VkImageViewCreateInfo vci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = optImg,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = f->vk,
        .components = rdna4_view_map(f, tex->_swz),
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

GARNET_INTERNAL BOOL rdna4_vs_try_bind(RDNA4Texture *tex, const char *callerSym) {
    if (!tex || !tex->_ios || !RDNA4R.ok) return NO;
    pthread_once(&g_surfOnce, gm_surface_init_once);

    const uint64_t nowNs = rdna4_now();
    VkImage optImg = VK_NULL_HANDLE;
    uint64_t vsId = 0ull;

    if (gm_vs_caller_is_capture(callerSym)) {
        /* Guardrail #4: Evict & UNBIND any cached read-only shadow for this IOSurface
         * before falling back to the DRAM IOSurface path for capture/SCStream callers. */
        uint64_t unusedSeed = 0ull;
        (void)gm_vs_cache_try_bind_shadow(&g_vsCache, tex->_iosId,
                                          (uint32_t)tex->_w, (uint32_t)tex->_h,
                                          (uint32_t)tex->_pf, callerSym, nowNs,
                                          &optImg, &vsId, &unusedSeed);
        if (g_vsCache.shadow_consumer_enabled) {
            (void)gm_vs_cache_flush_shadow_idle(&g_vsCache, nowNs, true,
                                                gm_surface_shadow_flush_cb, NULL);
        }
        return NO;
    }

    /* Opt-in Tier 2 WindowServer read-only VRAM shadow path (default OFF unless enabled). */
    if (g_vsCache.shadow_consumer_enabled && !g_vsCache.shadow_force_dram_sync) {
        uint64_t shadowSeed = 0ull;
        VkResult sr = gm_vs_cache_try_bind_shadow(&g_vsCache, tex->_iosId,
                                                  (uint32_t)tex->_w, (uint32_t)tex->_h,
                                                  (uint32_t)tex->_pf, callerSym, nowNs,
                                                  &optImg, &vsId, &shadowSeed);
        if (sr == VK_SUCCESS && vsId != 0ull && optImg != VK_NULL_HANDLE) {
            gm_surface_attach_opt_img(tex, optImg, vsId);
            return YES;
        }
    }

    /* Unbacked WindowServer VRAM pool has no initial IOSurface upload or per-commit writeback
     * and allocates R8_UNORM for A8Unorm; keep strictly opt-in and writable-only so read-only
     * shadow/window IOSurfaces use coherent zero-copy linear import or seed-tracked Path 3. */
    const char *wsVramEnv = garnet_getenv("GARNET_WS_VRAM_SURF", NULL);
    const BOOL wantWrite = ((tex->_usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0);
    if (!wantWrite || !wsVramEnv || strcmp(wsVramEnv, "1") != 0 || tex->_pf == MTLPixelFormatA8Unorm) {
        return NO;
    }

    VkResult r = gm_vs_cache_observe_and_bind(&g_vsCache, tex->_iosId,
                                              (uint32_t)tex->_w, (uint32_t)tex->_h,
                                              (uint32_t)tex->_pf, callerSym,
                                              nowNs, &optImg, &vsId);
    if (r != VK_SUCCESS || vsId == 0ull || optImg == VK_NULL_HANDLE) return NO;

    gm_surface_attach_opt_img(tex, optImg, vsId);
    return YES;
}

GARNET_INTERNAL void rdna4_vs_put(uint64_t vsId) {
    if (!vsId) return;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    gm_vs_cache_put(&g_vsCache, vsId);
}

GARNET_INTERNAL void rdna4_vs_wait_flush_done(uint64_t vsId) {
    (void)vsId;
    pthread_once(&g_surfOnce, gm_surface_init_once);
    const uint64_t nowNs = rdna4_now();
    /* Guardrail #4: Respect live lastSubmitNs + 50 ms quiescence for background shadow flush. */
    (void)gm_vs_cache_flush_shadow_idle(&g_vsCache, nowNs, false,
                                        gm_surface_shadow_flush_cb, NULL);
    (void)gm_vs_cache_flush_idle(&g_vsCache, nowNs + GM_VS_IDLE_FLUSH_NS,
                                 gm_surface_flush_cb, NULL);
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire_hostptr(uint32_t sid, uint32_t plane,
                                                  void *hostBase, size_t hostAllocBytes,
                                                  uint32_t w, uint32_t h,
                                                  uint32_t mtlFmt, uint32_t bpr,
                                                  VkImage *imgOut, VkDeviceMemory *memOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !sid || !hostBase || (((uintptr_t)hostBase & 4095u) != 0u)) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.coreDev.feats.external_memory_host || !vk->create_image ||
        !vk->get_mem_host_ptr_props || !vk->allocate_memory || !vk->bind_image_memory) {
        return NO;
    }
    pthread_once(&g_surfOnce, gm_surface_init_once);

    gm_imp_key_t key = {
        .iosurface_id = sid,
        .width = w,
        .height = h,
        .mtl_fmt = mtlFmt,
        .bytes_per_row = bpr,
        .plane = plane,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    bool inited = false;
    if (gm_impcache_lookup(&g_impCache, &key, rdna4_now(), &mem, &img, &inited)) {
        if (img != VK_NULL_HANDLE && mem != VK_NULL_HANDLE) {
            if (imgOut) *imgOut = img;
            if (memOut) *memOut = mem;
            return YES;
        }
    }

    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    if (!f) return NO;

    VkExternalMemoryImageCreateInfo extImg = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &extImg,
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
    if (vk->create_image(RDNA4R.dev, &ici, NULL, &img) != VK_SUCCESS) return NO;

    /* Verify linear subresource layout matches the IOSurface plane pitch & zero offset exactly;
     * otherwise reject so caller falls back safely to Path 3 (OPTIMAL VRAM + staging). */
    if (!vk->get_image_subresource_layout) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    VkImageSubresource subres = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .mipLevel = 0u,
        .arrayLayer = 0u,
    };
    VkSubresourceLayout subLayout = { 0 };
    vk->get_image_subresource_layout(RDNA4R.dev, img, &subres, &subLayout);
    if (subLayout.offset != 0u || (bpr != 0u && subLayout.rowPitch != (VkDeviceSize)bpr)) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);
    const VkDeviceSize alignedAlloc = (VkDeviceSize)((mr.size + 4095u) & ~4095ull);
    if (alignedAlloc == 0u || (hostAllocBytes > 0u && alignedAlloc > ((hostAllocBytes + 4095u) & ~4095ull))) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    VkMemoryHostPointerPropertiesEXT hp = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
    };
    if (vk->get_mem_host_ptr_props(RDNA4R.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                   hostBase, &hp) != VK_SUCCESS) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits & hp.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
    if (mt < 0) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    VkImportMemoryHostPointerInfoEXT imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = hostBase,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &imp,
        .allocationSize = alignedAlloc,
        .memoryTypeIndex = (uint32_t)mt,
    };
    if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem) != VK_SUCCESS ||
        vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    if (!gm_impcache_insert(&g_impCache, &key, mem, img, rdna4_now())) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        return NO;
    }
    if (imgOut) *imgOut = img;
    if (memOut) *memOut = mem;
    return YES;
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire(uint32_t sid, uint32_t w, uint32_t h,
                                          uint32_t mtlFmt, uint32_t bpr,
                                          VkImage *imgOut, VkDeviceMemory *memOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !sid) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_image || !vk->allocate_memory || !vk->bind_image_memory) return NO;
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
        if (img != VK_NULL_HANDLE && mem != VK_NULL_HANDLE) {
            if (imgOut) *imgOut = img;
            if (memOut) *memOut = mem;
            return YES;
        }
    }

    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    if (!f) return NO;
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
    if (vk->create_image(RDNA4R.dev, &ici, NULL, &img) != VK_SUCCESS)
        return NO;

    /* Always allocate and bind valid HOST_VISIBLE memory before caching or returning. */
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);
    int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
    if (mt < 0) mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mt < 0 || mr.size == 0u) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem) != VK_SUCCESS ||
        vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    if (!gm_impcache_insert(&g_impCache, &key, mem, img, rdna4_now())) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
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
    /* Record live WindowServer submit timestamp so Guardrail #4 enforces 50 ms quiescence. */
    gm_vs_cache_note_submit(&g_vsCache, nowNs);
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
