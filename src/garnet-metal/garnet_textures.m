/*
 * garnet_textures.m - Thin ObjC ABI shell for RDNA4Texture, pixel-format lookup,
 * image views, layout barriers, HIC fast path, and heap image planning.
 */
#include "garnet_metal_internal.h"
#include "garnet_resources_internal.h"
#include "garnet_pitch.h"

static pthread_mutex_t g_texRegMu = PTHREAD_MUTEX_INITIALIZER;
static NSMapTable<NSNumber *, RDNA4Texture *> *g_v4Textures = nil;

GARNET_INTERNAL const RDNA4Fmt *rdna4_fmt(NSUInteger pf) {
    const gm_fmt_info_t *info = gm_fmt_lookup((uint32_t)pf);
    if (!info) return NULL;
    static _Thread_local RDNA4Fmt tls;
    tls = (RDNA4Fmt){
        .mtl = info->mtl_fmt,
        .vk = info->vk_fmt,
        .srgb = info->srgb_partner,
        .storageVk = info->storage_vk_fmt,
        .bpp = info->bytes_per_block,
        .blockDim = info->block_dim,
        .channels = info->channels,
        .flags = (info->block_dim == 4u ? RDNA4F_BC : 0u) | (info->mtl_fmt == 1u ? RDNA4F_A8 : 0u),
        .viewAspect = info->view_aspect,
        .barrierAspect = info->barrier_aspect,
        .copyAspect = info->copy_aspect,
    };
    return &tls;
}

GARNET_INTERNAL BOOL rdna4_fmt_ds(NSUInteger pf) {
    return gm_fmt_is_depth_stencil((uint32_t)pf) ? YES : NO;
}

GARNET_INTERNAL VkFormatFeatureFlags rdna4_fmt_feats(VkFormat fmt, BOOL linear) {
    if (!RDNA4R.ok) return 0u;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, fmt, &fp);
    return linear ? fp.linearTilingFeatures : fp.optimalTilingFeatures;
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
    return RDNA4R.ok ? (uint32_t)(RDNA4R.lim.framebufferColorSampleCounts &
                                  RDNA4R.lim.framebufferDepthSampleCounts) : 0xFu;
}

__attribute__((unused)) GARNET_INTERNAL VkFormat rdna4_vkvfmt(MTLVertexFormat vf) {
    switch (vf) {
    case MTLVertexFormatFloat:  return VK_FORMAT_R32_SFLOAT;
    case MTLVertexFormatFloat2: return VK_FORMAT_R32G32_SFLOAT;
    case MTLVertexFormatFloat3: return VK_FORMAT_R32G32B32_SFLOAT;
    case MTLVertexFormatFloat4: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case MTLVertexFormatHalf2:  return VK_FORMAT_R16G16_SFLOAT;
    case MTLVertexFormatHalf4:  return VK_FORMAT_R16G16B16A16_SFLOAT;
    case MTLVertexFormatUChar4Normalized: return VK_FORMAT_R8G8B8A8_UNORM;
    default: return VK_FORMAT_UNDEFINED;
    }
}

