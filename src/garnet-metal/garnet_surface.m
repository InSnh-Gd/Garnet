/*
 * garnet_surface.m - Production ObjC ABI shell over core/gm_surface_display:
 * WindowServer OPTIMAL VRAM surface pool (gm_vram_surf_cache_t), Tier 2 Full-BAR
 * Shared VRAM Shadow consumer (same-session RADV selectors 44/45 with atomic 64 B
 * bind metadata, GPU timeline fence cache, 50 ms quiescence & capture exclusion),
 * IOSurface import & linear VkImage cache (gm_impcache_t), resource ledger
 * (gm_ledger_t), multi-slot display flip state machine (gm_dispflip_t), and
 * adaptive Present Hold.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_resources_internal.h"
#include "GarnetNativeABI.h"
#include "garnet_scanout_flip_pure.h"
#include "garnet_hdr_pq.h"
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <errno.h>
#include <execinfo.h>
#include <pthread.h>
#include <unistd.h>

typedef int (*gm_radv_rdna4n_call_fn)(VkDevice device,
                                      uint32_t sel,
                                      const uint64_t *sin,
                                      uint32_t nsin,
                                      const void *stin,
                                      size_t stinsz,
                                      uint64_t *sout,
                                      uint32_t *nsout,
                                      void *stout,
                                      size_t *stoutsz);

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

static gm_vram_surf_cache_t       g_vsCache;
static gm_impcache_t              g_impCache;
static _Atomic bool               g_impCacheReady = false;
static gm_ledger_t                g_ledger;
static gm_dispflip_t              g_dispFlip;
static pthread_mutex_t            g_surfMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t            g_surfInitMu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic bool               g_surfBasicReady = false;
static _Atomic bool               g_surfReady = false;
static gm_radv_rdna4n_call_fn     g_radvRdna4nCall = NULL;
static gm_radv_import_shadow_bo_fn g_radvImportShadowBo = NULL;
static gm_shadow_import_slot_t    g_shadowImports[GM_VS_CACHE_CAP];
static gm_shadow_fence_cache_t    g_shadowFences;
static pthread_mutex_t            g_vsReadbackStgMu = PTHREAD_MUTEX_INITIALIZER;
static RDNA4Buffer               *g_vsReadbackStgBuf = nil;
static size_t                     g_vsReadbackStgCap = 0u;
static _Atomic uint64_t           g_vsCaptureActiveUntilNs = 0ull;

static void *gm_scanout_radv_dlhandle(void);
static BOOL  gm_surface_ensure_init(void);
static uint32_t gm_ws_classify_caller_flags(void);

#define GM_CALLER_DISP     (1u << 0)
#define GM_CALLER_HDR_PROC (1u << 1)
#define GM_CALLER_CAPTURE  (1u << 2)

static int gm_shadow_fence_import_cb(void *ctx, uint64_t token, VkSemaphore *outSem) {
    (void)ctx;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1 || !outSem)
        return -ENOSYS;
    return RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1(RDNA4R.dev, token, outSem);
}

static void gm_shadow_fence_destroy_cb(void *ctx, VkSemaphore sem) {
    (void)ctx;
    if (sem != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_semaphore) {
        RDNA4R.coreDev.vk.destroy_semaphore(RDNA4R.dev, sem, NULL);
    }
}

static VkSemaphore gm_shadow_fence_acquire(uint64_t token) {
    if (token == 0ull || !RDNA4R.ok) return VK_NULL_HANDLE;
    if (!gm_surface_ensure_init()) return VK_NULL_HANDLE;
    return gm_shadow_fence_cache_acquire(&g_shadowFences, token);
}

GARNET_INTERNAL void rdna4_shadow_fence_release(uint64_t exportToken) {
    if (exportToken == 0ull) return;
    if (!gm_surface_ensure_init()) return;
    gm_shadow_fence_cache_release(&g_shadowFences, exportToken);
}

GARNET_INTERNAL BOOL rdna4_ioaccel_res_sync_seed(RDNA4Texture *tex,
                                                 VkSemaphore *outWaitSem,
                                                 uint64_t *outWaitVal) {
    if (outWaitSem) *outWaitSem = VK_NULL_HANDLE;
    if (outWaitVal) *outWaitVal = 0ull;
    if (!tex) return NO;
    RDNA4Texture *root = tex;
    while (root && root->_parentTex) root = root->_parentTex;
    if (!root || !root->_ioAccelSharedVram || !root->_ios ||
        !root->_iosId || !root->_ioAccelResId || !RDNA4R.ok ||
        RDNA4R.dev == VK_NULL_HANDLE) {
        return NO;
    }
    if (!gm_surface_ensure_init() || !g_radvRdna4nCall) return NO;

    const uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(root->_ios);
    struct rdna4n_ioaccel_res_sync_in in;
    struct rdna4n_ioaccel_res_sync_out out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.op = RDNA4N_IOACCEL_SYNC_OP_SYNC_SEED;
    in.iosurface_id = root->_iosId;
    in.ioaccel_resource_id = root->_ioAccelResId;
    in.cur_seed = curSeed;

    size_t outSz = sizeof(out);
    int rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
                              NULL, 0u, &in, sizeof(in),
                              NULL, NULL, &out, &outSz);
    if (rc != 0 || outSz < sizeof(out) || out.status != RDNA4N_IOACCEL_RES_OK) {
        pthread_mutex_lock(&g_surfMu);
        if (root->_shadowWaitSem != VK_NULL_HANDLE && root->_shadowWaitVal != 0ull) {
            if (outWaitSem) *outWaitSem = root->_shadowWaitSem;
            if (outWaitVal) *outWaitVal = root->_shadowWaitVal;
        }
        pthread_mutex_unlock(&g_surfMu);
        return NO;
    }

    atomic_store_explicit(&root->_iosLastSeed, out.synced_seed, memory_order_release);

    uint64_t token = out.fence_export_token;
    uint64_t val = out.fence_value;
    if (token == 0ull || val == 0ull) {
        pthread_mutex_lock(&g_surfMu);
        if (root->_ioAccelSyncFenceToken != 0ull && root->_ioAccelSyncFenceVal != 0ull) {
            token = root->_ioAccelSyncFenceToken;
            val = root->_ioAccelSyncFenceVal;
        }
        pthread_mutex_unlock(&g_surfMu);
    }
    if (token != 0ull && val != 0ull) {
        VkSemaphore wsem = VK_NULL_HANDLE;
        pthread_mutex_lock(&g_surfMu);
        if (root->_shadowFenceHeld && root->_shadowFenceToken == token &&
            root->_shadowWaitSem != VK_NULL_HANDLE) {
            wsem = root->_shadowWaitSem;
            root->_shadowWaitVal = val;
            root->_shadowFenceValue = val;
            root->_ioAccelSyncFenceToken = token;
            root->_ioAccelSyncFenceVal = val;
            pthread_mutex_unlock(&g_surfMu);
        } else {
            pthread_mutex_unlock(&g_surfMu);
            wsem = gm_shadow_fence_acquire(token);
            if (wsem != VK_NULL_HANDLE) {
                uint64_t oldToken = 0ull;
                pthread_mutex_lock(&g_surfMu);
                if (root->_shadowFenceHeld && root->_shadowFenceToken != 0ull) {
                    oldToken = root->_shadowFenceToken;
                }
                root->_shadowFenceToken = token;
                root->_shadowFenceValue = val;
                root->_shadowWaitSem = wsem;
                root->_shadowWaitVal = val;
                root->_shadowFenceHeld = YES;
                root->_ioAccelSyncFenceToken = token;
                root->_ioAccelSyncFenceVal = val;
                pthread_mutex_unlock(&g_surfMu);
                if (oldToken != 0ull) {
                    rdna4_shadow_fence_release(oldToken);
                }
            }
        }
        if (wsem != VK_NULL_HANDLE) {
            if (outWaitSem) *outWaitSem = wsem;
            if (outWaitVal) *outWaitVal = val;
        }
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_ioaccel_res_publish_write(RDNA4Texture *tex,
                                                     uint32_t syncobjHandle,
                                                     uint64_t fenceValue) {
    if (!tex) return NO;
    RDNA4Texture *root = tex;
    while (root && root->_parentTex) root = root->_parentTex;
    if (!root || !root->_ioAccelSharedVram || !root->_ios ||
        !root->_iosId || !root->_ioAccelResId || !RDNA4R.ok ||
        RDNA4R.dev == VK_NULL_HANDLE) {
        return NO;
    }
    if (!gm_surface_ensure_init() || !g_radvRdna4nCall) return NO;

    const uint32_t curSeed = (uint32_t)IOSurfaceGetSeed(root->_ios);
    struct rdna4n_ioaccel_res_sync_in in;
    struct rdna4n_ioaccel_res_sync_out out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.op = RDNA4N_IOACCEL_SYNC_OP_PUBLISH_WRITE;
    in.iosurface_id = root->_iosId;
    in.ioaccel_resource_id = root->_ioAccelResId;
    in.cur_seed = curSeed;
    if (syncobjHandle != 0u && fenceValue != 0ull) {
        in.flags = RDNA4N_IOACCEL_SYNC_F_HAS_SYNCOBJ;
        in.syncobj_handle = syncobjHandle;
        in.fence_value = fenceValue;
    }

    size_t outSz = sizeof(out);
    int rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOACCEL_RES_SYNC_STATE,
                              NULL, 0u, &in, sizeof(in),
                              NULL, NULL, &out, &outSz);
    if (rc != 0 || outSz < sizeof(out) || out.status != RDNA4N_IOACCEL_RES_OK) {
        return NO;
    }

    atomic_store_explicit(&root->_iosLastSeed, out.synced_seed, memory_order_release);
    if (out.fence_export_token != 0ull && out.fence_value != 0ull) {
        pthread_mutex_lock(&g_surfMu);
        root->_ioAccelSyncFenceToken = out.fence_export_token;
        root->_ioAccelSyncFenceVal = out.fence_value;
        pthread_mutex_unlock(&g_surfMu);
    }
    return YES;
}

#define GM_SHADOW_NEG_CAP 128u

typedef struct {
    uint32_t sid;
    uint64_t gen;
} gm_shadow_neg_entry_t;

static pthread_mutex_t       g_shadowNegMu = PTHREAD_MUTEX_INITIALIZER;
static gm_shadow_neg_entry_t g_shadowNegCache[GM_SHADOW_NEG_CAP];

static int gm_shadow_io_seed(void *ctx,
                             const struct garnet_iosurf_shadow_seed_in *in,
                             struct garnet_iosurf_shadow_seed_out *out) {
    (void)ctx;
    if (!in || !out) return -EINVAL;
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE || !g_radvRdna4nCall) return -ENOSYS;
    const bool isQuery = (in->flags == GARNET_SHADOW_SEED_F_QUERY);
    const uint32_t slot = in->iosurface_id & (GM_SHADOW_NEG_CAP - 1u);
    uint32_t shadowActive = 0u;
    uint64_t shadowGen = 0ull;
    const bool hasShadowState = isQuery &&
        gm_seqno_page_shadow_state(&RDNA4R.seqnoPage, &shadowActive, &shadowGen);
    if (hasShadowState) {
        if (shadowActive == 0u) {
            memset(out, 0, sizeof(*out));
            return -ENOENT;
        }
        if (in->iosurface_id != 0u) {
            pthread_mutex_lock(&g_shadowNegMu);
            const bool negHit = (g_shadowNegCache[slot].sid == in->iosurface_id &&
                                 g_shadowNegCache[slot].gen == shadowGen);
            pthread_mutex_unlock(&g_shadowNegMu);
            if (negHit) {
                memset(out, 0, sizeof(*out));
                return -ENOENT;
            }
        }
    } else if (!isQuery && in->iosurface_id != 0u) {
        pthread_mutex_lock(&g_shadowNegMu);
        if (g_shadowNegCache[slot].sid == in->iosurface_id) {
            g_shadowNegCache[slot].sid = 0u;
            g_shadowNegCache[slot].gen = 0ull;
        }
        pthread_mutex_unlock(&g_shadowNegMu);
    }
    size_t outSz = sizeof(*out);
    int rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOSURF_SHADOW_SEED,
                              NULL, 0u, in, sizeof(*in),
                              NULL, NULL, out, &outSz);
    /* Stamp negative misses with pre-ioctl shadowGen only on definitive NOT_FOUND
     * (never on GARNET_SHADOW_OK); any bind/unbind bumps shadowGen immediately. */
    if (hasShadowState && in->iosurface_id != 0u &&
        (rc == -ENOENT || (outSz == sizeof(*out) && out->status == GARNET_SHADOW_ERR_NOT_FOUND))) {
        pthread_mutex_lock(&g_shadowNegMu);
        g_shadowNegCache[slot].sid = in->iosurface_id;
        g_shadowNegCache[slot].gen = shadowGen;
        pthread_mutex_unlock(&g_shadowNegMu);
    }
    if (rc != 0) return rc;
    return (outSz == sizeof(*out)) ? 0 : -EIO;
}

static int gm_shadow_io_bind(void *ctx,
                             const struct garnet_iosurf_shadow_bind_in *in,
                             gm_shadow_bind_out_v2_t *out) {
    (void)ctx;
    if (!in || !out) return -EINVAL;
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE || !g_radvRdna4nCall) return -ENOSYS;
    size_t outSz = sizeof(*out);
    int rc = g_radvRdna4nCall(RDNA4R.dev, RDNA4N_SEL_IOSURF_SHADOW_BIND,
                              NULL, 0u, in, sizeof(*in),
                              NULL, NULL, out, &outSz);
    if (rc != 0) return rc;
    return (outSz == sizeof(*out)) ? 0 : -EIO;
}

static VkResult gm_shadow_import_bo(void *ctx,
                                    uint32_t bo_handle,
                                    uint64_t bo_size,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t mtl_fmt,
                                    uint32_t expected_bytes_per_row,
                                    VkImage *out_img) {
    (void)ctx;
    if (out_img) *out_img = VK_NULL_HANDLE;
    if (!RDNA4R.ok || bo_handle == 0u || bo_size == 0u || !out_img) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!g_radvImportShadowBo || !vk->create_image || !vk->bind_image_memory ||
        !vk->get_image_subresource_layout) {
        return VK_ERROR_EXTENSION_NOT_PRESENT;
    }

    const RDNA4Fmt *fmt = rdna4_fmt(mtl_fmt);
    if (!fmt || fmt->blockDim != 1u || gm_fmt_is_depth_stencil(mtl_fmt)) {
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = fmt->vk,
        .extent = { width, height, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    VkResult r = vk->create_image(RDNA4R.dev, &ici, NULL, &img);
    if (r != VK_SUCCESS || img == VK_NULL_HANDLE) {
        return (r != VK_SUCCESS) ? r : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkSubresourceLayout sl;
    memset(&sl, 0, sizeof(sl));
    VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u };
    vk->get_image_subresource_layout(RDNA4R.dev, img, &sr, &sl);
    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);

    /* If default linear row pitch differs from producer's 256B-aligned shadow pitch,
     * recreate with explicit DRM_FORMAT_MOD_LINEAR (modifier 0) and exact rowPitch. */
    if (expected_bytes_per_row != 0u && sl.rowPitch != (VkDeviceSize)expected_bytes_per_row &&
        (expected_bytes_per_row & 255u) == 0u && RDNA4R.drmModExt &&
        vk->get_pd_image_format_properties2) {
        VkPhysicalDeviceImageDrmFormatModifierInfoEXT modQuery = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
            .drmFormatModifier = 0ull,
            .sharingMode = ici.sharingMode,
        };
        VkPhysicalDeviceImageFormatInfo2 fmtQuery = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
            .pNext = &modQuery,
            .format = ici.format,
            .type = ici.imageType,
            .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
            .usage = ici.usage,
            .flags = ici.flags,
        };
        VkImageFormatProperties2 fmtProps = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2,
        };
        VkResult mqr = vk->get_pd_image_format_properties2(RDNA4R.pd, &fmtQuery, &fmtProps);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        img = VK_NULL_HANDLE;
        if (mqr == VK_SUCCESS) {
            VkSubresourceLayout planeLayout = {
                .offset = 0u,
                .size = 0u,
                .rowPitch = (VkDeviceSize)expected_bytes_per_row,
            };
            VkImageDrmFormatModifierExplicitCreateInfoEXT modInfo = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
                .drmFormatModifier = 0ull,
                .drmFormatModifierPlaneCount = 1u,
                .pPlaneLayouts = &planeLayout,
            };
            VkImageCreateInfo explicitIc = ici;
            explicitIc.pNext = &modInfo;
            explicitIc.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
            if (vk->create_image(RDNA4R.dev, &explicitIc, NULL, &img) == VK_SUCCESS &&
                img != VK_NULL_HANDLE) {
                VkImageSubresource explicitSr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0u, 0u };
                memset(&sl, 0, sizeof(sl));
                vk->get_image_subresource_layout(RDNA4R.dev, img, &explicitSr, &sl);
                memset(&mr, 0, sizeof(mr));
                rdna4_requirements2(VK_NULL_HANDLE, img, &mr, NULL, NULL, YES);
            }
        }
    }

    if (img == VK_NULL_HANDLE || sl.offset != 0u ||
        (expected_bytes_per_row != 0u && sl.rowPitch != (VkDeviceSize)expected_bytes_per_row) ||
        mr.size == 0u || mr.size > bo_size || mr.alignment > 65536u) {
        if (img != VK_NULL_HANDLE && vk->destroy_image) {
            vk->destroy_image(RDNA4R.dev, img, NULL);
        }
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = g_radvImportShadowBo(RDNA4R.dev, bo_handle, bo_size, &mem);
    if (r != VK_SUCCESS || mem == VK_NULL_HANDLE) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return (r != VK_SUCCESS) ? r : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    r = vk->bind_image_memory(RDNA4R.dev, img, mem, 0u);
    if (r != VK_SUCCESS) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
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
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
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

static BOOL gm_surface_ensure_init(void) {
    if (atomic_load_explicit(&g_surfReady, memory_order_acquire)) return YES;
    pthread_mutex_lock(&g_surfInitMu);
    if (!atomic_load_explicit(&g_surfBasicReady, memory_order_relaxed)) {
        gm_ledger_init(&g_ledger);
        gm_dispflip_init(&g_dispFlip, GM_DF_MAX_SLOTS);
        atomic_store_explicit(&g_surfBasicReady, true, memory_order_release);
    }
    if (!RDNA4R.ok) {
        pthread_mutex_unlock(&g_surfInitMu);
        return NO;
    }
    if (!atomic_load_explicit(&g_surfReady, memory_order_relaxed)) {
        bool isWs = rdna4_is_ws() ? true : false;
        bool vsKill = (access("/private/tmp/garnet-no-vram-surf", F_OK) == 0);
        gm_vs_cache_init(&g_vsCache, &RDNA4R.coreDev, &RDNA4P.core, isWs, vsKill);
        gm_shadow_fence_cache_init(&g_shadowFences, &RDNA4P.core, NULL,
                                   gm_shadow_fence_import_cb, gm_shadow_fence_destroy_cb);

        /* Resolve RADV same-session shadow symbols once RADV is open. */
        void *radvLib = gm_scanout_radv_dlhandle();
        g_radvRdna4nCall = (gm_radv_rdna4n_call_fn)dlsym(radvLib, "radv_darwin_rdna4n_call");
        g_radvImportShadowBo = (gm_radv_import_shadow_bo_fn)dlsym(radvLib, "radv_darwin_import_shadow_bo");

        /* Tier 2 Shared VRAM Shadow consumer: default ON for Full-BAR WindowServer with GPU timeline
         * fence handoff; Small-BAR stays Tier 1 iosurface, and non-WS multi-consumer remains opt-in. */
        const char *presentModeEnv = getenv("GARNET_WSI_PRESENT_MODE");
        const char *consumerEnv = getenv("GARNET_WSI_VRAM_SHADOW_CONSUMER");
        const char *zeroCopyEnv = getenv("GARNET_WSI_ZERO_COPY");
        const char *forceDramEnv = getenv("GARNET_WSI_FORCE_DRAM_SYNC");
        const bool forceDram = gm_vs_force_dram_sync_active(forceDramEnv);
        const bool fullBar = RDNA4R.coreDev.bar.full_bar;
        const bool hasShadowCap = RDNA4R.grntProbe.has_iosurf_shadow &&
                                  g_radvRdna4nCall != NULL &&
                                  g_radvImportShadowBo != NULL;
        const bool hasTimelineBridge = RDNA4R.grntProbe.has_timeline_syncobj &&
                                       RDNA4R.coreDev.feats.timeline_semaphore &&
                                       RDNA4R.coreDev.vk.radv_import_timeline_syncobj_v1 != NULL;
        const bool multiConsCap = RDNA4R.grntProbe.has_iosurf_multi_cons &&
                                  hasShadowCap && hasTimelineBridge;
        const bool shadowOn = gm_vs_shadow_consumer_enabled_v2(isWs, vsKill, fullBar,
                                                               hasShadowCap, hasTimelineBridge,
                                                               presentModeEnv, consumerEnv,
                                                               zeroCopyEnv, forceDramEnv) ||
                              (!isWs && gm_vs_shadow_nonws_consumer_enabled(vsKill, fullBar, multiConsCap,
                                                                            presentModeEnv, consumerEnv,
                                                                            zeroCopyEnv, forceDramEnv));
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
                                          : RDNA4N_VRAM_PRESSURE_NORMAL);

        gm_impcache_init(&g_impCache, &RDNA4R.coreDev, isWs, 0u);
        atomic_store_explicit(&g_impCacheReady, true, memory_order_release);
        atomic_store_explicit(&g_surfReady, true, memory_order_release);
    }
    pthread_mutex_unlock(&g_surfInitMu);
    return YES;
}

