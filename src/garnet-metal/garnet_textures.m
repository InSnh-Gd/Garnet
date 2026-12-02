/*
 * garnet_textures.m - Production RDNA4Texture ObjC ABI shell over core/gm_texture_format,
 * core/gm_surface_display, and core/gm_memory_pool.
 * Supports 1D/2D/3D/Cube/Array/MS textures, depth/stencil/color/storage usages, heap-backed
 * textures, IOSurface textures, buffer-backed linear textures, texture views with swizzles,
 * and CPU replaceRegion:/getBytes: via staging + rdna4_oneshot.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_swizzle.h"
#include <IOSurface/IOSurface.h>
#include <string.h>

static NSMapTable<NSNumber *, RDNA4Texture *> *g_v4Textures = nil;
static pthread_mutex_t g_texRegMu = PTHREAD_MUTEX_INITIALIZER;

static VkImageViewType gm_mtl_to_vk_view_type(MTLTextureType tt) {
    switch (tt) {
    case MTLTextureType1D:          return VK_IMAGE_VIEW_TYPE_1D;
    case MTLTextureType1DArray:     return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case MTLTextureType2DArray:     return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureType2DMultisampleArray: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case MTLTextureTypeCube:        return VK_IMAGE_VIEW_TYPE_CUBE;
    case MTLTextureTypeCubeArray:   return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case MTLTextureType3D:          return VK_IMAGE_VIEW_TYPE_3D;
    default:                        return VK_IMAGE_VIEW_TYPE_2D;
    }
}

static VkComponentSwizzle gm_mtl_swizzle_ch(MTLTextureSwizzle s) {
    switch (s) {
    case MTLTextureSwizzleZero:  return VK_COMPONENT_SWIZZLE_ZERO;
    case MTLTextureSwizzleOne:   return VK_COMPONENT_SWIZZLE_ONE;
    case MTLTextureSwizzleRed:   return VK_COMPONENT_SWIZZLE_R;
    case MTLTextureSwizzleGreen: return VK_COMPONENT_SWIZZLE_G;
    case MTLTextureSwizzleBlue:  return VK_COMPONENT_SWIZZLE_B;
    case MTLTextureSwizzleAlpha: return VK_COMPONENT_SWIZZLE_A;
    default:                     return VK_COMPONENT_SWIZZLE_IDENTITY;
    }
}

static RDNA4Fmt g_fmtBridge[128];
static uint32_t g_fmtBridgeCount = 0u;
static pthread_mutex_t g_fmtBridgeMu = PTHREAD_MUTEX_INITIALIZER;

GARNET_INTERNAL const RDNA4Fmt *rdna4_fmt(NSUInteger pf) {
    const gm_fmt_info_t *info = gm_fmt_lookup((uint32_t)pf);
    if (!info) return NULL;
    pthread_mutex_lock(&g_fmtBridgeMu);
    for (uint32_t i = 0u; i < g_fmtBridgeCount; ++i) {
        if (g_fmtBridge[i].mtl == info->mtl_fmt) {
            const RDNA4Fmt *res = &g_fmtBridge[i];
            pthread_mutex_unlock(&g_fmtBridgeMu);
            return res;
        }
    }
    const RDNA4Fmt *res = NULL;
    if (g_fmtBridgeCount < 128u) {
        RDNA4Fmt *dst = &g_fmtBridge[g_fmtBridgeCount++];
        memset(dst, 0, sizeof(*dst));
        dst->mtl = info->mtl_fmt;
        dst->vk = info->vk_fmt;
        dst->srgb = info->srgb_partner;
        dst->storageVk = info->storage_vk_fmt;
        dst->bpp = info->bytes_per_block;
        dst->blockDim = info->block_dim;
        dst->channels = info->channels;
        dst->flags = (info->mtl_fmt == GM_PF_A8Unorm ? RDNA4F_A8 : 0u) |
                     (info->kind == GM_FMT_KIND_BC ? RDNA4F_BC : 0u);
        dst->viewAspect = info->view_aspect;
        dst->barrierAspect = info->barrier_aspect;
        dst->copyAspect = info->copy_aspect;
        res = dst;
    }
    pthread_mutex_unlock(&g_fmtBridgeMu);
    return res;
}

GARNET_INTERNAL const RDNA4Fmt *rdna4_fmt_ds(NSUInteger pf) {
    return gm_fmt_is_depth_stencil((uint32_t)pf) ? rdna4_fmt(pf) : NULL;
}

GARNET_INTERNAL VkFormatFeatureFlags rdna4_fmt_feats(const RDNA4Fmt *f) {
    if (!RDNA4R.ok || !f || !RDNA4R.coreDev.vk.get_pd_format_properties) return 0u;
    VkFormatProperties fp;
    memset(&fp, 0, sizeof(fp));
    RDNA4R.coreDev.vk.get_pd_format_properties(RDNA4R.pd, f->vk, &fp);
    return fp.optimalTilingFeatures;
}

GARNET_INTERNAL VkPrimitiveTopology rdna4_topo(NSUInteger mtlPrim) {
    switch (mtlPrim) {
    case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    case 3: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

GARNET_INTERNAL uint32_t rdna4_ms_mask(void) {
    if (!RDNA4R.ok) return 0x1u;
    return (uint32_t)(RDNA4R.lim.framebufferColorSampleCounts &
                      RDNA4R.lim.framebufferDepthSampleCounts);
}

GARNET_INTERNAL VkResult rdna4_create_image_view(const VkImageViewCreateInfo *ci,
                                                 VkImageUsageFlags usage,
                                                 VkImageCreateFlags flags,
                                                 const RDNA4Fmt *fmt,
                                                 VkImageView *out) {
    (void)usage; (void)flags; (void)fmt;
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !ci || ci->image == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.create_image_view)
        return VK_ERROR_INITIALIZATION_FAILED;
    return RDNA4R.coreDev.vk.create_image_view(RDNA4R.dev, ci, NULL, out);
}

GARNET_INTERNAL void rdna4_tex_to(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout) {
    if (!cmd || !tex || tex->_img == VK_NULL_HANDLE || tex->_layout == layout) return;
    if (!RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    gm_layout_barrier_t lb = gm_tex_layout_barrier(tex->_layout, layout, RDNA4R.unifiedLayouts ? true : false);
    const RDNA4Fmt *f = rdna4_fmt(tex->_pf);
    VkImageMemoryBarrier b = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = lb.src_access,
        .dstAccessMask = lb.dst_access,
        .oldLayout = tex->_layout,
        .newLayout = layout,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = tex->_img,
        .subresourceRange = {
            .aspectMask = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0u,
            .levelCount = (uint32_t)(tex->_mips ? tex->_mips : 1u),
            .baseArrayLayer = 0u,
            .layerCount = (uint32_t)(tex->_arr ? tex->_arr : 1u),
        },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, lb.src_stage, lb.dst_stage, 0u,
                                           0u, NULL, 0u, NULL, 1u, &b);
    tex->_layout = layout;
}

GARNET_INTERNAL BOOL rdna4_is_identity_map(const VkComponentMapping *cm) {
    if (!cm) return YES;
    BOOL rOk = (cm->r == VK_COMPONENT_SWIZZLE_IDENTITY || cm->r == VK_COMPONENT_SWIZZLE_R);
    BOOL gOk = (cm->g == VK_COMPONENT_SWIZZLE_IDENTITY || cm->g == VK_COMPONENT_SWIZZLE_G);
    BOOL bOk = (cm->b == VK_COMPONENT_SWIZZLE_IDENTITY || cm->b == VK_COMPONENT_SWIZZLE_B);
    BOOL aOk = (cm->a == VK_COMPONENT_SWIZZLE_IDENTITY || cm->a == VK_COMPONENT_SWIZZLE_A);
    return rOk && gOk && bOk && aOk;
}

GARNET_INTERNAL VkComponentMapping rdna4_view_map(const RDNA4Fmt *f, MTLTextureSwizzleChannels swz) {
    VkComponentMapping cm = {
        .r = gm_mtl_swizzle_ch(swz.red),
        .g = gm_mtl_swizzle_ch(swz.green),
        .b = gm_mtl_swizzle_ch(swz.blue),
        .a = gm_mtl_swizzle_ch(swz.alpha),
    };
    if (f && (f->flags & RDNA4F_A8) && rdna4_is_identity_map(&cm)) {
        cm.r = VK_COMPONENT_SWIZZLE_ZERO;
        cm.g = VK_COMPONENT_SWIZZLE_ZERO;
        cm.b = VK_COMPONENT_SWIZZLE_ZERO;
        cm.a = VK_COMPONENT_SWIZZLE_R;
    }
    return cm;
}

GARNET_INTERNAL VkImageLayout rdna4_use_layout(RDNA4Texture *tex, VkImageLayout wanted) {
    (void)tex;
    if (RDNA4R.unifiedLayouts) return VK_IMAGE_LAYOUT_GENERAL;
    return wanted;
}

GARNET_INTERNAL void rdna4_tex_to_compute(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout) {
    rdna4_tex_to(cmd, tex, layout);
}

GARNET_INTERNAL BOOL rdna4_region_ok(RDNA4Texture *tex, MTLRegion r, NSUInteger mip,
                                     NSUInteger slice, const char *op) {
    (void)op;
    if (!tex || mip >= tex->_mips || slice >= tex->_arr) return NO;
    NSUInteger mw = tex->_w >> mip; if (!mw) mw = 1;
    NSUInteger mh = tex->_h >> mip; if (!mh) mh = 1;
    NSUInteger md = tex->_d >> mip; if (!md) md = 1;
    return r.origin.x + r.size.width <= mw &&
           r.origin.y + r.size.height <= mh &&
           r.origin.z + r.size.depth <= md;
}

GARNET_INTERNAL RDNA4Texture *rdna4_v4_lookup_texture(uint64_t resId, id dev) {
    if (!resId) return nil;
    pthread_mutex_lock(&g_texRegMu);
    RDNA4Texture *t = [g_v4Textures objectForKey:@(resId)];
    pthread_mutex_unlock(&g_texRegMu);
    if (t && dev && t->_dev && t->_dev != dev) return nil;
    return t;
}

GARNET_INTERNAL uint64_t rdna4_v4_texture_resource_id(RDNA4Texture *tex) {
    if (!tex) return 0ull;
    if (tex->_v4ResId) return tex->_v4ResId;
    uint32_t slot = gm_bindless_heap_alloc(&RDNA4R.bindlessHeap,
                                           atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire));
    if (slot == UINT32_MAX) return 0ull;
    tex->_v4ResId = (uint64_t)(slot + 1u);
    pthread_mutex_lock(&g_texRegMu);
    if (!g_v4Textures) g_v4Textures = [NSMapTable strongToWeakObjectsMapTable];
    [g_v4Textures setObject:tex forKey:@(tex->_v4ResId)];
    pthread_mutex_unlock(&g_texRegMu);
    return tex->_v4ResId;
}

GARNET_INTERNAL uint64_t rdna4_v4_texture_release(RDNA4Texture *tex) {
    if (!tex || !tex->_v4ResId) return 0ull;
    uint32_t slot = (uint32_t)(tex->_v4ResId - 1u);
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    gm_bindless_heap_retire(&RDNA4R.bindlessHeap, slot, ser);
    tex->_v4ResId = 0ull;
    return ser;
}

GARNET_INTERNAL BOOL rdna4_heap_image_plan_make(MTLTextureDescriptor *d, BOOL forHeap,
                                                RDNA4HeapImagePlan *plan, NSError **err) {
    if (!d || !plan) return NO;
    memset(plan, 0, sizeof(*plan));
    const RDNA4Fmt *f = rdna4_fmt(d.pixelFormat);
    if (!f) {
        if (err) *err = rdna4_err(40, @"unsupported texture pixel format");
        return NO;
    }
    BOOL isDS = (rdna4_fmt_ds(d.pixelFormat) != NULL);
    BOOL isCube = (d.textureType == MTLTextureTypeCube || d.textureType == MTLTextureTypeCubeArray);
    uint32_t layers = (uint32_t)(d.arrayLength ? d.arrayLength : 1u);
    if (isCube) layers *= 6u;

    VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    MTLTextureUsage mu = d.usage;
    if (mu == MTLTextureUsageUnknown || (mu & MTLTextureUsageShaderRead)) usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    if ((mu & MTLTextureUsageShaderWrite) && !isDS) usage |= VK_IMAGE_USAGE_STORAGE_BIT;
    if (mu == MTLTextureUsageUnknown || (mu & MTLTextureUsageRenderTarget)) {
        usage |= isDS ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    }

    VkImageCreateFlags flags = 0u;
    if (forHeap) flags |= VK_IMAGE_CREATE_ALIAS_BIT;
    if (isCube) flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    if (mu & MTLTextureUsagePixelFormatView) flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;

    plan->fmt = f;
    plan->create = (VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = flags,
        .imageType = (d.textureType == MTLTextureType3D) ? VK_IMAGE_TYPE_3D :
                     (d.textureType == MTLTextureType1D || d.textureType == MTLTextureType1DArray)
                         ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = { (uint32_t)(d.width ?: 1), (uint32_t)(d.height ?: 1), (uint32_t)(d.depth ?: 1) },
        .mipLevels = (uint32_t)(d.mipmapLevelCount ?: 1),
        .arrayLayers = layers,
        .samples = (VkSampleCountFlagBits)(d.sampleCount ?: 1),
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    return YES;
}

@implementation RDNA4Texture

+ (void)load {
    const char *n[] = { "MTLTexture", "MTLResource" };
    rdna4_add_protocols(self, n, 2u, "RDNA4Texture");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _tt = d.textureType;
    _pf = d.pixelFormat;
    _w = d.width ?: 1; _h = d.height ?: 1; _d = d.depth ?: 1;
    _mips = d.mipmapLevelCount ?: 1;
    _arr = d.arrayLength ?: 1;
    if (_tt == MTLTextureTypeCube || _tt == MTLTextureTypeCubeArray) _arr *= 6;
    _samples = d.sampleCount ?: 1;
    _usage = d.usage;
    _sm = d.storageMode;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid(NULL);
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    _swizzlePacked = 0x05040302u;

    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, heap != nil, &plan, err)) return nil;
    if (RDNA4R.ok && RDNA4R.coreDev.vk.create_image) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        VkImage image = VK_NULL_HANDLE;
        if (vk->create_image(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS) return nil;
        VkMemoryRequirements mr;
        BOOL prefersDedicated = NO, requiresDedicated = NO;
        rdna4_requirements2(VK_NULL_HANDLE, image, &mr, &prefersDedicated, &requiresDedicated, YES);

        if (heap && heap->_backing.mem != VK_NULL_HANDLE) {
            uint64_t off = 0, aid = 0;
            if (!gm_heap_alloc_ext(&heap->_alloc, (uint64_t)mr.size, (uint64_t)mr.size,
                                   (uint64_t)(mr.alignment ?: 4096u), &off, &aid) ||
                vk->bind_image_memory(RDNA4R.dev, image, heap->_backing.mem, (VkDeviceSize)off) != VK_SUCCESS) {
                if (aid) gm_heap_alloc_free(&heap->_alloc, aid);
                vk->destroy_image(RDNA4R.dev, image, NULL);
                return nil;
            }
            _hpOff = (NSUInteger)off;
            _hpSize = (NSUInteger)mr.size;
            _heapAllocId = aid;
            [heap rdna4TrackResource:self];
        } else {
            int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            BOOL dedicated = prefersDedicated || requiresDedicated;
            BOOL acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, dedicated, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
            if (!acquired && dedicated && !requiresDedicated) {
                acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
            }
            if (!acquired || vk->bind_image_memory(RDNA4R.dev, image, _mem.mem, _mem.off) != VK_SUCCESS) {
                rdna4_mem_free(&_mem);
                vk->destroy_image(RDNA4R.dev, image, NULL);
                return nil;
            }
        }
        _img = image;
        {
            VkImageViewCreateInfo vci = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .image = _img,
                .viewType = gm_mtl_to_vk_view_type(_tt),
                .format = plan.fmt->vk,
                .subresourceRange = {
                    .aspectMask = plan.fmt->viewAspect,
                    .baseMipLevel = 0u,
                    .levelCount = (uint32_t)(_mips ? _mips : 1u),
                    .baseArrayLayer = 0u,
                    .layerCount = (uint32_t)(_arr ? _arr : 1u),
                },
            };
            (void)rdna4_create_image_view(&vci, plan.create.usage, plan.create.flags, plan.fmt, &_view);
        }
    }
    return self;
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap
               placementOffset:(NSUInteger)offset error:(NSError **)err {
    self = [super init];
    if (!self || !heap) return nil;
    _dev = dev;
    _tt = d.textureType;
    _pf = d.pixelFormat;
    _w = d.width ?: 1; _h = d.height ?: 1; _d = d.depth ?: 1;
    _mips = d.mipmapLevelCount ?: 1;
    _arr = d.arrayLength ?: 1;
    if (_tt == MTLTextureTypeCube || _tt == MTLTextureTypeCubeArray) _arr *= 6;
    _samples = d.sampleCount ?: 1;
    _usage = d.usage;
    _sm = d.storageMode;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid(NULL);
    _purgeState = GM_PURGEABLE_NON_VOLATILE;
    _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    _swizzlePacked = 0x05040302u;

    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, YES, &plan, err)) return nil;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_image || heap->_backing.mem == VK_NULL_HANDLE)
        return nil;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    VkImage image = VK_NULL_HANDLE;
    if (vk->create_image(RDNA4R.dev, &plan.create, NULL, &image) != VK_SUCCESS) return nil;
    VkMemoryRequirements mr;
    rdna4_requirements2(VK_NULL_HANDLE, image, &mr, NULL, NULL, YES);
    uint64_t align = mr.alignment ? (uint64_t)mr.alignment : 4096ull;
    if ((offset & (align - 1ull)) != 0ull || offset > heap->_size || (uint64_t)mr.size > heap->_size - offset) {
        vk->destroy_image(RDNA4R.dev, image, NULL);
        return nil;
    }
    if (vk->bind_image_memory(RDNA4R.dev, image, heap->_backing.mem, (VkDeviceSize)offset) != VK_SUCCESS) {
        vk->destroy_image(RDNA4R.dev, image, NULL);
        return nil;
    }
    _hpOff = offset;
    _hpSize = (NSUInteger)mr.size;
    _heapAllocId = 0ull; /* Placement-bound at explicit offset. */
    [heap rdna4TrackResource:self];
    _img = image;
    {
        VkImageViewCreateInfo vci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = _img,
            .viewType = gm_mtl_to_vk_view_type(_tt),
            .format = plan.fmt->vk,
            .subresourceRange = {
                .aspectMask = plan.fmt->viewAspect,
                .baseMipLevel = 0u,
                .levelCount = (uint32_t)(_mips ? _mips : 1u),
                .baseArrayLayer = 0u,
                .layerCount = (uint32_t)(_arr ? _arr : 1u),
            },
        };
        (void)rdna4_create_image_view(&vci, plan.create.usage, plan.create.flags, plan.fmt, &_view);
    }
    return self;
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
                     iosurface:(IOSurfaceRef)iosurface plane:(NSUInteger)plane {
    self = [self initWithDevice:dev descriptor:d heap:nil error:NULL];
    if (!self) return nil;
    if (iosurface) {
        CFRetain(iosurface);
        _ios = iosurface;
        _iosId = IOSurfaceGetID(iosurface);
        _iosPlane = plane;
        _iosBpr = IOSurfaceGetBytesPerRowOfPlane(iosurface, plane);
        size_t allocSz = IOSurfaceGetAllocSize(iosurface);
        if (allocSz && _dev) {
            _iosStaging = [[RDNA4Buffer alloc] initWithDevice:_dev length:allocSz
                                                      options:MTLResourceStorageModeShared
                                                        bytes:NULL noCopy:NO readOnly:NO heap:nil];
        }
        rdna4_baseless_note(_iosId);
    }
    return self;
}