GARNET_INTERNAL VkImageView rdna4_create_image_view(VkImage img, VkFormat fmt, VkImageViewType vt,
                                                    VkImageAspectFlags asp, uint32_t baseMip, uint32_t mips,
                                                    uint32_t baseLayer, uint32_t layers) {
    if (!RDNA4R.ok || img == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    VkImageViewCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = vt,
        .format = fmt,
        .subresourceRange = {
            .aspectMask = asp,
            .baseMipLevel = baseMip,
            .levelCount = mips ? mips : 1u,
            .baseArrayLayer = baseLayer,
            .layerCount = layers ? layers : 1u,
        },
    };
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(RDNA4R.dev, &ci, NULL, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    return view;
}

GARNET_INTERNAL void rdna4_tex_to(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout) {
    if (!cmd || !tex || tex->_img == VK_NULL_HANDLE || tex->_layout == layout) return;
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
    vkCmdPipelineBarrier(cmd, lb.src_stage, lb.dst_stage, 0u, 0u, NULL, 0u, NULL, 1u, &b);
    tex->_layout = layout;
}

GARNET_INTERNAL void rdna4_tex_to_compute(VkCommandBuffer cmd, RDNA4Texture *tex, VkImageLayout layout) {
    rdna4_tex_to(cmd, tex, layout);
}

GARNET_INTERNAL BOOL rdna4_region_ok(RDNA4Texture *tex, MTLRegion r, NSUInteger mip, NSUInteger slice) {
    if (!tex || mip >= tex->_mips || slice >= tex->_arr) return NO;
    NSUInteger mw = tex->_w >> mip; if (!mw) mw = 1;
    NSUInteger mh = tex->_h >> mip; if (!mh) mh = 1;
    NSUInteger md = tex->_d >> mip; if (!md) md = 1;
    return r.origin.x + r.size.width <= mw &&
           r.origin.y + r.size.height <= mh &&
           r.origin.z + r.size.depth <= md;
}

GARNET_INTERNAL RDNA4Texture *rdna4_v4_lookup_texture(uint64_t resId) {
    if (!resId) return nil;
    pthread_mutex_lock(&g_texRegMu);
    RDNA4Texture *t = [g_v4Textures objectForKey:@(resId)];
    pthread_mutex_unlock(&g_texRegMu);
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

GARNET_INTERNAL void rdna4_v4_texture_release(RDNA4Texture *tex) {
    if (!tex || !tex->_v4ResId) return;
    uint32_t slot = (uint32_t)(tex->_v4ResId - 1u);
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    gm_bindless_heap_retire(&RDNA4R.bindlessHeap, slot, ser);
    tex->_v4ResId = 0ull;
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
    plan->fmt = f;
    plan->create = (VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .flags = forHeap ? VK_IMAGE_CREATE_ALIAS_BIT : 0u,
        .imageType = (d.textureType == MTLTextureType3D) ? VK_IMAGE_TYPE_3D :
                     (d.textureType == MTLTextureType1D || d.textureType == MTLTextureType1DArray)
                         ? VK_IMAGE_TYPE_1D : VK_IMAGE_TYPE_2D,
        .format = f->vk,
        .extent = { (uint32_t)d.width, (uint32_t)d.height, (uint32_t)d.depth },
        .mipLevels = (uint32_t)(d.mipmapLevelCount ? d.mipmapLevelCount : 1u),
        .arrayLayers = (uint32_t)(d.arrayLength ? d.arrayLength : 1u),
        .samples = (VkSampleCountFlagBits)(d.sampleCount ? d.sampleCount : 1u),
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    return YES;
}

@implementation RDNA4Texture

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _tt = d.textureType;
    _pf = d.pixelFormat;
    _w = d.width; _h = d.height; _d = d.depth;
    _mips = d.mipmapLevelCount ?: 1;
    _arr = d.arrayLength ?: 1;
    _samples = d.sampleCount ?: 1;
    _usage = d.usage;
    _sm = d.storageMode;
    _hpHeap = heap;
    _resUid = rdna4_resource_uid();
    _purgeState = GM_PURGEABLE_NON_VOLATILE;

    RDNA4HeapImagePlan plan;
    if (!rdna4_heap_image_plan_make(d, heap != nil, &plan, err)) return nil;
    if (RDNA4R.ok) {
        VkImage image = VK_NULL_HANDLE;
        if (vkCreateImage(RDNA4R.dev, &plan.create, NULL, &image) == VK_SUCCESS) {
            VkMemoryRequirements mr;
            BOOL prefersDedicated = NO, requiresDedicated = NO;
            rdna4_requirements2(VK_NULL_HANDLE, image, &mr, &prefersDedicated, &requiresDedicated, YES);
            int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, 0u);
            BOOL dedicated = prefersDedicated || requiresDedicated;
            BOOL acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, dedicated, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
            if (!acquired && dedicated && !requiresDedicated) {
                acquired = (mt >= 0 && rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, image, &_mem) == VK_SUCCESS);
            }
            if (acquired) {
                vkBindImageMemory(RDNA4R.dev, image, _mem.mem, _mem.off);
                _img = image;
                _view = rdna4_create_image_view(_img, plan.fmt->vk, VK_IMAGE_VIEW_TYPE_2D,
                                                plan.fmt->viewAspect, 0u, (uint32_t)_mips, 0u, (uint32_t)_arr);
            } else {
                vkDestroyImage(RDNA4R.dev, image, NULL);
            }
        }
    }
    return self;
}

- (void)dealloc {
    rdna4_v4_texture_release(self);
    if (_vsId) rdna4_vs_put(_vsId);
    if (_view != VK_NULL_HANDLE && RDNA4R.ok) vkDestroyImageView(RDNA4R.dev, _view, NULL);
    if (_img != VK_NULL_HANDLE && RDNA4R.ok) vkDestroyImage(RDNA4R.dev, _img, NULL);
    if (_mem.mem != VK_NULL_HANDLE) rdna4_mem_free(&_mem);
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
- (VkImage)vkImage { return _img; }
- (VkImageView)vkView { return _view; }
- (BOOL)rdna4IsIOS { return _ios != NULL; }
- (BOOL)rdna4IOSLinear { return _iosLinear; }
- (BOOL)rdna4HostReadOnly { return _hostReadOnly; }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = rdna4_v4_texture_resource_id(self) }; }

RDNA4_RESOURCE_SPI
@end