static bool gm_surface_readback_opt_to_ios(const gm_vram_surf_entry_t *e) {
    if (!e || !e->iosurface_id || e->opt_img == VK_NULL_HANDLE || !RDNA4R.ok) return false;
    /* Ensure producer GPU copy into VRAM shadow has completed before reading back to host DRAM. */
    if (e->is_shadow_ro && e->shadow_fence_token != 0ull && e->shadow_fence_value != 0ull) {
        VkSemaphore wsem = gm_shadow_fence_acquire(e->shadow_fence_token);
        if (wsem == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.wait_semaphores) {
            if (wsem != VK_NULL_HANDLE) rdna4_shadow_fence_release(e->shadow_fence_token);
            return false;
        }
        uint64_t waitVal = e->shadow_fence_value;
        VkSemaphoreWaitInfo wi = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
            .semaphoreCount = 1u,
            .pSemaphores = &wsem,
            .pValues = &waitVal,
        };
        const uint64_t waitNs = rdna4_is_ws() ? UINT64_C(2000000000) : UINT64_C(5000000000);
        VkResult wr = RDNA4R.coreDev.vk.wait_semaphores(RDNA4R.dev, &wi, waitNs);
        rdna4_shadow_fence_release(e->shadow_fence_token);
        if (wr != VK_SUCCESS) {
            if (wr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, wr);
            return false;
        }
    }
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

    RDNA4Buffer *oldStg = nil;
    pthread_mutex_lock(&g_vsReadbackStgMu);
    if (!g_vsReadbackStgBuf || g_vsReadbackStgCap < total) {
        RDNA4Buffer *fresh = [[RDNA4Buffer alloc] initWithDevice:nil length:total
                                                         options:MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED
                                                           bytes:NULL noCopy:NO readOnly:NO heap:nil];
        if (!fresh || fresh->_buf == VK_NULL_HANDLE || !fresh->_ptr) {
            pthread_mutex_unlock(&g_vsReadbackStgMu);
            CFRelease(surf);
            return false;
        }
        oldStg = g_vsReadbackStgBuf;
        g_vsReadbackStgBuf = fresh;
        g_vsReadbackStgCap = total;
    }
    RDNA4Buffer *stg = g_vsReadbackStgBuf;

    const uint32_t rowPixels = (uint32_t)(stgBpr / f->bpp);
    const VkImageLayout origLay = (e->last_layout != VK_IMAGE_LAYOUT_UNDEFINED &&
                                   e->last_layout != VK_IMAGE_LAYOUT_PREINITIALIZED)
        ? e->last_layout
        : (RDNA4R.unifiedLayouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    const VkImageLayout srcLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    BOOL copied = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = origLay,
            .newLayout = srcLay,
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
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, e->opt_img, srcLay,
                                                       stg->_buf, 1u, &bic);
        }
        VkImageMemoryBarrier toBack = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = srcLay,
            .newLayout = origLay,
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
                0u, 0u, NULL, 0u, NULL, 1u, &toBack);
        }
        rdna4_host_visibility_barrier(cmd);
    }, NULL);

    bool ok = false;
    if (copied && IOSurfaceLock(surf, 0, NULL) == kIOReturnSuccess) {
        void *dst = multi ? IOSurfaceGetBaseAddressOfPlane(surf, 0u) : IOSurfaceGetBaseAddress(surf);
        if (dst) {
            if (bpr == tightRow) {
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
    pthread_mutex_unlock(&g_vsReadbackStgMu);
    (void)oldStg;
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

static void gm_imp_cf_release(void *p);

static BOOL gm_surface_upload_ios_to_opt(RDNA4Texture *tex, VkImage optImg, VkImageLayout endLay) {
    if (!tex || !tex->_ios || optImg == VK_NULL_HANDLE || !RDNA4R.ok) return NO;
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier || !RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) return NO;
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    if (!f || !f->bpp) return NO;
    if (IOSurfaceLock(tex->_ios, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return NO;
    const size_t np = IOSurfaceGetPlaneCount(tex->_ios);
    const BOOL multi = (np > 0u && tex->_iosPlane < np);
    void *src = multi ? IOSurfaceGetBaseAddressOfPlane(tex->_ios, tex->_iosPlane)
                      : IOSurfaceGetBaseAddress(tex->_ios);
    const size_t bpr = multi ? IOSurfaceGetBytesPerRowOfPlane(tex->_ios, tex->_iosPlane)
                             : IOSurfaceGetBytesPerRow(tex->_ios);
    const size_t h = tex->_h;
    const size_t w = tex->_w;
    const size_t total = bpr * h;
    RDNA4Buffer *stg = (src && total > 0u && (bpr % f->bpp) == 0u)
        ? [[RDNA4Buffer alloc] initWithDevice:tex->_dev length:total
                                      options:MTLResourceStorageModeShared | RDNA4_OPT_NOZERO | RDNA4_OPT_HOST_CACHED
                                        bytes:NULL noCopy:NO readOnly:NO heap:nil]
        : nil;
    BOOL copied = NO;
    if (stg && stg->_ptr && stg->_buf != VK_NULL_HANDLE) {
        memcpy(stg->_ptr, src, total);
        if (stg->_mem.devLocal) gm_wc_sfence();
        copied = YES;
    }
    IOSurfaceUnlock(tex->_ios, kIOSurfaceLockReadOnly, NULL);
    if (!copied) return NO;

    const uint32_t rowPixels = (uint32_t)(bpr / f->bpp);
    const VkImageLayout dstLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    return rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageMemoryBarrier toDst = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0u,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = dstLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = optImg,
            .subresourceRange = { f->barrierAspect, 0u, 1u, 0u, 1u },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0u, 0u, NULL, 0u, NULL, 1u, &toDst);
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = rowPixels,
            .bufferImageHeight = (uint32_t)h,
            .imageSubresource = { f->barrierAspect, 0u, 0u, 1u },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { (uint32_t)w, (uint32_t)h, 1u },
        };
        RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(cmd, stg->_buf, optImg, dstLay, 1u, &bic);
        VkImageMemoryBarrier toEnd = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = dstLay,
            .newLayout = endLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = optImg,
            .subresourceRange = { f->barrierAspect, 0u, 1u, 0u, 1u },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            0u, 0u, NULL, 0u, NULL, 1u, &toEnd);
    }, NULL);
}

static void gm_surface_attach_opt_img(RDNA4Texture *tex, VkImage optImg, uint64_t vsId,
                                      VkImageLayout curLay,
                                      VkImageUsageFlags vkUsage,
                                      VkImageCreateFlags imageFlags,
                                      BOOL hasStorage) {
    tex->_vsId = vsId;
    if (optImg == VK_NULL_HANDLE) return;
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    if (!f) return;

    tex->_img = optImg;
    tex->_vsOwned = YES;
    tex->_vkUsage = vkUsage;
    tex->_imageFlags = imageFlags;
    tex->_hasStorageUsage = hasStorage;
    tex->_layout = curLay;
    gm_dr_tracker_init(&tex->_layoutTracker, optImg, f->barrierAspect,
                       gm_dr_unified_layouts_enabled(&RDNA4R.coreDev));
    tex->_layoutTracker.current_layout = curLay;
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
    (void)rdna4_create_image_view(&vci, tex->_vkUsage, tex->_imageFlags, f, &tex->_view);
}

static pthread_once_t g_surfEnvOnce = PTHREAD_ONCE_INIT;
static BOOL           g_surfWsVramAllowed = YES;
static BOOL           g_surfExplicitClass2 = NO;
static BOOL           g_surfNoClass2 = NO;
static bool           g_surfHdrBgraAllowed = true;
static bool           g_surfTestDispflip = false;

static void gm_surf_init_env_once(void) {
    const char *wsVramEnv = garnet_getenv("GARNET_WS_VRAM_SURF");
    g_surfWsVramAllowed = (!wsVramEnv || strcmp(wsVramEnv, "0") != 0) ? YES : NO;
    g_surfExplicitClass2 = (wsVramEnv && strcmp(wsVramEnv, "1") == 0) ? YES : NO;
    const char *noClass2Env = garnet_getenv("GARNET_NO_WS_CLASS2_VRAM");
    g_surfNoClass2 = (noClass2Env && strcmp(noClass2Env, "1") == 0) ? YES : NO;
    const char *noHdrBgraEnv = garnet_getenv("GARNET_NO_HDR_BGRA_SCANOUT");
    g_surfHdrBgraAllowed = !(noHdrBgraEnv && strcmp(noHdrBgraEnv, "1") == 0);
    const char *testEnv = garnet_getenv("GARNET_TEST_DISPFLIP");
    g_surfTestDispflip = (rdna4_allow() && testEnv && strcmp(testEnv, "1") == 0);
}

static inline bool gm_surf_test_dispflip_enabled(void) {
    pthread_once(&g_surfEnvOnce, gm_surf_init_env_once);
    return g_surfTestDispflip;
}

GARNET_INTERNAL BOOL rdna4_vs_try_bind(RDNA4Texture *tex, const char *callerSym) {
    if (!tex || !tex->_ios || tex->_iosPlane > 0u || tex->_ioAccelSharedVram || !RDNA4R.ok) return NO;
    if (!gm_surface_ensure_init()) return NO;

    const uint64_t nowNs = rdna4_now();
    VkImage optImg = VK_NULL_HANDLE;
    uint64_t vsId = 0ull;

    if (!callerSym && rdna4_is_ws() && (gm_ws_classify_caller_flags() & GM_CALLER_CAPTURE) != 0u) {
        callerSym = "CaptureSurface";
    }
    if (gm_vs_caller_is_capture(callerSym)) {
        /* Record active Screen Sharing / capture window so keepalive flushes dirty display
         * surfaces only while capture is active, then immediately flush this IOSurface. */
        atomic_store_explicit(&g_vsCaptureActiveUntilNs,
                              nowNs + GM_VS_CAPTURE_ACTIVE_WINDOW_NS,
                              memory_order_release);
        uint64_t unusedSeed = 0ull;
        (void)gm_vs_cache_try_bind_shadow(&g_vsCache, tex->_iosId,
                                          (uint32_t)tex->_w, (uint32_t)tex->_h,
                                          (uint32_t)tex->_pf, callerSym, nowNs,
                                          &optImg, &vsId, &unusedSeed);
        if (g_vsCache.shadow_consumer_enabled) {
            (void)gm_vs_cache_flush_shadow_idle(&g_vsCache, nowNs, true,
                                                gm_surface_shadow_flush_cb, NULL);
        }
        (void)gm_vs_cache_flush_iosurface(&g_vsCache, tex->_iosId, gm_surface_flush_cb, NULL);
        return NO;
    }

    /* Always bind to an already-resident VRAM entry BEFORE probing Tier 2 shadows so
     * WindowServer-owned Class 1/2 surfaces never incur per-wrap shadow seed ioctls. */
    pthread_once(&g_surfEnvOnce, gm_surf_init_env_once);
    const BOOL vsAllowed = g_surfWsVramAllowed;
    const BOOL explicitClass2 = g_surfExplicitClass2;
    const BOOL wantWrite = ((tex->_gmUsage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0);
    const BOOL wantShaderWrite = ((tex->_gmUsage & MTLTextureUsageShaderWrite) != 0);
    const uint32_t curSeed = IOSurfaceGetSeed(tex->_ios);
    const VkImageLayout initLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (vsAllowed && tex->_pf != MTLPixelFormatA8Unorm) {
        VkImageLayout cachedLay = VK_IMAGE_LAYOUT_UNDEFINED;
        uint32_t cachedSeed = 0u;
        bool seedValid = false;
        VkImageUsageFlags cachedUsage = 0u;
        VkImageCreateFlags cachedFlags = 0u;
        bool cachedHasStorage = false;
        bool needsReadBarrier = false;
        uint64_t cachedWriteGen = 0ull;
        if (gm_vs_cache_lookup_existing_ex(&g_vsCache, tex->_iosId,
                                           (uint32_t)tex->_w, (uint32_t)tex->_h,
                                           (uint32_t)tex->_pf, &optImg, &vsId,
                                           &cachedLay, &cachedSeed, &seedValid,
                                           &cachedUsage, &cachedFlags,
                                           &cachedHasStorage, &needsReadBarrier,
                                           &cachedWriteGen) &&
            vsId != 0ull && optImg != VK_NULL_HANDLE) {
            if (wantShaderWrite && !cachedHasStorage) {
                /* Fail closed to Path 3 when caller requests ShaderWrite on a non-storage slot;
                 * keep needs_read_barrier armed since this wrapper was not attached. */
                rdna4_vs_flush_one(vsId);
                gm_vs_cache_put(&g_vsCache, vsId);
                return NO;
            }
            if (!seedValid || cachedSeed != curSeed) {
                if (!gm_surface_upload_ios_to_opt(tex, optImg, initLay)) {
                    gm_vs_cache_put(&g_vsCache, vsId);
                    return NO;
                }
                gm_vs_cache_set_layout(&g_vsCache, vsId, initLay);
                gm_vs_cache_set_seed(&g_vsCache, vsId, curSeed, false, nowNs);
                cachedLay = initLay;
            } else if (cachedLay == VK_IMAGE_LAYOUT_UNDEFINED) {
                cachedLay = initLay;
            }
            gm_surface_attach_opt_img(tex, optImg, vsId, cachedLay,
                                      cachedUsage, cachedFlags, cachedHasStorage ? YES : NO);
            if (needsReadBarrier) {
                tex->_writtenDirty = YES;
                gm_vs_cache_clear_read_barrier(&g_vsCache, vsId, cachedWriteGen);
            }
            return YES;
        }
    }

    /* Tier 2 WindowServer read-only VRAM shadow path for cross-process app surfaces
     * (skipped for display swapchains and writable WindowServer targets). */
    if (!tex->_disp && !wantWrite &&
        g_vsCache.shadow_consumer_enabled && !g_vsCache.shadow_force_dram_sync) {
        uint64_t shadowSeed = 0ull;
        uint64_t fenceToken = 0ull;
        uint64_t fenceValue = 0ull;
        VkResult sr = gm_vs_cache_try_bind_shadow_ex(&g_vsCache, tex->_iosId,
                                                     (uint32_t)tex->_w, (uint32_t)tex->_h,
                                                     (uint32_t)tex->_pf, 0ull, 0ull,
                                                     callerSym, nowNs,
                                                     &optImg, &vsId, &shadowSeed,
                                                     &fenceToken, &fenceValue);
        if (sr == VK_SUCCESS && vsId != 0ull && optImg != VK_NULL_HANDLE) {
            VkSemaphore wsem = VK_NULL_HANDLE;
            if (fenceToken != 0ull && fenceValue != 0ull) {
                wsem = gm_shadow_fence_acquire(fenceToken);
                if (wsem == VK_NULL_HANDLE) {
                    /* Fail closed to Tier 1 DRAM: never sample unsynchronized VRAM. */
                    gm_vs_cache_put(&g_vsCache, vsId);
                    return NO;
                }
            }
            tex->_shadowFenceToken = fenceToken;
            tex->_shadowFenceValue = fenceValue;
            tex->_shadowWaitSem = wsem;
            tex->_shadowWaitVal = (wsem != VK_NULL_HANDLE) ? fenceValue : 0ull;
            tex->_isShadowRo = YES;
            tex->_shadowFenceHeld = (wsem != VK_NULL_HANDLE) ? YES : NO;
            gm_surface_attach_opt_img(tex, optImg, vsId,
                                      RDNA4R.unifiedLayouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      0u, NO);
            return YES;
        }
    }

    /* Class 1 WindowServer display swapchain surfaces (_disp) bind persistently in VRAM
     * (default ON unless GARNET_WS_VRAM_SURF=0 or /private/tmp/garnet-no-vram-surf),
     * keeping coherent VRAM pixels + DCC with zero DRAM round-trips. */
    if (tex->_disp && wantWrite && tex->_pf != MTLPixelFormatA8Unorm && vsAllowed) {
        bool isNew = false;
        VkImageLayout cachedLay = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageUsageFlags slotUsage = 0u;
        VkImageCreateFlags slotFlags = 0u;
        bool slotHasStorage = false;
        VkResult dr = gm_vs_cache_bind_display_owned_ex(&g_vsCache, tex->_iosId,
                                                        (uint32_t)tex->_w, (uint32_t)tex->_h,
                                                        (uint32_t)tex->_pf, nowNs,
                                                        wantShaderWrite ? true : false,
                                                        (void *)CFRetain(tex->_ios), gm_imp_cf_release,
                                                        &optImg, &vsId, &isNew, &cachedLay,
                                                        &slotUsage, &slotFlags, &slotHasStorage);
        if (dr == VK_SUCCESS && vsId != 0ull && optImg != VK_NULL_HANDLE) {
            if (isNew || !gm_vs_cache_seed_matches(&g_vsCache, vsId, curSeed)) {
                if (!gm_surface_upload_ios_to_opt(tex, optImg, initLay)) {
                    gm_vs_cache_put(&g_vsCache, vsId);
                    return NO;
                }
                gm_vs_cache_set_layout(&g_vsCache, vsId, initLay);
                gm_vs_cache_set_seed(&g_vsCache, vsId, curSeed, false, nowNs);
                cachedLay = initLay;
            } else if (cachedLay == VK_IMAGE_LAYOUT_UNDEFINED) {
                cachedLay = initLay;
            }
            gm_surface_attach_opt_img(tex, optImg, vsId, cachedLay,
                                      slotUsage, slotFlags, slotHasStorage ? YES : NO);
            return YES;
        }
    }

    /* Class 2 bounded VRAM pool: default ON for >=256x256 WindowServer RT/SW intermediates
     * (SkyLight layers/backdrops + HDRProcessor), bounded by 2-write admission and VRAM
     * pressure caps (kill-switch GARNET_NO_WS_CLASS2_VRAM=1; GARNET_WS_VRAM_SURF=0 disables all). */
    if (!wantWrite || !vsAllowed || tex->_pf == MTLPixelFormatA8Unorm ||
        tex->_iosPlane > 0u || tex->_w < GM_VS_CLASS2_MIN_DIM || tex->_h < GM_VS_CLASS2_MIN_DIM) {
        return NO;
    }
    if (!explicitClass2 && g_surfNoClass2) {
        return NO;
    }

    bool isNew = false;
    VkImageLayout cachedLay = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageUsageFlags slotUsage = 0u;
    VkImageCreateFlags slotFlags = 0u;
    bool slotHasStorage = false;
    VkResult r = gm_vs_cache_observe_and_bind_owned_ex(&g_vsCache, tex->_iosId,
                                                       (uint32_t)tex->_w, (uint32_t)tex->_h,
                                                       (uint32_t)tex->_pf, callerSym,
                                                       nowNs, wantShaderWrite ? true : false,
                                                       (void *)CFRetain(tex->_ios), gm_imp_cf_release,
                                                       &optImg, &vsId, &isNew, &cachedLay,
                                                       &slotUsage, &slotFlags, &slotHasStorage);
    if (r != VK_SUCCESS || vsId == 0ull || optImg == VK_NULL_HANDLE) return NO;

    if (isNew || !gm_vs_cache_seed_matches(&g_vsCache, vsId, curSeed)) {
        if (!gm_surface_upload_ios_to_opt(tex, optImg, initLay)) {
            gm_vs_cache_put(&g_vsCache, vsId);
            return NO;
        }
        gm_vs_cache_set_layout(&g_vsCache, vsId, initLay);
        gm_vs_cache_set_seed(&g_vsCache, vsId, curSeed, false, nowNs);
        cachedLay = initLay;
    } else if (cachedLay == VK_IMAGE_LAYOUT_UNDEFINED) {
        cachedLay = initLay;
    }
    gm_surface_attach_opt_img(tex, optImg, vsId, cachedLay,
                              slotUsage, slotFlags, slotHasStorage ? YES : NO);
    return YES;
}

static _Atomic int g_vsPressureEvictQueued = 0;

static dispatch_queue_t gm_vs_pressure_evict_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0);
        q = dispatch_queue_create("org.garnet.metal.vs-pressure-evict", attr);
    });
    return q;
}

GARNET_INTERNAL void rdna4_vs_update_vram_pressure(uint32_t level) {
    if (!RDNA4R.ok || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_vram_pressure(&g_vsCache, level);
    if (level >= RDNA4N_VRAM_PRESSURE_WARN && gm_vs_cache_class2_over_cap(&g_vsCache)) {
        if (atomic_exchange_explicit(&g_vsPressureEvictQueued, 1, memory_order_acq_rel) == 0) {
            dispatch_async(gm_vs_pressure_evict_queue(), ^{
                (void)gm_vs_cache_evict_class2_for_pressure(&g_vsCache, gm_surface_shadow_flush_cb, NULL);
                atomic_store_explicit(&g_vsPressureEvictQueued, 0, memory_order_release);
            });
        }
    }
}

GARNET_INTERNAL void rdna4_vs_set_layout(uint64_t vsId, VkImageLayout layout) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_layout(&g_vsCache, vsId, layout);
}

GARNET_INTERNAL VkImageLayout rdna4_vs_get_layout(uint64_t vsId) {
    if (!vsId || !gm_surface_ensure_init()) return VK_IMAGE_LAYOUT_UNDEFINED;
    return gm_vs_cache_get_layout(&g_vsCache, vsId);
}

GARNET_INTERNAL void rdna4_vs_note_write_seed(uint64_t vsId, uint32_t seed) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_set_seed(&g_vsCache, vsId, seed, true, rdna4_now());
}

GARNET_INTERNAL void rdna4_vs_flush_one(uint64_t vsId) {
    if (!vsId || !gm_surface_ensure_init()) return;
    (void)gm_vs_cache_flush_one(&g_vsCache, vsId, gm_surface_flush_cb, NULL);
}

GARNET_INTERNAL void rdna4_vs_put(uint64_t vsId) {
    if (!vsId || !gm_surface_ensure_init()) return;
    gm_vs_cache_put(&g_vsCache, vsId);
}

GARNET_INTERNAL void rdna4_vs_wait_flush_done(uint64_t vsId) {
    (void)vsId;
    if (!gm_surface_ensure_init()) return;
    const uint64_t nowNs = rdna4_now();
    /* Guardrail #4: Respect live lastSubmitNs + 50 ms quiescence for background shadow flush. */
    (void)gm_vs_cache_flush_shadow_idle(&g_vsCache, nowNs, false,
                                        gm_surface_shadow_flush_cb, NULL);
    (void)gm_vs_cache_flush_idle(&g_vsCache, nowNs + GM_VS_IDLE_FLUSH_NS,
                                 gm_surface_flush_cb, NULL);
}