- (instancetype)initWithBuffer:(RDNA4Buffer *)buf descriptor:(MTLTextureDescriptor *)d
                        offset:(NSUInteger)offset bytesPerRow:(NSUInteger)bpr {
    self = [self initWithDevice:buf ? buf->_dev : nil descriptor:d heap:nil error:NULL];
    if (!self) return nil;
    _parentBuf = buf;
    _bufOff = offset;
    _bufBpr = bpr;
    return self;
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf {
    return [self newTextureViewWithPixelFormat:pf textureType:_tt
                                        levels:NSMakeRange(0, _mips)
                                        slices:NSMakeRange(0, _arr)
                                       swizzle:MTLTextureSwizzleChannelsDefault];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt
                                         levels:(NSRange)levelRange slices:(NSRange)sliceRange {
    return [self newTextureViewWithPixelFormat:pf textureType:tt levels:levelRange slices:sliceRange
                                       swizzle:MTLTextureSwizzleChannelsDefault];
}

- (id<MTLTexture>)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt
                                         levels:(NSRange)levelRange slices:(NSRange)sliceRange
                                        swizzle:(MTLTextureSwizzleChannels)swizzle {
    const RDNA4Fmt *f = rdna4_fmt(pf);
    if (!f || _img == VK_NULL_HANDLE) return nil;
    RDNA4Texture *v = [[RDNA4Texture alloc] init];
    if (!v) return nil;
    v->_dev = _dev;
    v->_tt = tt;
    v->_pf = pf;
    v->_w = (_w >> levelRange.location) ?: 1;
    v->_h = (_h >> levelRange.location) ?: 1;
    v->_d = (_d >> levelRange.location) ?: 1;
    v->_mips = levelRange.length ?: 1;
    v->_arr = sliceRange.length ?: 1;
    v->_samples = _samples;
    v->_usage = _usage;
    v->_sm = _sm;
    v->_img = _img;
    v->_layout = _layout;
    v->_isView = YES;
    v->_parentTex = self;
    v->_parentLevel = levelRange.location;
    v->_parentSlice = sliceRange.location;
    v->_resUid = rdna4_resource_uid(NULL);
    v->_swizzlePacked = ((uint32_t)swizzle.red) | ((uint32_t)swizzle.green << 8) |
                        ((uint32_t)swizzle.blue << 16) | ((uint32_t)swizzle.alpha << 24);
    if (RDNA4R.ok && RDNA4R.coreDev.vk.create_image_view) {
        VkImageViewCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = _img,
            .viewType = gm_mtl_to_vk_view_type(tt),
            .format = f->vk,
            .components = {
                .r = gm_mtl_swizzle_ch(swizzle.red),
                .g = gm_mtl_swizzle_ch(swizzle.green),
                .b = gm_mtl_swizzle_ch(swizzle.blue),
                .a = gm_mtl_swizzle_ch(swizzle.alpha),
            },
            .subresourceRange = {
                .aspectMask = f->viewAspect,
                .baseMipLevel = (uint32_t)levelRange.location,
                .levelCount = (uint32_t)(levelRange.length ?: 1),
                .baseArrayLayer = (uint32_t)sliceRange.location,
                .layerCount = (uint32_t)(sliceRange.length ?: 1),
            },
        };
        (void)RDNA4R.coreDev.vk.create_image_view(RDNA4R.dev, &ci, NULL, &v->_view);
    }
    return (id<MTLTexture>)v;
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
        bytesPerImage:(NSUInteger)bytesPerImage {
    if (!pixelBytes || _img == VK_NULL_HANDLE || !RDNA4R.ok || !rdna4_region_ok(self, region, level, slice, "replaceRegion"))
        return;
    const RDNA4Fmt *f = rdna4_fmt(_pf);
    if (!f) return;
    NSUInteger bpp = f->bpp ? f->bpp : 4u;
    NSUInteger rowBytes = bytesPerRow ? bytesPerRow : (region.size.width * bpp);
    NSUInteger imgBytes = bytesPerImage ? bytesPerImage : (rowBytes * region.size.height);
    NSUInteger total = imgBytes * (region.size.depth ?: 1);
    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:_dev length:total
                                                   options:MTLResourceStorageModeShared
                                                     bytes:pixelBytes noCopy:NO readOnly:NO heap:nil];
    if (!stg || stg->_buf == VK_NULL_HANDLE) return;
    (void)rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        rdna4_tex_to(cmd, self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = (uint32_t)(rowBytes / bpp),
            .bufferImageHeight = (uint32_t)region.size.height,
            .imageSubresource = {
                .aspectMask = f->barrierAspect,
                .mipLevel = (uint32_t)level,
                .baseArrayLayer = (uint32_t)slice,
                .layerCount = 1u,
            },
            .imageOffset = { (int32_t)region.origin.x, (int32_t)region.origin.y, (int32_t)region.origin.z },
            .imageExtent = { (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)(region.size.depth ?: 1) },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) {
            RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(cmd, stg->_buf, _img,
                                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);
        }
        rdna4_tex_to(cmd, self, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }, NULL);
}