static void gm_imp_cf_release(void *p) {
    if (p) CFRelease((CFTypeRef)p);
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire_hostptr_ex(IOSurfaceRef surface, uint32_t plane,
                                                     void *hostBase, size_t hostAllocBytes,
                                                     uint32_t w, uint32_t h,
                                                     uint32_t mtlFmt, uint32_t bpr,
                                                     VkImage *imgOut, VkDeviceMemory *memOut,
                                                     BOOL *initedOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (initedOut) *initedOut = NO;
    const uint32_t sid = surface ? IOSurfaceGetID(surface) : 0u;
    if (!RDNA4R.ok || !surface || !sid || !hostBase || (((uintptr_t)hostBase & 4095u) != 0u)) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.coreDev.feats.external_memory_host || !vk->create_image ||
        !vk->get_mem_host_ptr_props || !vk->allocate_memory || !vk->bind_image_memory) {
        return NO;
    }
    if (!gm_surface_ensure_init()) return NO;

    gm_imp_key_t key = {
        .iosurface_id = sid,
        .width = w,
        .height = h,
        .mtl_fmt = mtlFmt,
        .bytes_per_row = bpr,
        .plane = plane,
        .host_base = (uintptr_t)hostBase,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    bool inited = false;
    if (gm_impcache_lookup(&g_impCache, &key, rdna4_now(), &mem, &img, &inited)) {
        if (img != VK_NULL_HANDLE && mem != VK_NULL_HANDLE) {
            if (imgOut) *imgOut = img;
            if (memOut) *memOut = mem;
            if (initedOut) *initedOut = inited ? YES : NO;
            return YES;
        }
    }

    const RDNA4Fmt *f = rdna4_fmt(mtlFmt);
    if (!f) return NO;
    if (vk->get_pd_format_properties && RDNA4R.pd != VK_NULL_HANDLE) {
        VkFormatProperties lfp;
        memset(&lfp, 0, sizeof(lfp));
        vk->get_pd_format_properties(RDNA4R.pd, f->vk, &lfp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((lfp.linearTilingFeatures & need) != need) return NO;
    }

    VkExternalMemoryImageCreateInfo extImg = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    const uint32_t qfis[2] = { RDNA4R.qfi, RDNA4R.computeQfi };
    const BOOL concurrentQ = (RDNA4R.asyncComputeOn && RDNA4R.qfi != RDNA4R.computeQfi) ? YES : NO;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = &extImg,
        .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = { w ? w : 1u, h ? h : 1u, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = concurrentQ ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = concurrentQ ? 2u : 0u,
        .pQueueFamilyIndices = concurrentQ ? qfis : NULL,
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
    if (alignedAlloc == 0u ||
        (mr.alignment > 1u && (((uintptr_t)hostBase) % (uintptr_t)mr.alignment) != 0u) ||
        (hostAllocBytes > 0u && alignedAlloc > ((hostAllocBytes + 4095u) & ~4095ull))) {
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
    VkResult allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    if (allocR != VK_SUCCESS) {
        if (RDNA4P.on) {
            gm_memory_pool_reap(&RDNA4P.core,
                                atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                                rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
        }
        (void)gm_impcache_evict_idle(&g_impCache, UINT64_MAX);
        allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    }
    if (allocR != VK_SUCCESS ||
        vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    CFRetain(surface);
    if (!gm_impcache_insert_sized(&g_impCache, &key, mem, img, (void *)surface, gm_imp_cf_release,
                                  (uint64_t)alignedAlloc, rdna4_now())) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        CFRelease(surface);
        return NO;
    }
    if (imgOut) *imgOut = img;
    if (memOut) *memOut = mem;
    return YES;
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire_hostptr(IOSurfaceRef surface, uint32_t plane,
                                                  void *hostBase, size_t hostAllocBytes,
                                                  uint32_t w, uint32_t h,
                                                  uint32_t mtlFmt, uint32_t bpr,
                                                  VkImage *imgOut, VkDeviceMemory *memOut) {
    return rdna4_linimg_acquire_hostptr_ex(surface, plane, hostBase, hostAllocBytes,
                                           w, h, mtlFmt, bpr, imgOut, memOut, NULL);
}

GARNET_INTERNAL void rdna4_linimg_mark_inited(VkDeviceMemory mem) {
    if (mem == VK_NULL_HANDLE || !gm_surface_ensure_init()) return;
    gm_impcache_mark_inited(&g_impCache, mem);
}

GARNET_INTERNAL BOOL rdna4_linimg_acquire(uint32_t sid, uint32_t w, uint32_t h,
                                          uint32_t mtlFmt, uint32_t bpr,
                                          VkImage *imgOut, VkDeviceMemory *memOut) {
    if (imgOut) *imgOut = VK_NULL_HANDLE;
    if (memOut) *memOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !sid) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_image || !vk->allocate_memory || !vk->bind_image_memory) return NO;
    if (!gm_surface_ensure_init()) return NO;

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
    if (vk->get_pd_format_properties && RDNA4R.pd != VK_NULL_HANDLE) {
        VkFormatProperties lfp;
        memset(&lfp, 0, sizeof(lfp));
        vk->get_pd_format_properties(RDNA4R.pd, f->vk, &lfp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                          VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        if ((lfp.linearTilingFeatures & need) != need) return NO;
    }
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
    VkResult allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    if (allocR != VK_SUCCESS) {
        if (RDNA4P.on) {
            gm_memory_pool_reap(&RDNA4P.core,
                                atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire),
                                rdna4_now() + GM_POOL_IDLE_RELEASE_NS + 1ull);
        }
        (void)gm_impcache_evict_idle(&g_impCache, UINT64_MAX);
        allocR = vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem);
    }
    if (allocR != VK_SUCCESS ||
        vk->bind_image_memory(RDNA4R.dev, img, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        return NO;
    }

    if (!gm_impcache_insert_sized(&g_impCache, &key, mem, img, NULL, NULL, (uint64_t)mr.size, rdna4_now())) {
        if (vk->destroy_image) vk->destroy_image(RDNA4R.dev, img, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        return NO;
    }
    if (imgOut) *imgOut = img;
    if (memOut) *memOut = mem;
    return YES;
}

GARNET_INTERNAL void rdna4_linimg_release(VkDeviceMemory mem) {
    if (mem == VK_NULL_HANDLE || !gm_surface_ensure_init()) return;
    gm_impcache_unref(&g_impCache, mem, rdna4_now());
}

GARNET_INTERNAL uint32_t rdna4_linimg_evict_idle(uint64_t nowNs) {
    if (!atomic_load_explicit(&g_impCacheReady, memory_order_acquire)) return 0u;
    return gm_impcache_evict_idle(&g_impCache, nowNs);
}

GARNET_INTERNAL uint32_t rdna4_linimg_flush_idle(void) {
    if (!atomic_load_explicit(&g_impCacheReady, memory_order_acquire)) return 0u;
    return gm_impcache_evict_idle(&g_impCache, UINT64_MAX);
}

GARNET_INTERNAL void rdna4_linimg_flush(void) {
    (void)rdna4_linimg_flush_idle();
}

GARNET_INTERNAL void rdna4_baseless_note(RDNA4Texture *tex) {
    if (!tex) return;
    (void)gm_surface_ensure_init();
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
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (root && root->_vsId && !root->_ioAccelSharedVram && gm_surface_ensure_init()) {
            gm_vs_cache_mark_dirty(&g_vsCache, root->_vsId, rdna4_now());
        }
    }
    return YES;
}

GARNET_INTERNAL void rdna4_ios_usek(RDNA4CommandBuffer *cb, RDNA4Texture *t,
                                    BOOL inEnc, BOOL writable, uint32_t workBits) {
    if (rdna4_ios_touch(cb, t, inEnc, writable, nil) && writable && workBits && cb && t && [t rdna4IsDisp]) {
        [cb rdna4DispNote:t bits:workBits pso:nil];
    }
}

/* ---- Zero-Copy DCN Scanout Flip via radv_darwin_scanout_* ---- */

#ifndef RDNA4N_SCANQ_DUAL_SAME_GEOM
#define RDNA4N_SCANQ_DUAL_SAME_GEOM (1u << 9)
#endif
#ifndef RDNA4N_SCANQ_DUAL_ACTIVE
#define RDNA4N_SCANQ_DUAL_ACTIVE (1u << 10)
#endif

#define GM_SCANOUT_NOFLIP_FILE     "/private/tmp/garnet-noflip"
#define GM_SCANOUT_PRESENTALL_FILE "/private/tmp/garnet-presentall"
#define GM_SCANOUT_IMP_CAP         4u
#define GM_SCANOUT_MAX_SURFS       32u

typedef int (*gm_scan_query_fn)(VkDevice, struct rdna4n_scan_query *);
typedef int (*gm_scan_acquire_fn)(VkDevice, uint64_t *, uint64_t *);
typedef int (*gm_scan_register_fn)(VkDevice, VkDeviceMemory, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t *, uint64_t *);
typedef int (*gm_scan_present_fn)(VkDevice, uint32_t, uint64_t[3]);
typedef int (*gm_scan_status_fn)(VkDevice, struct rdna4n_scan_status *);
typedef int (*gm_scan_release_fn)(VkDevice, uint64_t[2]);
typedef int (*gm_scan_raw_call_fn)(VkDevice, uint32_t, const uint64_t *, uint32_t, const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);
typedef int (*gm_scan_bo_handle_fn)(VkDevice, VkDeviceMemory, uint32_t *);

typedef struct {
    bool           occupied;
    uint32_t       sid;
    void          *host_base;
    VkDeviceSize   alloc_size;
    VkBuffer       buf;
    VkDeviceMemory mem;
    uint32_t       refcnt;
    uint64_t       last_used_ns;
} gm_scan_host_imp_t;

typedef struct {
    bool                  bound;
    bool                  acquired;
    bool                  exit_set;
    gm_scanout_state_t    state;
    uint32_t              gen;
    uint32_t              transient_fails;
    uint32_t              rr_cursor;
    gm_scan_query_fn      fq;
    gm_scan_acquire_fn    fa;
    gm_scan_register_fn   fg;
    gm_scan_present_fn    fp;
    gm_scan_status_fn     fs;
    gm_scan_release_fn    fr;
    gm_scan_raw_call_fn   raw_call;
    gm_scan_bo_handle_fn  bo_handle;
    uint32_t              pw;
    uint32_t              ph;
    uint32_t              pitch;
    uint32_t              live_fmt;
    uint32_t              hdr_active;
    uint32_t              refresh_mhz;
    uint64_t              slot_bytes;
    uint64_t              alloc_slot_bytes;
    VkBuffer              buf[RDNA4N_SCAN_MAX_SLOTS];
    VkDeviceMemory        mem[RDNA4N_SCAN_MAX_SLOTS];
    VkBuffer              scratch_buf;
    VkDeviceMemory        scratch_mem;
    uint64_t              alloc_scratch_bytes;
    uint32_t              kslot[RDNA4N_SCAN_MAX_SLOTS];
    bool                  slot_busy[RDNA4N_SCAN_MAX_SLOTS];
    bool                  slot_retry[RDNA4N_SCAN_MAX_SLOTS];
    bool                  slot_hold[RDNA4N_SCAN_MAX_SLOTS];
    uint32_t              slot_hold_sid[RDNA4N_SCAN_MAX_SLOTS];
    uint64_t              slot_hold_serial[RDNA4N_SCAN_MAX_SLOTS];
    uint64_t              slot_retry_gen[RDNA4N_SCAN_MAX_SLOTS];
    gm_scan_host_imp_t    host_imp[GM_SCANOUT_IMP_CAP];
    uint64_t              presents;
    uint64_t              present_busy;
    uint64_t              last_presented_serial;
    uint64_t              latest_ready_serial;
    uint64_t              last_l10r_ns;
    uint64_t              last_bgra_status_poll_ns;
    bool                  native_l10r_seen;
    garnet_scan_health_t  health;
    uint32_t              scan_ids[GM_SCANOUT_MAX_SURFS];
    uint32_t              nscan;
    uint32_t              scan_next;
    bool                  presentall;
    bool                  presentall_checked;
} gm_scanout_state_ctx_t;

typedef struct {
    pthread_mutex_t       pipe_mu;
    int                   comp_init; /* 0 = uninit, 1 = ready, -1 = failed closed */
    bool                  use_push_desc;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout      pipe_layout;
    VkPipeline            pipe;
    VkDescriptorPool      desc_pool;
    VkDescriptorSet       desc_set[RDNA4N_SCAN_MAX_SLOTS];
    int                   img_init;  /* 0 = uninit, 1 = ready, -1 = fallback to scratchBuf */
    VkDescriptorSetLayout img_dsl;
    VkPipelineLayout      img_pipe_layout;
    VkPipeline            img_pipe;
    VkDescriptorPool      img_desc_pool;
    VkDescriptorSet       img_desc_set[RDNA4N_SCAN_MAX_SLOTS];
    float                 ref_white_nits;
} gm_scanout_hdr_ctx_t;

static pthread_mutex_t        g_scanMu = PTHREAD_MUTEX_INITIALIZER;
static gm_scanout_state_ctx_t g_scan;
static gm_scanout_hdr_ctx_t   g_scanHdr = {
    .pipe_mu = PTHREAD_MUTEX_INITIALIZER,
    .ref_white_nits = GARNET_HDR_REF_WHITE_DEFAULT_NITS,
};
static dispatch_source_t      g_scanTimer = nil;

#define GM_SCAN_CS_CACHE_CAP 8u
typedef struct {
    bool                valid;
    uint32_t            sid;
    size_t              alloc;
    uint32_t            fourcc;
    size_t              cs_len;
    uint32_t            cs_crc32;
    uint64_t            last_use;
    garnet_colorspace_t cs;
} gm_scan_cs_cache_entry_t;

#define GM_SCAN_SURF_CS_CAP    16u
#define GM_SCAN_SURF_CS_TTL_NS UINT64_C(200000000)
typedef struct {
    bool                valid;
    uint32_t            sid;
    size_t              alloc;
    uint32_t            fourcc;
    uint32_t            seed;
    uint64_t            expire_ns;
    garnet_colorspace_t cs;
} gm_scan_surf_cs_entry_t;

static pthread_mutex_t          g_scanCsMu = PTHREAD_MUTEX_INITIALIZER;
static gm_scan_cs_cache_entry_t g_scanCsCache[GM_SCAN_CS_CACHE_CAP];
static gm_scan_surf_cs_entry_t  g_scanSurfCsCache[GM_SCAN_SURF_CS_CAP];
static uint32_t                 g_scanSurfCsNext = 0u;
static uint64_t                 g_scanCsClock = 0ull;

static void gm_scanout_clear_cs_cache(void) {
    pthread_mutex_lock(&g_scanCsMu);
    memset(g_scanCsCache, 0, sizeof(g_scanCsCache));
    memset(g_scanSurfCsCache, 0, sizeof(g_scanSurfCsCache));
    g_scanSurfCsNext = 0u;
    pthread_mutex_unlock(&g_scanCsMu);
}

static garnet_colorspace_t gm_scanout_parse_cf_cs(uint32_t sid, size_t alloc,
                                                  uint32_t fourcc, CFTypeRef val) {
    if (!val) return GARNET_CS_UNKNOWN;
    if (CFGetTypeID(val) == CFStringGetTypeID()) {
        char buf[128];
        if (CFStringGetCString((CFStringRef)val, buf, (CFIndex)sizeof(buf), kCFStringEncodingUTF8)) {
            return garnet_hdr_parse_colorspace_name(buf);
        }
        return GARNET_CS_UNKNOWN;
    }
    if (CFGetTypeID(val) == CFDataGetTypeID()) {
        const CFIndex n = CFDataGetLength((CFDataRef)val);
        const uint8_t *bytes = CFDataGetBytePtr((CFDataRef)val);
        if (n <= 0 || !bytes) return GARNET_CS_UNKNOWN;
        const size_t csLen = (size_t)n;
        const uint32_t crc = gm_crc32(bytes, csLen);
        pthread_mutex_lock(&g_scanCsMu);
        for (uint32_t i = 0u; i < GM_SCAN_CS_CACHE_CAP; ++i) {
            gm_scan_cs_cache_entry_t *e = &g_scanCsCache[i];
            if (e->valid && e->sid == sid && e->alloc == alloc &&
                e->fourcc == fourcc && e->cs_len == csLen && e->cs_crc32 == crc) {
                e->last_use = ++g_scanCsClock;
                const garnet_colorspace_t hit = e->cs;
                pthread_mutex_unlock(&g_scanCsMu);
                return hit;
            }
        }
        pthread_mutex_unlock(&g_scanCsMu);

        const garnet_colorspace_t parsed = garnet_hdr_parse_icc_profile(bytes, csLen);
        pthread_mutex_lock(&g_scanCsMu);
        uint32_t dst = 0u;
        uint64_t oldest = UINT64_MAX;
        for (uint32_t i = 0u; i < GM_SCAN_CS_CACHE_CAP; ++i) {
            if (!g_scanCsCache[i].valid) {
                dst = i;
                break;
            }
            if (g_scanCsCache[i].last_use < oldest) {
                oldest = g_scanCsCache[i].last_use;
                dst = i;
            }
        }
        g_scanCsCache[dst] = (gm_scan_cs_cache_entry_t){
            .valid = true,
            .sid = sid,
            .alloc = alloc,
            .fourcc = fourcc,
            .cs_len = csLen,
            .cs_crc32 = crc,
            .last_use = ++g_scanCsClock,
            .cs = parsed,
        };
        pthread_mutex_unlock(&g_scanCsMu);
        return parsed;
    }
    return GARNET_CS_UNKNOWN;
}

static garnet_colorspace_t gm_scanout_query_iosurface_cs(IOSurfaceRef surf) {
    if (!surf) return GARNET_CS_UNKNOWN;
    const uint32_t sid = (uint32_t)IOSurfaceGetID(surf);
    const size_t alloc = IOSurfaceGetAllocSize(surf);
    const uint32_t fourcc = (uint32_t)IOSurfaceGetPixelFormat(surf);
    const uint32_t seed = IOSurfaceGetSeed(surf);
    const uint64_t nowNs = rdna4_now();

    pthread_mutex_lock(&g_scanCsMu);
    for (uint32_t i = 0u; i < GM_SCAN_SURF_CS_CAP; ++i) {
        const gm_scan_surf_cs_entry_t *e = &g_scanSurfCsCache[i];
        if (e->valid && e->sid == sid && e->alloc == alloc &&
            e->fourcc == fourcc && e->seed == seed && nowNs < e->expire_ns) {
            garnet_colorspace_t hit = e->cs;
            pthread_mutex_unlock(&g_scanCsMu);
            return hit;
        }
    }
    pthread_mutex_unlock(&g_scanCsMu);

    garnet_colorspace_t cs = GARNET_CS_UNKNOWN;
    CFTypeRef val = IOSurfaceCopyValue(surf, CFSTR("IOSurfaceColorSpace"));
    if (val) {
        cs = gm_scanout_parse_cf_cs(sid, alloc, fourcc, val);
        CFRelease(val);
    }
    if (cs == GARNET_CS_UNKNOWN) {
        CFTypeRef icc = IOSurfaceCopyValue(surf, CFSTR("IOSurfaceICCProfile"));
        if (icc) {
            cs = gm_scanout_parse_cf_cs(sid, alloc, fourcc, icc);
            CFRelease(icc);
        }
    }

    pthread_mutex_lock(&g_scanCsMu);
    uint32_t dst = GM_SCAN_SURF_CS_CAP;
    for (uint32_t i = 0u; i < GM_SCAN_SURF_CS_CAP; ++i) {
        if (g_scanSurfCsCache[i].valid && g_scanSurfCsCache[i].sid == sid) {
            dst = i;
            break;
        }
    }
    if (dst == GM_SCAN_SURF_CS_CAP) {
        dst = g_scanSurfCsNext;
        g_scanSurfCsNext = (g_scanSurfCsNext + 1u) % GM_SCAN_SURF_CS_CAP;
    }
    g_scanSurfCsCache[dst] = (gm_scan_surf_cs_entry_t){
        .valid = true,
        .sid = sid,
        .alloc = alloc,
        .fourcc = fourcc,
        .seed = seed,
        .expire_ns = nowNs + GM_SCAN_SURF_CS_TTL_NS,
        .cs = cs,
    };
    pthread_mutex_unlock(&g_scanCsMu);
    return cs;
}

static bool gm_scanout_hdr_bgra_allowed(void) {
    pthread_once(&g_surfEnvOnce, gm_surf_init_env_once);
    return g_surfHdrBgraAllowed;
}

static garnet_scan_action_t gm_scanout_classify_locked(uint32_t fourcc, garnet_colorspace_t cs) {
    garnet_scan_action_t act = garnet_scan_classify_ex(
        g_scan.live_fmt, g_scan.hdr_active, g_scan.native_l10r_seen ? 1u : 0u, fourcc, cs);
    if (g_scan.hdr_active != 0u && act == GARNET_SCAN_BGRA_TO_L10R && !gm_scanout_hdr_bgra_allowed())
        return GARNET_SCAN_REJECT;
    return act;
}

static bool gm_scanout_hdr_ensure_pipeline(void) {
    pthread_mutex_lock(&g_scanHdr.pipe_mu);
    if (g_scanHdr.comp_init != 0) {
        bool ok = (g_scanHdr.comp_init > 0);
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return ok;
    }
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return false;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_descriptor_set_layout || !vk->create_pipeline_layout ||
        !vk->create_shader_module || !vk->create_compute_pipelines ||
        !vk->cmd_bind_pipeline || !vk->cmd_push_constants || !vk->cmd_dispatch) {
        g_scanHdr.comp_init = -1;
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return false;
    }
    const bool push = (RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet != NULL);
    VkDescriptorSetLayoutBinding bindings[2] = {
        { .binding = 0u, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1u, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1u, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutCreateInfo dslCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u,
        .bindingCount = 2u,
        .pBindings = bindings,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkShaderModule sm = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet sets[RDNA4N_SCAN_MAX_SLOTS];
    memset(sets, 0, sizeof(sets));

    VkResult r = vk->create_descriptor_set_layout(RDNA4R.dev, &dslCi, NULL, &dsl);
    if (r == VK_SUCCESS) {
        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0u,
            .size = (uint32_t)sizeof(garnet_hdr_pq_pc_t),
        };
        VkPipelineLayoutCreateInfo plCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1u,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pcr,
        };
        r = vk->create_pipeline_layout(RDNA4R.dev, &plCi, NULL, &pl);
    }
    if (r == VK_SUCCESS) {
        VkShaderModuleCreateInfo smCi = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(garnet_hdr_pq_comp_spv),
            .pCode = garnet_hdr_pq_comp_spv,
        };
        r = vk->create_shader_module(RDNA4R.dev, &smCi, NULL, &sm);
    }
    if (r == VK_SUCCESS) {
        VkComputePipelineCreateInfo cpCi = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = sm,
                .pName = "main",
            },
            .layout = pl,
        };
        r = vk->create_compute_pipelines(RDNA4R.dev, RDNA4R.pc, 1u, &cpCi, NULL, &pipe);
    }
    if (sm != VK_NULL_HANDLE && vk->destroy_shader_module)
        vk->destroy_shader_module(RDNA4R.dev, sm, NULL);
    if (r == VK_SUCCESS && !push) {
        if (!vk->create_descriptor_pool || !vk->allocate_descriptor_sets ||
            !vk->update_descriptor_sets || !vk->cmd_bind_descriptor_sets) {
            r = VK_ERROR_FEATURE_NOT_PRESENT;
        } else {
            VkDescriptorPoolSize ps = {
                .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 2u * RDNA4N_SCAN_MAX_SLOTS,
            };
            VkDescriptorPoolCreateInfo dpCi = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                .maxSets = RDNA4N_SCAN_MAX_SLOTS,
                .poolSizeCount = 1u,
                .pPoolSizes = &ps,
            };
            r = vk->create_descriptor_pool(RDNA4R.dev, &dpCi, NULL, &pool);
            if (r == VK_SUCCESS) {
                VkDescriptorSetLayout layouts[RDNA4N_SCAN_MAX_SLOTS];
                for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) layouts[i] = dsl;
                VkDescriptorSetAllocateInfo da = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                    .descriptorPool = pool,
                    .descriptorSetCount = RDNA4N_SCAN_MAX_SLOTS,
                    .pSetLayouts = layouts,
                };
                r = vk->allocate_descriptor_sets(RDNA4R.dev, &da, sets);
            }
        }
    }
    if (r != VK_SUCCESS) {
        if (pool != VK_NULL_HANDLE && vk->destroy_descriptor_pool)
            vk->destroy_descriptor_pool(RDNA4R.dev, pool, NULL);
        if (pipe != VK_NULL_HANDLE && vk->destroy_pipeline)
            vk->destroy_pipeline(RDNA4R.dev, pipe, NULL);
        if (pl != VK_NULL_HANDLE && vk->destroy_pipeline_layout)
            vk->destroy_pipeline_layout(RDNA4R.dev, pl, NULL);
        if (dsl != VK_NULL_HANDLE && vk->destroy_descriptor_set_layout)
            vk->destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
        g_scanHdr.comp_init = -1;
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        RDNA4LOG_ERR("scanout: HDR10 Compute-PQ pipeline creation failed (vk %d); failing closed", r);
        return false;
    }
    g_scanHdr.use_push_desc = push;
    g_scanHdr.dsl = dsl;
    g_scanHdr.pipe_layout = pl;
    g_scanHdr.pipe = pipe;
    g_scanHdr.desc_pool = pool;
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) g_scanHdr.desc_set[i] = sets[i];
    g_scanHdr.comp_init = 1;
    pthread_mutex_unlock(&g_scanHdr.pipe_mu);
    RDNA4LOG("scanout: HDR10 Compute-PQ pipeline ready (%s)", push ? "push-descriptor" : "slot-descriptor");
    return true;
}

static void gm_scanout_hdr_dispatch_compute_pq(VkCommandBuffer cmd, VkBuffer src, int slot,
                                               VkBuffer dstBuf, const garnet_hdr_pq_pc_t *pc) {
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    VkDescriptorBufferInfo bi[2] = {
        { .buffer = src, .offset = 0u, .range = VK_WHOLE_SIZE },
        { .buffer = dstBuf, .offset = 0u, .range = VK_WHOLE_SIZE },
    };
    VkWriteDescriptorSet ws[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[0] },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[1] },
    };
    vk->cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_scanHdr.pipe);
    if (g_scanHdr.use_push_desc) {
        RDNA4R.cmdPushDescSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_scanHdr.pipe_layout, 0u, 2u, ws);
    } else {
        ws[0].dstSet = g_scanHdr.desc_set[slot];
        ws[1].dstSet = g_scanHdr.desc_set[slot];
        vk->update_descriptor_sets(RDNA4R.dev, 2u, ws, 0u, NULL);
        vk->cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_scanHdr.pipe_layout,
                                     0u, 1u, &g_scanHdr.desc_set[slot], 0u, NULL);
    }
    vk->cmd_push_constants(cmd, g_scanHdr.pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0u, (uint32_t)sizeof(*pc), pc);
    uint32_t gx = 0u, gy = 0u;
    garnet_hdr_pq_dispatch_groups(pc->width, pc->height, &gx, &gy);
    vk->cmd_dispatch(cmd, gx, gy, 1u);
}

static bool gm_scanout_hdr_ensure_img_pipeline(void) {
    pthread_mutex_lock(&g_scanHdr.pipe_mu);
    if (g_scanHdr.img_init != 0) {
        bool ok = (g_scanHdr.img_init > 0);
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return ok;
    }
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return false;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_descriptor_set_layout || !vk->create_pipeline_layout ||
        !vk->create_shader_module || !vk->create_compute_pipelines ||
        !vk->cmd_bind_pipeline || !vk->cmd_push_constants || !vk->cmd_dispatch) {
        __atomic_store_n(&g_scanHdr.img_init, -1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return false;
    }
    const bool push = (RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet != NULL);
    VkDescriptorSetLayoutBinding bindings[2] = {
        { .binding = 0u, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 1u, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
        { .binding = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1u, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT },
    };
    VkDescriptorSetLayoutCreateInfo dslCi = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u,
        .bindingCount = 2u,
        .pBindings = bindings,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkShaderModule sm = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkDescriptorSet sets[RDNA4N_SCAN_MAX_SLOTS];
    memset(sets, 0, sizeof(sets));

    VkResult r = vk->create_descriptor_set_layout(RDNA4R.dev, &dslCi, NULL, &dsl);
    if (r == VK_SUCCESS) {
        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0u,
            .size = (uint32_t)sizeof(garnet_hdr_pq_pc_t),
        };
        VkPipelineLayoutCreateInfo plCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1u,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pcr,
        };
        r = vk->create_pipeline_layout(RDNA4R.dev, &plCi, NULL, &pl);
    }
    if (r == VK_SUCCESS) {
        VkShaderModuleCreateInfo smCi = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(garnet_hdr_pq_img_comp_spv),
            .pCode = garnet_hdr_pq_img_comp_spv,
        };
        r = vk->create_shader_module(RDNA4R.dev, &smCi, NULL, &sm);
    }
    if (r == VK_SUCCESS) {
        VkComputePipelineCreateInfo cpCi = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = sm,
                .pName = "main",
            },
            .layout = pl,
        };
        r = vk->create_compute_pipelines(RDNA4R.dev, RDNA4R.pc, 1u, &cpCi, NULL, &pipe);
    }
    if (sm != VK_NULL_HANDLE && vk->destroy_shader_module)
        vk->destroy_shader_module(RDNA4R.dev, sm, NULL);
    if (r == VK_SUCCESS && !push) {
        if (!vk->create_descriptor_pool || !vk->allocate_descriptor_sets ||
            !vk->update_descriptor_sets || !vk->cmd_bind_descriptor_sets) {
            r = VK_ERROR_FEATURE_NOT_PRESENT;
        } else {
            VkDescriptorPoolSize ps[2] = {
                { .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = RDNA4N_SCAN_MAX_SLOTS },
                { .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = RDNA4N_SCAN_MAX_SLOTS },
            };
            VkDescriptorPoolCreateInfo dpCi = {
                .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                .maxSets = RDNA4N_SCAN_MAX_SLOTS,
                .poolSizeCount = 2u,
                .pPoolSizes = ps,
            };
            r = vk->create_descriptor_pool(RDNA4R.dev, &dpCi, NULL, &pool);
            if (r == VK_SUCCESS) {
                VkDescriptorSetLayout layouts[RDNA4N_SCAN_MAX_SLOTS];
                for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) layouts[i] = dsl;
                VkDescriptorSetAllocateInfo da = {
                    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                    .descriptorPool = pool,
                    .descriptorSetCount = RDNA4N_SCAN_MAX_SLOTS,
                    .pSetLayouts = layouts,
                };
                r = vk->allocate_descriptor_sets(RDNA4R.dev, &da, sets);
            }
        }
    }
    if (r != VK_SUCCESS) {
        if (pool != VK_NULL_HANDLE && vk->destroy_descriptor_pool)
            vk->destroy_descriptor_pool(RDNA4R.dev, pool, NULL);
        if (pipe != VK_NULL_HANDLE && vk->destroy_pipeline)
            vk->destroy_pipeline(RDNA4R.dev, pipe, NULL);
        if (pl != VK_NULL_HANDLE && vk->destroy_pipeline_layout)
            vk->destroy_pipeline_layout(RDNA4R.dev, pl, NULL);
        if (dsl != VK_NULL_HANDLE && vk->destroy_descriptor_set_layout)
            vk->destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
        __atomic_store_n(&g_scanHdr.img_init, -1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_scanHdr.pipe_mu);
        return false;
    }
    g_scanHdr.use_push_desc = push;
    g_scanHdr.img_dsl = dsl;
    g_scanHdr.img_pipe_layout = pl;
    g_scanHdr.img_pipe = pipe;
    g_scanHdr.img_desc_pool = pool;
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) g_scanHdr.img_desc_set[i] = sets[i];
    __atomic_store_n(&g_scanHdr.img_init, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_scanHdr.pipe_mu);
    RDNA4LOG("scanout: HDR10 single-pass image Compute-PQ pipeline ready (%s)",
             push ? "push-descriptor" : "slot-descriptor");
    return true;
}

static void gm_scanout_hdr_dispatch_compute_pq_img(VkCommandBuffer cmd, VkImageView srcView,
                                                   VkImageLayout srcLay, int slot,
                                                   VkBuffer dstBuf, const garnet_hdr_pq_pc_t *pc) {
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    VkDescriptorImageInfo ii = {
        .sampler = VK_NULL_HANDLE,
        .imageView = srcView,
        .imageLayout = srcLay,
    };
    VkDescriptorBufferInfo bi = {
        .buffer = dstBuf,
        .offset = 0u,
        .range = VK_WHOLE_SIZE,
    };
    VkWriteDescriptorSet ws[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0u, .descriptorCount = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ii },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1u, .descriptorCount = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi },
    };
    vk->cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_scanHdr.img_pipe);
    if (g_scanHdr.use_push_desc) {
        RDNA4R.cmdPushDescSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_scanHdr.img_pipe_layout, 0u, 2u, ws);
    } else {
        ws[0].dstSet = g_scanHdr.img_desc_set[slot];
        ws[1].dstSet = g_scanHdr.img_desc_set[slot];
        vk->update_descriptor_sets(RDNA4R.dev, 2u, ws, 0u, NULL);
        vk->cmd_bind_descriptor_sets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_scanHdr.img_pipe_layout,
                                     0u, 1u, &g_scanHdr.img_desc_set[slot], 0u, NULL);
    }
    vk->cmd_push_constants(cmd, g_scanHdr.img_pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                           0u, (uint32_t)sizeof(*pc), pc);
    uint32_t gx = 0u, gy = 0u;
    garnet_hdr_pq_dispatch_groups(pc->width, pc->height, &gx, &gy);
    vk->cmd_dispatch(cmd, gx, gy, 1u);
}

static bool gm_scanout_hdr_record_compute_pq(VkCommandBuffer cmd, VkBuffer src, VkDeviceSize srcOffset,
                                             int slot, VkBuffer dstBuf, uint32_t w, uint32_t h,
                                             uint32_t dstPitch, uint32_t srcBpr,
                                             garnet_colorspace_t cs, garnet_scan_action_t action,
                                             float refWhiteNits) {
    if (slot < 0 || slot >= (int)RDNA4N_SCAN_MAX_SLOTS || src == VK_NULL_HANDLE ||
        dstBuf == VK_NULL_HANDLE || srcOffset > UINT32_MAX) {
        return false;
    }
    garnet_hdr_pq_pc_t pc;
    if (!garnet_hdr_pq_fill_pc(&pc, action, cs, w, h, srcBpr, dstPitch, (uint32_t)srcOffset, refWhiteNits))
        return false;
    if (!gm_scanout_hdr_ensure_pipeline())
        return false;
    gm_scanout_hdr_dispatch_compute_pq(cmd, src, slot, dstBuf, &pc);
    return true;
}

static void *gm_scanout_radv_dlhandle(void) {
    /* garnet_backend.m opens libvulkan_radeon.dylib with RTLD_LOCAL; resolve via dladdr + RTLD_NOLOAD. */
    if (RDNA4R.coreDev.vk.get_instance_proc_addr) {
        Dl_info dli;
        memset(&dli, 0, sizeof(dli));
        if (dladdr((const void *)RDNA4R.coreDev.vk.get_instance_proc_addr, &dli) != 0 &&
            dli.dli_fname && dli.dli_fname[0]) {
            void *h = dlopen(dli.dli_fname, RTLD_NOW | RTLD_NOLOAD);
            if (h) return h;
        }
    }
    return RTLD_DEFAULT;
}

static bool gm_scanout_any_slot_busy_locked(void) {
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) {
        if (g_scan.slot_busy[i]) return true;
    }
    return false;
}

static void gm_scanout_cancel_all_retries_locked(void) {
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) {
        if (g_scan.slot_retry[i] || g_scan.slot_hold[i]) {
            g_scan.slot_retry[i] = false;
            g_scan.slot_hold[i] = false;
            g_scan.slot_hold_sid[i] = 0u;
            g_scan.slot_hold_serial[i] = 0ull;
            g_scan.slot_retry_gen[i]++;
            g_scan.slot_busy[i] = false;
        }
    }
}

static void gm_scanout_free_slots_locked(void) {
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE) return;
    if (g_scan.acquired || gm_scanout_any_slot_busy_locked()) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) {
        if (g_scan.buf[i] != VK_NULL_HANDLE && vk->destroy_buffer) {
            vk->destroy_buffer(RDNA4R.dev, g_scan.buf[i], NULL);
            g_scan.buf[i] = VK_NULL_HANDLE;
        }
        if (g_scan.mem[i] != VK_NULL_HANDLE && vk->free_memory) {
            vk->free_memory(RDNA4R.dev, g_scan.mem[i], NULL);
            g_scan.mem[i] = VK_NULL_HANDLE;
        }
        g_scan.kslot[i] = RDNA4N_SCAN_NO_SLOT;
    }
    if (g_scan.scratch_buf != VK_NULL_HANDLE && vk->destroy_buffer) {
        vk->destroy_buffer(RDNA4R.dev, g_scan.scratch_buf, NULL);
        g_scan.scratch_buf = VK_NULL_HANDLE;
    }
    if (g_scan.scratch_mem != VK_NULL_HANDLE && vk->free_memory) {
        vk->free_memory(RDNA4R.dev, g_scan.scratch_mem, NULL);
        g_scan.scratch_mem = VK_NULL_HANDLE;
    }
    g_scan.alloc_slot_bytes = 0ull;
    g_scan.alloc_scratch_bytes = 0ull;
}

static void gm_scanout_release_locked(void) {
    garnet_scan_health_begin_release(&g_scan.health);
    if (g_scanTimer) {
        dispatch_source_cancel(g_scanTimer);
        g_scanTimer = nil;
    }
    if (g_scan.acquired && g_scan.fr && RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE) {
        uint64_t out[2] = { 0ull, 0ull };
        int rc = g_scan.fr(RDNA4R.dev, out);
        RDNA4LOG("scanout: release rc=%d verified=%llu plane_mc=0x%llx",
                 rc, (unsigned long long)out[0], (unsigned long long)out[1]);
    }
    gm_scanout_cancel_all_retries_locked();
    g_scan.acquired = false;
    g_scan.gen++;
    g_scan.last_presented_serial = 0ull;
    g_scan.latest_ready_serial = 0ull;
    g_scan.last_l10r_ns = 0ull;
    g_scan.last_bgra_status_poll_ns = 0ull;
    g_scan.native_l10r_seen = false;
    garnet_scan_health_on_release(&g_scan.health, 0ull, 0ull);
}

static _Atomic int g_scanPostReleaseFlushQueued = 0;

static void gm_scanout_schedule_post_release_vs_flush(void) {
    if (!rdna4_is_ws() || !RDNA4R.ok) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&g_scanPostReleaseFlushQueued, &expected, 1,
                                                 memory_order_acq_rel, memory_order_relaxed)) {
        return;
    }
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        atomic_store_explicit(&g_scanPostReleaseFlushQueued, 0, memory_order_release);
        if (rdna4_is_ws() && gm_surface_ensure_init()) {
            (void)gm_vs_cache_flush_idle(&g_vsCache, rdna4_now() + GM_VS_IDLE_FLUSH_NS,
                                         gm_surface_flush_cb, NULL);
        }
    });
}

static void gm_scanout_release_for_reject_locked(const char *why, uint64_t nowNs) {
    gm_scanout_release_locked();
    gm_scanout_clear_cs_cache();
    g_scan.state = GM_SCANOUT_UNBOUND;
    garnet_scan_health_on_release(&g_scan.health, nowNs, GARNET_SCAN_REACQUIRE_COOLDOWN_NS);
    gm_scanout_schedule_post_release_vs_flush();
    RDNA4LOG("scanout: released HUBP0 to DisplayPipe (%s); cooldown 250 ms", why ? why : "reject");
}

static void gm_scanout_note_in_cb_reject_locked(uint32_t sid, const char *why, uint64_t nowNs) {
    if (g_scan.state != GM_SCANOUT_ACTIVE || !g_scan.acquired) return;
    if (garnet_scan_health_note_in_cb_reject(&g_scan.health, sid)) {
        gm_scanout_release_for_reject_locked(why, nowNs);
    }
}

static void gm_scanout_note_try_present_reject_locked(uint32_t sid, const char *why, uint64_t nowNs) {
    if (g_scan.state != GM_SCANOUT_ACTIVE || !g_scan.acquired) return;
    if (garnet_scan_health_note_try_present_reject(&g_scan.health, sid)) {
        gm_scanout_release_for_reject_locked(why, nowNs);
    }
}

static void gm_scanout_release_dual_same_geom_locked(uint64_t nowNs) {
    const bool wasDual = (g_scan.health.dual_same_geom != 0u);
    if (g_scan.acquired || g_scan.state == GM_SCANOUT_ACTIVE) {
        gm_scanout_release_locked();
        gm_scanout_clear_cs_cache();
    }
    g_scan.state = GM_SCANOUT_UNBOUND;
    garnet_scan_health_note_dual_same_geom(&g_scan.health, nowNs, GARNET_SCAN_REACQUIRE_COOLDOWN_NS);
    if (!wasDual) {
        RDNA4LOG("scanout: secondary display shares identical geometry; leaving DisplayPipe active");
    }
}

static bool gm_scanout_is_secondary_display_locked(uint32_t surfW, uint32_t surfH, uint64_t nowNs) {
    if (g_scan.pw == 0u || g_scan.ph == 0u || (surfW == g_scan.pw && surfH == g_scan.ph))
        return false;
    if (garnet_scan_health_is_secondary_surface(&g_scan.health, surfW, surfH, g_scan.pw, g_scan.ph))
        return true;
    /* Refresh dual-display topology once if a geometry mismatch arrives while ACTIVE
     * so Display 1 hotplug between 1 Hz keepalive ticks never poisons consec_rejects. */
    if (g_scan.state == GM_SCANOUT_ACTIVE && g_scan.acquired && g_scan.fq &&
        RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE) {
        struct rdna4n_scan_query q;
        memset(&q, 0, sizeof(q));
        if (g_scan.fq(RDNA4R.dev, &q) == 0) {
            garnet_scan_health_set_dual_active(&g_scan.health,
                                               (q.flags & RDNA4N_SCANQ_DUAL_ACTIVE) != 0u ? 1 : 0);
            if ((q.flags & RDNA4N_SCANQ_DUAL_SAME_GEOM) != 0u) {
                gm_scanout_release_dual_same_geom_locked(nowNs);
                return false;
            }
            if (garnet_scan_health_is_secondary_surface(&g_scan.health, surfW, surfH,
                                                        g_scan.pw, g_scan.ph)) {
                return true;
            }
        }
    }
    return false;
}

static void gm_scanout_free_host_imps_locked(void) {
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    for (uint32_t i = 0u; i < GM_SCANOUT_IMP_CAP; ++i) {
        gm_scan_host_imp_t *e = &g_scan.host_imp[i];
        if (!e->occupied || e->refcnt > 0u) continue;
        if (e->buf != VK_NULL_HANDLE && vk->destroy_buffer) {
            vk->destroy_buffer(RDNA4R.dev, e->buf, NULL);
        }
        if (e->mem != VK_NULL_HANDLE && vk->free_memory) {
            vk->free_memory(RDNA4R.dev, e->mem, NULL);
        }
        memset(e, 0, sizeof(*e));
    }
}

static void gm_scanout_off_locked(const char *why) {
    gm_scanout_release_locked();
    gm_scanout_clear_cs_cache();
    g_scan.state = GM_SCANOUT_OFF;
    gm_scanout_free_slots_locked();
    gm_scanout_free_host_imps_locked();
    if (why) RDNA4LOG("scanout: OFF (%s); falling back to DisplayPipe", why);
}

static void gm_scanout_rebind_mode_change_locked(void) {
    garnet_scan_health_begin_release(&g_scan.health);
    if (g_scanTimer) {
        dispatch_source_cancel(g_scanTimer);
        g_scanTimer = nil;
    }
    gm_scanout_cancel_all_retries_locked();
    gm_scanout_clear_cs_cache();
    g_scan.acquired = false;
    g_scan.state = GM_SCANOUT_UNBOUND;
    g_scan.gen++;
    g_scan.last_presented_serial = 0ull;
    g_scan.latest_ready_serial = 0ull;
    g_scan.last_l10r_ns = 0ull;
    g_scan.last_bgra_status_poll_ns = 0ull;
    g_scan.native_l10r_seen = false;
    garnet_scan_health_on_release(&g_scan.health, 0ull, 0ull);
    g_scan.health.dual_same_geom = 0u;
    if (g_scan.fq && RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE) {
        struct rdna4n_scan_query q;
        memset(&q, 0, sizeof(q));
        uint32_t pitch = 0u;
        uint64_t slotBytes = 0ull;
        const bool hasRawReg = (g_scan.raw_call != NULL && g_scan.bo_handle != NULL);
        if (g_scan.fq(RDNA4R.dev, &q) == 0) {
            garnet_scan_health_set_dual_active(&g_scan.health,
                                               (q.flags & RDNA4N_SCANQ_DUAL_ACTIVE) != 0u ? 1 : 0);
            if (gm_scanout_query_valid(&q, hasRawReg, &pitch, &slotBytes)) {
                g_scan.pw = q.plane_w;
                g_scan.ph = q.plane_h;
                g_scan.pitch = pitch;
                g_scan.live_fmt = q.hubp_format;
                g_scan.hdr_active = (q.flags & RDNA4N_SCANQ_HDR10) != 0 ? 1u : 0u;
                g_scan.refresh_mhz = q.refresh_mhz;
                g_scan.slot_bytes = slotBytes;
            }
            if ((q.flags & RDNA4N_SCANQ_DUAL_SAME_GEOM) != 0u) {
                gm_scanout_release_dual_same_geom_locked(rdna4_now());
            }
        }
    }
    gm_scanout_schedule_post_release_vs_flush();
    RDNA4LOG("scanout: kernel released plane for display mode change; re-bound %ux%u pitch=%u fmt=%u hdr=%u",
             g_scan.pw, g_scan.ph, g_scan.pitch, g_scan.live_fmt, g_scan.hdr_active);
}

static void gm_scanout_atexit(void) {
    pthread_mutex_lock(&g_scanMu);
    if (g_scan.acquired) {
        gm_scanout_release_locked();
        g_scan.state = GM_SCANOUT_OFF;
    }
    pthread_mutex_unlock(&g_scanMu);
}