- (void)replaceRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level
            withBytes:(const void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow {
    [self replaceRegion:region mipmapLevel:level slice:0 withBytes:pixelBytes
            bytesPerRow:bytesPerRow bytesPerImage:0];
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
   bytesPerImage:(NSUInteger)bytesPerImage fromRegion:(MTLRegion)region
     mipmapLevel:(NSUInteger)level slice:(NSUInteger)slice {
    if (!pixelBytes || _img == VK_NULL_HANDLE || !RDNA4R.ok || !rdna4_region_ok(self, region, level, slice, "getBytes"))
        return;
    const RDNA4Fmt *f = rdna4_fmt(_pf);
    if (!f) return;
    NSUInteger bpp = f->bpp ? f->bpp : 4u;
    NSUInteger rowBytes = bytesPerRow ? bytesPerRow : (region.size.width * bpp);
    NSUInteger imgBytes = bytesPerImage ? bytesPerImage : (rowBytes * region.size.height);
    NSUInteger total = imgBytes * (region.size.depth ?: 1);
    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:_dev length:total
                                                   options:MTLResourceStorageModeShared
                                                     bytes:NULL noCopy:NO readOnly:NO heap:nil];
    if (!stg || stg->_buf == VK_NULL_HANDLE || !stg->_ptr) return;
    BOOL ok = rdna4_oneshot(NULL, ^(VkCommandBuffer cmd) {
        VkImageLayout prev = _layout;
        rdna4_tex_to(cmd, self, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy bic = {
            .bufferOffset = 0u,
            .bufferRowLength = (uint32_t)(rowBytes / bpp),
            .bufferImageHeight = (uint32_t)region.size.height,
            .imageSubresource = {
                .aspectMask = f->barrierAspect,
                .mipLevel = (uint32_t)level,
                .baseArrayLayer = (uint32_t)slice,
                .layerCount = 1u,
            },
            .imageOffset = { (int32_t)region.origin.x, (int32_t)region.origin.y, (int32_t)region.origin.z },
            .imageExtent = { (uint32_t)region.size.width, (uint32_t)region.size.height, (uint32_t)(region.size.depth ?: 1) },
        };
        if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
            RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(cmd, _img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                                       stg->_buf, 1u, &bic);
        }
        rdna4_host_visibility_barrier(cmd);
        if (prev != VK_IMAGE_LAYOUT_UNDEFINED && prev != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
            rdna4_tex_to(cmd, self, prev);
        }
    }, NULL);
    if (ok) memcpy(pixelBytes, stg->_ptr, total);
}

- (void)getBytes:(void *)pixelBytes bytesPerRow:(NSUInteger)bytesPerRow
      fromRegion:(MTLRegion)region mipmapLevel:(NSUInteger)level {
    [self getBytes:pixelBytes bytesPerRow:bytesPerRow bytesPerImage:0
        fromRegion:region mipmapLevel:level slice:0];
}

- (void)dealloc {
    rdna4_v4_texture_release(self);
    if (_vsId) rdna4_vs_put(_vsId);
    if (_view != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_image_view) {
        RDNA4R.coreDev.vk.destroy_image_view(RDNA4R.dev, _view, NULL);
    }
    if (!_isView) {
        if (_img != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_image) {
            RDNA4R.coreDev.vk.destroy_image(RDNA4R.dev, _img, NULL);
        }
        if (_hpHeap && _heapAllocId) {
            gm_heap_alloc_free(&((RDNA4Heap *)_hpHeap)->_alloc, _heapAllocId);
        } else if (!_hpHeap && _mem.mem != VK_NULL_HANDLE) {
            rdna4_mem_free(&_mem);
        }
    }
    if (_ios) CFRelease(_ios);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (MTLTextureType)textureType { return _tt; }
- (MTLPixelFormat)pixelFormat { return _pf; }
- (NSUInteger)width { return _w; }
- (NSUInteger)height { return _h; }
- (NSUInteger)depth { return _d; }
- (NSUInteger)mipmapLevelCount { return _mips; }
- (NSUInteger)arrayLength { return _arr; }
- (NSUInteger)sampleCount { return _samples; }
- (MTLTextureUsage)usage { return _usage; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)_sm; }
- (id<MTLTexture>)parentTexture { return (id<MTLTexture>)_parentTex; }
- (NSUInteger)parentRelativeLevel { return _parentLevel; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (id<MTLBuffer>)buffer { return (id<MTLBuffer>)_parentBuf; }
- (NSUInteger)bufferOffset { return _bufOff; }
- (NSUInteger)bufferBytesPerRow { return _bufBpr; }
- (IOSurfaceRef)iosurface { return _ios; }
- (NSUInteger)iosurfacePlane { return _iosPlane; }
- (BOOL)isFramebufferOnly { return _framebufferOnly; }
- (VkImage)vkImage { return _img; }
- (VkImageView)vkView { return _view; }
- (BOOL)rdna4IsIOS { return _ios != NULL; }
- (BOOL)rdna4IOSLinear { return _iosLinear; }
- (BOOL)rdna4HostReadOnly { return _hostReadOnly; }
- (BOOL)rdna4IsDS { return rdna4_fmt_ds(_pf) != NULL; }
- (BOOL)rdna4IsUInt { const gm_fmt_info_t *fi = gm_fmt_lookup((uint32_t)_pf); return fi && fi->kind == GM_FMT_KIND_UINT; }
- (BOOL)rdna4IsSInt { const gm_fmt_info_t *fi = gm_fmt_lookup((uint32_t)_pf); return fi && fi->kind == GM_FMT_KIND_SINT; }
- (BOOL)rdna4IsTexel { return _tt == MTLTextureTypeTextureBuffer && _parentBuf != nil; }
- (BOOL)rdna4TexelWritable { return [self rdna4IsTexel] && ((_usage & MTLTextureUsageShaderWrite) != 0); }
- (RDNA4Buffer *)rdna4TexelBuffer { return [self rdna4IsTexel] ? _parentBuf : nil; }
- (VkBufferView)rdna4TexelView { return VK_NULL_HANDLE; }
- (uint32_t)rdna4Samples { return _samples ? _samples : 1u; }
- (uint32_t)rdna4Layers { return _layers ? _layers : (_arr ? _arr : 1u); }
- (BOOL)isCompressed { const RDNA4Fmt *f = rdna4_fmt(_pf); return f && (f->flags & RDNA4F_BC) != 0; }
- (NSUInteger)bytesPerPixel { const RDNA4Fmt *f = rdna4_fmt(_pf); return f ? (NSUInteger)f->bpp : 4u; }
- (VkImageAspectFlags)rdna4Aspects { return _aspects ? _aspects : VK_IMAGE_ASPECT_COLOR_BIT; }
- (VkImageAspectFlags)rdna4CopyAspect { return [self rdna4Aspects]; }
- (void *)rdna4IBase { return _ios ? IOSurfaceGetBaseAddressOfPlane(_ios, _iosPlane) : NULL; }
- (NSUInteger)rdna4IOSBytesPerRow { return _ios ? IOSurfaceGetBytesPerRowOfPlane(_ios, _iosPlane) : _bufBpr; }
- (NSUInteger)rdna4MipLevel:(NSUInteger)l { return _parentLevel + l; }
- (NSUInteger)rdna4Slice:(NSUInteger)s { return _parentSlice + s; }
- (VkImageLayout)layout { return _layout; }
- (BOOL)rdna4LastWriterWasGfxAttachment { return _lastWriterWasGfxAttachment; }
- (void)rdna4SetLastWriterWasGfxAttachment:(BOOL)v { _lastWriterWasGfxAttachment = v; }
- (BOOL)rdna4IsDisp { return _dispImgOnly; }
- (BOOL)rdna4DispImgOnly { return _dispImgOnly; }
- (IOSurfaceRef)rdna4UCSurface { return _ios; }
- (BOOL)rdna4BufLinear { return _parentBuf != nil; }
- (BOOL)rdna4IsWritableUsage { return (_usage & (MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget)) != 0; }
RDNA4_RESOURCE_SPI_CUSTOM_UID(rdna4_v4_texture_resource_id(self))
@end