static void gm_scanout_keepalive_tick(void) {
    pthread_mutex_lock(&g_scanMu);
    if (g_scan.state == GM_SCANOUT_ACTIVE && g_scan.acquired && g_scan.fs &&
        RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE) {
        const uint64_t nowNs = rdna4_now();
        if (garnet_scan_health_allow_keepalive(&g_scan.health)) {
            g_scan.health.unhealthy_ticks = 0u;
            struct rdna4n_scan_status st;
            memset(&st, 0, sizeof(st));
            int rc = g_scan.fs(RDNA4R.dev, &st);
            gm_scanout_status_verdict_t v = gm_scanout_status_verdict(rc, &st);
            if (v == GM_SCANOUT_ST_MODE_CHANGE) {
                gm_scanout_rebind_mode_change_locked();
            } else if (v == GM_SCANOUT_ST_FAIL_CLOSED) {
                gm_scanout_off_locked("keep-alive status lost plane");
            } else if (g_scan.fq) {
                struct rdna4n_scan_query q;
                memset(&q, 0, sizeof(q));
                if (g_scan.fq(RDNA4R.dev, &q) == 0) {
                    garnet_scan_health_set_dual_active(&g_scan.health,
                                                       (q.flags & RDNA4N_SCANQ_DUAL_ACTIVE) != 0u ? 1 : 0);
                    if ((q.flags & RDNA4N_SCANQ_DUAL_SAME_GEOM) != 0u) {
                        gm_scanout_release_dual_same_geom_locked(nowNs);
                    } else {
                        uint32_t pitch = 0u;
                        uint64_t slotBytes = 0ull;
                        const bool hasRawReg = (g_scan.raw_call != NULL && g_scan.bo_handle != NULL);
                        if (gm_scanout_query_valid(&q, hasRawReg, &pitch, &slotBytes)) {
                            const uint32_t newHdr = (q.flags & RDNA4N_SCANQ_HDR10) != 0 ? 1u : 0u;
                            if (garnet_scan_live_fmt_needs_rebind(1, g_scan.live_fmt, q.hubp_format) ||
                                q.plane_w != g_scan.pw || q.plane_h != g_scan.ph ||
                                pitch != g_scan.pitch) {
                                gm_scanout_release_for_reject_locked(
                                    "keep-alive detected plane format/geometry change", nowNs);
                            } else if (newHdr != g_scan.hdr_active) {
                                g_scan.hdr_active = newHdr;
                                g_scan.native_l10r_seen = false;
                                g_scan.last_l10r_ns = 0ull;
                                g_scan.last_bgra_status_poll_ns = 0ull;
                                gm_scanout_clear_cs_cache();
                                RDNA4LOG("scanout: keep-alive updated HDR state -> %u", newHdr);
                            }
                        }
                    }
                }
            }
        } else if (garnet_scan_health_note_unhealthy_tick(&g_scan.health) &&
                   !gm_scanout_any_slot_busy_locked()) {
            /* Release cleanly before the 5 s kernel kIdleNs watchdog fires and forces GM_SCANOUT_OFF. */
            gm_scanout_release_for_reject_locked("unhealthy keep-alive timeout", nowNs);
        }
    }
    pthread_mutex_unlock(&g_scanMu);
    /* Flush dirty WindowServer OPTIMAL+DCC display surfaces to IOSurface DRAM only while
     * Screen Sharing / capture is active; skip unconditional 50 ms readback on idle desktop. */
    if (rdna4_is_ws() && gm_surface_ensure_init()) {
        const uint64_t flushNowNs = rdna4_now();
        const uint64_t captureUntil = atomic_load_explicit(&g_vsCaptureActiveUntilNs, memory_order_acquire);
        const bool captureActive = (captureUntil != 0ull && flushNowNs < captureUntil);
        if (gm_vs_idle_flush_should_run(false, captureActive, false)) {
            (void)gm_vs_cache_flush_idle(&g_vsCache, flushNowNs, gm_surface_flush_cb, NULL);
        }
    }
}

static void gm_scanout_bind_locked(void) {
    if (g_scan.bound) return;
    g_scan.bound = true;
    garnet_scan_health_reset(&g_scan.health);
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) {
        g_scan.kslot[i] = RDNA4N_SCAN_NO_SLOT;
    }

    const bool testMode = gm_surf_test_dispflip_enabled();
    const bool noflipFile = (access(GM_SCANOUT_NOFLIP_FILE, F_OK) == 0);
    const char *flipEnv = getenv("GARNET_SCANOUT_FLIP");
    if (!gm_scanout_enabled(rdna4_is_ws() ? true : false, testMode, noflipFile, flipEnv)) {
        g_scan.state = GM_SCANOUT_OFF;
        return;
    }

    void *lib = gm_scanout_radv_dlhandle();
    g_scan.fq = (gm_scan_query_fn)dlsym(lib, "radv_darwin_scanout_query");
    g_scan.fa = (gm_scan_acquire_fn)dlsym(lib, "radv_darwin_scanout_acquire");
    g_scan.fg = (gm_scan_register_fn)dlsym(lib, "radv_darwin_scanout_register");
    g_scan.fp = (gm_scan_present_fn)dlsym(lib, "radv_darwin_scanout_present");
    g_scan.fs = (gm_scan_status_fn)dlsym(lib, "radv_darwin_scanout_status");
    g_scan.fr = (gm_scan_release_fn)dlsym(lib, "radv_darwin_scanout_release");
    g_scan.raw_call = (gm_scan_raw_call_fn)dlsym(lib, "radv_darwin_rdna4n_call");
    g_scan.bo_handle = (gm_scan_bo_handle_fn)dlsym(lib, "radv_darwin_rdna4n_bo_handle");
    if (!g_scan.fq || !g_scan.fa || !g_scan.fg || !g_scan.fp || !g_scan.fs || !g_scan.fr) {
        g_scan.fr = NULL;
        gm_scanout_off_locked("radv_darwin_scanout_* symbols unavailable");
        return;
    }

    struct rdna4n_scan_query q;
    memset(&q, 0, sizeof(q));
    int rc = g_scan.fq(RDNA4R.dev, &q);
    uint32_t pitch = 0u;
    uint64_t slotBytes = 0ull;
    const bool hasRawReg = (g_scan.raw_call != NULL && g_scan.bo_handle != NULL);
    if (rc != 0) {
        gm_scanout_acq_verdict_t av = gm_scanout_acquire_verdict(
            rc, &g_scan.transient_fails, GM_SCAN_MAX_TRANSIENT_ACQUIRE);
        if (av == GM_SCANOUT_ACQ_RETRY) {
            g_scan.bound = false;
            return;
        }
        gm_scanout_off_locked("scanout_query failed");
        return;
    }
    const bool qValid = gm_scanout_query_valid(&q, hasRawReg, &pitch, &slotBytes);
    garnet_scan_health_set_dual_active(&g_scan.health,
                                       (q.flags & RDNA4N_SCANQ_DUAL_ACTIVE) != 0u ? 1 : 0);
    if ((q.flags & RDNA4N_SCANQ_DUAL_SAME_GEOM) != 0u) {
        g_scan.transient_fails = 0u;
        if (qValid) {
            g_scan.pw = q.plane_w;
            g_scan.ph = q.plane_h;
            g_scan.pitch = pitch;
            g_scan.live_fmt = q.hubp_format;
            g_scan.hdr_active = (q.flags & RDNA4N_SCANQ_HDR10) != 0 ? 1u : 0u;
            g_scan.refresh_mhz = q.refresh_mhz;
            g_scan.slot_bytes = slotBytes;
        }
        gm_scanout_release_dual_same_geom_locked(rdna4_now());
        return;
    }
    if (!qValid) {
        gm_scanout_off_locked("scanout_query unsupported or invalid plane geometry");
        return;
    }
    g_scan.transient_fails = 0u;
    g_scan.pw = q.plane_w;
    g_scan.ph = q.plane_h;
    g_scan.pitch = pitch;
    g_scan.live_fmt = q.hubp_format;
    g_scan.hdr_active = (q.flags & RDNA4N_SCANQ_HDR10) != 0 ? 1u : 0u;
    g_scan.refresh_mhz = q.refresh_mhz;
    g_scan.slot_bytes = slotBytes;
    g_scan.native_l10r_seen = false;
    g_scan.last_l10r_ns = 0ull;
    g_scan.last_bgra_status_poll_ns = 0ull;
    g_scan.latest_ready_serial = 0ull;
    g_scan.state = GM_SCANOUT_UNBOUND;
    RDNA4LOG("scanout: bound %ux%u pitch=%u fmt=%u hdr=%u flags=0x%x slot_bytes=%llu",
             g_scan.pw, g_scan.ph, g_scan.pitch, g_scan.live_fmt, g_scan.hdr_active, q.flags,
             (unsigned long long)g_scan.slot_bytes);
}

static int gm_scanout_register_slot_locked(VkDeviceMemory mem, uint32_t *slotOut, uint64_t *mcOut) {
    if (g_scan.live_fmt == RDNA4N_SCAN_FMT_ARGB8888 && g_scan.fg) {
        return g_scan.fg(RDNA4R.dev, mem, 0ull, g_scan.pitch, g_scan.pw, g_scan.ph, slotOut, mcOut);
    }
    if (g_scan.raw_call && g_scan.bo_handle) {
        uint32_t handle = 0u;
        int rc = g_scan.bo_handle(RDNA4R.dev, mem, &handle);
        if (rc != 0) return rc;
        const struct rdna4n_scan_reg reg = {
            .handle = handle,
            .reserved0 = 0u,
            .offset = 0ull,
            .pitch_bytes = g_scan.pitch,
            .height = g_scan.ph,
            .width = g_scan.pw,
            .format = g_scan.live_fmt,
        };
        uint64_t out[2] = { 0ull, 0ull };
        uint32_t nout = 2u;
        rc = g_scan.raw_call(RDNA4R.dev, RDNA4N_SEL_SCAN_REGISTER, NULL, 0u,
                             &reg, sizeof(reg), out, &nout, NULL, NULL);
        if (rc != 0) return rc;
        if (nout != 2u) return -EIO;
        *slotOut = (uint32_t)out[0];
        *mcOut = out[1];
        return 0;
    }
    return -ENOSYS;
}

static bool gm_scanout_alloc_slots_locked(void) {
    if (g_scan.alloc_slot_bytes == g_scan.slot_bytes && g_scan.slot_bytes != 0ull &&
        g_scan.buf[0] != VK_NULL_HANDLE && g_scan.mem[0] != VK_NULL_HANDLE) {
        return true;
    }
    gm_scanout_free_slots_locked();
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_buffer || !vk->allocate_memory || !vk->bind_buffer_memory) return false;

    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) {
        VkBufferCreateInfo bci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = (VkDeviceSize)g_scan.slot_bytes,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &g_scan.buf[i]) != VK_SUCCESS) {
            gm_scanout_free_slots_locked();
            return false;
        }
        VkMemoryRequirements mr;
        memset(&mr, 0, sizeof(mr));
        rdna4_requirements2(g_scan.buf[i], VK_NULL_HANDLE, &mr, NULL, NULL, NO);
        int mt = rdna4_find_mem(mr.memoryTypeBits,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (mt < 0 || mr.size == 0u) {
            gm_scanout_free_slots_locked();
            return false;
        }
        VkMemoryAllocateInfo mai = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = mr.size,
            .memoryTypeIndex = (uint32_t)mt,
        };
        if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &g_scan.mem[i]) != VK_SUCCESS ||
            vk->bind_buffer_memory(RDNA4R.dev, g_scan.buf[i], g_scan.mem[i], 0u) != VK_SUCCESS) {
            gm_scanout_free_slots_locked();
            return false;
        }
    }
    g_scan.alloc_slot_bytes = g_scan.slot_bytes;
    return true;
}

/* Dedicated non-scanout intermediate VRAM buffer for compute scanout conversions
 * ('BGRA'->'l10r', 'w30r'->PQ, and 8-Bpp 'RGhA'->PQ). Pre-sizes for 8-Bpp HDR10 FP16
 * when HDR is active so mid-stream growth is avoided, and never replaces an existing
 * scratch buffer while any scanout slot is busy (preventing GPU UAF). */
static bool gm_scanout_ensure_scratch_locked(size_t needBytes) {
    uint64_t targetBytes = g_scan.slot_bytes;
    if (g_scan.hdr_active != 0u) {
        uint64_t hdr8Bytes = 0ull;
        if (!__builtin_mul_overflow((uint64_t)g_scan.pw, (uint64_t)g_scan.ph, &hdr8Bytes) &&
            !__builtin_mul_overflow(hdr8Bytes, 8ull, &hdr8Bytes) &&
            hdr8Bytes > targetBytes) {
            targetBytes = hdr8Bytes;
        }
        if (g_scan.slot_bytes <= UINT64_MAX / 2ull && g_scan.slot_bytes * 2ull > targetBytes) {
            targetBytes = g_scan.slot_bytes * 2ull;
        }
    }
    if ((uint64_t)needBytes > targetBytes) targetBytes = (uint64_t)needBytes;
    if (targetBytes == 0ull || targetBytes > UINT64_MAX - 65535ull) return false;
    targetBytes = (targetBytes + 65535ull) & ~UINT64_C(65535);
    if (g_scan.alloc_scratch_bytes >= targetBytes &&
        g_scan.scratch_buf != VK_NULL_HANDLE && g_scan.scratch_mem != VK_NULL_HANDLE) {
        return true;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE ||
        !vk->create_buffer || !vk->allocate_memory || !vk->bind_buffer_memory) {
        return false;
    }
    /* Fail closed if an existing scratch buffer must be replaced while any scanout slot
     * is busy: !busy guarantees zero recording or in-flight scanout CBs reference it. */
    if ((g_scan.scratch_buf != VK_NULL_HANDLE || g_scan.scratch_mem != VK_NULL_HANDLE) &&
        gm_scanout_any_slot_busy_locked()) {
        return false;
    }

    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = (VkDeviceSize)targetBytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    rdna4_requirements2(buf, VK_NULL_HANDLE, &mr, NULL, NULL, NO);
    int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0 || mr.size == 0u) {
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return false;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = mr.size,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem) != VK_SUCCESS ||
        vk->bind_buffer_memory(RDNA4R.dev, buf, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return false;
    }

    VkBuffer oldBuf = g_scan.scratch_buf;
    VkDeviceMemory oldMem = g_scan.scratch_mem;
    g_scan.scratch_buf = buf;
    g_scan.scratch_mem = mem;
    g_scan.alloc_scratch_bytes = targetBytes;

    if (oldBuf != VK_NULL_HANDLE && vk->destroy_buffer)
        vk->destroy_buffer(RDNA4R.dev, oldBuf, NULL);
    if (oldMem != VK_NULL_HANDLE && vk->free_memory)
        vk->free_memory(RDNA4R.dev, oldMem, NULL);
    return true;
}

static bool gm_scanout_acquire_locked(void) {
    if (g_scan.state != GM_SCANOUT_UNBOUND) return g_scan.state == GM_SCANOUT_ACTIVE;
    if (gm_scanout_any_slot_busy_locked()) return false;
    const uint64_t nowNs = rdna4_now();
    if (!garnet_scan_health_can_acquire(&g_scan.health, nowNs)) return false;

    struct rdna4n_scan_query q;
    memset(&q, 0, sizeof(q));
    uint32_t pitch = 0u;
    uint64_t slotBytes = 0ull;
    const bool hasRawReg = (g_scan.raw_call != NULL && g_scan.bo_handle != NULL);
    const int qrc = g_scan.fq(RDNA4R.dev, &q);
    if (qrc == 0) {
        garnet_scan_health_set_dual_active(&g_scan.health,
                                           (q.flags & RDNA4N_SCANQ_DUAL_ACTIVE) != 0u ? 1 : 0);
    }
    if (qrc == 0 && (q.flags & RDNA4N_SCANQ_DUAL_SAME_GEOM) != 0u) {
        gm_scanout_release_dual_same_geom_locked(nowNs);
        return false;
    }
    if (qrc == 0 && gm_scanout_query_valid(&q, hasRawReg, &pitch, &slotBytes)) {
        const uint32_t newHdr = (q.flags & RDNA4N_SCANQ_HDR10) != 0 ? 1u : 0u;
        if (q.hubp_format != g_scan.live_fmt || newHdr != g_scan.hdr_active) {
            g_scan.native_l10r_seen = false;
            g_scan.last_l10r_ns = 0ull;
            g_scan.last_bgra_status_poll_ns = 0ull;
            gm_scanout_clear_cs_cache();
        }
        g_scan.pw = q.plane_w;
        g_scan.ph = q.plane_h;
        g_scan.pitch = pitch;
        g_scan.live_fmt = q.hubp_format;
        g_scan.hdr_active = newHdr;
        g_scan.refresh_mhz = q.refresh_mhz;
        g_scan.slot_bytes = slotBytes;
        g_scan.health.dual_same_geom = 0u;
    } else if (g_scan.health.dual_same_geom != 0u) {
        g_scan.health.reacquire_after_ns = nowNs + GARNET_SCAN_REACQUIRE_COOLDOWN_NS;
        return false;
    }
    if (g_scan.alloc_slot_bytes != g_scan.slot_bytes ||
        (g_scan.scratch_buf != VK_NULL_HANDLE && g_scan.alloc_scratch_bytes < g_scan.slot_bytes)) {
        gm_scanout_free_slots_locked();
    }

    uint64_t cmc = 0ull, fc = 0ull;
    int rc = g_scan.fa(RDNA4R.dev, &cmc, &fc);
    gm_scanout_acq_verdict_t av = gm_scanout_acquire_verdict(
        rc, &g_scan.transient_fails, GM_SCAN_MAX_TRANSIENT_ACQUIRE);
    if (av == GM_SCANOUT_ACQ_RETRY) return false;
    if (av == GM_SCANOUT_ACQ_FAIL_CLOSED) {
        gm_scanout_off_locked("scanout_acquire failed");
        return false;
    }
    g_scan.acquired = true;

    if (!gm_scanout_alloc_slots_locked()) {
        gm_scanout_off_locked("visible-VRAM scanout slot allocation failed");
        return false;
    }
    for (uint32_t i = 0u; i < RDNA4N_SCAN_MAX_SLOTS; ++i) {
        uint32_t ksl = RDNA4N_SCAN_NO_SLOT;
        uint64_t mc = 0ull;
        rc = gm_scanout_register_slot_locked(g_scan.mem[i], &ksl, &mc);
        if (rc != 0 || ksl >= RDNA4N_SCAN_MAX_SLOTS) {
            gm_scanout_off_locked("scanout_register failed");
            return false;
        }
        g_scan.kslot[i] = ksl;
    }

    g_scan.state = GM_SCANOUT_ACTIVE;
    g_scan.gen++;
    garnet_scan_health_on_acquire(&g_scan.health);
    if (!g_scan.exit_set) {
        g_scan.exit_set = true;
        atexit(gm_scanout_atexit);
    }
    dispatch_source_t t = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                                 dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    if (t) {
        dispatch_source_set_timer(t, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                  NSEC_PER_SEC, NSEC_PER_SEC / 10);
        dispatch_source_set_event_handler(t, ^{ gm_scanout_keepalive_tick(); });
        g_scanTimer = t;
        dispatch_resume(t);
    }
    RDNA4LOG("scanout: ACQUIRED %ux%u pitch=%u fmt=%u console_mc=0x%llx fc=%llu",
             g_scan.pw, g_scan.ph, g_scan.pitch, g_scan.live_fmt,
             (unsigned long long)cmc, (unsigned long long)fc);
    return true;
}

static bool gm_scanout_copy_from_vs_vram(uint32_t sid, uint32_t surfFourcc,
                                         uint32_t pw, uint32_t ph,
                                         uint32_t pitch, VkBuffer dstBuf) {
    VkImage optImg = VK_NULL_HANDLE;
    uint64_t vsId = 0ull;
    VkImageLayout origLay = VK_IMAGE_LAYOUT_UNDEFINED;
    gm_mutex_lock(&g_vsCache.surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &g_vsCache.entries[i];
        if (e->occupied && e->iosurface_id == sid && e->opt_img != VK_NULL_HANDLE &&
            e->width == pw && e->height == ph &&
            garnet_scan_mtl_fmt_matches_fourcc(surfFourcc, e->mtl_fmt)) {
            e->refcnt++;
            optImg = e->opt_img;
            vsId = e->vs_id;
            origLay = e->last_layout;
            break;
        }
    }
    gm_mutex_unlock(&g_vsCache.surface_mu);
    if (optImg == VK_NULL_HANDLE) return false;

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    const VkImageLayout srcLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (origLay == VK_IMAGE_LAYOUT_UNDEFINED || origLay == VK_IMAGE_LAYOUT_PREINITIALIZED) {
        origLay = RDNA4R.unifiedLayouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    BOOL copied = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = origLay,
            .newLayout = srcLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = optImg,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
        };
        if (vk->cmd_pipeline_barrier) {
            vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0u, 0u, NULL, 0u, NULL, 1u, &toSrc);
        }
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = pitch / 4u,
            .bufferImageHeight = ph,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { pw, ph, 1u },
        };
        if (vk->cmd_copy_image_to_buffer) {
            vk->cmd_copy_image_to_buffer(cmd, optImg, srcLay, dstBuf, 1u, &bic);
        }
        VkMemoryBarrier vis = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
        };
        if (srcLay != origLay) {
            VkImageMemoryBarrier toOrig = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                 VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                .oldLayout = srcLay,
                .newLayout = origLay,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .image = optImg,
                .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
            };
            if (vk->cmd_pipeline_barrier) {
                vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0u, 1u, &vis, 0u, NULL, 1u, &toOrig);
            }
        } else if (vk->cmd_pipeline_barrier) {
            vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     0u, 1u, &vis, 0u, NULL, 0u, NULL);
        }
    }, NULL);
    gm_vs_cache_put(&g_vsCache, vsId);
    return copied ? true : false;
}

static VkBuffer gm_scanout_acquire_host_buf(uint32_t sid, void *hostBase,
                                            size_t copyBytes, size_t allocSz,
                                            uint32_t *slotIdxOut) {
    if (slotIdxOut) *slotIdxOut = UINT32_MAX;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.coreDev.feats.external_memory_host || !hostBase ||
        (((uintptr_t)hostBase & 4095u) != 0u) ||
        !vk->create_buffer || !vk->get_mem_host_ptr_props ||
        !vk->allocate_memory || !vk->bind_buffer_memory || !vk->cmd_copy_buffer) {
        return VK_NULL_HANDLE;
    }
    const VkDeviceSize alignedSz = (VkDeviceSize)((copyBytes + 4095ull) & ~4095ull);
    const VkDeviceSize alignedAlloc = (VkDeviceSize)((allocSz + 4095ull) & ~4095ull);
    if (alignedSz == 0u || (alignedAlloc > 0u && alignedSz > alignedAlloc)) return VK_NULL_HANDLE;

    const uint64_t nowNs = rdna4_now();
    pthread_mutex_lock(&g_scanMu);
    for (uint32_t i = 0u; i < GM_SCANOUT_IMP_CAP; ++i) {
        gm_scan_host_imp_t *e = &g_scan.host_imp[i];
        if (e->occupied && e->sid == sid && e->host_base == hostBase && e->alloc_size == alignedSz) {
            e->refcnt++;
            e->last_used_ns = nowNs;
            VkBuffer b = e->buf;
            pthread_mutex_unlock(&g_scanMu);
            if (slotIdxOut) *slotIdxOut = i;
            return b;
        }
    }
    pthread_mutex_unlock(&g_scanMu);

    VkExternalMemoryBufferCreateInfo extBuf = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &extBuf,
        .size = alignedSz,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (vk->create_buffer(RDNA4R.dev, &bci, NULL, &buf) != VK_SUCCESS) return VK_NULL_HANDLE;

    VkMemoryRequirements mr;
    memset(&mr, 0, sizeof(mr));
    rdna4_requirements2(buf, VK_NULL_HANDLE, &mr, NULL, NULL, NO);
    VkMemoryHostPointerPropertiesEXT hp = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT,
    };
    if (mr.size > alignedSz ||
        vk->get_mem_host_ptr_props(RDNA4R.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                   hostBase, &hp) != VK_SUCCESS) {
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return VK_NULL_HANDLE;
    }
    int mt = gm_vk_find_mem_type(&RDNA4R.mp, mr.memoryTypeBits & hp.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT, 0u);
    if (mt < 0) {
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return VK_NULL_HANDLE;
    }
    VkImportMemoryHostPointerInfoEXT imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        .pHostPointer = hostBase,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &imp,
        .allocationSize = alignedSz,
        .memoryTypeIndex = (uint32_t)mt,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vk->allocate_memory(RDNA4R.dev, &mai, NULL, &mem) != VK_SUCCESS ||
        vk->bind_buffer_memory(RDNA4R.dev, buf, mem, 0u) != VK_SUCCESS) {
        if (mem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        return VK_NULL_HANDLE;
    }

    VkBuffer evictBuf = VK_NULL_HANDLE;
    VkDeviceMemory evictMem = VK_NULL_HANDLE;
    int target = -1;
    uint64_t oldest = UINT64_MAX;
    pthread_mutex_lock(&g_scanMu);
    for (uint32_t i = 0u; i < GM_SCANOUT_IMP_CAP; ++i) {
        gm_scan_host_imp_t *e = &g_scan.host_imp[i];
        if (!e->occupied) {
            target = (int)i;
            break;
        }
        if (e->refcnt == 0u && e->last_used_ns < oldest) {
            oldest = e->last_used_ns;
            target = (int)i;
        }
    }
    if (target >= 0) {
        gm_scan_host_imp_t *e = &g_scan.host_imp[target];
        if (e->occupied) {
            evictBuf = e->buf;
            evictMem = e->mem;
        }
        *e = (gm_scan_host_imp_t){
            .occupied = true,
            .sid = sid,
            .host_base = hostBase,
            .alloc_size = alignedSz,
            .buf = buf,
            .mem = mem,
            .refcnt = 1u,
            .last_used_ns = nowNs,
        };
    }
    pthread_mutex_unlock(&g_scanMu);

    if (evictBuf != VK_NULL_HANDLE && vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, evictBuf, NULL);
    if (evictMem != VK_NULL_HANDLE && vk->free_memory) vk->free_memory(RDNA4R.dev, evictMem, NULL);

    if (target < 0) {
        if (vk->destroy_buffer) vk->destroy_buffer(RDNA4R.dev, buf, NULL);
        if (vk->free_memory) vk->free_memory(RDNA4R.dev, mem, NULL);
        return VK_NULL_HANDLE;
    }
    if (slotIdxOut) *slotIdxOut = (uint32_t)target;
    return buf;
}

static void gm_scanout_release_host_buf(uint32_t slotIdx) {
    if (slotIdx >= GM_SCANOUT_IMP_CAP) return;
    pthread_mutex_lock(&g_scanMu);
    if (g_scan.host_imp[slotIdx].occupied && g_scan.host_imp[slotIdx].refcnt > 0u) {
        g_scan.host_imp[slotIdx].refcnt--;
    }
    pthread_mutex_unlock(&g_scanMu);
}

static bool gm_scanout_copy_staging_buf_to_slot(RDNA4Buffer *staging, size_t copyBytes,
                                               VkBuffer dstBuf, BOOL *unresolved) {
    VkBuffer srcBuf = [staging vkBuffer];
    if (srcBuf == VK_NULL_HANDLE || dstBuf == VK_NULL_HANDLE || copyBytes == 0u) return false;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->cmd_copy_buffer) return false;
    return rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkBufferCopy bc = { .srcOffset = [staging rdna4VkOffset], .dstOffset = 0u, .size = (VkDeviceSize)copyBytes };
        vk->cmd_copy_buffer(cmd, srcBuf, dstBuf, 1u, &bc);
        VkMemoryBarrier vis = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
        };
        if (vk->cmd_pipeline_barrier) {
            vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     0u, 1u, &vis, 0u, NULL, 0u, NULL);
        }
    }, unresolved) ? true : false;
}

static bool gm_scanout_copy_surface_to_slot(IOSurfaceRef surf, uint32_t sid,
                                            uint32_t surfFourcc,
                                            RDNA4Buffer *staging, uint32_t stagingBpr,
                                            uint32_t pw, uint32_t ph, uint32_t pitch,
                                            size_t allocSz,
                                            VkBuffer dstBuf, VkDeviceMemory dstMem, BOOL *unresolved) {
    const size_t copyBytes = (size_t)pitch * (size_t)ph;
    if (copyBytes == 0u) return false;

    /* Fast path 0: GPU DMA from CB N's atomic staging snapshot (immune to live VkImage races). */
    if (staging && stagingBpr == pitch && staging->_len >= copyBytes) {
        if (gm_scanout_copy_staging_buf_to_slot(staging, copyBytes, dstBuf, unresolved)) return true;
        if (*unresolved) {
            rdna4_quarantine(staging, VK_ERROR_DEVICE_LOST);
            return false;
        }
    }
    /* Fast path 1: GPU VRAM-to-VRAM copy when WindowServer holds the surface in g_vsCache. */
    if (gm_scanout_copy_from_vs_vram(sid, surfFourcc, pw, ph, pitch, dstBuf)) return true;

    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return false;
    void *hostBase = IOSurfaceGetBaseAddress(surf);
    bool ok = false;

    /* Fast path 2: Zero-copy GPU DMA from imported host-memory IOSurface into visible-VRAM slot. */
    if (hostBase) {
        uint32_t impIdx = UINT32_MAX;
        VkBuffer srcBuf = gm_scanout_acquire_host_buf(sid, hostBase, copyBytes, allocSz, &impIdx);
        if (srcBuf != VK_NULL_HANDLE) {
            const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
            ok = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
                VkBufferCopy bc = { .srcOffset = 0u, .dstOffset = 0u, .size = (VkDeviceSize)copyBytes };
                vk->cmd_copy_buffer(cmd, srcBuf, dstBuf, 1u, &bc);
                VkMemoryBarrier vis = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT,
                };
                if (vk->cmd_pipeline_barrier) {
                    vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                             0u, 1u, &vis, 0u, NULL, 0u, NULL);
                }
            }, NULL) ? true : false;
            gm_scanout_release_host_buf(impIdx);
        }
    }

    /* Fallback path: sequential WC write directly into the visible-VRAM scanout slot. */
    if (!ok && hostBase && RDNA4R.coreDev.vk.map_memory && RDNA4R.coreDev.vk.unmap_memory) {
        void *mapped = NULL;
        if (RDNA4R.coreDev.vk.map_memory(RDNA4R.dev, dstMem, 0u, (VkDeviceSize)copyBytes, 0u, &mapped) == VK_SUCCESS &&
            mapped) {
            memcpy(mapped, hostBase, copyBytes);
            if (RDNA4R.coreDev.vk.flush_mapped_memory_ranges) {
                VkMappedMemoryRange rng = {
                    .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
                    .memory = dstMem,
                    .offset = 0u,
                    .size = VK_WHOLE_SIZE,
                };
                (void)RDNA4R.coreDev.vk.flush_mapped_memory_ranges(RDNA4R.dev, 1u, &rng);
            }
            RDNA4R.coreDev.vk.unmap_memory(RDNA4R.dev, dstMem);
            ok = true;
        }
    }

    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    return ok;
}

static bool gm_scanout_compute_from_vs_vram(uint32_t sid, uint32_t surfFourcc,
                                            int slotIdx, uint32_t pw, uint32_t ph,
                                            uint32_t dstPitch, uint32_t srcBpr,
                                            garnet_colorspace_t cs,
                                            garnet_scan_action_t action,
                                            VkBuffer scratchBuf, VkBuffer dstBuf) {
    if (!garnet_scan_action_uses_compute(action))
        return false;
    if (scratchBuf == VK_NULL_HANDLE || dstBuf == VK_NULL_HANDLE) return false;
    const uint32_t srcBpp = garnet_scan_action_src_bpp(action);
    const uint32_t scratchPitch = garnet_scan_action_is_fp16(action) ? srcBpr : dstPitch;
    if (srcBpp == 0u || (scratchPitch % srcBpp) != 0u) return false;
    if (!gm_scanout_hdr_ensure_pipeline()) return false;
    garnet_hdr_pq_pc_t pcCheck;
    if (!garnet_hdr_pq_fill_pc(&pcCheck, action, cs, pw, ph, scratchPitch, dstPitch, 0u, g_scanHdr.ref_white_nits))
        return false;

    VkImage optImg = VK_NULL_HANDLE;
    uint64_t vsId = 0ull;
    VkImageLayout origLay = VK_IMAGE_LAYOUT_UNDEFINED;
    gm_mutex_lock(&g_vsCache.surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &g_vsCache.entries[i];
        if (e->occupied && e->iosurface_id == sid && e->opt_img != VK_NULL_HANDLE &&
            e->width == pw && e->height == ph &&
            garnet_scan_mtl_fmt_matches_fourcc(surfFourcc, e->mtl_fmt)) {
            e->refcnt++;
            optImg = e->opt_img;
            vsId = e->vs_id;
            origLay = e->last_layout;
            break;
        }
    }
    gm_mutex_unlock(&g_vsCache.surface_mu);
    if (optImg == VK_NULL_HANDLE) return false;

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    const VkImageLayout srcLay = RDNA4R.unifiedLayouts
        ? VK_IMAGE_LAYOUT_GENERAL
        : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (origLay == VK_IMAGE_LAYOUT_UNDEFINED || origLay == VK_IMAGE_LAYOUT_PREINITIALIZED) {
        origLay = RDNA4R.unifiedLayouts ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }
    __block bool recorded = false;
    BOOL ran = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkBufferMemoryBarrier prevCompToXfer = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = scratchBuf,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = origLay,
            .newLayout = srcLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = optImg,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
        };
        if (vk->cmd_pipeline_barrier) {
            vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0u, 0u, NULL, 1u, &prevCompToXfer, 1u, &toSrc);
        }
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = scratchPitch / srcBpp,
            .bufferImageHeight = ph,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { pw, ph, 1u },
        };
        if (vk->cmd_copy_image_to_buffer) {
            vk->cmd_copy_image_to_buffer(cmd, optImg, srcLay, scratchBuf, 1u, &bic);
        }
        if (vk->cmd_pipeline_barrier) {
            VkBufferMemoryBarrier xferToComp = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = scratchBuf,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            if (srcLay != origLay) {
                VkImageMemoryBarrier toOrig = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                    .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                    .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                     VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                    .oldLayout = srcLay,
                    .newLayout = origLay,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .image = optImg,
                    .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
                };
                vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                         0u, 0u, NULL, 1u, &xferToComp, 1u, &toOrig);
            } else {
                vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                         0u, 0u, NULL, 1u, &xferToComp, 0u, NULL);
            }
        }
        recorded = gm_scanout_hdr_record_compute_pq(
            cmd, scratchBuf, 0u, slotIdx, dstBuf, pw, ph, dstPitch, scratchPitch,
            cs, action, g_scanHdr.ref_white_nits);
    }, NULL);
    gm_vs_cache_put(&g_vsCache, vsId);
    return (ran && recorded);
}

static bool gm_scanout_compute_pq_surface_to_slot(IOSurfaceRef surf, uint32_t sid,
                                                  uint32_t surfFourcc,
                                                  RDNA4Buffer *staging, uint32_t stagingBpr,
                                                  int slotIdx, uint32_t pw, uint32_t ph,
                                                  uint32_t dstPitch, uint32_t srcBpr,
                                                  size_t allocSz, garnet_colorspace_t cs,
                                                  garnet_scan_action_t action,
                                                  VkBuffer scratchBuf, VkBuffer dstBuf,
                                                  BOOL *unresolved) {
    const size_t srcBytes = (size_t)srcBpr * (size_t)ph;
    if (srcBytes == 0u || !surf || dstBuf == VK_NULL_HANDLE) return false;
    if (!gm_scanout_hdr_ensure_pipeline()) return false;

    const uint64_t bpp = (uint64_t)garnet_scan_action_src_bpp(action);
    if (bpp != 0u && staging && stagingBpr >= pw * bpp && (stagingBpr & 3u) == 0u &&
        staging->_len >= (size_t)stagingBpr * (size_t)ph) {
        VkBuffer stgBuf = [staging vkBuffer];
        VkDeviceSize stgOff = [staging rdna4VkOffset];
        if (stgBuf != VK_NULL_HANDLE && stgOff <= UINT32_MAX && (stgOff & 3u) == 0u) {
            __block bool recorded = false;
            BOOL ran = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
                recorded = gm_scanout_hdr_record_compute_pq(
                    cmd, stgBuf, stgOff, slotIdx, dstBuf, pw, ph, dstPitch, stagingBpr,
                    cs, action, g_scanHdr.ref_white_nits);
            }, unresolved);
            if (ran && recorded) return true;
            if (unresolved && *unresolved) {
                rdna4_quarantine(staging, VK_ERROR_DEVICE_LOST);
                return false;
            }
        }
    }
    if (gm_scanout_compute_from_vs_vram(sid, surfFourcc, slotIdx, pw, ph, dstPitch, srcBpr, cs, action,
                                        scratchBuf, dstBuf)) {
        return true;
    }

    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return false;
    void *hostBase = IOSurfaceGetBaseAddress(surf);
    bool ok = false;
    if (hostBase) {
        uint32_t impIdx = UINT32_MAX;
        VkBuffer srcBuf = gm_scanout_acquire_host_buf(sid, hostBase, srcBytes, allocSz, &impIdx);
        if (srcBuf != VK_NULL_HANDLE) {
            __block bool recorded = false;
            BOOL ran = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
                recorded = gm_scanout_hdr_record_compute_pq(
                    cmd, srcBuf, 0u, slotIdx, dstBuf, pw, ph, dstPitch, srcBpr,
                    cs, action, g_scanHdr.ref_white_nits);
            }, NULL);
            ok = (ran && recorded);
            gm_scanout_release_host_buf(impIdx);
        }
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
    return ok;
}

static bool gm_scanout_present_action_ok(garnet_scan_action_t action,
                                         uint32_t surfW, uint32_t surfH,
                                         uint32_t surfBpr, size_t surfAlloc,
                                         uint32_t surfFourcc) {
    if (action == GARNET_SCAN_RAW_COPY) {
        return gm_scanout_surface_matches(g_scan.pw, g_scan.ph, g_scan.pitch, g_scan.live_fmt,
                                          surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    }
    if (garnet_scan_action_uses_compute(action)) {
        return garnet_hdr_src_geom_ok(action, surfW, surfH, surfBpr, (uint64_t)surfAlloc,
                                      g_scan.pw, g_scan.ph, g_scan.pitch) != 0;
    }
    return false;
}

static bool gm_scanout_in_cb_action_ok(garnet_scan_action_t action,
                                       uint32_t surfW, uint32_t surfH,
                                       uint32_t surfBpr, size_t surfAlloc,
                                       uint32_t surfFourcc) {
    if (action == GARNET_SCAN_RAW_COPY) {
        return gm_scanout_surface_matches(g_scan.pw, g_scan.ph, g_scan.pitch, g_scan.live_fmt,
                                          surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    }
    if (garnet_scan_action_uses_compute(action)) {
        const uint32_t srcBpp = garnet_scan_action_src_bpp(action);
        if (srcBpp == 0u || (surfBpr % srcBpp) != 0u) return false;
        return garnet_hdr_src_geom_ok(action, surfW, surfH, surfBpr, (uint64_t)surfAlloc,
                                      g_scan.pw, g_scan.ph, g_scan.pitch) != 0;
    }
    return false;
}

static bool gm_scanout_refresh_query_locked(uint32_t surfW, uint32_t surfH) {
    if (!g_scan.fq) return false;
    if (g_scan.state != GM_SCANOUT_UNBOUND && (surfW != g_scan.pw || surfH != g_scan.ph))
        return false;
    struct rdna4n_scan_query q;
    memset(&q, 0, sizeof(q));
    uint32_t pitch = 0u;
    uint64_t slotBytes = 0ull;
    const bool hasRawReg = (g_scan.raw_call != NULL && g_scan.bo_handle != NULL);
    if (g_scan.fq(RDNA4R.dev, &q) != 0)
        return false;
    garnet_scan_health_set_dual_active(&g_scan.health,
                                       (q.flags & RDNA4N_SCANQ_DUAL_ACTIVE) != 0u ? 1 : 0);
    if ((q.flags & RDNA4N_SCANQ_DUAL_SAME_GEOM) != 0u) {
        gm_scanout_release_dual_same_geom_locked(rdna4_now());
        return false;
    }
    if (!gm_scanout_query_valid(&q, hasRawReg, &pitch, &slotBytes))
        return false;
    g_scan.health.dual_same_geom = 0u;
    const uint32_t newHdr = (q.flags & RDNA4N_SCANQ_HDR10) != 0 ? 1u : 0u;
    const bool geomChanged = (g_scan.state == GM_SCANOUT_UNBOUND) &&
        (q.plane_w != g_scan.pw || q.plane_h != g_scan.ph ||
         pitch != g_scan.pitch || slotBytes != g_scan.slot_bytes);
    if (!geomChanged && q.hubp_format == g_scan.live_fmt && newHdr == g_scan.hdr_active)
        return false;
    if (garnet_scan_live_fmt_needs_rebind(g_scan.state == GM_SCANOUT_ACTIVE ? 1 : 0,
                                          g_scan.live_fmt, q.hubp_format)) {
        /* Never mutate live_fmt while kernel scanout slots are registered for the old format. */
        const bool busy = gm_scanout_any_slot_busy_locked();
        if (busy) {
            gm_scanout_release_for_reject_locked("live HUBP format changed while slots busy", rdna4_now());
            return false;
        }
        gm_scanout_release_locked();
        gm_scanout_clear_cs_cache();
        g_scan.state = GM_SCANOUT_UNBOUND;
        g_scan.pw = q.plane_w;
        g_scan.ph = q.plane_h;
        g_scan.pitch = pitch;
        g_scan.slot_bytes = slotBytes;
        g_scan.refresh_mhz = q.refresh_mhz;
        g_scan.live_fmt = q.hubp_format;
        g_scan.hdr_active = newHdr;
        gm_scanout_schedule_post_release_vs_flush();
        return true;
    }
    if (g_scan.state == GM_SCANOUT_UNBOUND) {
        g_scan.pw = q.plane_w;
        g_scan.ph = q.plane_h;
        g_scan.pitch = pitch;
        g_scan.slot_bytes = slotBytes;
        g_scan.refresh_mhz = q.refresh_mhz;
    }
    if (q.hubp_format != g_scan.live_fmt || newHdr != g_scan.hdr_active) {
        g_scan.native_l10r_seen = false;
        g_scan.last_l10r_ns = 0ull;
        g_scan.last_bgra_status_poll_ns = 0ull;
        gm_scanout_clear_cs_cache();
    }
    g_scan.live_fmt = q.hubp_format;
    g_scan.hdr_active = newHdr;
    return true;
}

static bool gm_scanout_account_disp_locked(uint32_t sid, uint32_t dispMask) {
    if (!g_scan.presentall_checked) {
        g_scan.presentall_checked = true;
        g_scan.presentall = (access(GM_SCANOUT_PRESENTALL_FILE, F_OK) == 0);
    }
    bool isScanSurf = false;
    if (sid != 0u) {
        for (uint32_t i = 0u; i < g_scan.nscan; ++i) {
            if (g_scan.scan_ids[i] == sid) {
                isScanSurf = true;
                break;
            }
        }
        if ((dispMask & RDNA4DF_W_DRAW_FINAL) != 0u && !isScanSurf) {
            if (g_scan.nscan < GM_SCANOUT_MAX_SURFS) {
                g_scan.scan_ids[g_scan.nscan++] = sid;
            } else {
                g_scan.scan_ids[g_scan.scan_next] = sid;
                g_scan.scan_next = (g_scan.scan_next + 1u) % GM_SCANOUT_MAX_SURFS;
            }
            isScanSurf = true;
        }
    }
    return rdna4df_should_present(dispMask, g_scan.presentall ? 1 : 0, isScanSurf ? 1 : 0) != 0;
}

static bool gm_scanout_try_present(IOSurfaceRef surf, uint32_t sid,
                                   RDNA4Buffer *staging,
                                   uint32_t stagingBpr, int dfSlot,
                                   uint64_t presentSerial) {
    if (!surf || !RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE || gm_vk_is_quarantined(&RDNA4R.coreDev))
        return false;
    const uint32_t surfW = (uint32_t)IOSurfaceGetWidth(surf);
    const uint32_t surfH = (uint32_t)IOSurfaceGetHeight(surf);
    const uint32_t surfBpr = (uint32_t)IOSurfaceGetBytesPerRow(surf);
    const size_t surfAlloc = IOSurfaceGetAllocSize(surf);
    const uint32_t surfFourcc = (uint32_t)IOSurfaceGetPixelFormat(surf);
    const garnet_colorspace_t surfCs = gm_scanout_query_iosurface_cs(surf);

    if (dfSlot >= 0 && gm_dispflip_is_superseded(&g_dispFlip, dfSlot)) return false;

    pthread_mutex_lock(&g_scanMu);
    if (!gm_scanout_serial_is_current(presentSerial, g_scan.last_presented_serial,
                                      g_scan.latest_ready_serial)) {
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    gm_scanout_bind_locked();
    if (!g_scan.bound || g_scan.state == GM_SCANOUT_OFF) {
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    const uint64_t nowNs = rdna4_now();
    if (g_scan.state == GM_SCANOUT_UNBOUND &&
        !garnet_scan_health_can_acquire(&g_scan.health, nowNs)) {
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    if (surfFourcc == RDNA4S_FOURCC_BGRA && g_scan.native_l10r_seen &&
        surfW == g_scan.pw && surfH == g_scan.ph &&
        garnet_scan_should_unlatch_l10r(nowNs, g_scan.last_l10r_ns, GARNET_SCAN_L10R_UNLATCH_NS)) {
        g_scan.native_l10r_seen = false;
        g_scan.last_l10r_ns = 0ull;
    }

    garnet_scan_action_t action = gm_scanout_classify_locked(surfFourcc, surfCs);
    bool geomMatches = gm_scanout_present_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    if (!geomMatches && gm_scanout_refresh_query_locked(surfW, surfH)) {
        action = gm_scanout_classify_locked(surfFourcc, surfCs);
        geomMatches = gm_scanout_present_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    }
    if (!geomMatches) {
        if (!gm_scanout_is_secondary_display_locked(surfW, surfH, nowNs)) {
            gm_scanout_note_try_present_reject_locked(
                sid, "try_present rejected format/colorspace/geometry", nowNs);
        }
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    if (g_scan.state == GM_SCANOUT_UNBOUND) {
        if (!gm_scanout_acquire_locked()) {
            pthread_mutex_unlock(&g_scanMu);
            return false;
        }
        action = gm_scanout_classify_locked(surfFourcc, surfCs);
        geomMatches = gm_scanout_present_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
        if (!geomMatches) {
            if (!gm_scanout_is_secondary_display_locked(surfW, surfH, nowNs)) {
                gm_scanout_note_try_present_reject_locked(sid, "try_present post-acquire reject", nowNs);
            }
            pthread_mutex_unlock(&g_scanMu);
            return false;
        }
    }
    if (garnet_scan_action_is_native_10bit(g_scan.live_fmt, g_scan.hdr_active, action, surfFourcc)) {
        g_scan.native_l10r_seen = true;
        g_scan.last_l10r_ns = nowNs;
    }
    const bool wantCompute = (garnet_scan_action_uses_compute(action) != 0);

    struct rdna4n_scan_status st;
    memset(&st, 0, sizeof(st));
    int rc = g_scan.fs(RDNA4R.dev, &st);
    gm_scanout_status_verdict_t sv = gm_scanout_status_verdict(rc, &st);
    if (sv == GM_SCANOUT_ST_MODE_CHANGE) {
        gm_scanout_rebind_mode_change_locked();
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    if (sv == GM_SCANOUT_ST_FAIL_CLOSED) {
        gm_scanout_off_locked("scanout_status failed or plane lost");
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }

    VkBuffer scratchBuf = VK_NULL_HANDLE;
    if (wantCompute) {
        const uint32_t scratchPitch = garnet_scan_action_is_fp16(action) ? surfBpr : g_scan.pitch;
        uint64_t needScratch = 0ull;
        if (__builtin_mul_overflow((uint64_t)scratchPitch, (uint64_t)g_scan.ph, &needScratch) ||
            !gm_scanout_ensure_scratch_locked((size_t)needScratch)) {
            if (!gm_scanout_any_slot_busy_locked()) {
                gm_scanout_release_for_reject_locked("try_present compute scratch error", nowNs);
            } else {
                gm_scanout_note_try_present_reject_locked(sid, "try_present compute scratch busy", nowNs);
            }
            pthread_mutex_unlock(&g_scanMu);
            return false;
        }
        scratchBuf = g_scan.scratch_buf;
    }

    bool reclaimedRetry = false;
    int slotIdx = gm_scanout_pick_reusable_or_retry_slot(&st, g_scan.kslot, g_scan.slot_busy,
                                                         g_scan.slot_retry, RDNA4N_SCAN_MAX_SLOTS,
                                                         g_scan.rr_cursor, &reclaimedRetry);
    if (slotIdx < 0) {
        if (!gm_scanout_any_slot_busy_locked()) {
            gm_scanout_release_for_reject_locked("try_present unrecoverable slot exhaustion", nowNs);
        }
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    if (reclaimedRetry) {
        g_scan.slot_retry[slotIdx] = false;
        g_scan.slot_retry_gen[slotIdx]++;
    }
    g_scan.slot_hold[slotIdx] = false;
    g_scan.slot_hold_sid[slotIdx] = 0u;
    g_scan.slot_hold_serial[slotIdx] = 0ull;
    g_scan.slot_busy[slotIdx] = true;
    g_scan.rr_cursor = ((uint32_t)slotIdx + 1u) % RDNA4N_SCAN_MAX_SLOTS;
    const VkBuffer dstBuf = g_scan.buf[slotIdx];
    const VkDeviceMemory dstMem = g_scan.mem[slotIdx];
    const uint32_t ksl = g_scan.kslot[slotIdx];
    const uint32_t pw = g_scan.pw;
    const uint32_t ph = g_scan.ph;
    const uint32_t pitch = g_scan.pitch;
    const uint32_t gen = g_scan.gen;
    pthread_mutex_unlock(&g_scanMu);

    BOOL unresolved = NO;
    const bool copied = wantCompute
        ? gm_scanout_compute_pq_surface_to_slot(surf, sid, surfFourcc, staging, stagingBpr, slotIdx,
                                                pw, ph, pitch, surfBpr, surfAlloc, surfCs,
                                                action, scratchBuf, dstBuf, &unresolved)
        : gm_scanout_copy_surface_to_slot(surf, sid, surfFourcc, staging, stagingBpr,
                                          pw, ph, pitch, surfAlloc, dstBuf, dstMem, &unresolved);

    const bool supAfterCopy = (dfSlot >= 0 && gm_dispflip_is_superseded(&g_dispFlip, dfSlot));
    pthread_mutex_lock(&g_scanMu);
    if (unresolved) {
        gm_scanout_off_locked("IOSurface snapshot copy did not retire");
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    g_scan.slot_busy[slotIdx] = false;
    if (!copied || supAfterCopy || g_scan.state != GM_SCANOUT_ACTIVE || g_scan.gen != gen ||
        !gm_scanout_serial_is_current(presentSerial, g_scan.last_presented_serial,
                                      g_scan.latest_ready_serial)) {
        if (!copied && !supAfterCopy && g_scan.state == GM_SCANOUT_ACTIVE && g_scan.gen == gen) {
            gm_scanout_note_try_present_reject_locked(
                sid, "try_present surface copy/compute failed", rdna4_now());
        }
        if (g_scan.state == GM_SCANOUT_OFF) gm_scanout_free_slots_locked();
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    if (presentSerial > g_scan.latest_ready_serial) {
        g_scan.latest_ready_serial = presentSerial;
    }

    uint64_t presOut[3] = { 0ull, 0ull, 0ull };
    rc = g_scan.fp(RDNA4R.dev, ksl, presOut);
    gm_scanout_present_verdict_t pv = gm_scanout_present_verdict(rc);
    if (pv == GM_SCANOUT_PRES_OK) {
        g_scan.presents++;
        garnet_scan_health_on_present_ok(&g_scan.health);
        if (presentSerial > g_scan.last_presented_serial) {
            g_scan.last_presented_serial = presentSerial;
        }
        pthread_mutex_unlock(&g_scanMu);
        return true;
    }
    if (pv == GM_SCANOUT_PRES_BUSY) {
        g_scan.present_busy++;
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    if (pv == GM_SCANOUT_PRES_CHECK_STATUS) {
        memset(&st, 0, sizeof(st));
        int src = g_scan.fs(RDNA4R.dev, &st);
        if (gm_scanout_status_verdict(src, &st) == GM_SCANOUT_ST_MODE_CHANGE) {
            gm_scanout_rebind_mode_change_locked();
        } else {
            gm_scanout_off_locked("scanout_present lost plane");
        }
        pthread_mutex_unlock(&g_scanMu);
        return false;
    }
    gm_scanout_off_locked("scanout_present hard error");
    pthread_mutex_unlock(&g_scanMu);
    return false;
}

typedef struct {
    bool     occupied;
    uint32_t sid;
    size_t   w, h, bpr, alloc;
} gm_disp_pos_cache_t;

static gm_disp_pos_cache_t g_dispPosCache[64];
static uint32_t            g_dispPosNext = 0u;
static pthread_mutex_t     g_dispPosMu = PTHREAD_MUTEX_INITIALIZER;

#define GM_BT_CACHE_CAP 128u
#define GM_BT_MAX_FRAMES 24

typedef struct {
    bool      valid;
    uint64_t  hash;
    uint32_t  count;
    uintptr_t head[4];
    uint32_t  flags;
} gm_bt_cache_entry_t;

static gm_bt_cache_entry_t g_btCache[GM_BT_CACHE_CAP];
static pthread_mutex_t     g_btCacheMu = PTHREAD_MUTEX_INITIALIZER;

/* Cached <execinfo.h> stack classifier: resolves dladdr() once per unique call stack
 * instead of allocating NSArray + taking dyld loader lock on every IOSurface wrap. */
static uint32_t gm_ws_classify_caller_flags(void) {
    void *frames[GM_BT_MAX_FRAMES];
    int n = backtrace(frames, GM_BT_MAX_FRAMES);
    if (n <= 1) return 0u;

    uint64_t h = UINT64_C(14695981039346656037);
    for (int i = 1; i < n; ++i) {
        uintptr_t p = (uintptr_t)frames[i];
        h ^= (uint64_t)p;
        h *= UINT64_C(1099511628211);
    }
    const uint32_t cnt = (uint32_t)(n - 1);
    uintptr_t head[4] = {
        (n > 1) ? (uintptr_t)frames[1] : 0u,
        (n > 2) ? (uintptr_t)frames[2] : 0u,
        (n > 3) ? (uintptr_t)frames[3] : 0u,
        (n > 4) ? (uintptr_t)frames[4] : 0u,
    };
    const uint32_t slot = (uint32_t)(h & (GM_BT_CACHE_CAP - 1u));

    pthread_mutex_lock(&g_btCacheMu);
    const gm_bt_cache_entry_t *e = &g_btCache[slot];
    if (e->valid && e->hash == h && e->count == cnt &&
        e->head[0] == head[0] && e->head[1] == head[1] &&
        e->head[2] == head[2] && e->head[3] == head[3]) {
        uint32_t flags = e->flags;
        pthread_mutex_unlock(&g_btCacheMu);
        return flags;
    }
    pthread_mutex_unlock(&g_btCacheMu);

    uint32_t flags = 0u;
    for (int i = 1; i < n; ++i) {
        Dl_info di;
        if (!dladdr(frames[i], &di) || !di.dli_sname) continue;
        if (strstr(di.dli_sname, "DisplaySurface") && strstr(di.dli_sname, "GetMTLTexture")) {
            flags |= GM_CALLER_DISP;
        }
        if (strstr(di.dli_sname, "HDRProcessor") || strstr(di.dli_sname, "DolbyVision")) {
            flags |= GM_CALLER_HDR_PROC;
        }
        if (gm_vs_caller_is_capture(di.dli_sname)) {
            flags |= GM_CALLER_CAPTURE;
        }
    }

    pthread_mutex_lock(&g_btCacheMu);
    g_btCache[slot] = (gm_bt_cache_entry_t){
        .valid = true,
        .hash = h,
        .count = cnt,
        .head = { head[0], head[1], head[2], head[3] },
        .flags = flags,
    };
    pthread_mutex_unlock(&g_btCacheMu);
    return flags;
}

GARNET_INTERNAL BOOL rdna4_classify_disp_surface(IOSurfaceRef surf, NSUInteger usage,
                                                 NSUInteger texW, NSUInteger texH,
                                                 NSUInteger plane) {
    if (!surf || plane > 0u || !(usage & MTLTextureUsageRenderTarget)) return NO;
    const BOOL testMode = gm_surf_test_dispflip_enabled() ? YES : NO;
    if (!rdna4_is_ws() && !testMode) return NO;

    const size_t sw = IOSurfaceGetWidth(surf);
    const size_t sh = IOSurfaceGetHeight(surf);
    if (texW != sw || texH != sh || sw < 1024u || sh < 600u) return NO;

    const uint32_t sid = (uint32_t)IOSurfaceGetID(surf);
    const size_t bpr = IOSurfaceGetBytesPerRow(surf);
    const size_t alloc = IOSurfaceGetAllocSize(surf);
    size_t needAlloc = 0u;
    if (bpr == 0u || __builtin_mul_overflow(bpr, sh, &needAlloc) || alloc < needAlloc) return NO;

    pthread_mutex_lock(&g_dispPosMu);
    for (uint32_t i = 0u; i < 64u; ++i) {
        const gm_disp_pos_cache_t *e = &g_dispPosCache[i];
        if (e->occupied && e->sid == sid && e->w == sw && e->h == sh &&
            e->bpr == bpr && e->alloc == alloc) {
            pthread_mutex_unlock(&g_dispPosMu);
            return YES;
        }
    }
    pthread_mutex_unlock(&g_dispPosMu);

    if (!testMode && (gm_ws_classify_caller_flags() & GM_CALLER_DISP) == 0u) return NO;

    /* Cache only positive verdicts so a surface wrapped earlier by a non-display caller
     * still matches when DisplaySurface::GetMTLTexture wraps it later. */
    pthread_mutex_lock(&g_dispPosMu);
    g_dispPosCache[g_dispPosNext] = (gm_disp_pos_cache_t){
        .occupied = true,
        .sid = sid,
        .w = sw,
        .h = sh,
        .bpr = bpr,
        .alloc = alloc,
    };
    g_dispPosNext = (g_dispPosNext + 1u) % 64u;
    pthread_mutex_unlock(&g_dispPosMu);
    return YES;
}

GARNET_INTERNAL BOOL rdna4_scanout_is_active(void) {
    pthread_mutex_lock(&g_scanMu);
    const BOOL active = (g_scan.state == GM_SCANOUT_ACTIVE && g_scan.acquired) ? YES : NO;
    pthread_mutex_unlock(&g_scanMu);
    return active;
}

GARNET_INTERNAL BOOL rdna4_scanout_needs_vs_flush(IOSurfaceRef surf) {
    if (!surf) return YES;
    const uint32_t surfW = (uint32_t)IOSurfaceGetWidth(surf);
    const uint32_t surfH = (uint32_t)IOSurfaceGetHeight(surf);
    const uint32_t surfBpr = (uint32_t)IOSurfaceGetBytesPerRow(surf);
    const size_t surfAlloc = IOSurfaceGetAllocSize(surf);
    const uint32_t surfFourcc = (uint32_t)IOSurfaceGetPixelFormat(surf);
    const garnet_colorspace_t surfCs = (surfFourcc != RDNA4S_FOURCC_BGRA)
        ? gm_scanout_query_iosurface_cs(surf)
        : GARNET_CS_UNKNOWN;

    pthread_mutex_lock(&g_scanMu);
    const bool active = (g_scan.state == GM_SCANOUT_ACTIVE && g_scan.acquired);
    garnet_scan_action_t action = GARNET_SCAN_REJECT;
    bool geomOk = false;
    if (active) {
        action = gm_scanout_classify_locked(surfFourcc, surfCs);
        geomOk = gm_scanout_present_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    }
    const int needFlush = garnet_scan_surface_needs_vs_flush(
        active ? 1 : 0, &g_scan.health, action, geomOk ? 1 : 0);
    pthread_mutex_unlock(&g_scanMu);
    return needFlush ? YES : NO;
}

static _Atomic uint64_t g_dispCommitSeq = 0ull;

static dispatch_queue_t gm_scanout_present_queue(void) {
    static dispatch_queue_t q = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
            DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
        q = dispatch_queue_create("com.garnet.scanout.present", attr);
    });
    return q;
}

GARNET_INTERNAL uint64_t rdna4_disp_next_commit_seq(void) {
    return atomic_fetch_add_explicit(&g_dispCommitSeq, 1ull, memory_order_acq_rel) + 1ull;
}

GARNET_INTERNAL BOOL rdna4_scanout_record_in_cb(VkCommandBuffer cmd, RDNA4Texture *tex,
                                                int *outSlotIdx, uint32_t *outKslot,
                                                uint32_t *outGen) {
    if (outSlotIdx) *outSlotIdx = -1;
    if (outKslot) *outKslot = RDNA4N_SCAN_NO_SLOT;
    if (outGen) *outGen = 0u;
    if (!cmd || !tex || !tex->_ios || tex->_img == VK_NULL_HANDLE || [tex rdna4IOSLinear]) return NO;
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->cmd_copy_image_to_buffer || !vk->cmd_pipeline_barrier) return NO;
    if (!gm_surface_ensure_init()) return NO;

    IOSurfaceRef surf = tex->_ios;
    const uint32_t surfSid = (uint32_t)IOSurfaceGetID(surf);
    const uint32_t surfW = (uint32_t)IOSurfaceGetWidth(surf);
    const uint32_t surfH = (uint32_t)IOSurfaceGetHeight(surf);
    const uint32_t surfBpr = (uint32_t)IOSurfaceGetBytesPerRow(surf);
    const size_t surfAlloc = IOSurfaceGetAllocSize(surf);
    const uint32_t surfFourcc = (uint32_t)IOSurfaceGetPixelFormat(surf);
    const garnet_colorspace_t surfCs = gm_scanout_query_iosurface_cs(surf);

    pthread_mutex_lock(&g_scanMu);
    gm_scanout_bind_locked();
    if (!g_scan.bound || g_scan.state == GM_SCANOUT_OFF) {
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    const uint64_t nowNs = rdna4_now();
    if (g_scan.state == GM_SCANOUT_UNBOUND &&
        !garnet_scan_health_can_acquire(&g_scan.health, nowNs)) {
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    if (surfFourcc == RDNA4S_FOURCC_BGRA && g_scan.native_l10r_seen &&
        surfW == g_scan.pw && surfH == g_scan.ph &&
        garnet_scan_should_unlatch_l10r(nowNs, g_scan.last_l10r_ns, GARNET_SCAN_L10R_UNLATCH_NS)) {
        g_scan.native_l10r_seen = false;
        g_scan.last_l10r_ns = 0ull;
    }
    garnet_scan_action_t action = gm_scanout_classify_locked(surfFourcc, surfCs);
    bool geomMatches = gm_scanout_in_cb_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    if (!geomMatches && gm_scanout_refresh_query_locked(surfW, surfH)) {
        action = gm_scanout_classify_locked(surfFourcc, surfCs);
        geomMatches = gm_scanout_in_cb_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
    }
    if (!geomMatches) {
        if (!gm_scanout_is_secondary_display_locked(surfW, surfH, nowNs)) {
            gm_scanout_note_in_cb_reject_locked(
                surfSid, "record_in_cb rejected format/colorspace/geometry", nowNs);
        }
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    if (g_scan.state == GM_SCANOUT_UNBOUND) {
        if (!gm_scanout_acquire_locked()) {
            pthread_mutex_unlock(&g_scanMu);
            return NO;
        }
        action = gm_scanout_classify_locked(surfFourcc, surfCs);
        geomMatches = gm_scanout_in_cb_action_ok(action, surfW, surfH, surfBpr, surfAlloc, surfFourcc);
        if (!geomMatches) {
            if (!gm_scanout_is_secondary_display_locked(surfW, surfH, nowNs)) {
                gm_scanout_note_in_cb_reject_locked(surfSid, "record_in_cb post-acquire reject", nowNs);
            }
            pthread_mutex_unlock(&g_scanMu);
            return NO;
        }
    }
    if (garnet_scan_action_is_native_10bit(g_scan.live_fmt, g_scan.hdr_active, action, surfFourcc)) {
        g_scan.native_l10r_seen = true;
        g_scan.last_l10r_ns = nowNs;
    }
    const bool needCompute = (garnet_scan_action_uses_compute(action) != 0);
    const uint32_t srcBpp = garnet_scan_action_src_bpp(action);
    const uint32_t scratchPitch = garnet_scan_action_is_fp16(action) ? surfBpr : g_scan.pitch;
    if (needCompute && (srcBpp == 0u || (scratchPitch % srcBpp) != 0u)) {
        gm_scanout_note_in_cb_reject_locked(surfSid, "record_in_cb unaligned compute scratch pitch", nowNs);
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    struct rdna4n_scan_status st;
    memset(&st, 0, sizeof(st));
    int rc = g_scan.fs(RDNA4R.dev, &st);
    gm_scanout_status_verdict_t sv = gm_scanout_status_verdict(rc, &st);
    if (sv == GM_SCANOUT_ST_MODE_CHANGE) {
        gm_scanout_rebind_mode_change_locked();
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    if (sv == GM_SCANOUT_ST_FAIL_CLOSED) {
        gm_scanout_off_locked("scanout_status failed or plane lost");
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    const bool swzIdent = (tex->_swz.red == MTLTextureSwizzleRed &&
                           tex->_swz.green == MTLTextureSwizzleGreen &&
                           tex->_swz.blue == MTLTextureSwizzleBlue &&
                           tex->_swz.alpha == MTLTextureSwizzleAlpha);
    if (!garnet_scan_in_cb_tex_valid(surfFourcc, (uint32_t)tex->_pf, swzIdent ? 1 : 0)) {
        gm_scanout_note_in_cb_reject_locked(
            surfSid, "record_in_cb rejected mismatched tex pixelFormat/swizzle", nowNs);
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    const bool useImgCompute = needCompute && tex->_view != VK_NULL_HANDLE && swzIdent &&
                               ((tex->_vkUsage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0u) &&
                               (__atomic_load_n(&g_scanHdr.img_init, __ATOMIC_ACQUIRE) >= 0) &&
                               ((garnet_scan_action_is_fp16(action) && tex->_pf == MTLPixelFormatRGBA16Float) ||
                                (action == GARNET_SCAN_BGRA_TO_L10R && tex->_pf == MTLPixelFormatBGRA8Unorm) ||
                                (action == GARNET_SCAN_COMPUTE_SRGB_PQ_L10R && tex->_pf == MTLPixelFormatBGR10A2Unorm));

    VkBuffer scratchBuf = VK_NULL_HANDLE;
    if (needCompute && !useImgCompute) {
        uint64_t needScratch = 0ull;
        if (__builtin_mul_overflow((uint64_t)scratchPitch, (uint64_t)g_scan.ph, &needScratch) ||
            !gm_scanout_ensure_scratch_locked((size_t)needScratch)) {
            if (!gm_scanout_any_slot_busy_locked()) {
                gm_scanout_release_for_reject_locked("record_in_cb compute scratch error", nowNs);
            } else {
                gm_scanout_note_in_cb_reject_locked(surfSid, "record_in_cb compute scratch busy", nowNs);
            }
            pthread_mutex_unlock(&g_scanMu);
            return NO;
        }
        scratchBuf = g_scan.scratch_buf;
    }
    bool reclaimedRetry = false;
    int slotIdx = gm_scanout_pick_reusable_or_retry_slot(&st, g_scan.kslot, g_scan.slot_busy,
                                                         g_scan.slot_retry, RDNA4N_SCAN_MAX_SLOTS,
                                                         g_scan.rr_cursor, &reclaimedRetry);
    if (slotIdx < 0) {
        if (!gm_scanout_any_slot_busy_locked()) {
            gm_scanout_release_for_reject_locked("record_in_cb unrecoverable slot exhaustion", nowNs);
        } else if (outSlotIdx) {
            *outSlotIdx = GM_SCAN_SLOT_TRANSIENT_BUSY;
        }
        pthread_mutex_unlock(&g_scanMu);
        return NO;
    }
    if (reclaimedRetry) {
        g_scan.slot_retry[slotIdx] = false;
        g_scan.slot_retry_gen[slotIdx]++;
    }
    g_scan.slot_hold[slotIdx] = false;
    g_scan.slot_hold_sid[slotIdx] = 0u;
    g_scan.slot_hold_serial[slotIdx] = 0ull;
    g_scan.slot_busy[slotIdx] = true;
    g_scan.rr_cursor = ((uint32_t)slotIdx + 1u) % RDNA4N_SCAN_MAX_SLOTS;
    const VkBuffer dstBuf = g_scan.buf[slotIdx];
    const uint32_t ksl = g_scan.kslot[slotIdx];
    const uint32_t pw = g_scan.pw;
    const uint32_t ph = g_scan.ph;
    const uint32_t pitch = g_scan.pitch;
    const uint32_t gen = g_scan.gen;
    pthread_mutex_unlock(&g_scanMu);

    garnet_hdr_pq_pc_t compPc = {0};
    if (needCompute) {
        const bool pipeOk = useImgCompute
            ? gm_scanout_hdr_ensure_img_pipeline()
            : gm_scanout_hdr_ensure_pipeline();
        if (slotIdx < 0 || slotIdx >= (int)RDNA4N_SCAN_MAX_SLOTS ||
            dstBuf == VK_NULL_HANDLE ||
            (!useImgCompute && scratchBuf == VK_NULL_HANDLE) ||
            !garnet_hdr_pq_fill_pc(&compPc, action, surfCs, pw, ph, scratchPitch, pitch, 0u, g_scanHdr.ref_white_nits) ||
            !pipeOk) {
            /* Fail closed before recording any GPU copy into scratchBuf or dstBuf. */
            rdna4_scanout_cancel_slot(slotIdx);
            pthread_mutex_lock(&g_scanMu);
            if (g_scan.state == GM_SCANOUT_ACTIVE && g_scan.acquired) {
                gm_scanout_release_for_reject_locked("compute pipeline or push-constant error", rdna4_now());
            }
            pthread_mutex_unlock(&g_scanMu);
            return NO;
        }
    }

    /* Record pure VRAM -> visible-VRAM copy/compute directly inside CB so GPU FIFO order is
     * exact and retireQ never runs a CPU copy. Kernel GFX EOP RELEASE_MEM performs GCR_GL2_WB
     * before CB retirement triggers scanPresent, avoiding a redundant ALL_COMMANDS stall. */
    if (useImgCompute) {
        const VkImageLayout srcLay = rdna4_use_layout(tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        rdna4_tex_to(cmd, tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        gm_scanout_hdr_dispatch_compute_pq_img(cmd, tex->_view, srcLay, slotIdx, dstBuf, &compPc);
    } else {
        const VkImageLayout srcLay = rdna4_use_layout(tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        rdna4_tex_to(cmd, tex, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = needCompute ? (scratchPitch / srcBpp) : (pitch / 4u),
            .bufferImageHeight = ph,
            .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
            .imageOffset = { 0, 0, 0 },
            .imageExtent = { pw, ph, 1u },
        };
        if (needCompute) {
            VkBufferMemoryBarrier prevCompToXfer = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_SHADER_READ_BIT,
                .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = scratchBuf,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0u, 0u, NULL, 1u, &prevCompToXfer, 0u, NULL);
            vk->cmd_copy_image_to_buffer(cmd, tex->_img, srcLay, scratchBuf, 1u, &bic);
            VkBufferMemoryBarrier xferToComp = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = scratchBuf,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            vk->cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     0u, 0u, NULL, 1u, &xferToComp, 0u, NULL);
            gm_scanout_hdr_dispatch_compute_pq(cmd, scratchBuf, slotIdx, dstBuf, &compPc);
        } else {
            vk->cmd_copy_image_to_buffer(cmd, tex->_img, srcLay, dstBuf, 1u, &bic);
        }
        rdna4_tex_to(cmd, tex, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }

    if (outSlotIdx) *outSlotIdx = slotIdx;
    if (outKslot) *outKslot = ksl;
    if (outGen) *outGen = gen;
    return YES;
}

GARNET_INTERNAL void rdna4_scanout_cancel_slot(int slotIdx) {
    if (slotIdx < 0 || slotIdx >= (int)RDNA4N_SCAN_MAX_SLOTS) return;
    pthread_mutex_lock(&g_scanMu);
    g_scan.slot_retry[slotIdx] = false;
    g_scan.slot_hold[slotIdx] = false;
    g_scan.slot_hold_sid[slotIdx] = 0u;
    g_scan.slot_hold_serial[slotIdx] = 0ull;
    g_scan.slot_retry_gen[slotIdx]++;
    g_scan.slot_busy[slotIdx] = false;
    if (g_scan.state == GM_SCANOUT_OFF) {
        gm_scanout_free_slots_locked();
    }
    pthread_mutex_unlock(&g_scanMu);
}

static void gm_scanout_present_slot_try(int slotIdx, uint32_t ksl, uint32_t gen,
                                        uint64_t presentSerial, uint32_t attempt,
                                        uint64_t retryTok) {
    bool scheduleRetry = false;
    uint64_t retryDelayNs = 0ull;
    uint64_t nextRetryTok = 0ull;

    pthread_mutex_lock(&g_scanMu);
    if (attempt > 0u) {
        if (slotIdx < 0 || slotIdx >= (int)RDNA4N_SCAN_MAX_SLOTS ||
            !g_scan.slot_retry[slotIdx] || g_scan.slot_retry_gen[slotIdx] != retryTok) {
            /* Slot was reclaimed by a newer frame or mode change; do not touch slot_busy. */
            pthread_mutex_unlock(&g_scanMu);
            return;
        }
        g_scan.slot_retry[slotIdx] = false;
    }
    if (g_scan.state == GM_SCANOUT_ACTIVE && g_scan.gen == gen && g_scan.fp &&
        RDNA4R.ok && RDNA4R.dev != VK_NULL_HANDLE &&
        gm_scanout_serial_is_current(presentSerial, g_scan.last_presented_serial,
                                     g_scan.latest_ready_serial)) {
        uint64_t presOut[3] = { 0ull, 0ull, 0ull };
        int rc = g_scan.fp(RDNA4R.dev, ksl, presOut);
        gm_scanout_present_verdict_t pv = gm_scanout_present_verdict(rc);
        if (pv == GM_SCANOUT_PRES_OK) {
            g_scan.presents++;
            garnet_scan_health_on_present_ok(&g_scan.health);
            if (presentSerial > g_scan.last_presented_serial) {
                g_scan.last_presented_serial = presentSerial;
            }
        } else if (pv == GM_SCANOUT_PRES_BUSY) {
            g_scan.present_busy++;
            if (attempt < 2u && slotIdx >= 0 && slotIdx < (int)RDNA4N_SCAN_MAX_SLOTS &&
                gm_scanout_serial_is_current(presentSerial, g_scan.last_presented_serial,
                                             g_scan.latest_ready_serial)) {
                scheduleRetry = true;
                /* Wait one full VBL period so the pending flip is guaranteed latched on retry #1
                 * instead of waking mid-frame for a duplicate kBusy refusal; latest_ready_serial
                 * and slot_retry reclamation still drop/reclaim immediately if a newer frame arrives. */
                retryDelayNs = rdna4df_retry_delay_ns(g_scan.refresh_mhz);
                g_scan.slot_retry[slotIdx] = true;
                nextRetryTok = ++g_scan.slot_retry_gen[slotIdx];
            }
        } else if (pv == GM_SCANOUT_PRES_CHECK_STATUS) {
            struct rdna4n_scan_status st;
            memset(&st, 0, sizeof(st));
            int src = g_scan.fs ? g_scan.fs(RDNA4R.dev, &st) : -ENODEV;
            if (gm_scanout_status_verdict(src, &st) == GM_SCANOUT_ST_MODE_CHANGE) {
                gm_scanout_rebind_mode_change_locked();
            } else {
                gm_scanout_off_locked("scanout_present lost plane");
            }
        } else {
            gm_scanout_off_locked("scanout_present hard error");
        }
    }
    if (!scheduleRetry) {
        if (slotIdx >= 0 && slotIdx < (int)RDNA4N_SCAN_MAX_SLOTS) {
            g_scan.slot_retry[slotIdx] = false;
            g_scan.slot_hold[slotIdx] = false;
            g_scan.slot_hold_sid[slotIdx] = 0u;
            g_scan.slot_hold_serial[slotIdx] = 0ull;
            g_scan.slot_busy[slotIdx] = false;
        }
        if (g_scan.state == GM_SCANOUT_OFF) {
            gm_scanout_free_slots_locked();
        }
    }
    pthread_mutex_unlock(&g_scanMu);

    if (scheduleRetry) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)retryDelayNs),
                       gm_scanout_present_queue(), ^{
            gm_scanout_present_slot_try(slotIdx, ksl, gen, presentSerial, attempt + 1u, nextRetryTok);
        });
    }
}

GARNET_INTERNAL void rdna4_scanout_present_slot_async(int slotIdx, uint32_t ksl, uint32_t gen,
                                                      uint32_t sid, uint32_t dispMask, int dfSlot,
                                                      uint64_t commitNs, uint64_t presentSerial) {
    const BOOL surfReady = gm_surface_ensure_init();
    if (surfReady && rdna4_is_ws()) gm_vs_cache_note_submit(&g_vsCache, rdna4_now());
    if (dfSlot >= 0 && gm_dispflip_is_superseded(&g_dispFlip, dfSlot)) {
        rdna4_scanout_cancel_slot(slotIdx);
        gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
        return;
    }
    bool armedHold = false;
    uint64_t holdTok = 0ull;
    pthread_mutex_lock(&g_scanMu);
    if (presentSerial != 0ull && g_scan.state == GM_SCANOUT_ACTIVE && g_scan.gen == gen &&
        presentSerial > g_scan.latest_ready_serial) {
        g_scan.latest_ready_serial = presentSerial;
    }
    if (slotIdx >= 0 && slotIdx < (int)RDNA4N_SCAN_MAX_SLOTS && dfSlot >= 0 &&
        (dispMask & RDNA4DF_W_DRAW_FINAL) != 0u && sid != 0u &&
        g_scan.state == GM_SCANOUT_ACTIVE && g_scan.gen == gen) {
        g_scan.slot_hold[slotIdx] = true;
        g_scan.slot_hold_sid[slotIdx] = sid;
        g_scan.slot_hold_serial[slotIdx] = presentSerial;
        holdTok = ++g_scan.slot_retry_gen[slotIdx];
        armedHold = true;
    }
    pthread_mutex_unlock(&g_scanMu);
    dispatch_async(gm_scanout_present_queue(), ^{
        if (dfSlot >= 0) {
            if ((dispMask & RDNA4DF_W_DRAW_FINAL) != 0u) {
                pthread_mutex_lock(&g_scanMu);
                const uint32_t refreshMhz = g_scan.refresh_mhz;
                pthread_mutex_unlock(&g_scanMu);
                const uint64_t holdCap = rdna4df_hold_cap_ns(refreshMhz, GM_DF_HOLD_WINDOW_NS);
                const uint64_t holdNs = rdna4df_hold_wait_ns(commitNs, rdna4_now(), holdCap);
                if (holdNs > 0ull) {
                    (void)gm_dispflip_present_hold_wait(&g_dispFlip, dfSlot, holdNs);
                }
            }
            if (armedHold) {
                pthread_mutex_lock(&g_scanMu);
                const bool reclaimed = (!g_scan.slot_hold[slotIdx] ||
                                        g_scan.slot_retry_gen[slotIdx] != holdTok);
                if (!reclaimed) {
                    g_scan.slot_hold[slotIdx] = false;
                    g_scan.slot_hold_sid[slotIdx] = 0u;
                    g_scan.slot_hold_serial[slotIdx] = 0ull;
                }
                pthread_mutex_unlock(&g_scanMu);
                if (reclaimed) {
                    gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
                    return;
                }
            }
            if (gm_dispflip_is_superseded(&g_dispFlip, dfSlot)) {
                rdna4_scanout_cancel_slot(slotIdx);
                gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
                return;
            }
        }
        if (dfSlot >= 0) gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
        gm_scanout_present_slot_try(slotIdx, ksl, gen, presentSerial, 0u, 0ull);
    });
}

GARNET_INTERNAL int rdna4_disp_commit_begin(IOSurfaceRef surf, uint32_t sid, uint32_t dispMask,
                                            uint64_t presentSerial, uint64_t commitNs) {
    (void)gm_surface_ensure_init();
    const bool testMode = gm_surf_test_dispflip_enabled();
    if (!rdna4_is_ws() && !testMode) return -1;

    const uint32_t surfFourcc = surf ? (uint32_t)IOSurfaceGetPixelFormat(surf) : 0u;
    const uint32_t surfW = surf ? (uint32_t)IOSurfaceGetWidth(surf) : 0u;
    const uint32_t surfH = surf ? (uint32_t)IOSurfaceGetHeight(surf) : 0u;
    const garnet_colorspace_t surfCs = (surf && surfFourcc != RDNA4S_FOURCC_BGRA)
        ? gm_scanout_query_iosurface_cs(surf)
        : GARNET_CS_UNKNOWN;

    pthread_mutex_lock(&g_scanMu);
    const bool shouldPresent = gm_scanout_account_disp_locked(sid, dispMask);
    bool rejectSecondaryBgra = false;
    bool bypassHold = false;
    if (shouldPresent && surf && g_scan.bound && g_scan.state == GM_SCANOUT_ACTIVE &&
        g_scan.live_fmt == RDNA4N_SCAN_FMT_ARGB2101010) {
        const uint64_t nowNs = commitNs ? commitNs : rdna4_now();
        const garnet_scan_action_t nativeAct = garnet_scan_classify(
            g_scan.live_fmt, g_scan.hdr_active, surfFourcc, surfCs);
        if (garnet_scan_action_is_native_10bit(g_scan.live_fmt, g_scan.hdr_active, nativeAct, surfFourcc) &&
            surfW == g_scan.pw && surfH == g_scan.ph) {
            g_scan.native_l10r_seen = true;
            g_scan.last_l10r_ns = nowNs;
        } else if (surfFourcc == RDNA4S_FOURCC_BGRA && g_scan.native_l10r_seen) {
            const uint64_t pollCooldownNs = g_scan.hdr_active
                ? GARNET_SCAN_L10R_UNLATCH_NS
                : UINT64_C(50000000);
            const bool l10rExpired = garnet_scan_should_unlatch_l10r(
                nowNs, g_scan.last_l10r_ns, GARNET_SCAN_L10R_UNLATCH_NS) != 0;
            if (surfW != g_scan.pw || surfH != g_scan.ph) {
                /* Different-geometry surface (e.g. Display 1): do not return -2 so retire
                 * still runs surface-aware rdna4_scanout_needs_vs_flush() for DisplayPipe. */
                bypassHold = true;
            } else if (l10rExpired ||
                       gm_scanout_should_poll_bgra_status(nowNs, g_scan.last_l10r_ns,
                                                          g_scan.last_bgra_status_poll_ns,
                                                          pollCooldownNs)) {
                g_scan.last_bgra_status_poll_ns = nowNs;
                struct rdna4n_scan_status st;
                memset(&st, 0, sizeof(st));
                int rc = g_scan.fs ? g_scan.fs(RDNA4R.dev, &st) : -ENODEV;
                gm_scanout_status_verdict_t sv = gm_scanout_status_verdict(rc, &st);
                if (sv == GM_SCANOUT_ST_MODE_CHANGE) {
                    gm_scanout_rebind_mode_change_locked();
                } else if (sv == GM_SCANOUT_ST_FAIL_CLOSED) {
                    gm_scanout_off_locked("scanout_status lost plane");
                } else if (l10rExpired) {
                    /* Unlatch after 250 ms without native 10-bit/HDR frames in both HDR10 and
                     * SDR 10-bit so transient 'l10r' frames never permanently reject 'BGRA'. */
                    g_scan.native_l10r_seen = false;
                    g_scan.last_l10r_ns = 0ull;
                } else {
                    rejectSecondaryBgra = true;
                }
            } else {
                rejectSecondaryBgra = true;
            }
        }
    }
    pthread_mutex_unlock(&g_scanMu);
    if (!shouldPresent || rejectSecondaryBgra) return -2;
    if (bypassHold) return -1;

    if (presentSerial != 0ull && sid != 0u) {
        gm_dispflip_supersede_older(&g_dispFlip, sid, presentSerial);
        /* Immediately release any scanout slot held in Present Hold for an older frame of
         * the same display surface before rdna4_scanout_record_in_cb allocates a slot. */
        pthread_mutex_lock(&g_scanMu);
        (void)gm_scanout_reclaim_superseded_hold_slots(
            g_scan.slot_busy, g_scan.slot_hold, g_scan.slot_hold_sid,
            g_scan.slot_hold_serial, g_scan.slot_retry_gen,
            RDNA4N_SCAN_MAX_SLOTS, sid, presentSerial);
        pthread_mutex_unlock(&g_scanMu);
    }
    const bool isCompCommit = ((dispMask & RDNA4DF_W_DRAW_FINAL) == 0u &&
                               (dispMask & RDNA4DF_W_DRAW_COMP) != 0u);
    gm_dispflip_note_frame(&g_dispFlip, isCompCommit, commitNs);
    gm_rect_t dmg = { 0, 0, 0, 0 };
    return gm_dispflip_acquire_slot(&g_dispFlip, sid, presentSerial, &dmg);
}

GARNET_INTERNAL void rdna4_disp_cancel_slot(int dfSlot) {
    if (dfSlot < 0) return;
    (void)gm_surface_ensure_init();
    gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
}

/* Tracks in-flight CBs whose Path-3 IOSurface DRAM writeback has not yet finished
 * so a subsequent CB re-wrapping the same IOSurface waits for DRAM coherence before
 * uploading pixels (and wakes BEFORE Present Hold so multi-pass superseding never stalls). */
#define GM_IOS_PUB_MAX 32u
typedef struct {
    uint64_t token;
    uint32_t sid;
} gm_ios_pub_entry_t;

static pthread_mutex_t    g_iosPubMu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t     g_iosPubCond = PTHREAD_COND_INITIALIZER;
static gm_ios_pub_entry_t g_iosPub[GM_IOS_PUB_MAX];
static uint32_t           g_iosPubCount = 0u;
static _Atomic uint32_t   g_iosPubActive = 0u;

GARNET_INTERNAL void rdna4_ios_begin_pending_publish(uint64_t token, const uint32_t *sids, uint32_t count) {
    if (!token || !sids || !count) return;
    pthread_mutex_lock(&g_iosPubMu);
    for (uint32_t i = 0u; i < count && g_iosPubCount < GM_IOS_PUB_MAX; ++i) {
        if (sids[i] == 0u) continue;
        g_iosPub[g_iosPubCount++] = (gm_ios_pub_entry_t){ .token = token, .sid = sids[i] };
    }
    atomic_store_explicit(&g_iosPubActive, g_iosPubCount, memory_order_release);
    pthread_mutex_unlock(&g_iosPubMu);
}

GARNET_INTERNAL void rdna4_ios_end_pending_publish(uint64_t token) {
    if (!token || atomic_load_explicit(&g_iosPubActive, memory_order_acquire) == 0u) return;
    pthread_mutex_lock(&g_iosPubMu);
    uint32_t out = 0u;
    bool removed = false;
    for (uint32_t i = 0u; i < g_iosPubCount; ++i) {
        if (g_iosPub[i].token == token) {
            removed = true;
        } else {
            g_iosPub[out++] = g_iosPub[i];
        }
    }
    g_iosPubCount = out;
    atomic_store_explicit(&g_iosPubActive, g_iosPubCount, memory_order_release);
    if (removed) pthread_cond_broadcast(&g_iosPubCond);
    pthread_mutex_unlock(&g_iosPubMu);
}

GARNET_INTERNAL void rdna4_ios_wait_pending_publish(uint32_t sid) {
    if (sid == 0u || atomic_load_explicit(&g_iosPubActive, memory_order_acquire) == 0u) return;
    pthread_mutex_lock(&g_iosPubMu);
    const uint64_t deadlineNs = rdna4_now() + UINT64_C(500000000);
    for (;;) {
        bool found = false;
        for (uint32_t i = 0u; i < g_iosPubCount; ++i) {
            if (g_iosPub[i].sid == sid) { found = true; break; }
        }
        if (!found) break;
        const uint64_t nowNs = rdna4_now();
        if (nowNs >= deadlineNs) break;
        const uint64_t remNs = deadlineNs - nowNs;
        struct timespec ts;
#if defined(__APPLE__)
        ts.tv_sec = (time_t)(remNs / UINT64_C(1000000000));
        ts.tv_nsec = (long)(remNs % UINT64_C(1000000000));
        (void)pthread_cond_timedwait_relative_np(&g_iosPubCond, &g_iosPubMu, &ts);
#else
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t ns = (uint64_t)ts.tv_nsec + remNs;
        ts.tv_sec += (time_t)(ns / UINT64_C(1000000000));
        ts.tv_nsec = (long)(ns % UINT64_C(1000000000));
        (void)pthread_cond_timedwait(&g_iosPubCond, &g_iosPubMu, &ts);
#endif
    }
    pthread_mutex_unlock(&g_iosPubMu);
}

GARNET_INTERNAL BOOL rdna4_present_iosurface_ex(IOSurfaceRef surf, RDNA4Buffer *staging,
                                                uint32_t stagingBpr,
                                                uint32_t dispMask, int dfSlot,
                                                uint64_t commitNs, uint64_t presentSerial) {
    const BOOL surfReady = gm_surface_ensure_init();
    uint64_t nowNs = rdna4_now();
    /* Record live WindowServer submit timestamp so 50 ms quiescence is enforced. */
    if (surfReady && rdna4_is_ws()) {
        gm_vs_cache_note_submit(&g_vsCache, nowNs);
    }
    if (!surf) {
        if (dfSlot >= 0) gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
        return NO;
    }

    /* Only run scanout flip & adaptive Present Hold when scanout flip is enabled for
     * WindowServer (or explicit test mode); never stall non-WS client apps 3 ms/frame. */
    const bool testMode = gm_surf_test_dispflip_enabled();
    if (!rdna4_is_ws() && !testMode) {
        if (dfSlot >= 0) gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
        return NO;
    }

    const uint32_t sid = (uint32_t)IOSurfaceGetID(surf);
    if (dfSlot >= 0) {
        if ((dispMask & RDNA4DF_W_DRAW_FINAL) != 0u) {
            const uint64_t holdNs = rdna4df_hold_wait_ns(commitNs, nowNs, GM_DF_HOLD_WINDOW_NS);
            if (holdNs > 0ull) {
                (void)gm_dispflip_present_hold_wait(&g_dispFlip, dfSlot, holdNs);
            }
        }
        if (gm_dispflip_is_superseded(&g_dispFlip, dfSlot)) {
            gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
            return NO;
        }
    } else {
        if (dispMask != 0u) {
            pthread_mutex_lock(&g_scanMu);
            const bool shouldPresent = gm_scanout_account_disp_locked(sid, dispMask);
            pthread_mutex_unlock(&g_scanMu);
            if (!shouldPresent) return NO;
        }
        if (presentSerial != 0ull && sid != 0u) {
            gm_dispflip_supersede_older(&g_dispFlip, sid, presentSerial);
        }
    }

    BOOL presented = gm_scanout_try_present(surf, sid, staging, stagingBpr,
                                            dfSlot, presentSerial) ? YES : NO;
    if (dfSlot >= 0) {
        gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
    }
    return presented;
}

GARNET_INTERNAL void rdna4_present_iosurface_async(IOSurfaceRef surf, RDNA4Buffer *staging,
                                                   uint32_t stagingBpr,
                                                   uint32_t dispMask, int dfSlot,
                                                   uint64_t commitNs, uint64_t presentSerial) {
    const BOOL surfReady = gm_surface_ensure_init();
    if (surfReady && rdna4_is_ws()) gm_vs_cache_note_submit(&g_vsCache, rdna4_now());
    if (!surf) {
        if (dfSlot >= 0) gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
        return;
    }
    if (dfSlot >= 0 && gm_dispflip_is_superseded(&g_dispFlip, dfSlot)) {
        gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
        return;
    }
    CFRetain(surf);
    dispatch_async(gm_scanout_present_queue(), ^{
        bool stale = (dfSlot >= 0 && gm_dispflip_is_superseded(&g_dispFlip, dfSlot));
        if (!stale && presentSerial != 0ull) {
            pthread_mutex_lock(&g_scanMu);
            stale = !gm_scanout_serial_is_current(
                presentSerial, g_scan.last_presented_serial, g_scan.latest_ready_serial);
            pthread_mutex_unlock(&g_scanMu);
        }
        if (stale) {
            if (dfSlot >= 0) gm_dispflip_complete_slot(&g_dispFlip, dfSlot);
            CFRelease(surf);
            return;
        }
        (void)rdna4_present_iosurface_ex(surf, staging, stagingBpr,
                                         dispMask, dfSlot, commitNs, presentSerial);
        CFRelease(surf);
    });
}

GARNET_INTERNAL void rdna4_present_iosurface(IOSurfaceRef surf, uint64_t presentSerial) {
    (void)rdna4_present_iosurface_ex(surf, nil, 0u,
                                     RDNA4DF_W_DRAW_FINAL, -1, 0ull, presentSerial);
}
