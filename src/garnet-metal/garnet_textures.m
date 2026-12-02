// garnet_textures.m - GarnetMetal modular compilation unit: Metal textures and IOSurface backing.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_plane.h"
#include "garnet_pitch.h"
#include "garnet_texture_transfer.h"
#include "garnet_buffer_ranges.h"
#include "garnet_resources_internal.h"
#include "garnet_sparse_internal.h"

_Static_assert((unsigned)VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT == RDNA4P_VK_CREATE_MUTABLE_FORMAT, "mutable format flag matches garnet_pitch.h");
_Static_assert((unsigned)VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT == RDNA4TD_VK_CREATE_2D_ARRAY_COMPATIBLE, "2D-array compatible flag matches garnet_texdesc.h");
_Static_assert((unsigned)MTLTextureUsagePixelFormatView == RDNA4TD_USE_PFV, "PixelFormatView usage matches garnet_texdesc.h");
_Static_assert((unsigned long)MTLPixelFormatRGBA8Unorm == RDNA4TD_PF_RGBA8_UNORM &&
               (unsigned long)MTLPixelFormatRGBA8Unorm_sRGB == RDNA4TD_PF_RGBA8_SRGB &&
               (unsigned long)MTLPixelFormatBGRA8Unorm == RDNA4TD_PF_BGRA8_UNORM &&
               (unsigned long)MTLPixelFormatBGRA8Unorm_sRGB == RDNA4TD_PF_BGRA8_SRGB &&
               (unsigned long)MTLPixelFormatBC1_RGBA == RDNA4TD_PF_BC1_RGBA &&
               (unsigned long)MTLPixelFormatBC1_RGBA_sRGB == RDNA4TD_PF_BC1_RGBA_SRGB &&
               (unsigned long)MTLPixelFormatBC2_RGBA == RDNA4TD_PF_BC2_RGBA &&
               (unsigned long)MTLPixelFormatBC2_RGBA_sRGB == RDNA4TD_PF_BC2_RGBA_SRGB &&
               (unsigned long)MTLPixelFormatBC3_RGBA == RDNA4TD_PF_BC3_RGBA &&
               (unsigned long)MTLPixelFormatBC3_RGBA_sRGB == RDNA4TD_PF_BC3_RGBA_SRGB &&
               (unsigned long)MTLPixelFormatBC7_RGBAUnorm == RDNA4TD_PF_BC7_UNORM &&
               (unsigned long)MTLPixelFormatBC7_RGBAUnorm_sRGB == RDNA4TD_PF_BC7_SRGB,
               "sRGB twin pixel formats match garnet_texdesc.h");

@implementation RDNA4Buffer (Textures)
// Linear textures over this buffer (public -newTextureWithDescriptor:offset:bytesPerRow:, SPI -newLinearTexture..., -newTiledTexture...): see RDNA4Texture initWithDevice:descriptor:buffer:
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr {
    NSError *e = nil; id t = [[RDNA4Texture alloc] initWithDevice:_dev descriptor:d buffer:self offset:off bytesPerRow:bpr error:&e];
    if (!t) RDNA4LOG_WARN("buffer newTextureWithDescriptor:offset:bytesPerRow: NIL: %s; pf %lu type %lu usage 0x%lx storage %lu %lux%lu", e.localizedDescription.UTF8String,
                          (unsigned long)d.pixelFormat, (unsigned long)d.textureType, (unsigned long)d.usage, (unsigned long)d.storageMode, (unsigned long)d.width, (unsigned long)d.height);
    if (t) [[self rdna4ResourceHeap] rdna4TrackResource:t];
    return t;
}
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi { (void)bpi; return [self newTextureWithDescriptor:d offset:off bytesPerRow:bpr]; }
- (id)newTiledTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr { return [self newTextureWithDescriptor:d offset:off bytesPerRow:bpr]; }
@end

static void rdna4_layout_barrier_masks(VkImageLayout layout, BOOL isSrc,
                                       VkPipelineStageFlags *stage, VkAccessFlags *access) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_UNDEFINED:
        *stage = isSrc ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        *access = isSrc ? 0 : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        return;
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        *access = isSrc ? VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                        : (VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        return;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        *access = isSrc ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT
                        : (VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        return;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        *access = isSrc ? 0 : VK_ACCESS_SHADER_READ_BIT;
        return;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = isSrc ? 0 : VK_ACCESS_TRANSFER_READ_BIT;
        return;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
        *stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        *access = VK_ACCESS_TRANSFER_WRITE_BIT;
        return;
    default:
        *stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        *access = isSrc ? VK_ACCESS_MEMORY_WRITE_BIT : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        return;
    }
}

GARNET_INTERNAL void rdna4_image_transition(VkCommandBuffer cmd, RDNA4Texture *t, VkImageLayout oldLayout, VkImageLayout newLayout) {
    if (oldLayout == newLayout) return;
    VkImage img = [t vkImage];
    if (!img) return;
    VkPipelineStageFlags srcStage = 0, dstStage = 0;
    VkAccessFlags srcAccess = 0, dstAccess = 0;
    rdna4_layout_barrier_masks(oldLayout, YES, &srcStage, &srcAccess);
    rdna4_layout_barrier_masks(newLayout, NO, &dstStage, &dstAccess);
    VkImageMemoryBarrier ib = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcAccess, .dstAccessMask = dstAccess,
        .oldLayout = oldLayout, .newLayout = newLayout, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { rdna4dp_barrier_aspect([t rdna4Aspects]), 0, [t rdna4Levels], 0, [t rdna4ImageLayers] } };   // bundle 10: a depth/stencil image's barrier names its own aspects
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, NULL, 0, NULL, 1, &ib);
    [t setLayout:newLayout];
}
GARNET_INTERNAL VkImageLayout rdna4_use_layout(RDNA4Texture *texture, VkImageLayout preferred) {
    return garnet_radv_v021_use_layout(
        RDNA4R.unifiedLayouts ? 1 : 0,
        ([texture rdna4IOSLinear] || [texture rdna4BufLinear]) ? 1 : 0,
        [texture rdna4IsTexel] ? 1 : 0,
        preferred);
}
// Layout transition recorded into cmd; the texture object tracks the layout at RECORD time (command buffers execute in order).
GARNET_INTERNAL void rdna4_tex_to(VkCommandBuffer cmd, RDNA4Texture *t, VkImageLayout nl) {
    if ([t rdna4IsTexel]) {
        const VkImageLayout oldLayout = [t layout];
        const BOOL writable = [t rdna4TexelWritable];
        if (oldLayout == nl && !writable) return;
        RDNA4Buffer *buffer = [t rdna4TexelBuffer];
        if (!buffer) return;
        VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = writable ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : VK_ACCESS_SHADER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = [buffer vkBuffer], .offset = [buffer rdna4VkOffset] + [t bufferOffset],
            .size = (VkDeviceSize)[t width] * (VkDeviceSize)[t bytesPerPixel]};
        const VkPipelineStageFlags dstStages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, dstStages,
            0, 0, NULL, 1, &barrier, 0, NULL);
        [t setLayout:nl];
        return;
    }
    if (![t rdna4IOSLinear]) rdna4_image_transition(cmd, t, [t layout], rdna4_use_layout(t, nl));
}
GARNET_INTERNAL void rdna4_tex_to_compute(VkCommandBuffer cmd, RDNA4Texture *t, VkImageLayout nl) {
    if ([t rdna4IsTexel]) {
        const VkImageLayout oldLayout = [t layout];
        const BOOL writable = [t rdna4TexelWritable];
        if (oldLayout == nl && !writable) return;
        RDNA4Buffer *buffer = [t rdna4TexelBuffer];
        if (!buffer) return;
        VkBufferMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
            .dstAccessMask = writable ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT) : VK_ACCESS_SHADER_READ_BIT,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = [buffer vkBuffer], .offset = [buffer rdna4VkOffset] + [t bufferOffset],
            .size = (VkDeviceSize)[t width] * (VkDeviceSize)[t bytesPerPixel]};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, NULL, 1, &barrier, 0, NULL);
        [t setLayout:nl];
        return;
    }
    if ([t rdna4IOSLinear]) return;
    nl = rdna4_use_layout(t, nl);
    const VkImageLayout oldLayout = [t layout];
    if (oldLayout == nl) return;
    VkImage img = [t vkImage];
    if (!img) return;
    const BOOL computeOnly = (rdna4_gfx_or_rt_ever_encoded_load() == 0u);
    const VkPipelineStageFlags srcStage = (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
        : (computeOnly ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                       : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    const VkAccessFlags srcAccess = (oldLayout == VK_IMAGE_LAYOUT_UNDEFINED)
        ? 0
        : (computeOnly ? (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)
                       : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT));
    const VkPipelineStageFlags dstStage = (nl == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
        : (computeOnly ? (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT)
                       : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    const VkAccessFlags dstAccess = (nl == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
        ? VK_ACCESS_SHADER_READ_BIT
        : (computeOnly ? (VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                          VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT)
                       : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT));
    VkImageMemoryBarrier ib = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = srcAccess, .dstAccessMask = dstAccess,
        .oldLayout = oldLayout, .newLayout = nl,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { rdna4dp_barrier_aspect([t rdna4Aspects]), 0, [t rdna4Levels], 0, [t rdna4ImageLayers] } };
    vkCmdPipelineBarrier(cmd, srcStage, dstStage, 0, 0, NULL, 0, NULL, 1, &ib);
    [t setLayout:nl];
}
GARNET_INTERNAL BOOL rdna4_region_ok(RDNA4Texture *t, MTLRegion r, NSUInteger level, NSUInteger slice, const char *what) {
    if (level >= [t mipmapLevelCount] || slice >= [t rdna4Layers]) { RDNA4LOG_WARN("%s: mip level %lu / slice %lu: the texture has %lu level(s) and %u slice(s); refused", what, (unsigned long)level, (unsigned long)slice, (unsigned long)[t mipmapLevelCount], [t rdna4Layers]); return NO; }
    NSUInteger lw = MAX((NSUInteger)1, t.width >> level), lh = MAX((NSUInteger)1, t.height >> level), ld = MAX((NSUInteger)1, t.depth >> level);   // depth is 1 for everything but 3D
    if (!r.size.width || !r.size.height || !r.size.depth || r.origin.x > lw || r.size.width > lw - r.origin.x ||
        r.origin.y > lh || r.size.height > lh - r.origin.y || r.origin.z > ld || r.size.depth > ld - r.origin.z) {
        RDNA4LOG_WARN("%s: region origin %lu,%lu,%lu size %lux%lux%lu outside the %lux%lux%lu level %lu; refused", what, (unsigned long)r.origin.x, (unsigned long)r.origin.y,
                      (unsigned long)r.origin.z, (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)r.size.depth, (unsigned long)lw, (unsigned long)lh, (unsigned long)ld, (unsigned long)level); return NO; }
    if ([t isCompressed] &&
        ((r.origin.x & 3) || (r.origin.y & 3) ||
         ((r.size.width & 3) && r.origin.x + r.size.width != lw) ||
         ((r.size.height & 3) && r.origin.y + r.size.height != lh))) {
        RDNA4LOG_WARN("%s: block-compressed region origin/size (%lu,%lu %lux%lu) is not 4x4 block aligned on %lux%lu level; refused", what, (unsigned long)r.origin.x, (unsigned long)r.origin.y, (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)lw, (unsigned long)lh);
        return NO;
    }
    return YES;
}


static const RDNA4Fmt *rdna4_storage_fmt(MTLPixelFormat pf, const RDNA4Fmt *fmt, int *useExtended) {
    if (useExtended) *useExtended = 0;
    if (!fmt) return NULL;
    const VkFormatFeatureFlags baseFeats = rdna4_fmt_feats(fmt);
    const unsigned long twinPf = rdna4td_srgb_storage_twin((unsigned long)pf);
    const RDNA4Fmt *twin = twinPf ? rdna4_fmt((MTLPixelFormat)twinPf) : NULL;
    const VkFormatFeatureFlags twinFeats = twin ? rdna4_fmt_feats(twin) : 0;
    int ext = 0;
    if (!rdna4td_storage_support((unsigned long)pf, (unsigned)baseFeats, (unsigned)twinFeats,
                                 (unsigned)VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, &ext))
        return NULL;
    if (useExtended) *useExtended = ext;
    return ext ? twin : fmt;
}

GARNET_INTERNAL VkResult rdna4_create_image_view(VkImageViewCreateInfo *vc, VkImageUsageFlags rootImgUsage,
                                                 unsigned rootImgFlags, const RDNA4Fmt *viewFmt, VkImageView *outView) {
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    rootImgUsage &= ~VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
#endif
    VkImageViewUsageCreateInfo vuc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO };
    const unsigned restricted = rdna4td_view_restricted_usage(
        (unsigned)rootImgUsage, (rootImgFlags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) ? 1 : 0,
        (unsigned)VK_IMAGE_USAGE_STORAGE_BIT,
        viewFmt ? (unsigned)rdna4_fmt_feats(viewFmt) : 0u,
        (unsigned)VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
    if (restricted) {
        vuc.usage = (VkImageUsageFlags)restricted;
        vuc.pNext = vc->pNext;
        vc->pNext = &vuc;
    }
    return vkCreateImageView(RDNA4R.dev, vc, NULL, outView);
}

// Constructors and SizeAndAlign queries share the same Vulkan image description.
GARNET_INTERNAL BOOL rdna4_heap_image_plan_make(MTLTextureDescriptor *d, BOOL aliasable, rdna4_heap_image_plan *p, NSError **err) {
    if (!d || !p) return NO;
    memset(p, 0, sizeof *p);
    if (!d.width || !d.height || d.width > UINT32_MAX || d.height > UINT32_MAX ||
        d.depth > UINT32_MAX || d.mipmapLevelCount > UINT32_MAX ||
        d.arrayLength > UINT32_MAX || d.sampleCount > UINT32_MAX) {
        if (err) *err = rdna4_err(31, @"texture geometry is zero or exceeds Vulkan's 32-bit fields");
        return NO;
    }
    p->fmt = rdna4_fmt(d.pixelFormat);
    if (!p->fmt && rdna4dp_is_dsformat((unsigned long)d.pixelFormat)) {
        rdna4dp_fmt_t df;
        if (!rdna4dp_fmt((unsigned long)d.pixelFormat, &df)) {
            if (err) *err = rdna4_err(30, [NSString stringWithFormat:@"pixel format %lu: %s", (unsigned long)d.pixelFormat, df.why]);
            return NO;
        }
        p->fmt = rdna4_fmt_ds(d.pixelFormat);
        p->isDS = p->fmt != NULL;
        p->aspects = df.aspects;
    }
    if (!p->fmt) {
        if (err) *err = rdna4_err(30, [NSString stringWithFormat:@"pixel format %lu not supported", (unsigned long)d.pixelFormat]);
        return NO;
    }
    if (!rdna4td_map((unsigned long)d.textureType, d.width, d.height, d.depth, d.arrayLength, d.sampleCount, d.mipmapLevelCount, (unsigned long)d.usage, &p->td)) {
        if (err) *err = rdna4_err(31, [NSString stringWithFormat:@"%s (type %lu %lux%lu depth %lu mips %lu array %lu samples %lu usage 0x%lx)", p->td.why,
            (unsigned long)d.textureType, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)d.depth, (unsigned long)d.mipmapLevelCount,
            (unsigned long)d.arrayLength, (unsigned long)d.sampleCount, (unsigned long)d.usage]);
        return NO;
    }
    p->is1D = p->td.is1D;
    p->is3D = p->td.is3D;
    p->arr1D = d.textureType == MTLTextureType1DArray;
    p->levels = p->td.levels;
    p->depth = p->td.depth;
    p->samples = p->td.samples > 1 ? p->td.samples : 0;
    NSUInteger md = MAX(MAX(d.width, d.height), p->is3D ? p->depth : (NSUInteger)1), maxLevels = 1;
    while (md > 1) { md >>= 1; maxLevels++; }
    if (p->levels > maxLevels) {
        if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"%lu mip levels for a %lux%lux%lu texture (at most %lu)",
            (unsigned long)p->levels, (unsigned long)d.width, (unsigned long)d.height, (unsigned long)p->depth, (unsigned long)maxLevels]);
        return NO;
    }
    {
        const char *swzWhy = NULL;
        if (!rdna4swz_check(rdna4_swz_from_mtl(d.swizzle), (unsigned long)d.usage, 0, 0, &swzWhy)) {
            if (err) *err = rdna4_err(44, [NSString stringWithFormat:@"%s", swzWhy]);
            return NO;
        }
    }
    if (rdna4_fmt_is_bc(p->fmt)) {
        if (p->is1D || p->samples > 1 || (d.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite))) {
            if (err) *err = rdna4_err(44, @"block-compressed textures do not support 1D, multisample, render-target, or ShaderWrite usage");
            return NO;
        }
    }
    if (!rdna4_radv_open(err)) return NO;
    if (!p->isDS) {
        p->fmt = rdna4_fmt(d.pixelFormat);
        if (!p->fmt) {
            if (err) *err = rdna4_err(30, [NSString stringWithFormat:@"pixel format %lu not supported", (unsigned long)d.pixelFormat]);
            return NO;
        }
    }
    if ((p->fmt->flags & RDNA4F_A8) && (d.usage & MTLTextureUsageRenderTarget)) {
        if (err) *err = rdna4_err(44, @"A8Unorm render targets are not supported (VK_FORMAT_A8_UNORM_KHR unavailable)");
        return NO;
    }
    if (rdna4_fmt_is_bc(p->fmt) && !RDNA4R.bcCompression) {
        if (err) *err = rdna4_err(30, @"RADV does not support BC texture compression");
        return NO;
    }
    if (d.textureType == MTLTextureTypeCubeArray && !RDNA4R.cubeArray) {
        if (err) *err = rdna4_err(31, @"RADV does not support cube-array image views");
        return NO;
    }
    if (p->samples > 1 && d.storageMode != MTLStorageModePrivate) {
        if (err) *err = rdna4_err(31, [NSString stringWithFormat:@"multisample textures are Private storage only (storage mode %lu)", (unsigned long)d.storageMode]);
        return NO;
    }
    if (p->is1D && (d.height != 1 || d.width > RDNA4R.lim.maxImageDimension1D || p->td.layersIvar > RDNA4R.lim.maxImageArrayLayers)) {
        if (err) *err = rdna4_err(37, [NSString stringWithFormat:@"1D texture %lux%lu array %lu outside RADV limits (width <= %u, layers <= %u, height 1)",
            (unsigned long)d.width, (unsigned long)d.height, (unsigned long)p->td.layersIvar, RDNA4R.lim.maxImageDimension1D, RDNA4R.lim.maxImageArrayLayers]);
        return NO;
    }
    if (p->is3D && (d.width > RDNA4R.lim.maxImageDimension3D || d.height > RDNA4R.lim.maxImageDimension3D || p->depth > RDNA4R.lim.maxImageDimension3D)) {
        if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"3D texture %lux%lux%lu outside the RADV limit %u",
            (unsigned long)d.width, (unsigned long)d.height, (unsigned long)p->depth, RDNA4R.lim.maxImageDimension3D]);
        return NO;
    }
    VkFormatFeatureFlags ff = rdna4_fmt_feats(p->fmt);
    const VkFormatFeatureFlags need = p->isDS ? 0 : (VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT);
    if (p->isDS) {
        const char *why = NULL;
        if (!rdna4dp_check((unsigned long)d.textureType, (unsigned long)d.usage, (unsigned long)d.storageMode, (unsigned)ff, &why)) {
            if (err) *err = rdna4_err(48, [NSString stringWithFormat:@"%s (pixel format %lu vk %d features 0x%x type %lu storage %lu usage 0x%lx)",
                why, (unsigned long)d.pixelFormat, p->fmt->vk, ff, (unsigned long)d.textureType, (unsigned long)d.storageMode, (unsigned long)d.usage]);
            return NO;
        }
    }
    if ((ff & need) != need) {
        if (err) *err = rdna4_err(38, [NSString stringWithFormat:@"pixel format %lu (vk %d): RADV features 0x%x lack sampled/transfer",
            (unsigned long)d.pixelFormat, p->fmt->vk, ff]);
        return NO;
    }
    p->canRT = p->isDS ? ((ff & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0)
                       : (!p->is1D && (!p->is3D || (d.usage & MTLTextureUsageRenderTarget)) && !rdna4_fmt_is_bc(p->fmt) && !(p->fmt->flags & RDNA4F_A8) && (ff & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT));
    if ((d.usage & MTLTextureUsageRenderTarget) && !p->canRT) {
        if (err) *err = rdna4_err(39, [NSString stringWithFormat:@"pixel format %lu (vk %d) type %lu cannot be a render target on RADV (features 0x%x)",
            (unsigned long)d.pixelFormat, p->fmt->vk, (unsigned long)d.textureType, ff]);
        return NO;
    }
    if (!rdna4swz_is_identity(rdna4_swz_from_mtl(d.swizzle))) p->canRT = NO;
    // Vulkan forbids VK_IMAGE_USAGE_STORAGE_BIT on multisample images without shaderStorageImageMultisample;
    // MSAA textures with RenderTarget/ShaderRead (e.g., ANGLE WebGL) omit STORAGE_BIT while staying renderable/sampled.
    // Metal treats MTLTextureUsageUnknown (0) as allowing any format-compatible usage including shader write.
    const BOOL explicitSt = (d.usage & MTLTextureUsageShaderWrite) != 0;
    int srgbExtSt = 0;
    const RDNA4Fmt *stFmt = (!p->isDS && !rdna4_fmt_is_bc(p->fmt) && p->td.samples <= 1)
        ? rdna4_storage_fmt(d.pixelFormat, p->fmt, &srgbExtSt) : NULL;
    const BOOL autoSt = (d.usage == MTLTextureUsageUnknown) && !p->isDS && !rdna4_fmt_is_bc(p->fmt) &&
        p->td.samples <= 1 && ((ff & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0);
    p->wantSt = (explicitSt && p->td.samples <= 1) || autoSt;
    if (explicitSt && p->wantSt && !stFmt) {
        if (err) *err = rdna4_err(40, [NSString stringWithFormat:@"pixel format %lu (vk %d) has no storage-image support on RADV (features 0x%x)",
            (unsigned long)d.pixelFormat, p->fmt->vk, ff]);
        return NO;
    }
    VkImageUsageFlags iu = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
        (p->canRT ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) : 0) |
        (p->wantSt ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    if (p->isDS) iu = ((ff & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT) ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0) |
        ((ff & VK_FORMAT_FEATURE_TRANSFER_DST_BIT) ? VK_IMAGE_USAGE_TRANSFER_DST_BIT : 0) |
        ((ff & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) ? VK_IMAGE_USAGE_SAMPLED_BIT : 0) |
        (p->canRT ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : 0);
    VkImageCreateFlags icf = ((d.usage & MTLTextureUsagePixelFormatView) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0) | p->td.flags |
        (aliasable ? VK_IMAGE_CREATE_ALIAS_BIT : 0) |
        ((RDNA4R.sampleLocationsExt && p->isDS && p->td.samples > 1) ? VK_IMAGE_CREATE_SAMPLE_LOCATIONS_COMPATIBLE_DEPTH_BIT_EXT : 0);
    if (explicitSt && p->wantSt && srgbExtSt)
        icf |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    const BOOL autoMutable = !(icf & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && !p->isDS &&
        p->td.imageType == RDNA4TD_VK_IMAGE_2D && rdna4td_has_srgb_twin((unsigned long)d.pixelFormat);
    if (autoMutable) icf |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkImageType vit = (VkImageType)p->td.imageType;
    VkImageFormatProperties ifp = {0};
    VkResult qr = vkGetPhysicalDeviceImageFormatProperties ? vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, p->fmt->vk, vit, VK_IMAGE_TILING_OPTIMAL, iu, icf, &ifp) : VK_SUCCESS;
    if (qr != VK_SUCCESS && autoSt && (iu & VK_IMAGE_USAGE_STORAGE_BIT)) {
        iu &= ~VK_IMAGE_USAGE_STORAGE_BIT;
        p->wantSt = NO;
        qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, p->fmt->vk, vit, VK_IMAGE_TILING_OPTIMAL, iu, icf, &ifp);
    }
    if (qr != VK_SUCCESS && p->canRT && !(d.usage & MTLTextureUsageRenderTarget)) {
        iu &= ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, p->fmt->vk, vit, VK_IMAGE_TILING_OPTIMAL, iu, icf, &ifp);
    }
    if (qr != VK_SUCCESS && autoMutable) {
        icf &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, p->fmt->vk, vit, VK_IMAGE_TILING_OPTIMAL, iu, icf, &ifp);
    }
    if (qr != VK_SUCCESS) {
        if (err) *err = rdna4_err(41, [NSString stringWithFormat:@"RADV refuses image type %s format %d usage 0x%x (vkGetPhysicalDeviceImageFormatProperties = %d)",
            p->is1D ? "1D" : p->is3D ? "3D" : "2D", p->fmt->vk, iu, qr]);
        return NO;
    }
    if (p->td.samples > 1) {
        unsigned fc = vkGetPhysicalDeviceImageFormatProperties ? (unsigned)ifp.sampleCounts : 0u;
        if (!rdna4ms_texture_ok(p->td.samples, fc, p->isDS ? rdna4_ms_mask() : (unsigned)(RDNA4R.lim.framebufferColorSampleCounts))) {
            if (err) *err = rdna4_err(49, [NSString stringWithFormat:@"%u samples are not supported for pixel format %lu (vk %d): the format offers 0x%x, the device's framebuffer limits 0x%x",
                p->td.samples, (unsigned long)d.pixelFormat, p->fmt->vk, fc, p->isDS ? rdna4_ms_mask() : (unsigned)RDNA4R.lim.framebufferColorSampleCounts]);
            return NO;
        }
    }
    if (vkGetPhysicalDeviceImageFormatProperties && p->td.layers > ifp.maxArrayLayers) {
        if (err) *err = rdna4_err(47, [NSString stringWithFormat:@"%u array layers (%s) > RADV's %u for this format",
            p->td.layers, p->td.kind == RDNA4TD_K_CUBE ? "cube: 6 faces" : "array", ifp.maxArrayLayers]);
        return NO;
    }
    if (vkGetPhysicalDeviceImageFormatProperties && p->levels > ifp.maxMipLevels) {
        if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"%lu mip levels > RADV's %u for this format", (unsigned long)p->levels, ifp.maxMipLevels]);
        return NO;
    }
    if (vkGetPhysicalDeviceImageFormatProperties &&
        (d.width > ifp.maxExtent.width || d.height > ifp.maxExtent.height ||
         (p->is3D && p->depth > ifp.maxExtent.depth))) {
        if (err) *err = rdna4_err(37, @"texture geometry exceeds the format's Vulkan image extent");
        return NO;
    }
    p->create = (VkImageCreateInfo){ .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = vit, .format = p->fmt->vk,
        .extent = { (uint32_t)d.width, (uint32_t)d.height, p->is3D ? (uint32_t)p->depth : 1 },
        .mipLevels = (uint32_t)p->levels, .arrayLayers = p->td.layers, .samples = (VkSampleCountFlagBits)p->td.samples,
        .flags = icf, .tiling = VK_IMAGE_TILING_OPTIMAL, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .usage = iu };
    if (garnet_async_compute_use_concurrent_image(RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi, p->isDS ? 1 : 0)) {
        p->create.sharingMode = VK_SHARING_MODE_CONCURRENT;
        p->create.queueFamilyIndexCount = 2;
        p->create.pQueueFamilyIndices = RDNA4R.sharedQfis;
    }
    return YES;
}

@implementation RDNA4Texture
// Texture buffers share their VkBuffer storage directly; they never enter the image-copy path.
- (instancetype)initTextureBufferWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d
    buffer:(RDNA4Buffer *)buffer offset:(NSUInteger)off error:(NSError **)err {
    self = [super init]; if (!self) return nil;
    #define TBFAIL(...) do { if (err) *err = rdna4_err(131, [NSString stringWithFormat:__VA_ARGS__]); return nil; } while (0)
    const RDNA4Fmt *format = rdna4_fmt(d.pixelFormat);
    NSUInteger bytes;
    if (!d || d.textureType != MTLTextureTypeTextureBuffer || !d.width || d.height != 1 ||
        d.depth != 1 || d.arrayLength != 1 || d.sampleCount != 1 || d.mipmapLevelCount != 1 ||
        (d.usage & ~(MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite)) ||
        !format || d.pixelFormat == MTLPixelFormatA8Unorm || (format->flags & (RDNA4F_A8 | RDNA4F_BC)) ||
        __builtin_mul_overflow(d.width, (NSUInteger)format->bpp, &bytes))
        TBFAIL(@"invalid texture-buffer geometry, format, or usage");
    {
        const char *swzWhy = NULL;
        if (!rdna4swz_check(rdna4_swz_from_mtl(d.swizzle), (unsigned long)d.usage, RDNA4SWZ_FMT_TEXEL, 0, &swzWhy))
            TBFAIL(@"%s", swzWhy);
    }
    if (buffer && (![buffer isKindOfClass:[RDNA4Buffer class]] || [buffer device] != dev ||
        [buffer isAliasable] || !rdna4_buffer_range(buffer.length, off, bytes)))
        TBFAIL(@"texture-buffer backing is foreign, aliasable, or too small");
    if (buffer && [buffer rdna4HostReadOnly] && (d.usage & MTLTextureUsageShaderWrite))
        TBFAIL(@"texture-buffer write usage requires writable backing");
    if (!rdna4_radv_open(err)) return nil;
    if (!RDNA4R.robustTexelBuffers) TBFAIL(@"texture buffers require robustBufferAccess2 for defined out-of-bounds access");
    VkFormatProperties features = {0};
    vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, format->vk, &features);
    VkFormatFeatureFlags required = VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT |
        ((d.usage & MTLTextureUsageShaderWrite) ? VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT : 0);
    uint64_t absolute;
    if ((features.bufferFeatures & required) != required || !vkCreateBufferView || !vkDestroyBufferView ||
        !RDNA4R.lim.maxTexelBufferElements || d.width > RDNA4R.lim.maxTexelBufferElements ||
        __builtin_add_overflow((uint64_t)[buffer rdna4VkOffset], (uint64_t)off, &absolute) ||
        absolute > UINT64_MAX - bytes ||
        off % 256 || absolute % format->bpp ||
        (RDNA4R.lim.minTexelBufferOffsetAlignment && absolute % RDNA4R.lim.minTexelBufferOffsetAlignment))
        TBFAIL(@"texture-buffer format, size, or offset exceeds Vulkan requirements");
    if (!buffer) {
        NSUInteger options = ((NSUInteger)d.storageMode << 4) | d.cpuCacheMode |
            ((NSUInteger)d.hazardTrackingMode << 8);
        buffer = [[RDNA4Buffer alloc] initWithDevice:dev length:bytes options:options error:err];
        if (!buffer) return nil;
        absolute = [buffer rdna4VkOffset]; _texelOwnedBuffer = YES;
        if (absolute > UINT64_MAX - bytes || absolute % format->bpp ||
            (RDNA4R.lim.minTexelBufferOffsetAlignment && absolute % RDNA4R.lim.minTexelBufferOffsetAlignment))
            TBFAIL(@"allocated texture-buffer backing has an invalid Vulkan offset");
    }
    VkBufferViewCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
        .buffer = [buffer vkBuffer], .format = format->vk, .offset = absolute, .range = bytes};
    VkResult result = vkCreateBufferView(RDNA4R.dev, &info, NULL, &_texelView);
    if (result != VK_SUCCESS) { _texelView = VK_NULL_HANDLE; TBFAIL(@"vkCreateBufferView = %d", result); }
    _texel = YES; _dev = dev; _hostBuf = buffer; _hoff = off;
    _texelStorage = (features.bufferFeatures & VK_FORMAT_FEATURE_STORAGE_TEXEL_BUFFER_BIT) != 0 &&
        (!d.usage || (d.usage & MTLTextureUsageShaderWrite));
    _hasStorageUsage = _texelStorage;
    _w = d.width; _h = _depth = _levels = 1; _pf = d.pixelFormat; _fmt = format;
    _usage = d.usage; _opts = [buffer resourceOptions]; _size = [buffer allocatedSize];
    _swz = (MTLTextureSwizzleChannels){MTLTextureSwizzleRed, MTLTextureSwizzleGreen,
        MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha};
    #undef TBFAIL
    return self;
}
- (BOOL)rdna4IsTexel { return _texel; }
- (VkBufferView)rdna4TexelView { return _texelView; }
- (RDNA4Buffer *)rdna4TexelBuffer { return _texel ? _hostBuf : nil; }
- (BOOL)rdna4TexelWritable { return _texelStorage && ![self rdna4HostReadOnly]; }

- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d error:(NSError **)err {
    if (d.textureType == MTLTextureTypeTextureBuffer)
        return [self initTextureBufferWithDevice:dev descriptor:d buffer:nil offset:0 error:err];
    return [self initWithDevice:dev descriptor:d heap:nil error:err];
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap error:(NSError **)err {
    return [self initWithDevice:dev descriptor:d heap:heap offset:0 hasOffset:NO error:err];
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap offset:(NSUInteger)offset error:(NSError **)err {
    return [self initWithDevice:dev descriptor:d heap:heap offset:offset hasOffset:YES error:err];
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d heap:(RDNA4Heap *)heap offset:(NSUInteger)offset hasOffset:(BOOL)hasOffset error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    _dev = dev; _w = d.width; _h = d.height; _pf = d.pixelFormat; _usage = d.usage; _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    _hpHeap = heap;
    _swz = d.swizzle;
    _opts = ((NSUInteger)d.storageMode << 4) | ((NSUInteger)d.cpuCacheMode) | ((NSUInteger)d.hazardTrackingMode << 8);
    rdna4_heap_image_plan plan;
    if (!rdna4_heap_image_plan_make(d, heap != nil, &plan, err)) return nil;
    _fmt = plan.fmt;
    BOOL isDS = plan.isDS, is1D = plan.is1D, is3D = plan.is3D;
    rdna4td_t ti = plan.td;
    NSUInteger levels = plan.levels, depth = plan.depth;
    _is1D = is1D; _arr1D = plan.arr1D; _layers = ti.layersIvar; _tdk = ti.kind; _is3D = is3D; _levels = levels; _depth = depth; _samples = plan.samples; _aspects = plan.aspects;
    VkImageCreateInfo ic = plan.create;
    _imageFlags = ic.flags;
    _vkUsage = ic.usage;
    _hasStorageUsage = (ic.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    _imgCreate = ic; _imgCreateValid = YES; _imgViewType = (VkImageViewType)ti.viewType;
    VkResult r = VK_SUCCESS;
    VkMemoryRequirements mr = {0};
    int mt = -1;
    BOOL hicAllocated = NO;
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    if (!heap && RDNA4R.hostImageCopy && RDNA4R.getFormatProps2) {
        const MTLStorageMode sm = d.storageMode;
        const BOOL smOk = (sm == MTLStorageModeShared || sm == MTLStorageModeManaged);
        VkFormatProperties3 fp3 = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3 };
        VkFormatProperties2 fp2 = { .sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, .pNext = &fp3 };
        RDNA4R.getFormatProps2(RDNA4R.pd, _fmt->vk, &fp2);
        const int fmtHic = (fp3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0 ? 1 : 0;
        const garnet_hic_tex_caps_t hicCaps = {
            .hic_enabled = RDNA4R.hostImageCopy ? 1 : 0,
            .full_bar = RDNA4R.barPolicy.full_bar,
            .storage_mode_shared_or_managed = smOk ? 1 : 0,
            .sample_count = (int)(plan.samples ? plan.samples : 1),
            .is_depth_stencil = isDS ? 1 : 0,
            .is_iosurface = 0,
            .is_buf_linear = 0,
            .is_sparse = 0,
            .is_heap_backed = 0,
            .is_texel_buf = 0,
            .fmt_supports_host_transfer = fmtHic,
        };
        if (garnet_radv_v021_hic_tex_eligible(&hicCaps)) {
            VkImageCreateInfo hicIc = ic;
            hicIc.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
            VkImageFormatProperties ifp = {0};
            const BOOL fmtOk = !vkGetPhysicalDeviceImageFormatProperties ||
                vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, hicIc.format, hicIc.imageType, hicIc.tiling,
                    hicIc.usage, hicIc.flags, &ifp) == VK_SUCCESS;
            VkImage hicImg = VK_NULL_HANDLE;
            if (fmtOk && vkCreateImage(RDNA4R.dev, &hicIc, NULL, &hicImg) == VK_SUCCESS) {
                VkMemoryRequirements hicMr = {0};
                BOOL hicPrefDed = NO, hicReqDed = NO;
                if (rdna4_requirements2(VK_NULL_HANDLE, hicImg, &hicMr, &hicPrefDed, &hicReqDed, NO)) {
                    const int hicMt = rdna4_find_mem(hicMr.memoryTypeBits,
                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
                    if (hicMt >= 0) {
                        RDNA4Mem hicPm = {0};
                        VkDeviceMemory hicMem = VK_NULL_HANDLE;
                        BOOL hicPooled = NO;
                        VkResult hr = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                        if (RDNA4P.on) {
                            hr = rdna4_mem_alloc((uint32_t)hicMt, hicMr, NO, NO, VK_NULL_HANDLE, hicImg, &hicPm);
                            if (hr == VK_SUCCESS) {
                                hicPooled = YES;
                                hr = vkBindImageMemory(RDNA4R.dev, hicImg, hicPm.mem, hicPm.off);
                            }
                        } else {
                            VkMemoryAllocateInfo hma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                .allocationSize = hicMr.size, .memoryTypeIndex = (uint32_t)hicMt };
                            hr = vkAllocateMemory(RDNA4R.dev, &hma, NULL, &hicMem);
                            if (hr == VK_SUCCESS) hr = vkBindImageMemory(RDNA4R.dev, hicImg, hicMem, 0);
                        }
                        if (hr == VK_SUCCESS) {
                            _img = hicImg;
                            ic = hicIc;
                            _vkUsage = ic.usage;
                            _imgCreate = ic;
                            mr = hicMr;
                            mt = hicMt;
                            _pooled = hicPooled;
                            if (hicPooled) _pm = hicPm;
                            else _mem = hicMem;
                            _size = (NSUInteger)hicMr.size;
                            _acct = hicMr.size;
                            atomic_fetch_add(&rdna4_alloc_total, _acct);
                            _hostTransferEnabled = YES;
                            hicAllocated = YES;
                        } else {
                            if (hicPooled) rdna4_mem_free(&hicPm);
                            if (hicMem) vkFreeMemory(RDNA4R.dev, hicMem, NULL);
                        }
                    }
                }
                if (!hicAllocated) vkDestroyImage(RDNA4R.dev, hicImg, NULL);
            }
        }
    }
#endif
    if (!hicAllocated) {
        r = vkCreateImage(RDNA4R.dev, &ic, NULL, &_img);
        if (r != VK_SUCCESS) { if (err) *err = rdna4_err(32, [NSString stringWithFormat:@"vkCreateImage = %d", r]); return nil; }
        BOOL prefersDedicated = NO, requiresDedicated = NO;
        if (!rdna4_requirements2(VK_NULL_HANDLE, _img, &mr, &prefersDedicated, &requiresDedicated, heap != nil)) {
            if (err) *err = rdna4_err(22, @"heap textures require vkGetImageMemoryRequirements2 and dedicated requirements");
            [self rdna4AbortHeapConstruction];
            return nil;
        }
        // Heap textures sub-allocate inside shared slabs unless dedicated memory is strictly required;
        // RADV sets prefersDedicatedAllocation on tiled images, which would otherwise break aliasing.
        BOOL dedicated = heap ? requiresDedicated : (prefersDedicated || requiresDedicated);
        if (heap) {
            VkDeviceMemory hmem = VK_NULL_HANDLE; uint64_t bindOff = 0, rangeSize = 0; uint8_t *map = NULL;
            if (hasOffset) {
                _hpOff = offset;
                _hpSize = (NSUInteger)mr.size;
                if (![heap rdna4AcquirePlacementBackingForBuffer:VK_NULL_HANDLE image:_img requirements:mr offset:offset
                                                      hostImport:NO requiresDedicated:requiresDedicated
                                                             mem:&hmem offset:&bindOff map:&map block:&_hpBlk
                                                           lease:&_hpLease rangeSize:&rangeSize error:err]) {
                    [self rdna4AbortHeapConstruction];
                    return nil;
                }
                dedicated = NO;
            } else {
                if (![heap rdna4ReserveRequirements:mr offset:&_hpOff id:&_hpId]) {
                    if (err) *err = rdna4_err(22, [NSString stringWithFormat:@"heap has no logical range for a %llu-byte image requirement", (unsigned long long)mr.size]);
                    [self rdna4AbortHeapConstruction];
                    return nil;
                }
                _hpSize = (NSUInteger)mr.size;
                BOOL acquired = [heap rdna4AcquireBackingForBuffer:VK_NULL_HANDLE image:_img requirements:mr dedicated:dedicated hostImport:NO
                                                               mem:&hmem offset:&bindOff map:&map block:&_hpBlk lease:&_hpLease rangeSize:&rangeSize error:err];
                if (!acquired && dedicated && !requiresDedicated) {
                    if (err) *err = nil;
                    dedicated = NO;
                    acquired = [heap rdna4AcquireBackingForBuffer:VK_NULL_HANDLE image:_img requirements:mr dedicated:NO hostImport:NO
                                                              mem:&hmem offset:&bindOff map:&map block:&_hpBlk lease:&_hpLease rangeSize:&rangeSize error:err];
                }
                if (!acquired) {
                    [self rdna4AbortHeapConstruction];
                    return nil;
                }
            }
            (void)map;
            _hpBindOff = bindOff; _hpPhysSize = rangeSize; _hpDedicated = dedicated;
            _size = (NSUInteger)mr.size; _acct = 0;
            r = vkBindImageMemory(RDNA4R.dev, _img, hmem, bindOff);
            if (r != VK_SUCCESS) {
                if (err) *err = rdna4_err(35, [NSString stringWithFormat:@"vkBindImageMemory = %d (heap block, offset %llu)", r, (unsigned long long)bindOff]);
                [self rdna4AbortHeapConstruction];
                return nil;
            }
        } else {
            mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt < 0) { if (err) *err = rdna4_err(33, @"no device-local memory type"); return nil; }
            VkMemoryAllocateInfo ma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
            if (RDNA4P.on) {   // P1
                r = rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, _img, &_pm);
                if (r != VK_SUCCESS) { if (err) *err = rdna4_err(34, [NSString stringWithFormat:@"vkAllocateMemory = %d (pool)", r]); return nil; }
                _pooled = YES; _size = (NSUInteger)mr.size; _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
                r = vkBindImageMemory(RDNA4R.dev, _img, _pm.mem, _pm.off);
                if (r != VK_SUCCESS) { if (err) *err = rdna4_err(35, [NSString stringWithFormat:@"vkBindImageMemory = %d (pool, offset %llu)", r, (unsigned long long)_pm.off]); return nil; }
            } else {
                r = vkAllocateMemory(RDNA4R.dev, &ma, NULL, &_mem);
                if (r != VK_SUCCESS) { if (err) *err = rdna4_err(34, [NSString stringWithFormat:@"vkAllocateMemory = %d", r]); return nil; }
                _size = (NSUInteger)mr.size; _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
                r = vkBindImageMemory(RDNA4R.dev, _img, _mem, 0);
                if (r != VK_SUCCESS) { if (err) *err = rdna4_err(35, [NSString stringWithFormat:@"vkBindImageMemory = %d", r]); return nil; }
            }
        }
    }
    VkComponentMapping cm = rdna4_view_map(_fmt, _swz); _viewSwz = !rdna4_is_identity_map(&cm);
    VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = _img,
        .viewType = (VkImageViewType)ti.viewType,
        .format = _fmt->vk, .components = cm, .subresourceRange = { isDS ? rdna4dp_view_aspect(_aspects) : VK_IMAGE_ASPECT_COLOR_BIT, 0, (uint32_t)_levels, 0, ti.layers } };   // bundle 10: a depth/stencil sampling view has ONE aspect
    r = rdna4_create_image_view(&vc, _vkUsage, _imageFlags, _fmt, &_view);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(36, [NSString stringWithFormat:@"vkCreateImageView = %d", r]);
        if (heap) [self rdna4AbortHeapConstruction];
        return nil;
    }
    if (heap) {
        _hpBacking = [[RDNA4HeapBacking alloc] initWithBuffer:VK_NULL_HANDLE image:_img view:_view];
        if (!_hpBacking || ![heap rdna4BindSucceeded:_hpBlk lease:_hpLease owner:_hpBacking]) {
            if (err) *err = rdna4_err(22, @"cannot retain the heap texture's lifecycle backing");
            [self rdna4AbortHeapConstruction];
            return nil;
        }
    }
    RDNA4LOGR("RDNA4Texture %p: %lux%lu%s pf %lu vkformat %d levels %lu (alloc %llu, memtype %d)%s", (__bridge void *)self, (unsigned long)_w, (unsigned long)_h, is3D ? [NSString stringWithFormat:@"x%lu (3D)", (unsigned long)_depth].UTF8String : "",
           (unsigned long)_pf, _fmt->vk, (unsigned long)_levels, (unsigned long long)mr.size, mt, _viewSwz ? " [sampled through a swizzled view]" : "");
    return self;
}
// A single-level, identity-swizzle view for attachments, input attachments and storage images. Level 0 of a one-level, unswizzled texture is the sampling view itself.
// Bundle 9: a cube or 2D-array texture is attached one layer at a time (a plain 2D view of layer ly); every other texture has only layer 0.
- (VkImageView)rdna4AttViewLevel:(uint32_t)lv { return [self rdna4AttViewLevel:lv layer:0]; }
- (VkImageView)rdna4AttViewLevel:(uint32_t)lv layer:(uint32_t)ly {
    BOOL sameAsp = !_aspects || _aspects == rdna4dp_view_aspect(_aspects);   // bundle 10: the sampling view is the attachment view unless a combined depth/stencil format needs both aspects
    if (lv == 0 && ly == 0 && _levels <= 1 && !_viewSwz && !rdna4td_is_layered2d(_tdk) && sameAsp) return _view;
    RDNA4Texture *imageRoot = self; while (imageRoot->_root) imageRoot = imageRoot->_root;
    rdna4td_att_t av; if (!rdna4td_att_view(imageRoot->_tdk, (unsigned)imageRoot->_layers, [self rdna4Slice:ly], &av)) { RDNA4LOG("rdna4AttViewLevel %u layer %u: the texture has %u layer(s); falling back to the sampling view", lv, ly, [self rdna4Layers]); return _view; }
    @synchronized (self) {
        if (!_lvViews) _lvViews = [NSMutableDictionary dictionary];
        NSNumber *key = @(((unsigned long long)ly << 32) | lv);
        NSNumber *have = _lvViews[key]; if (have) return (VkImageView)(uintptr_t)have.unsignedLongLongValue;
        VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = [self vkImage],
            .viewType = (VkImageViewType)av.viewType, .format = _fmt->vk,
            .subresourceRange = { rdna4dp_barrier_aspect(_aspects), [self rdna4MipLevel:lv], 1, av.baseLayer, av.layerCount } };   // bundle 10: colour, or every depth/stencil aspect of the format
        VkImageView v = VK_NULL_HANDLE; VkResult r = rdna4_create_image_view(&vc, imageRoot->_vkUsage, imageRoot->_imageFlags, _fmt, &v);
        if (r != VK_SUCCESS) { RDNA4LOG("rdna4AttViewLevel %u layer %u: vkCreateImageView = %d; falling back to the sampling view", lv, ly, r); return _view; }
        _lvViews[key] = @((unsigned long long)(uintptr_t)v);
        [(_root ? _viewHpBacking : _hpBacking) addView:v];
        return v;
    }
}
- (VkImageView)rdna4AttViewLevel:(uint32_t)lv layer:(uint32_t)ly layerCount:(uint32_t)lc {
    if (lc <= 1) return [self rdna4AttViewLevel:lv layer:ly];
    RDNA4Texture *imageRoot = [self rdna4ImageRoot];
    @synchronized (self) {
        if (!_lvViews) _lvViews = [NSMutableDictionary dictionary];
        unsigned long long rawKey = (1ULL << 62) | ((unsigned long long)lc << 40) | ((unsigned long long)ly << 16) | (unsigned long long)lv;
        NSNumber *key = @(rawKey);
        NSNumber *have = _lvViews[key]; if (have) return (VkImageView)(uintptr_t)have.unsignedLongLongValue;
        VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = [self vkImage],
            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = _fmt->vk,
            .subresourceRange = { rdna4dp_barrier_aspect(_aspects), [self rdna4MipLevel:lv], 1, [self rdna4Slice:ly], lc } };
        VkImageView v = VK_NULL_HANDLE; VkResult r = rdna4_create_image_view(&vc, imageRoot->_vkUsage, imageRoot->_imageFlags, _fmt, &v);
        if (r != VK_SUCCESS) { RDNA4LOG("rdna4AttViewLevel %u layer %u+%u: vkCreateImageView = %d; falling back to single layer", lv, ly, lc, r); return [self rdna4AttViewLevel:lv layer:ly]; }
        _lvViews[key] = @((unsigned long long)(uintptr_t)v);
        [(_root ? _viewHpBacking : _hpBacking) addView:v];
        return v;
    }
}
- (VkImageView)rdna4AttView3DLevel:(uint32_t)lv depthPlane:(uint32_t)dp layerCount:(uint32_t)lc {
    if (!_is3D || !(_imageFlags & VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT)) return VK_NULL_HANDLE;
    rdna4td_att_t av;
    if (!rdna4td_3d_att_view((unsigned)_depth, lv, dp, lc ? lc : 1u, &av)) return VK_NULL_HANDLE;
    RDNA4Texture *imageRoot = [self rdna4ImageRoot];
    @synchronized (self) {
        if (!_lvViews) _lvViews = [NSMutableDictionary dictionary];
        unsigned long long rawKey = (2ULL << 62) | ((unsigned long long)av.layerCount << 40) | ((unsigned long long)av.baseLayer << 16) | (unsigned long long)lv;
        NSNumber *key = @(rawKey);
        NSNumber *have = _lvViews[key]; if (have) return (VkImageView)(uintptr_t)have.unsignedLongLongValue;
        VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = [self vkImage],
            .viewType = (VkImageViewType)av.viewType, .format = _fmt->vk,
            .subresourceRange = { rdna4dp_barrier_aspect(_aspects), [self rdna4MipLevel:lv], 1, av.baseLayer, av.layerCount } };
        VkImageView v = VK_NULL_HANDLE; VkResult r = rdna4_create_image_view(&vc, imageRoot->_vkUsage, imageRoot->_imageFlags, _fmt, &v);
        if (r != VK_SUCCESS) { RDNA4LOG_WARN("rdna4AttView3DLevel %u depthPlane %u+%u: vkCreateImageView = %d", lv, av.baseLayer, av.layerCount, r); return VK_NULL_HANDLE; }
        _lvViews[key] = @((unsigned long long)(uintptr_t)v);
        [(_root ? _viewHpBacking : _hpBacking) addView:v];
        return v;
    }
}
- (VkImageView)rdna4StorageViewForMip:(uint32_t)lv {
    if (_aspects || _texel) return VK_NULL_HANDLE;
    if (lv >= [self mipmapLevelCount]) return VK_NULL_HANDLE;
    RDNA4Texture *root = [self rdna4ImageRoot];
    if (!root->_hasStorageUsage) return VK_NULL_HANDLE;
    const RDNA4Fmt *stFmt = rdna4_storage_fmt(_pf, _fmt, NULL);
    if (!stFmt) return VK_NULL_HANDLE;
    const BOOL fmtDiffers = (stFmt->vk != _fmt->vk);
    if (fmtDiffers && !(root->_imageFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT))
        return VK_NULL_HANDLE;
    const BOOL isCube = (_tdk == RDNA4TD_K_CUBE || _tdk == RDNA4TD_K_CUBEARRAY);
    if (lv == 0u && _levels <= 1u && !_viewSwz && !isCube && !fmtDiffers) return _view;
    VkImageViewType vt = VK_IMAGE_VIEW_TYPE_2D;
    uint32_t baseLayer = _is3D ? 0u : [self rdna4Slice:0];
    uint32_t layerCount = 1u;
    if (_is3D) {
        vt = VK_IMAGE_VIEW_TYPE_3D;
        layerCount = 1u;
    } else if (_tdk == RDNA4TD_K_1D) {
        vt = VK_IMAGE_VIEW_TYPE_1D;
        layerCount = 1u;
    } else if (_tdk == RDNA4TD_K_1DARRAY) {
        vt = VK_IMAGE_VIEW_TYPE_1D_ARRAY;
        layerCount = [self rdna4Layers];
    } else if (rdna4td_is_layered2d(_tdk)) {
        vt = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        layerCount = [self rdna4Layers];
    }
    @synchronized (self) {
        if (!_lvViews) _lvViews = [NSMutableDictionary dictionary];
        NSNumber *key = @((3ULL << 62) | (unsigned long long)lv);
        NSNumber *have = _lvViews[key];
        if (have) return (VkImageView)(uintptr_t)have.unsignedLongLongValue;
        VkImage img = [self vkImage];
        if (!img) return VK_NULL_HANDLE;
        VkImageViewUsageCreateInfo vuc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        };
        VkImageViewCreateInfo vc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = fmtDiffers ? &vuc : NULL,
            .image = img,
            .viewType = vt,
            .format = stFmt->vk,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, [self rdna4MipLevel:lv], 1u, baseLayer, layerCount },
        };
        VkImageView v = VK_NULL_HANDLE;
        VkResult r = vkCreateImageView(RDNA4R.dev, &vc, NULL, &v);
        if (r != VK_SUCCESS) {
            RDNA4LOG_WARN("rdna4StorageViewForMip %u: vkCreateImageView = %d", lv, r);
            return VK_NULL_HANDLE;
        }
        _lvViews[key] = @((unsigned long long)(uintptr_t)v);
        [(_root ? _viewHpBacking : _hpBacking) addView:v];
        return v;
    }
}
- (VkImageView)rdna4StorageView {
    return [self rdna4StorageViewForMip:0u];
}
- (BOOL)rdna4HasStorageUsage { return _hasStorageUsage; }
- (BOOL)rdna4IsWritableUsage {
    return _hasStorageUsage && (_usage == MTLTextureUsageUnknown || (_usage & MTLTextureUsageShaderWrite) != 0);
}
- (BOOL)rdna4FXImage:(garnet_fx_image_t *)image writable:(BOOL)writable {
    RDNA4Texture *root = [self rdna4ImageRoot];
    VkImage vkImage = [root vkImage];
    if (!vkImage || !_view || [self textureType] != MTLTextureType2D || [root rdna4Samples] != 1 ||
        [root isKindOfClass:RDNA4SparseTexture.class] || [root rdna4ResourceAliasable] ||
        [root storageMode] == MTLStorageModeMemoryless || !_w || !_h || _w > UINT32_MAX || _h > UINT32_MAX)
        return NO;
    if (writable && (!(root->_usage & MTLTextureUsageShaderWrite) || _levels > 1 || _viewSwz ||
                     [self rdna4IsDS] || [self rdna4HostReadOnly] ||
                     !(rdna4_fmt_feats(_fmt) & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)))
        return NO;
    if ([self rdna4IsDS]) {
        VkFormatProperties properties;
        vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, _fmt->vk, &properties);
        if (!(properties.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) return NO;
    }
    *image = (garnet_fx_image_t){.image = vkImage, .view = _view, .format = _fmt->vk,
        .layout = [root layout], .extent = {(uint32_t)_w, (uint32_t)_h}};
    return YES;
}
- (void)rdna4AdoptHeap:(RDNA4Heap *)h offset:(NSUInteger)o size:(NSUInteger)sz bid:(uint64_t)bid {
    _hpHeap = h; _hpOff = o; _hpSize = sz; _hpId = bid;
    if (h) _hpPhysSize = sz;
    if (_acct) { atomic_fetch_sub(&rdna4_alloc_total, _acct); _acct = 0; }   // the heap's size is what counts
}
- (RDNA4Texture *)rdna4ImageRoot {
    RDNA4Texture *root = self;
    while (root->_root) root = root->_root;
    return root;
}
- (RDNA4Heap *)rdna4ResourceHeap { RDNA4Texture *root = [self rdna4ImageRoot]; return root->_hpHeap ?: [root->_hostBuf rdna4ResourceHeap]; }
- (NSUInteger)rdna4ResourceHeapOffset {
    if (_texel) return [_hostBuf rdna4ResourceHeapOffset];
    RDNA4Texture *root = [self rdna4ImageRoot];
    if (root->_hpHeap) return [root->_hpHeap type] == MTLHeapTypePlacement ? root->_hpOff : 0;
    return root->_hostBuf ? [root->_hostBuf rdna4ResourceHeapOffset] : 0;
}
- (BOOL)rdna4ResourceAliasable { return _texel ? [_hostBuf isAliasable] : _root ? [_root rdna4ResourceAliasable] : _hpAl; }
- (void)rdna4ResourceMakeAliasable {
    if (_root) {
        RDNA4_ONCE("makeAliasable on a texture view: prohibited by Metal; ignored without releasing the base resource");
        return;
    }
    RDNA4_HEAP_RETIRE;
}
- (BOOL)rdna4ResourceAliases:(id)other {
    if (_texel) return [_hostBuf rdna4ResourceAliases:other];
    RDNA4Texture *root = [self rdna4ImageRoot];
    return root->_hpHeap && root->_hpBlk &&
        [root->_hpHeap rdna4Block:root->_hpBlk offset:root->_hpBindOff size:root->_hpPhysSize aliases:other];
}
- (uint64_t)rdna4BackingBlock { return _texel ? [_hostBuf rdna4BackingBlock] : _root ? [_root rdna4BackingBlock] : _hpBlk; }
- (uint64_t)rdna4BackingOffset { return _texel ? [_hostBuf rdna4BackingOffset] : _root ? [_root rdna4BackingOffset] : _hpBindOff; }
- (uint64_t)rdna4BackingSize { return _texel ? [_hostBuf rdna4BackingSize] : _root ? [_root rdna4BackingSize] : _hpPhysSize; }
- (void)rdna4AbortHeapConstruction {
    RDNA4Heap *heap = _hpHeap;
    uint64_t bid = _hpId, block = _hpBlk, lease = _hpLease;
    const BOOL bound = _hpBacking != nil;
    [self rdna4DestroyRetiredBacking];
    _hpBacking = nil;
    if (heap && block && bound) [heap rdna4CloseBackingHandle:block];
    if (heap && lease) [heap rdna4AbandonBacking:lease];
    if (heap && bid) [heap rdna4Free:bid];
    _hpHeap = nil;
    _hpId = _hpBlk = _hpLease = _hpBindOff = _hpPhysSize = 0;
    _hpDedicated = _hpAl = NO; _hpOff = _hpSize = 0; _size = 0; _acct = 0;
}
- (void)rdna4DestroyFBCache {
    os_unfair_lock_lock(&_fbLock);
    const uint8_t n = _fbCacheN;
    _fbCacheN = 0;
    VkFramebuffer fbs[4];
    for (uint8_t i = 0; i < n; i++) { fbs[i] = _fbCache[i].fb; _fbCache[i].fb = VK_NULL_HANDLE; }
    os_unfair_lock_unlock(&_fbLock);
    if (RDNA4R.ok) for (uint8_t i = 0; i < n; i++) if (fbs[i]) vkDestroyFramebuffer(RDNA4R.dev, fbs[i], NULL);
}
- (VkFramebuffer)rdna4CachedFramebufferForRP:(VkRenderPass)rp view:(VkImageView)view width:(uint32_t)w height:(uint32_t)h {
    if (!RDNA4DO.on || RDNA4P.auditSubmit || !RDNA4R.ok || _hpHeap || (_root && [self rdna4ResourceHeap]) || !rp || !view ||
        RDNA4R.realCreateFB == NULL || vkCreateFramebuffer != RDNA4R.realCreateFB ||
        vkDestroyFramebuffer != RDNA4R.realDestroyFB)
        return VK_NULL_HANDLE;
    os_unfair_lock_lock(&_fbLock);
    for (uint8_t i = 0; i < _fbCacheN; i++) {
        if (_fbCache[i].rp == rp && _fbCache[i].view == view && _fbCache[i].w == w && _fbCache[i].h == h) {
            VkFramebuffer hit = _fbCache[i].fb;
            os_unfair_lock_unlock(&_fbLock);
            return hit;
        }
    }
    const BOOL full = _fbCacheN >= 4u;
    os_unfair_lock_unlock(&_fbLock);
    if (full) return VK_NULL_HANDLE;   // never evict a potentially in-flight cached FB; caller falls back to per-pass handles
    VkFramebufferCreateInfo fbc = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
        .attachmentCount = 1, .pAttachments = &view, .width = w, .height = h, .layers = 1 };
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (vkCreateFramebuffer(RDNA4R.dev, &fbc, NULL, &fb) != VK_SUCCESS || !fb) return VK_NULL_HANDLE;
    os_unfair_lock_lock(&_fbLock);
    for (uint8_t i = 0; i < _fbCacheN; i++) {
        if (_fbCache[i].rp == rp && _fbCache[i].view == view && _fbCache[i].w == w && _fbCache[i].h == h) {
            VkFramebuffer existing = _fbCache[i].fb;
            os_unfair_lock_unlock(&_fbLock);
            vkDestroyFramebuffer(RDNA4R.dev, fb, NULL);
            return existing;
        }
    }
    if (_fbCacheN < 4u) {
        _fbCache[_fbCacheN++] = (RDNA4TexFBCacheEnt){ rp, view, w, h, fb };
        os_unfair_lock_unlock(&_fbLock);
        return fb;
    }
    os_unfair_lock_unlock(&_fbLock);
    vkDestroyFramebuffer(RDNA4R.dev, fb, NULL);
    return VK_NULL_HANDLE;
}
- (void)rdna4DestroyRetiredBacking {
    const uint64_t v4Wait = (atomic_load_explicit(&_v4HeapIdx, memory_order_acquire) ||
                             atomic_load_explicit(&_v4LevelBase, memory_order_relaxed))
        ? rdna4_v4_texture_release(self) : 0ull;
    [self rdna4DestroyFBCache];
    if (_texelView && RDNA4R.ok) rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_BUFFER_VIEW, (uint64_t)(uintptr_t)_texelView);
    _texelView = VK_NULL_HANDLE;
    if (_hpBacking) [_hpBacking destroyHandles];
    else if (RDNA4R.ok) {
        for (NSNumber *lvv in _lvViews.allValues)
            rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE_VIEW, lvv.unsignedLongLongValue);
        if (_view) rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE_VIEW, (uint64_t)(uintptr_t)_view);
        if (_vramSurfCached) {
            uint64_t vsId = _vramSurfId;
            _vramSurfCached = NO; _vramSurfId = 0; _img = VK_NULL_HANDLE; _ibuf = VK_NULL_HANDLE;
            rdna4_vs_put(vsId);
        } else if (_img && !_root) {
            if (_iosLinearCached) rdna4_linimg_put(_img);
            else rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE, (uint64_t)(uintptr_t)_img);
        }
        _iosLinearCached = NO;
    }
    [_lvViews removeAllObjects];
    _view = VK_NULL_HANDLE; if (!_root) _img = VK_NULL_HANDLE;
}
// Metal keeps a texture valid after makeAliasable; only its contents become undefined. Views of
// such a texture must still be creatable, so give it a fresh image instead of refusing the view.
- (BOOL)rdna4RebuildRetiredBacking:(NSError **)err {
    if (_root || _texel || _is3D || _ios || _iosLinear || _bufLinear || _vramSurfCached || !_imgCreateValid ||
        !RDNA4R.ok || !_fmt)
        return NO;
    if ([self vkImage]) return YES;
    VkImageCreateInfo ic = _imgCreate;
    ic.pNext = NULL;
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    ic.usage &= ~VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
#endif
    _hostTransferEnabled = NO;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    RDNA4Mem pm = {0};
    BOOL pooled = NO;
    VkResult r = vkCreateImage(RDNA4R.dev, &ic, NULL, &img);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(98, [NSString stringWithFormat:@"vkCreateImage(rebuild) = %d", r]);
        return NO;
    }
    VkMemoryRequirements mr = {0};
    vkGetImageMemoryRequirements(RDNA4R.dev, img, &mr);
    int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        if (err) *err = rdna4_err(98, @"no device-local memory type for the rebuilt image");
        vkDestroyImage(RDNA4R.dev, img, NULL);
        return NO;
    }
    if (RDNA4P.on) {
        r = rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, img, &pm);
        if (r == VK_SUCCESS) {
            pooled = YES;
            r = vkBindImageMemory(RDNA4R.dev, img, pm.mem, pm.off);
        }
    } else {
        VkMemoryAllocateInfo ma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
        r = vkAllocateMemory(RDNA4R.dev, &ma, NULL, &mem);
        if (r == VK_SUCCESS) r = vkBindImageMemory(RDNA4R.dev, img, mem, 0);
    }
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(98, [NSString stringWithFormat:@"rebuilding the image memory = %d", r]);
        if (pooled) rdna4_mem_free(&pm);
        if (mem) vkFreeMemory(RDNA4R.dev, mem, NULL);
        vkDestroyImage(RDNA4R.dev, img, NULL);
        return NO;
    }
    VkComponentMapping cm = rdna4_view_map(_fmt, _swz);
    _viewSwz = !rdna4_is_identity_map(&cm);
    VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
        .viewType = _imgViewType, .format = _fmt->vk, .components = cm,
        .subresourceRange = { _aspects ? rdna4dp_view_aspect(_aspects) : VK_IMAGE_ASPECT_COLOR_BIT,
            0, (uint32_t)_levels, 0, rdna4td_nlayers((unsigned)_layers) } };
    VkImageView view = VK_NULL_HANDLE;
    r = rdna4_create_image_view(&vc, ic.usage, ic.flags, _fmt, &view);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(98, [NSString stringWithFormat:@"vkCreateImageView(rebuild) = %d", r]);
        if (pooled) rdna4_mem_free(&pm);
        if (mem) vkFreeMemory(RDNA4R.dev, mem, NULL);
        vkDestroyImage(RDNA4R.dev, img, NULL);
        return NO;
    }
    _img = img; _view = view; _mem = mem; _pm = pm; _pooled = pooled;
    _size = (NSUInteger)mr.size; _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
    _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    [_hpBacking rdna4MarkDetached];
    [_hpHeap rdna4NoteBackingDetached];
    _hpBacking = nil;
    _hpBlk = _hpLease = _hpBindOff = _hpPhysSize = _hpId = 0;
    _hpOff = _hpSize = 0; _hpDedicated = NO;
    RDNA4LOGR("RDNA4Texture %p: rebuilt the retired heap image backing (%lux%lu, %llu bytes)",
        (__bridge void *)self, (unsigned long)_w, (unsigned long)_h, (unsigned long long)mr.size);
    return YES;
}
- (void)dealloc {
    const uint64_t v4Wait = (atomic_load_explicit(&_v4HeapIdx, memory_order_acquire) ||
                             atomic_load_explicit(&_v4LevelBase, memory_order_relaxed))
        ? rdna4_v4_texture_release(self) : 0ull;
    [self rdna4DestroyFBCache];
    const BOOL heapBacked = _hpHeap && _hpBlk;
    RDNA4_HEAP_DEALLOC;
    if (RDNA4R.ok && !heapBacked) {
        if (_texelView) rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_BUFFER_VIEW, (uint64_t)(uintptr_t)_texelView);
        if (_root && _viewHpBacking) {
            for (NSNumber *lvv in _lvViews.allValues) {
                VkImageView v = (VkImageView)(uintptr_t)lvv.unsignedLongLongValue;
                if ([_viewHpBacking removeView:v]) rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE_VIEW, (uint64_t)(uintptr_t)v);
            }
            if (_view && [_viewHpBacking removeView:_view]) rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE_VIEW, (uint64_t)(uintptr_t)_view);
        } else {
            for (NSNumber *lvv in _lvViews.allValues)
                rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE_VIEW, lvv.unsignedLongLongValue);
            if (_view) rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE_VIEW, (uint64_t)(uintptr_t)_view);
        }
        if (_vramSurfCached) {
            uint64_t vsId = _vramSurfId;
            _vramSurfCached = NO; _vramSurfId = 0; _img = VK_NULL_HANDLE; _ibuf = VK_NULL_HANDLE;
            rdna4_vs_put(vsId);
        } else {
            if (_img && !_root) {
                if (_iosLinearCached) rdna4_linimg_put(_img);
                else rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_IMAGE, (uint64_t)(uintptr_t)_img);
            }
            _iosLinearCached = NO;
            if (_pooled) { rdna4_mem_free_deferred(&_pm, v4Wait); atomic_fetch_sub(&rdna4_alloc_total, _acct); }   // P1
            else if (_mem) { rdna4_v4_defer_vk_handle(v4Wait, RDNA4X_V4_RETIRE_MEMORY, (uint64_t)(uintptr_t)_mem); atomic_fetch_sub(&rdna4_alloc_total, _acct); }
            if (_ibuf) vkDestroyBuffer(RDNA4R.dev, _ibuf, NULL);
        }
        if (_imem && _impShared) rdna4_imp_put(_imem);   // P4: the shared import goes back to the cache (kept 2 s; freed later through the fence)
        else if (_imem) { vkFreeMemory(RDNA4R.dev, _imem, NULL); @synchronized ([GarnetDevice class]) { RDNA4R.impTotal -= _ialloc; } }
    }
    if (_led) rdna4_led_del(self);   // build 16 (P5 Step 0)
    if (_ios) CFRelease(_ios);   // build 16 (F3): no use count is held for the texture's life any more; a command buffer holds it while in flight
}
RDNA4_DNR(RDNA4Texture)
// ---- 11h.6: IOSurface-backed texture ----
// Accepts a 2D, page-aligned (P2: any plane of a 2/3-plane surface, via garnet_plane.h), page-multiple 32 bpp surface (BGRA8Unorm / RGBA8Unorm descriptors); anything else returns nil + log.
// The surface is retained for the texture's lifetime (build 16, F3: NOT use-counted for its life; a command buffer use-counts it while in flight, garnet_ledger.h); its pages are imported once (whole allocation).
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)plane error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    #define IOSFAIL(code, ...) do { NSString *m_ = [NSString stringWithFormat:__VA_ARGS__]; RDNA4LOG_WARN("newTexture(iosurface): refused: %s", m_.UTF8String); if (err) *err = rdna4_err(code, m_); return nil; } while (0)
    if (!s) IOSFAIL(70, @"NULL IOSurface");
    _dev = dev; _w = d.width; _h = d.height; _pf = d.pixelFormat; _usage = d.usage; _layout = VK_IMAGE_LAYOUT_UNDEFINED; _iosPlane = plane;
    _swz = d.swizzle;
    _opts = ((NSUInteger)d.storageMode << 4) | ((NSUInteger)d.cpuCacheMode) | ((NSUInteger)d.hazardTrackingMode << 8);
    _fmt = rdna4_fmt(_pf);
    // m11h9: any pixel format of the table whose bytes per pixel equal the surface's bytes per element (BGR10A2Unorm 'l10r' and RGBA16Float 'RGhA' are what the compositor's
    // display surfaces use); an A8 / render-target mismatch is refused below by the same rules as an ordinary texture.
    if (!_fmt) IOSFAIL(71, @"pixel format %lu is not in the format table", (unsigned long)_pf);
    if (rdna4_fmt_is_bc(_fmt)) IOSFAIL(71, @"block-compressed IOSurface textures are not supported");
    {
        const char *swzWhy = NULL;
        if (!rdna4swz_check(rdna4_swz_from_mtl(_swz), (unsigned long)d.usage, 0, 0, &swzWhy))
            IOSFAIL(71, @"%s", swzWhy);
    }
    if (d.textureType != MTLTextureType2D || d.depth != 1 || d.arrayLength != 1 || d.mipmapLevelCount != 1 || d.sampleCount != 1) IOSFAIL(72, @"only single 2D textures (no mips/array/MSAA)");
    size_t pc = IOSurfaceGetPlaneCount(s);
    // P2: a plane p < planeCount of a 2- or 3-plane surface is accepted (CoreAnimation makes one texture per plane of a bi-planar YUV surface). The kill file
    // /private/tmp/garnet-noplanes (latched once per process) restores the old refusal of every multi-plane surface.
    static int noplanes = -1; if (noplanes < 0) { noplanes = rdna4_sb_access_exists(RDNA4_NOPLANES_FILE) ? 1 : 0; if (noplanes) RDNA4LOG("P2 planes: multi-plane IOSurfaces REFUSED (kill file " RDNA4_NOPLANES_FILE " exists; latched for the life of this process)"); }
    if (pc > 1 && noplanes) IOSFAIL(73, @"IOSurface has %zu planes; single-plane surfaces only", pc);
    size_t pidx = pc > 1 ? plane : 0;   // pc <= 1: any plane != 0 is refused by rdna4pl_geom below, exactly as before
    size_t sw = pc ? IOSurfaceGetWidthOfPlane(s, pidx) : IOSurfaceGetWidth(s), sh = pc ? IOSurfaceGetHeightOfPlane(s, pidx) : IOSurfaceGetHeight(s);
    size_t bpe = pc ? IOSurfaceGetBytesPerElementOfPlane(s, pidx) : IOSurfaceGetBytesPerElement(s);
    size_t bpr = pc ? IOSurfaceGetBytesPerRowOfPlane(s, pidx) : IOSurfaceGetBytesPerRow(s);
    rdna4pl_in pin = { .pc = pc, .plane = plane, .pw = sw, .ph = sh, .pbpe = bpe, .pbpr = bpr, .poff = 0, .alloc = 0, .dw = _w, .dh = _h, .dbpp = _fmt->bpp };
    rdna4pl_out pout;
    if (!rdna4pl_geom(&pin, &pout)) IOSFAIL(pout.code, @"%s", pout.why);
    if (!rdna4_radv_open(err)) return nil;
    _fmt = rdna4_fmt(_pf);
    if (!_fmt) IOSFAIL(71, @"pixel format %lu is not in the format table", (unsigned long)_pf);
    if ((_fmt->flags & RDNA4F_A8) && (d.usage & MTLTextureUsageRenderTarget)) IOSFAIL(71, @"A8Unorm render targets are not supported");
    int iosSrgbExtSt = 0;
    const RDNA4Fmt *iosStFmt = NULL;
    {   // the colour-attachment / sampled features of this format (RADV decides; before m11h9 every surface was 32 bpp BGRA8/RGBA8 and this was implied)
        VkFormatFeatureFlags ff = rdna4_fmt_feats(_fmt), nd = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
            ((d.usage & MTLTextureUsageRenderTarget) ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0);
        if ((ff & nd) != nd) IOSFAIL(92, @"pixel format %lu (vk %d): RADV features 0x%x lack 0x%x", (unsigned long)_pf, _fmt->vk, ff, nd & ~ff);
        if (d.usage & MTLTextureUsageShaderWrite) {
            iosStFmt = rdna4_storage_fmt(_pf, _fmt, &iosSrgbExtSt);
            if (!iosStFmt) IOSFAIL(92, @"pixel format %lu (vk %d): RADV features 0x%x lack 0x%x", (unsigned long)_pf, _fmt->vk, ff, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT);
        }
    }
    if (!RDNA4R.hostExt || !rdna4_vkGetMHPP) IOSFAIL(78, @"VK_EXT_external_memory_host is not available on this RADV");
    // Read-only lock to query base address without bumping IOSurfaceGetSeed (which would invalidate Phase B VRAM / Path (b) upload caches).
    IOSurfaceLock(s, kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync, NULL);
    void *base = IOSurfaceGetBaseAddress(s);   // P2: the whole allocation is imported from the surface base; the plane is used at its offset
    void *pbase = pc ? IOSurfaceGetBaseAddressOfPlane(s, pidx) : base;
    IOSurfaceUnlock(s, kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync, NULL);
    size_t alloc = IOSurfaceGetAllocSize(s);
    uint32_t spf = IOSurfaceGetPixelFormat(s);
    RDNA4LOGR("newTexture(iosurface): id %u %zux%zu bpr %zu allocSize %zu base %p pixelFormat 0x%08x planes %zu", IOSurfaceGetID(s), sw, sh, bpr, alloc, base, spf, pc);
    // F1 (build 16): when the import of the surface is refused (out of the kernel's import budget, an unimportable range) this init does NOT return nil (SkyLight aborts on a nil texture: AbortWithTextureInfo). It jumps to
    // the "baseless" branch below (same GPU-only image, same classification) with f1 set: the content captured through this wrapper is blank, the process stays up. The import cache is flushed and the import retried
    // first (rdna4_imp_get). The branch itself is not edited for this except that a size difference between descriptor and plane no longer refuses and no "protected" note is logged.
    BOOL f1 = NO;
    #define RDNA4F1_FALL(...) do { f1 = YES; atomic_fetch_add(&RDNA4LED.f1Fallbacks, 1); static _Atomic int f1log_; if (atomic_fetch_add(&f1log_, 1) < 16) { NSString *w_ = [NSString stringWithFormat:__VA_ARGS__]; RDNA4LOG_WARN("F1: the import of IOSurface %u was refused (%s): GPU-only texture instead of nil (the content captured through this wrapper is blank; the process stays up)", IOSurfaceGetID(s), w_.UTF8String); } goto nobase_path; } while (0)
    if (!pbase || !base) {   // P4: a protected IOSurface has no CPU mapping (CoreDisplay's DisplaySurface::GetMTLTexture cannot survive a nil texture). Not refused: a device-local optimal image of the descriptor's
        // size/format that is NOT backed by the surface's memory (the surface's contents are not shared). No import, no _ibuf, no _ibase: rdna4IsIOS is NO, so no upload/write-back copy and no CPU path touches a NULL base.
        // P6: classified like any other IOSurface texture (below, before return): with only the VkImage as D-copy source (vkCmdCopyImageToBuffer).
      nobase_path:
        if (!f1) rdna4_baseless_note(IOSurfaceGetID(s));
        if (!f1 && (_w != sw || _h != sh)) IOSFAIL(79, @"IOSurface has no CPU mapping and the descriptor %lux%lu differs from the plane %zux%zu", (unsigned long)_w, (unsigned long)_h, sw, sh);
        VkFormatFeatureFlags nbf = rdna4_fmt_feats(_fmt);
        BOOL nbAtt = !(_fmt->flags & RDNA4F_A8) && (nbf & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
        BOOL nbSt = ((d.usage & MTLTextureUsageShaderWrite) != 0 && iosStFmt != NULL) ||
            (d.usage == MTLTextureUsageUnknown && ((nbf & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0));
        BOOL nbExtSt = nbSt && (d.usage & MTLTextureUsageShaderWrite) != 0 && iosSrgbExtSt != 0;
        VkImageUsageFlags nbu = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (nbAtt ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) : 0) |
                                (nbSt ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
        _hasStorageUsage = nbSt;
        VkImageCreateInfo nic = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | (nbExtSt ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0),
            .imageType = VK_IMAGE_TYPE_2D, .format = _fmt->vk, .extent = { (uint32_t)_w, (uint32_t)_h, 1 },
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = nbu, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        if (garnet_async_compute_use_concurrent_image(RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi, 0)) {
            nic.sharingMode = VK_SHARING_MODE_CONCURRENT;
            nic.queueFamilyIndexCount = 2;
            nic.pQueueFamilyIndices = RDNA4R.sharedQfis;
        }
        VkResult nr = vkCreateImage(RDNA4R.dev, &nic, NULL, &_img);
        if (nr != VK_SUCCESS && !nbExtSt && !(_usage & MTLTextureUsagePixelFormatView)) {
            nic.flags = 0;
            nr = vkCreateImage(RDNA4R.dev, &nic, NULL, &_img);
        }
        if (nr != VK_SUCCESS) { _img = VK_NULL_HANDLE; IOSFAIL(85, @"vkCreateImage(optimal, no CPU mapping) = %d", nr); }
        _imageFlags = nic.flags;
        _vkUsage = nic.usage;
        VkMemoryRequirements nmr; vkGetImageMemoryRequirements(RDNA4R.dev, _img, &nmr);
        int nmt = rdna4_find_mem(nmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (nmt < 0) IOSFAIL(86, @"no device-local memory type");
        if (RDNA4P.on) {
            nr = rdna4_mem_alloc((uint32_t)nmt, nmr, NO, NO, VK_NULL_HANDLE, _img, &_pm);
            if (nr != VK_SUCCESS) IOSFAIL(87, @"vkAllocateMemory(image) = %d (pool)", nr);
            _pooled = YES; _acct = nmr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
            nr = vkBindImageMemory(RDNA4R.dev, _img, _pm.mem, _pm.off);
            if (nr != VK_SUCCESS) IOSFAIL(88, @"vkBindImageMemory = %d (pool, offset %llu)", nr, (unsigned long long)_pm.off);
        } else {
            VkMemoryAllocateInfo nma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = nmr.size, .memoryTypeIndex = (uint32_t)nmt };
            nr = vkAllocateMemory(RDNA4R.dev, &nma, NULL, &_mem);
            if (nr != VK_SUCCESS) { _mem = VK_NULL_HANDLE; IOSFAIL(87, @"vkAllocateMemory(image) = %d", nr); }
            _acct = nmr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
            nr = vkBindImageMemory(RDNA4R.dev, _img, _mem, 0);
            if (nr != VK_SUCCESS) IOSFAIL(88, @"vkBindImageMemory = %d", nr);
        }
        _levels = 1; _depth = 1; _size = nmr.size;
        VkComponentMapping nbm = rdna4_view_map(_fmt, _swz); _viewSwz = !rdna4_is_identity_map(&nbm);
        VkImageViewCreateInfo nvc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = _img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = _fmt->vk, .components = nbm, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
        nr = rdna4_create_image_view(&nvc, _vkUsage, _imageFlags, _fmt, &_view);
        if (nr != VK_SUCCESS) IOSFAIL(91, @"vkCreateImageView = %d", nr);
        _iosNoBase = YES; _ios = (IOSurfaceRef)CFRetain(s); rdna4_led_add(self, s, 0, spf, (uint32_t)pc, YES); _led = YES;   // retained (F3: not use-counted for its life) and entered in the ledger; set last so a failed init above never releases
        RDNA4LOGR("newTexture(iosurface) %p: plane %lu %zux%zu bpr %zu pf %lu -> GPU-ONLY (no CPU mapping): optimal VkImage, not backed by the surface's memory", (__bridge void *)self, (unsigned long)plane, sw, sh, bpr, (unsigned long)_pf);
        // P6: same rule as the mapped surfaces (rdna4s_classify: geometry/pitch vs the plane + the DisplaySurface::GetMTLTexture backtrace). Inputs: width/height/pixel format/bytesPerRow/allocSize from the IOSurface
        // object (none needs a CPU mapping); alloc 0 -> bpr*height (rdna4df_nobase_alloc); the cache key's base is 0, which no mapped surface has (a mapped one passed the !base test above).
        // The image is the copy source, so the format must be 4 bytes per texel (the slot's pitch is in 4-byte texels) and the image must be the plane's size.
        if (pc <= 1 && _fmt->bpp == 4 && rdna4s_classify(sw, sh, spf, d.usage, bpr, (size_t)rdna4df_nobase_alloc(alloc, bpr, sh), IOSurfaceGetID(s), NULL)) {
            _disp = YES;
            static _Atomic int nblog; if (atomic_fetch_add(&nblog, 1) < 8) RDNA4LOG("scanout: display surface %u has no CPU mapping (protected): its copies into the scanout slot come from the VkImage (vkCmdCopyImageToBuffer, TRANSFER_SRC)", IOSurfaceGetID(s));
        }
        return self;
    }
    if (((uintptr_t)base & (RDNA4R.hostAlign - 1)) || !alloc) RDNA4F1_FALL(@"base %p / allocSize %zu: base not aligned to %llu (page-aligned surfaces only)", base, alloc, (unsigned long long)RDNA4R.hostAlign);
    pin.alloc = alloc; pin.poff = ((uintptr_t)pbase >= (uintptr_t)base) ? (uint64_t)((uintptr_t)pbase - (uintptr_t)base) : UINT64_MAX;
    if (!rdna4pl_bound(&pin, &pout)) IOSFAIL(pout.code, @"%s", pout.why);
    const NSUInteger poff = (NSUInteger)pout.off;
    if (pc > 1) RDNA4LOGR("newTexture(iosurface): plane %lu of %zu: offset %lu size %zux%zu bpe %zu bpr %zu (bufferRowLength %zu texels)", (unsigned long)plane, pc, (unsigned long)poff, sw, sh, bpe, bpr, pout.rowlen);
    // m11h6: IOSurface allocations are page-granular in the VM map, but IOSurfaceGetAllocSize reports the exact byte size (e.g. 5760, 303360, 1840000).
    // Import the whole pages that hold the surface: round up to the host-pointer alignment. The extra tail bytes are the surface's own page, never another object's.
    const size_t ialloc = (alloc + (size_t)RDNA4R.hostAlign - 1) & ~((size_t)RDNA4R.hostAlign - 1);
    if (ialloc != alloc) RDNA4LOGR("newTexture(iosurface): allocSize %zu rounded up to %zu for the page-granular import", alloc, ialloc);
    if (ialloc > RDNA4N_IMPORT_MAX_BO)
        RDNA4F1_FALL(@"allocSize %zu > %llu MiB (the RDNA4N per-BO import limit)", ialloc, (unsigned long long)(RDNA4N_IMPORT_MAX_BO >> 20));
    // Import (whole allocation). The kernel refuses BAR pages, unaligned ranges and > 256 MiB per client; that arrives as a vkAllocateMemory error.
    VkMemoryHostPointerPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    uint64_t timp_ = rdna4_now();
    VkResult r = rdna4_vkGetMHPP(RDNA4R.dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, base, &hp);
    if (r != VK_SUCCESS || !hp.memoryTypeBits) RDNA4F1_FALL(@"vkGetMemoryHostPointerPropertiesEXT = %d bits 0x%x", r, hp.memoryTypeBits);
    int hmt = rdna4_find_mem(hp.memoryTypeBits, 0);
    VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT, .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = base };
    VkMemoryAllocateInfo ma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = ialloc, .memoryTypeIndex = (uint32_t)hmt };
    BOOL impHit = NO;
    if (RDNA4IC.on) { r = rdna4_imp_get(s, base, ialloc, &ma, &_imem, &impHit); _impShared = YES; }   // P4: shared import (a reused one is a hit)
    else r = rdna4_import_alloc(&ma, &_imem);
    rdna4t_add(&T1.imp, rdna4_now() - timp_);
    if (rdna4f1_action((int)r) == RDNA4F1_FALLBACK) { _imem = VK_NULL_HANDLE; _impShared = NO; RDNA4F1_FALL(@"vkAllocateMemory(import %zu B at %p) = %d, running import total %llu B", ialloc, base, r, (unsigned long long)RDNA4R.impTotal); }
    int protection = rdna4nc_host_readonly(base, ialloc);
    _hostReadOnly = protection != 0;
    if (protection < 0) RDNA4LOGR("RDNA4Texture %p: NO-COPY protection unknown, treating as read-only", (__bridge void *)self);
    if (_hostReadOnly) RDNA4LOGR("RDNA4Texture %p: NO-COPY %zu bytes at %p imported READ-ONLY (GPU writes will be dropped)", (__bridge void *)self, ialloc, base);
    if (impHit) { static _Atomic int nlog; if (atomic_fetch_add(&nlog, 1) < 8) RDNA4LOGR("newTexture(iosurface): id %u import REUSED from the cache (%zu B)", IOSurfaceGetID(s), ialloc); }
    else @synchronized ([GarnetDevice class]) { RDNA4R.impTotal += ialloc; RDNA4LOGR("newTexture(iosurface): imported %zu B (host memory type %d, bits 0x%x); running import total %llu B", ialloc, hmt, hp.memoryTypeBits, (unsigned long long)RDNA4R.impTotal); }
    _ialloc = ialloc; _ibase = (uint8_t *)base + poff; _ioff = poff; _ibpr = bpr; _ios = (IOSurfaceRef)CFRetain(s); rdna4_led_add(self, s, ialloc, spf, (uint32_t)pc, NO); _led = YES; _size = ialloc;   // F3: retained, not use-counted for its life; entered in the ledger
    // S5.2a: classify display surfaces BEFORE Phase B VRAM cache lookup so Class 1 (_disp) promotes directly into hi-pool VRAM.
    if (pc <= 1 && _w == sw && _h == sh && rdna4s_classify(sw, sh, spf, d.usage, bpr, alloc, IOSurfaceGetID(s), base)) {   // build 7: only an exact-size texture can be a display surface
        _disp = YES;
    }
    VkFormatFeatureFlags offs = rdna4_fmt_feats(_fmt);
    BOOL attOK = !(_fmt->flags & RDNA4F_A8) && (offs & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT);
    VkImageUsageFlags use = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | (attOK ? (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT) : 0) |
                            ((d.usage & MTLTextureUsageShaderWrite) ? VK_IMAGE_USAGE_STORAGE_BIT : 0);
    const char *force = garnet_getenv("GARNET_IOS_PATH", "RDNA4M_IOS_PATH");   // test hook: "b" forces the copy path
    if (RDNA4VS.on && RDNA4IC.on && _impShared && pc <= 1 && !iosSrgbExtSt && !(force && force[0] == 'a') &&
        rdna4_vs_try_bind(s, base, ialloc, alloc, poff, _w, _h, bpr, _fmt, d.usage, use, offs, attOK, _disp, _hostReadOnly, &ma, &_img, &_ibuf, &_vramSurfId)) {
        _vramSurfCached = YES;
        _iosLinear = NO;
        _hasStorageUsage = (use & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
        uint32_t vsListCnt = 0;
        (void)garnet_vs_format_family((uint32_t)_fmt->vk, NULL, NULL, &vsListCnt);
        _imageFlags = vsListCnt == 2u ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0;
        _vkUsage = use;
    }
    if (!_vramSurfCached && !_disp && d.usage == MTLTextureUsageUnknown && (offs & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
        use |= VK_IMAGE_USAGE_STORAGE_BIT;
    // The first submitted segment restores the first-use snapshot with vkCmdCopyBufferToImage into the
    // LINEAR image bound to these host pages, even for a sampled-only use. RO imports need path (b).
    // Route non-WindowServer RenderTarget IOSurfaces onto pooled OPTIMAL VRAM + GFX12 DCC (path (b))
    // so multi-pass compositing runs at VRAM bandwidth instead of PCIe LINEAR read-modify-write.
    const BOOL preferOptRt = garnet_ios_prefer_optimal_rt(
        rdna4_is_ws() ? 1 : 0, _disp ? 1 : 0, _vramSurfCached ? 1 : 0,
        _hostReadOnly ? 1 : 0, (force && force[0] == 'a') ? 1 : 0,
        (d.usage & MTLTextureUsageRenderTarget) ? 1 : 0, attOK ? 1 : 0,
        pc, (uint64_t)_w, (uint64_t)_h, (uint64_t)ialloc,
        rdna4_device_caps().working_set,
        atomic_load_explicit(&rdna4_alloc_total, memory_order_relaxed)) != 0;
    BOOL tryA = !_vramSurfCached && !_hostReadOnly && !(force && force[0] == 'b') && !preferOptRt;
    VkImageUsageFlags linUse = use;
    const BOOL linSrgbExtSt = iosSrgbExtSt && (linUse & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
    if (tryA) {   // path (a) needs the LINEAR-tiling features for every usage asked for (RADV does not check at vkCreateImage); otherwise the copy path (b)
        VkFormatProperties lfp = {0}; vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, _fmt->vk, &lfp);
        if (d.usage == MTLTextureUsageUnknown && (linUse & VK_IMAGE_USAGE_STORAGE_BIT) &&
            !(lfp.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
            linUse &= ~VK_IMAGE_USAGE_STORAGE_BIT;
        VkFormatFeatureFlags lneed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
            (attOK ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT : 0) |
            (((linUse & VK_IMAGE_USAGE_STORAGE_BIT) && !linSrgbExtSt) ? VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT : 0);
        BOOL linTwinOK = YES;
        if (linSrgbExtSt) {
            VkFormatProperties twinLfp = {0};
            if (iosStFmt) vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, iosStFmt->vk, &twinLfp);
            linTwinOK = (twinLfp.linearTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
        }
        if ((lfp.linearTilingFeatures & lneed) != lneed || !linTwinOK) { RDNA4LOGR("newTexture(iosurface): path (a) unavailable: LINEAR features 0x%x lack 0x%x for vk format %d", lfp.linearTilingFeatures, lneed & ~lfp.linearTilingFeatures, _fmt->vk); tryA = NO; }
        else RDNA4LOGR("newTexture(iosurface): LINEAR features 0x%x cover 0x%x for vk format %d", lfp.linearTilingFeatures, lneed, _fmt->vk);
    }
    if (tryA) {
        const VkImageCreateFlags liFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT |
            (linSrgbExtSt ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0);
        const rdna4li_key lk = { .id = IOSurfaceGetID(s), .base = (uint64_t)(uintptr_t)base, .size = ialloc, .poff = poff,
                                 .w = (uint32_t)_w, .h = (uint32_t)_h, .bpr = bpr,
                                 .vk_fmt = (uint32_t)_fmt->vk, .usage = (uint32_t)linUse, .flags = (uint32_t)liFlags,
                                 .mem = (void *)_imem };
        VkImage cachedImg = VK_NULL_HANDLE; int cachedInited = 0;
        if (RDNA4IC.on && _impShared && rdna4_linimg_get(&lk, &cachedImg, &cachedInited)) {
            _img = cachedImg;
            _iosLinear = YES;
            _iosLinearCached = YES;
            _hasStorageUsage = (linUse & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
            _imageFlags = liFlags;
            _vkUsage = linUse;
            if (cachedInited) { _iosLinearSubmitted = YES; _layout = VK_IMAGE_LAYOUT_GENERAL; }
        } else {
        VkExternalMemoryImageCreateInfo emi = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
        VkImageCreateInfo ic = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &emi, .flags = liFlags, .imageType = VK_IMAGE_TYPE_2D, .format = _fmt->vk, .extent = { (uint32_t)_w, (uint32_t)_h, 1 },
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR, .usage = linUse, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        if (garnet_async_compute_use_concurrent_image(RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi, 0)) {
            ic.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ic.queueFamilyIndexCount = 2;
            ic.pQueueFamilyIndices = RDNA4R.sharedQfis;
        }
        VkImage li = VK_NULL_HANDLE; r = vkCreateImage(RDNA4R.dev, &ic, NULL, &li);
        if (r != VK_SUCCESS) RDNA4LOGR("newTexture(iosurface): path (a) unavailable: linear vkCreateImage = %d", r);
        else {
            VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 }; VkSubresourceLayout sl; vkGetImageSubresourceLayout(RDNA4R.dev, li, &sr, &sl);
            VkMemoryRequirements mr; vkGetImageMemoryRequirements(RDNA4R.dev, li, &mr);
            const VkDeviceSize naturalRowPitch = sl.rowPitch;
            const BOOL naturalPitchOK = sl.rowPitch == bpr && sl.offset == 0;
            BOOL pitchOK = naturalPitchOK;
            BOOL explicitOK = NO, alreadyBound = NO;
            int explicitReason = rdna4p_explicit_pitch_reason(bpr, _w, _fmt->bpp, sl.rowPitch, ic.flags, ic.mipLevels, ic.arrayLayers, ic.samples, RDNA4R.drmModExt);
            if (sl.rowPitch == bpr && sl.offset != 0) explicitReason = RDNA4P_EXPLICIT_OFFSET;
            if (!pitchOK && explicitReason == RDNA4P_EXPLICIT_TRY) {
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierQuery = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                    .drmFormatModifier = 0,
                    .sharingMode = ic.sharingMode,
                    .queueFamilyIndexCount = ic.queueFamilyIndexCount,
                    .pQueueFamilyIndices = ic.pQueueFamilyIndices };
                VkPhysicalDeviceImageFormatInfo2 formatQuery = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                    .pNext = &modifierQuery, .format = ic.format, .type = ic.imageType,
                    .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = ic.usage, .flags = ic.flags };
                VkImageFormatProperties2 formatProps = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
                VkResult qr = vkGetPhysicalDeviceImageFormatProperties2(RDNA4R.pd, &formatQuery, &formatProps);
                vkDestroyImage(RDNA4R.dev, li, NULL); li = VK_NULL_HANDLE;
                if (qr == VK_SUCCESS) {
                    VkSubresourceLayout planeLayout = { .offset = 0, .size = 0, .rowPitch = bpr };
                    VkImageDrmFormatModifierExplicitCreateInfoEXT modifierInfo = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
                        .pNext = &emi, .drmFormatModifier = 0,
                        .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &planeLayout };
                    VkImageCreateInfo explicitIc = ic;
                    explicitIc.pNext = &modifierInfo;
                    explicitIc.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                    r = vkCreateImage(RDNA4R.dev, &explicitIc, NULL, &li);
                    if (r == VK_SUCCESS) {
                        VkImageSubresource explicitSr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
                        vkGetImageSubresourceLayout(RDNA4R.dev, li, &explicitSr, &sl);
                        vkGetImageMemoryRequirements(RDNA4R.dev, li, &mr);
                        pitchOK = sl.rowPitch == bpr && sl.offset == 0;
                        BOOL explicitFits = pitchOK && rdna4pl_bind_ok(poff, mr.size, mr.alignment, ialloc) &&
                            (mr.alignment == 0 || ((uintptr_t)base % mr.alignment) == 0) && (mr.memoryTypeBits & (1u << hmt));
                        if (explicitFits) {
                            r = vkBindImageMemory(RDNA4R.dev, li, _imem, poff);
                            explicitFits = r == VK_SUCCESS;
                            alreadyBound = explicitFits;
                        }
                        explicitOK = explicitFits;
                        if (!explicitFits) {
                            explicitReason = pitchOK ? RDNA4P_EXPLICIT_BIND : RDNA4P_EXPLICIT_LAYOUT;
                            pitchOK = NO;
                            vkDestroyImage(RDNA4R.dev, li, NULL); li = VK_NULL_HANDLE;
                        }
                    } else explicitReason = RDNA4P_EXPLICIT_CREATE_FAILED;
                } else explicitReason = RDNA4P_EXPLICIT_UNSUPPORTED;
            }
            static _Atomic int explicitLogCount;
            if (!naturalPitchOK && atomic_fetch_add(&explicitLogCount, 1) < 8)
                RDNA4LOG("newTexture(iosurface): natural pitch %llu vs IOSurface bpr %zu -> explicit pitch %s%s%s%s",
                    (unsigned long long)naturalRowPitch, bpr, explicitOK ? "OK" : "refused",
                    explicitOK ? "" : " (", explicitOK ? "" : rdna4p_explicit_pitch_reason_text(explicitReason), explicitOK ? "" : ")");
            NSString *pitchResult = !naturalPitchOK ? [NSString stringWithFormat:@" -> explicit pitch %@%@",
                explicitOK ? @"OK" : @"refused", explicitOK ? @"" : [NSString stringWithFormat:@" (%s)", rdna4p_explicit_pitch_reason_text(explicitReason)]] : @"";
            RDNA4LOGR("newTexture(iosurface): linear layout for %lux%lu (descriptor; surface %zux%zu): rowPitch %llu offset %llu size %llu vs IOSurface bytesPerRow %zu -> %s%s; image req size %llu align %llu typeBits 0x%x (host bits 0x%x)",
                   (unsigned long)_w, (unsigned long)_h, sw, sh, (unsigned long long)sl.rowPitch, (unsigned long long)sl.offset, (unsigned long long)sl.size, bpr, naturalPitchOK ? "MATCH" : "MISMATCH",
                   pitchResult.UTF8String,
                   (unsigned long long)mr.size, (unsigned long long)mr.alignment, mr.memoryTypeBits, hp.memoryTypeBits);
            BOOL fits = pitchOK && rdna4pl_bind_ok(poff, mr.size, mr.alignment, ialloc) && (mr.alignment == 0 || ((uintptr_t)base % mr.alignment) == 0) && (mr.memoryTypeBits & (1u << hmt));
            if (pitchOK && !fits && poff) RDNA4LOGR("newTexture(iosurface): plane offset %lu: LINEAR bind at that offset not possible (image align %llu size %llu, import %zu) -> copy path (b)", (unsigned long)poff, (unsigned long long)mr.alignment, (unsigned long long)mr.size, ialloc);
            if (pitchOK && !fits) RDNA4LOGR("newTexture(iosurface): path (a) unavailable: image requirements do not fit the import (size/alignment/memory type)");
            if (fits && !alreadyBound) { r = vkBindImageMemory(RDNA4R.dev, li, _imem, poff); if (r != VK_SUCCESS) { RDNA4LOGR("newTexture(iosurface): path (a) unavailable: vkBindImageMemory = %d", r); fits = NO; } }
            if (fits && li) {
                _iosLinear = YES;
                _hasStorageUsage = (linUse & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
                _imageFlags = liFlags;
                _vkUsage = linUse;
                if (RDNA4IC.on && _impShared) {
                    int racedInited = 0;
                    _img = rdna4_linimg_add(&lk, li, &racedInited);
                    _iosLinearCached = YES;
                    if (racedInited) { _iosLinearSubmitted = YES; _layout = VK_IMAGE_LAYOUT_GENERAL; }
                } else {
                    _img = li;
                }
            } else if (li) vkDestroyImage(RDNA4R.dev, li, NULL);
        }
        }
    }
    if (!_vramSurfCached && !_iosLinear) {   // path (b): optimal device-local image + a VkBuffer over the import
        const BOOL optExtSt = iosSrgbExtSt && (use & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
        uint32_t optFmtListU32[2] = { 0, 0 };
        int optMut = 0, optExt = 0;
        const uint32_t optFmtListCnt = garnet_ios_opt_image_format_list(
            (uint32_t)_fmt->vk,
            (_usage & MTLTextureUsagePixelFormatView) ? 1 : 0,
            (use & VK_IMAGE_USAGE_STORAGE_BIT) ? 1 : 0,
            optExtSt ? 1 : 0,
            optFmtListU32, &optMut, &optExt);
        const VkFormat optVkFmtList[2] = { (VkFormat)optFmtListU32[0], (VkFormat)optFmtListU32[1] };
        VkImageFormatListCreateInfo optFlci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
            .viewFormatCount = optFmtListCnt,
            .pViewFormats = optVkFmtList,
        };
        VkImageCreateInfo ic = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = optFmtListCnt == 2u ? &optFlci : NULL,
            .flags = (optMut ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0) | (optExt ? VK_IMAGE_CREATE_EXTENDED_USAGE_BIT : 0),
            .imageType = VK_IMAGE_TYPE_2D, .format = _fmt->vk, .extent = { (uint32_t)_w, (uint32_t)_h, 1 },
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = use, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
        if (garnet_async_compute_use_concurrent_image(RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi, 0)) {
            ic.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ic.queueFamilyIndexCount = 2;
            ic.pQueueFamilyIndices = RDNA4R.sharedQfis;
        }
        r = vkCreateImage(RDNA4R.dev, &ic, NULL, &_img);
        if (r != VK_SUCCESS && !optExtSt && !(_usage & MTLTextureUsagePixelFormatView)) {
            ic.pNext = NULL;
            ic.flags = 0;
            r = vkCreateImage(RDNA4R.dev, &ic, NULL, &_img);
        }
        if (r != VK_SUCCESS) { _img = VK_NULL_HANDLE; IOSFAIL(85, @"vkCreateImage(optimal) = %d", r); }
        _imageFlags = ic.flags;
        _vkUsage = ic.usage;
        _hasStorageUsage = (ic.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
        VkMemoryRequirements mr; vkGetImageMemoryRequirements(RDNA4R.dev, _img, &mr);
        int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt < 0) IOSFAIL(86, @"no device-local memory type");
        VkMemoryAllocateInfo m2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
        if (RDNA4P.on) {   // P1 (the optimal device-local image of path (b); the import stays as it was)
            r = rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, _img, &_pm);
            if (r != VK_SUCCESS) IOSFAIL(87, @"vkAllocateMemory(image) = %d (pool)", r);
            _pooled = YES; _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
            r = vkBindImageMemory(RDNA4R.dev, _img, _pm.mem, _pm.off);
            if (r != VK_SUCCESS) IOSFAIL(88, @"vkBindImageMemory = %d (pool, offset %llu)", r, (unsigned long long)_pm.off);
        } else {
        r = vkAllocateMemory(RDNA4R.dev, &m2, NULL, &_mem);
        if (r != VK_SUCCESS) { _mem = VK_NULL_HANDLE; IOSFAIL(87, @"vkAllocateMemory(image) = %d", r); }
        _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
        r = vkBindImageMemory(RDNA4R.dev, _img, _mem, 0);
        if (r != VK_SUCCESS) IOSFAIL(88, @"vkBindImageMemory = %d", r);
        }
    }
    // Both paths (a) and (b) need a buffer alias; Phase B VRAM-cached entries already borrow entry->ibuf.
    if (!_vramSurfCached) {
        VkExternalMemoryBufferCreateInfo emb = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
        VkBufferCreateInfo bc = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &emb,
            .size = alloc, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
        if (garnet_async_compute_use_concurrent_buffer(RDNA4R.asyncComputeOn ? 1 : 0, RDNA4R.qfi, RDNA4R.computeQfi)) {
            bc.sharingMode = VK_SHARING_MODE_CONCURRENT;
            bc.queueFamilyIndexCount = 2;
            bc.pQueueFamilyIndices = RDNA4R.sharedQfis;
        }
        r = vkCreateBuffer(RDNA4R.dev, &bc, NULL, &_ibuf);
        if (r != VK_SUCCESS) { _ibuf = VK_NULL_HANDLE; IOSFAIL(89, @"vkCreateBuffer(import) = %d", r); }
        r = vkBindBufferMemory(RDNA4R.dev, _ibuf, _imem, 0);
        if (r != VK_SUCCESS) IOSFAIL(90, @"vkBindBufferMemory(import) = %d", r);
    }
    _levels = 1; _depth = 1;
    VkComponentMapping icm = rdna4_view_map(_fmt, _swz); _viewSwz = !rdna4_is_identity_map(&icm);
    VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = _img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = _fmt->vk, .components = icm, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    r = rdna4_create_image_view(&vc, _vkUsage, _imageFlags, _fmt, &_view);
    if (r != VK_SUCCESS) IOSFAIL(91, @"vkCreateImageView = %d", r);
    RDNA4LOGR("newTexture(iosurface) %p: plane %lu offset %lu %zux%zu bpr %zu pf %lu -> PATH (%s): %s", (__bridge void *)self, (unsigned long)plane, (unsigned long)poff, sw, sh, bpr, (unsigned long)_pf,
           _vramSurfCached ? "vram" : (_iosLinear ? "a" : "b"),
           _vramSurfCached ? "OPTIMAL hi-pool VRAM cached surface (shared optImg, lazy writeback)" :
           (_iosLinear ? "LINEAR VkImage bound directly to the imported IOSurface pages" : "optimal VkImage + copies to/from a VkBuffer over the imported pages (bufferRowLength = bytesPerRow/4)"));
    #undef IOSFAIL
    return self;
}
static BOOL rdna4_buf_tex_linear_enabled(void) {
    const char *env = getenv("GARNET_NO_BUF_TEX_LINEAR");
    return (env && env[0] == '1' && env[1] == '\0') ? NO : YES;
}
static BOOL rdna4_buf_tex_linear_imported_enabled(void) {
    const char *env = getenv("GARNET_BUF_TEX_LINEAR_IMPORTED");
    return (env && env[0] == '1' && env[1] == '\0') ? YES : NO;
}
// A texture over a buffer (Metal's linear texture; QuartzCore's client-memory backing stores). Single-level 2D, formats of the table, Shared/Managed buffer.
// For non-DCC HOST_VISIBLE Managed dual-copy VRAM (and opt-in imported host-memory buffers via
// GARNET_BUF_TEX_LINEAR_IMPORTED=1), binds a zero-copy VK_IMAGE_TILING_LINEAR / DRM_FORMAT_MOD_LINEAR
// VkImage directly onto the buffer's backing memory (initialLayout PREINITIALIZED) when layout,
// alignment, and format support match; imported host buffers default to copy path (b) into pooled
// OPTIMAL VRAM + DCC so client backing-store teardown never stalls on synchronous GPU fence waits.
- (instancetype)initWithDevice:(id)dev descriptor:(MTLTextureDescriptor *)d buffer:(RDNA4Buffer *)b offset:(NSUInteger)off bytesPerRow:(NSUInteger)bpr error:(NSError **)err {
    if (d.textureType == MTLTextureTypeTextureBuffer) {
        self = [self initTextureBufferWithDevice:dev descriptor:d buffer:b offset:off error:err];
        if (self) _ibpr = bpr ?: _w * _fmt->bpp;
        return self;
    }
    self = [super init]; if (!self) return nil;
    #define BFAIL(code, ...) do { if (err) *err = rdna4_err(code, [NSString stringWithFormat:__VA_ARGS__]); return nil; } while (0)
    _dev = dev; _w = d.width; _h = d.height; _pf = d.pixelFormat; _usage = d.usage; _layout = VK_IMAGE_LAYOUT_UNDEFINED;
    _swz = d.swizzle;
    _opts = ((NSUInteger)d.storageMode << 4) | ((NSUInteger)d.cpuCacheMode) | ((NSUInteger)d.hazardTrackingMode << 8);
    _fmt = rdna4_fmt(_pf);
    if (!_fmt) BFAIL(120, @"pixel format %lu not supported", (unsigned long)_pf);
    if (rdna4_fmt_is_bc(_fmt)) BFAIL(120, @"block-compressed buffer-backed textures are not supported");
    if (d.textureType != MTLTextureType2D || d.depth != 1 || d.arrayLength != 1 || d.mipmapLevelCount != 1 || d.sampleCount != 1) BFAIL(121, @"only single 2D textures (no mips/array/MSAA)");
    if (![b isKindOfClass:[RDNA4Buffer class]] || ![b contents]) BFAIL(122, @"the buffer has no CPU mapping (Private storage)");
    uint32_t bpp = _fmt->bpp;
    rdna4_texture_transfer transfer;
    if (!rdna4_texture_transfer_layout(_w, _h, 1, bpp, bpr, 0, &transfer) || bpr % bpp)
        BFAIL(123, @"bytesPerRow %lu or geometry invalid for a %lu-wide %u-byte format", (unsigned long)bpr, (unsigned long)_w, bpp);
    if (off % 4 || off % bpp) BFAIL(124, @"offset %lu must be a multiple of 4 and of the pixel size", (unsigned long)off);
    uint64_t vkoff;
    if (__builtin_add_overflow([b rdna4VkOffset], (uint64_t)off, &vkoff) ||
        !rdna4nc_vk_offset_ok(vkoff, bpp, RDNA4NC_ALIGN_IMAGE)) BFAIL(124, @"buffer-backed texture Vulkan offset overflows or violates pixel alignment");
    if (!rdna4_buffer_range([b length], off, transfer.span)) BFAIL(125, @"offset %lu + %lu rows of %lu bytes exceed the %lu-byte buffer", (unsigned long)off, (unsigned long)_h, (unsigned long)bpr, (unsigned long)[b length]);
    rdna4_heap_image_plan plan;
    if (!rdna4_heap_image_plan_make(d, NO, &plan, err)) return nil;
    _fmt = plan.fmt;
    VkImageCreateInfo ic = plan.create;
    VkDeviceMemory bMem = VK_NULL_HANDLE;
    uint64_t bMemOff = 0ull, bMemCap = 0ull;
    int bBackingMt = -1;
    const BOOL isManagedDual = [b rdna4ManagedDual];
    const BOOL isImported = [b rdna4Imported];
    if (!plan.isDS &&
        garnet_buf_tex_linear_backing_ok(isManagedDual ? 1 : 0, isImported ? 1 : 0,
                                         [b rdna4HostReadOnly] ? 1 : 0,
                                         rdna4_buf_tex_linear_imported_enabled() ? 1 : 0) &&
        rdna4_buf_tex_linear_enabled() &&
        [b rdna4BackingVkMemory:&bMem offset:&bMemOff size:&bMemCap memType:&bBackingMt]) {
        const int noCpuAccess = (bBackingMt < 0 || (uint32_t)bBackingMt >= RDNA4R.mp.memoryTypeCount ||
            (RDNA4R.mp.memoryTypes[bBackingMt].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) == 0u) ? 1 : 0;
        if (!noCpuAccess) {
        VkExternalMemoryImageCreateInfo emi = {
            .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
        };
        VkImageCreateInfo lic = ic;
        lic.pNext = isImported ? &emi : NULL;
        lic.tiling = VK_IMAGE_TILING_LINEAR;
        lic.initialLayout = VK_IMAGE_LAYOUT_PREINITIALIZED;
        lic.flags |= VK_IMAGE_CREATE_ALIAS_BIT;
        VkImageFormatProperties ifp = {0};
        VkResult qr = vkGetPhysicalDeviceImageFormatProperties
            ? vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, lic.format, lic.imageType, VK_IMAGE_TILING_LINEAR, lic.usage, lic.flags, &ifp)
            : VK_SUCCESS;
        if (qr != VK_SUCCESS && !(_usage & MTLTextureUsageRenderTarget) &&
            (lic.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))) {
            lic.usage &= ~(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT);
            qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, lic.format, lic.imageType, VK_IMAGE_TILING_LINEAR, lic.usage, lic.flags, &ifp);
        }
        if (qr != VK_SUCCESS && !(_usage & MTLTextureUsagePixelFormatView) &&
            !(lic.flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) && (lic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
            lic.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            qr = vkGetPhysicalDeviceImageFormatProperties(RDNA4R.pd, lic.format, lic.imageType, VK_IMAGE_TILING_LINEAR, lic.usage, lic.flags, &ifp);
        }
        VkImage li = VK_NULL_HANDLE;
        if (qr == VK_SUCCESS && vkCreateImage(RDNA4R.dev, &lic, NULL, &li) == VK_SUCCESS && li != VK_NULL_HANDLE) {
            VkImageSubresource sr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
            VkSubresourceLayout sl = {0};
            VkMemoryRequirements mr = {0};
            vkGetImageSubresourceLayout(RDNA4R.dev, li, &sr, &sl);
            vkGetImageMemoryRequirements(RDNA4R.dev, li, &mr);
            if ((sl.rowPitch != bpr || sl.offset != 0) &&
                rdna4p_explicit_pitch_reason(bpr, _w, bpp, (size_t)sl.rowPitch,
                                             lic.flags & ~VK_IMAGE_CREATE_ALIAS_BIT,
                                             lic.mipLevels, lic.arrayLayers, (uint32_t)lic.samples,
                                             RDNA4R.drmModExt) == RDNA4P_EXPLICIT_TRY &&
                vkGetPhysicalDeviceImageFormatProperties2) {
                VkPhysicalDeviceImageDrmFormatModifierInfoEXT modifierQuery = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_DRM_FORMAT_MODIFIER_INFO_EXT,
                    .drmFormatModifier = 0,
                    .sharingMode = lic.sharingMode,
                    .queueFamilyIndexCount = lic.queueFamilyIndexCount,
                    .pQueueFamilyIndices = lic.pQueueFamilyIndices };
                VkPhysicalDeviceImageFormatInfo2 formatQuery = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,
                    .pNext = &modifierQuery, .format = lic.format, .type = lic.imageType,
                    .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT, .usage = lic.usage, .flags = lic.flags };
                VkImageFormatProperties2 formatProps = { .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2 };
                VkResult mqr = vkGetPhysicalDeviceImageFormatProperties2(RDNA4R.pd, &formatQuery, &formatProps);
                if (mqr != VK_SUCCESS && !(_usage & MTLTextureUsagePixelFormatView) &&
                    !(lic.flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT) &&
                    (lic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) {
                    lic.flags &= ~VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
                    formatQuery.flags = lic.flags;
                    mqr = vkGetPhysicalDeviceImageFormatProperties2(RDNA4R.pd, &formatQuery, &formatProps);
                }
                vkDestroyImage(RDNA4R.dev, li, NULL);
                li = VK_NULL_HANDLE;
                if (mqr == VK_SUCCESS) {
                    VkSubresourceLayout planeLayout = { .offset = 0, .size = 0, .rowPitch = bpr };
                    VkImageDrmFormatModifierExplicitCreateInfoEXT modifierInfo = {
                        .sType = VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
                        .pNext = isImported ? &emi : NULL,
                        .drmFormatModifier = 0, .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &planeLayout };
                    VkImageCreateInfo explicitIc = lic;
                    explicitIc.pNext = &modifierInfo;
                    explicitIc.tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT;
                    if (vkCreateImage(RDNA4R.dev, &explicitIc, NULL, &li) == VK_SUCCESS && li != VK_NULL_HANDLE) {
                        VkImageSubresource explicitSr = { VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0 };
                        vkGetImageSubresourceLayout(RDNA4R.dev, li, &explicitSr, &sl);
                        vkGetImageMemoryRequirements(RDNA4R.dev, li, &mr);
                    }
                }
            }
            const BOOL hostBaseAligned = !isImported || mr.alignment <= 1ull ||
                ((((uintptr_t)[b contents] - (uintptr_t)[b rdna4VkOffset]) % (uintptr_t)mr.alignment) == 0);
            if (li != VK_NULL_HANDLE && hostBaseAligned &&
                garnet_buf_tex_linear_eligible_ex(1, noCpuAccess, 0, rdna4_fmt_is_bc(_fmt) ? 1 : 0, 0, 1,
                                                  lic.mipLevels, lic.arrayLayers, (uint32_t)lic.samples,
                                                  (uint64_t)bpr, (uint64_t)sl.rowPitch, (uint64_t)sl.offset,
                                                  bBackingMt, mr.memoryTypeBits, bMemOff, bMemCap, (uint64_t)off,
                                                  (uint64_t)mr.alignment, (uint64_t)RDNA4R.lim.bufferImageGranularity,
                                                  (uint64_t)mr.size) &&
                vkBindImageMemory(RDNA4R.dev, li, bMem, (VkDeviceSize)(bMemOff + (uint64_t)off)) == VK_SUCCESS) {
                _img = li;
                _bufLinear = YES;
                _layout = VK_IMAGE_LAYOUT_PREINITIALIZED;
                _imageFlags = lic.flags;
                _vkUsage = lic.usage;
                _hasStorageUsage = (lic.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
                _size = (NSUInteger)mr.size;
                _acct = 0;
                [b rdna4MarkLinearTexAlias];
            } else if (li != VK_NULL_HANDLE) {
                vkDestroyImage(RDNA4R.dev, li, NULL);
            }
        }
        }
    }
    if (!_bufLinear) {
        uint32_t bufFmtListU32[2] = { 0, 0 };
        const uint32_t bufFmtListCnt = (!plan.isDS && !ic.pNext &&
            (ic.flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) &&
            !(ic.flags & VK_IMAGE_CREATE_EXTENDED_USAGE_BIT))
            ? garnet_ios_opt_image_format_list((uint32_t)ic.format,
                                               (_usage & MTLTextureUsagePixelFormatView) ? 1 : 0,
                                               (ic.usage & VK_IMAGE_USAGE_STORAGE_BIT) ? 1 : 0,
                                               0, bufFmtListU32, NULL, NULL)
            : 0u;
        const VkFormat bufVkFmtList[2] = { (VkFormat)bufFmtListU32[0], (VkFormat)bufFmtListU32[1] };
        VkImageFormatListCreateInfo bufFlci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
            .viewFormatCount = bufFmtListCnt,
            .pViewFormats = bufVkFmtList,
        };
        if (bufFmtListCnt == 2u) ic.pNext = &bufFlci;
        _imageFlags = ic.flags;
        _vkUsage = ic.usage;
        _hasStorageUsage = (ic.usage & VK_IMAGE_USAGE_STORAGE_BIT) != 0;
        VkResult r = vkCreateImage(RDNA4R.dev, &ic, NULL, &_img);
        if (r != VK_SUCCESS) { _img = VK_NULL_HANDLE; BFAIL(126, @"vkCreateImage = %d", r); }
        VkMemoryRequirements mr; vkGetImageMemoryRequirements(RDNA4R.dev, _img, &mr);
        int mt = rdna4_find_mem(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt < 0) BFAIL(127, @"no device-local memory type");
        VkMemoryAllocateInfo ma = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
        if (RDNA4P.on) {   // P1
            r = rdna4_mem_alloc((uint32_t)mt, mr, NO, NO, VK_NULL_HANDLE, _img, &_pm);
            if (r != VK_SUCCESS) BFAIL(128, @"vkAllocateMemory = %d (pool)", r);
            _pooled = YES; _size = (NSUInteger)mr.size; _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
            r = vkBindImageMemory(RDNA4R.dev, _img, _pm.mem, _pm.off);
            if (r != VK_SUCCESS) BFAIL(129, @"vkBindImageMemory = %d (pool, offset %llu)", r, (unsigned long long)_pm.off);
        } else {
        r = vkAllocateMemory(RDNA4R.dev, &ma, NULL, &_mem);
        if (r != VK_SUCCESS) { _mem = VK_NULL_HANDLE; BFAIL(128, @"vkAllocateMemory = %d", r); }
        _size = (NSUInteger)mr.size; _acct = mr.size; atomic_fetch_add(&rdna4_alloc_total, _acct);
        r = vkBindImageMemory(RDNA4R.dev, _img, _mem, 0);
        if (r != VK_SUCCESS) BFAIL(129, @"vkBindImageMemory = %d", r);
        }
    }
    _levels = 1; _depth = 1;
    VkComponentMapping bcm = rdna4_view_map(_fmt, _swz); _viewSwz = !rdna4_is_identity_map(&bcm);
    VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = _img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = _fmt->vk, .components = bcm, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    VkResult vr = rdna4_create_image_view(&vc, _vkUsage, _imageFlags, _fmt, &_view);
    if (vr != VK_SUCCESS) BFAIL(130, @"vkCreateImageView = %d", vr);
    _hostBuf = b; _hoff = off; _ibase = (uint8_t *)[b contents] + off; _ibpr = bpr;
    RDNA4LOG("RDNA4Texture %p: %lux%lu pf %lu over buffer %p offset %lu bytesPerRow %lu (%s memory; %s)", (__bridge void *)self, (unsigned long)_w, (unsigned long)_h, (unsigned long)_pf,
           (__bridge void *)b, (unsigned long)off, (unsigned long)bpr, isImported ? "client" : "bundle",
           _bufLinear ? (isImported ? "linear host alias" : "linear VRAM alias") : "copy path b");
    #undef BFAIL
    return self;
}
- (BOOL)rdna4IsDisp { return _root ? [_root rdna4IsDisp] : _disp; }
- (const uint8_t *)rdna4IBase { return _root ? [_root rdna4IBase] : _ibase; }
- (IOSurfaceRef)rdna4IOSRef { return _root ? [_root rdna4IOSRef] : (_iosNoBase ? NULL : _ios); }   // P4: a base-less texture is not an IOSurface-coherent texture (sid tracking, CRC)
- (VkBuffer)rdna4DispBuf { return _root ? [_root rdna4DispBuf] : _ibuf; }
- (BOOL)rdna4DispImgOnly { return _root ? [_root rdna4DispImgOnly] : (_disp && _iosNoBase && !_ibuf); }
- (unsigned)rdna4DispSid { return _root ? [_root rdna4DispSid] : ((_disp && _ios) ? (unsigned)IOSurfaceGetID(_ios) : 0); }
- (BOOL)rdna4IsIOS { return _root ? [_root rdna4IsIOS] : ((_ios != NULL && !_iosNoBase) || (_hostBuf != nil && !_texel && !_bufLinear)); }
- (BOOL)rdna4BufLinear { return _root ? [_root rdna4BufLinear] : _bufLinear; }
- (NSUInteger)rdna4IOSOffset { return _root ? [_root rdna4IOSOffset] : (_hostBuf ? [_hostBuf rdna4VkOffset] + _hoff : _ioff); }
- (IOSurfaceRef)rdna4UCSurface { return _root ? [_root rdna4UCSurface] : _ios; }
- (void)rdna4AliasKey:(uint32_t *)sid off:(uint64_t *)off {
    if (_root) { [_root rdna4AliasKey:sid off:off]; return; }
    if (_hostBuf) { *sid = 0; *off = (uint64_t)(uintptr_t)[_hostBuf contents] + (uint64_t)_hoff; }
    else { *sid = _ios ? (uint32_t)IOSurfaceGetID(_ios) : 0; *off = (uint64_t)_ioff; }
}
- (BOOL)rdna4HostReadOnly { return _root ? [_root rdna4HostReadOnly] : (_hostReadOnly || [_hostBuf rdna4HostReadOnly]); }
- (BOOL)rdna4IOSLinear { return _root ? [_root rdna4IOSLinear] : _iosLinear; }
- (BOOL)rdna4IOSLinearNeedsInit {
    if (!_iosLinear || _iosLinearSubmitted) return NO;
    if (_iosLinearCached && _img && rdna4_linimg_is_inited(_img)) {
        _iosLinearSubmitted = YES;
        _layout = VK_IMAGE_LAYOUT_GENERAL;
        return NO;
    }
    return YES;
}
- (void)rdna4IOSLinearDidSubmit { _iosLinearSubmitted = YES; if (_iosLinearCached && _img) rdna4_linimg_mark_inited(_img); }
- (BOOL)rdna4VramSurfCached { return _root ? [_root rdna4VramSurfCached] : _vramSurfCached; }
- (uint64_t)rdna4VramSurfId { return _root ? [_root rdna4VramSurfId] : _vramSurfId; }
- (uint64_t)rdna4PathBSeedState { return _root ? [_root rdna4PathBSeedState] : atomic_load_explicit(&_pathBSeedState, memory_order_acquire); }
- (void)rdna4PathBSetSeed:(uint32_t)seed {
    if (_root) { [_root rdna4PathBSetSeed:seed]; return; }
    atomic_store_explicit(&_pathBSeedState, garnet_vs_pathb_pack(seed), memory_order_release);
}
- (void)rdna4PathBInvalidate {
    if (_root) { [_root rdna4PathBInvalidate]; return; }
    atomic_store_explicit(&_pathBSeedState, 0ULL, memory_order_release);
}
- (VkBuffer)rdna4IOSBuffer { return _root ? [_root rdna4IOSBuffer] : (_hostBuf ? [_hostBuf vkBuffer] : _ibuf); }
- (size_t)rdna4IOSBytesPerRow { return _root ? [_root rdna4IOSBytesPerRow] : _ibpr; }
// 11e CPU access. Shared and Managed textures accept replaceRegion:/getBytes: (Managed has no separate CPU copy here: both are the one
// DEVICE_LOCAL image reached through a host-visible staging buffer + a one-shot copy that is WAITED, so the data is in place when the call
// returns). Private textures are REFUSED (Metal does not allow CPU access to them): there is no NSError channel in these selectors, so the
// refusal is an RDNA4LOG line and a no-op. Rows are re-packed tightly into the staging buffer, so any bytesPerRow is accepted.
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
static BOOL rdna4_hic_ensure_layout(RDNA4Texture *tex, VkImageLayout *outLay) {
    if (!tex || !outLay || !RDNA4R.hostImageCopy || !RDNA4R.transitionImageLayout) return NO;
    [tex waitUntilComplete];
    VkImageLayout cur = [tex layout];
    if (cur == VK_IMAGE_LAYOUT_UNDEFINED || cur == VK_IMAGE_LAYOUT_PREINITIALIZED) {
        const VkHostImageLayoutTransitionInfoEXT ti = {
            .sType = VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO_EXT,
            .image = [tex vkImage],
            .oldLayout = cur,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .subresourceRange = { rdna4dp_barrier_aspect([tex rdna4Aspects]), 0u, [tex rdna4Levels], 0u, [tex rdna4ImageLayers] },
        };
        const VkResult vr = RDNA4R.transitionImageLayout(RDNA4R.dev, 1u, &ti);
        if (vr != VK_SUCCESS) return NO;
        [tex setLayout:VK_IMAGE_LAYOUT_GENERAL];
        cur = VK_IMAGE_LAYOUT_GENERAL;
    }
    *outLay = cur;
    return YES;
}
#endif

- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl slice:(NSUInteger)slice withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi {
    if (!bytes) { RDNA4LOG_WARN("replaceRegion: NULL bytes; refused"); return; }
    if ([self rdna4HostReadOnly]) { RDNA4LOG_WARN("replaceRegion: read-only backing; CPU write refused"); return; }
    if (!rdna4_region_ok(self, r, lvl, slice, "replaceRegion")) return;
    BOOL bc = rdna4_fmt_is_bc(_fmt);
    NSUInteger bw = bc ? (r.size.width + 3) / 4 : r.size.width;
    NSUInteger bh = bc ? (r.size.height + 3) / 4 : r.size.height;
    NSUInteger rowBytes = 0;
    if (__builtin_mul_overflow(bw, (NSUInteger)_fmt->bpp, &rowBytes)) return;
    if ((_is1D || _texel) && bpr < rowBytes) bpr = rowBytes;
    rdna4_texture_transfer transfer;
    if (!rdna4_texture_transfer_layout(bw, bh, r.size.depth,
            _fmt->bpp, bpr, bpi, &transfer) ||
        !rdna4_texture_transfer_pointer(bytes, transfer.span)) {
        RDNA4LOG_WARN("replaceRegion: CPU row/image layout is too small or overflows; refused"); return;
    }
    if (_texel) {
        if (![_hostBuf contents]) { RDNA4LOG_WARN("replaceRegion: Private texture buffer; refused"); return; }
        memcpy((uint8_t *)[_hostBuf contents] + _hoff + r.origin.x * _fmt->bpp, bytes, rowBytes);
        if ([_hostBuf rdna4ManagedDual])
            [_hostBuf didModifyRange:NSMakeRange(_hoff + r.origin.x * _fmt->bpp, rowBytes)];
        return;
    }
    if ([self rdna4IsIOS] || [self rdna4BufLinear]) {   // 11h.6: the IOSurface (or buffer) memory IS the CPU copy; path b re-uploads at first use, Managed dual-copy uploads via didModifyRange:
        if ([self rdna4VramSurfCached]) {
            const uint64_t vsId = [self rdna4VramSurfId];
            const BOOL fullRegion = (r.origin.x == 0 && r.origin.y == 0 && r.size.width == _w && r.size.height == _h);
            if (!fullRegion) (void)rdna4_vs_flush_entry_sync(vsId);
            else rdna4_vs_wait_flush_done(vsId);
        }
        uint8_t *base = (uint8_t *)[self rdna4IBase]; size_t stride = [self rdna4IOSBytesPerRow];
        for (NSUInteger y = 0; y < r.size.height; y++) memcpy(base + (r.origin.y + y) * stride + r.origin.x * _fmt->bpp, (const uint8_t *)bytes + y * bpr, rowBytes);
        id tb = [self buffer];
        if ([tb isKindOfClass:[RDNA4Buffer class]] && [(RDNA4Buffer *)tb rdna4ManagedDual] && r.size.height > 0 && rowBytes > 0) {
            const NSUInteger dirtyStart = [self bufferOffset] + r.origin.y * stride + r.origin.x * _fmt->bpp;
            const NSUInteger dirtyLen = (r.size.height - 1u) * stride + rowBytes;
            [(RDNA4Buffer *)tb didModifyRange:NSMakeRange(dirtyStart, dirtyLen)];
        }
        if ([self rdna4VramSurfCached]) rdna4_vs_invalidate_cpu([self rdna4VramSurfId]);
        [self rdna4PathBInvalidate];
        RDNA4LOGR("replaceRegion: %lux%lu into the IOSurface memory", (unsigned long)r.size.width, (unsigned long)r.size.height); return;
    }
    if ([self storageMode] == MTLStorageModePrivate) { RDNA4LOG_WARN("replaceRegion: texture %p is Private: CPU access refused (no NSError channel; no-op)", (__bridge void *)self); return; }
    const VkImageAspectFlags copyAsp = (VkImageAspectFlags)[self rdna4CopyAspect];
    if (!copyAsp) { RDNA4LOG_WARN("replaceRegion: combined depth+stencil CPU transfer unsupported; refused"); return; }
    const uint32_t copyMip = [self rdna4MipLevel:lvl];
    const uint32_t copyLayer = [self rdna4Slice:slice];
    NSUInteger nz = r.size.depth;
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    if (garnet_radv_v021_hic_should_use_write([self rdna4HostTransferEnabled] ? 1 : 0,
                                              RDNA4R.hostImageCopy ? 1 : 0,
                                              (uint64_t)transfer.packed_bytes)) {
        uint32_t memRowLen = 0u, memImgH = 0u;
        uint64_t hicPacked = 0ull;
        if (garnet_radv_v021_hic_compute_memory_strides(
                (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)nz,
                _fmt->bpp, bc ? 1 : 0, (uint64_t)bpr, (uint64_t)bpi,
                &memRowLen, &memImgH, &hicPacked)) {
            VkImageLayout curLay = VK_IMAGE_LAYOUT_UNDEFINED;
            if (rdna4_hic_ensure_layout(self, &curLay)) {
                const VkMemoryToImageCopyEXT region = {
                    .sType = VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY_EXT,
                    .pHostPointer = bytes,
                    .memoryRowLength = memRowLen,
                    .memoryImageHeight = memImgH,
                    .imageSubresource = { copyAsp, copyMip, copyLayer, 1u },
                    .imageOffset = { (int32_t)r.origin.x, (int32_t)r.origin.y, (int32_t)r.origin.z },
                    .imageExtent = { (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)nz },
                };
                const VkCopyMemoryToImageInfoEXT info = {
                    .sType = VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO_EXT,
                    .dstImage = [self vkImage],
                    .dstImageLayout = curLay,
                    .regionCount = 1u,
                    .pRegions = &region,
                };
                const VkResult hvr = RDNA4R.copyMemoryToImage(RDNA4R.dev, &info);
                if (hvr == VK_SUCCESS) {
                    [self rdna4SetLastWriterWasGfxAttachment:NO];
                    RDNA4LOGR("replaceRegion(HIC): %lux%lux%lu at %lu,%lu,%lu level %lu (%llu B): ok",
                              (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)nz,
                              (unsigned long)r.origin.x, (unsigned long)r.origin.y, (unsigned long)r.origin.z,
                              (unsigned long)lvl, (unsigned long long)hicPacked);
                    return;
                }
                RDNA4LOG_WARN("replaceRegion(HIC): vkCopyMemoryToImageEXT = %d; falling back to staging", hvr);
            }
        }
    }
#endif
    NSError *err = nil;
    NSUInteger opts = MTLResourceStorageModeShared | RDNA4_OPT_NOZERO;
    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:_dev length:transfer.packed_bytes options:opts error:&err];
    if (!stg) { RDNA4LOG_ERR("replaceRegion: staging buffer failed: %s", err.localizedDescription.UTF8String); return; }
    for (NSUInteger z = 0; z < nz; z++) for (NSUInteger y = 0; y < bh; y++)
        memcpy((uint8_t *)[stg contents] + (z * bh + y) * rowBytes, (const uint8_t *)bytes + z * bpi + y * bpr, rowBytes);
    BOOL ok = rdna4_oneshot(&err, ^(VkCommandBuffer cmd) {
        const VkImageLayout dstLay = rdna4_use_layout(self, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkImageLayout postLay = rdna4_use_layout(self, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        if ([self layout] == dstLay) rdna4_full_barrier(cmd);
        rdna4_tex_to(cmd, self, dstLay);
        VkBufferImageCopy bic = { .bufferOffset = [stg rdna4VkOffset], .bufferRowLength = 0, .bufferImageHeight = 0,
            .imageSubresource = { copyAsp, copyMip, copyLayer, 1 }, .imageOffset = { (int32_t)r.origin.x, (int32_t)r.origin.y, (int32_t)r.origin.z },
            .imageExtent = { (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)nz } };
        vkCmdCopyBufferToImage(cmd, [stg vkBuffer], [self vkImage], dstLay, 1, &bic);
        rdna4_tex_to(cmd, self, postLay);
        if (dstLay == postLay) rdna4_full_barrier(cmd);
        [self rdna4SetLastWriterWasGfxAttachment:NO];
    }, NULL);
    RDNA4LOGR("replaceRegion: %lux%lux%lu at %lu,%lu,%lu level %lu (%s, storageMode %lu): %s", (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)nz, (unsigned long)r.origin.x,
           (unsigned long)r.origin.y, (unsigned long)r.origin.z, (unsigned long)lvl, ok ? "uploaded" : "FAILED", (unsigned long)[self storageMode], ok ? "ok" : err.localizedDescription.UTF8String);
}
- (void)replaceRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl withBytes:(const void *)bytes bytesPerRow:(NSUInteger)bpr {
    NSUInteger bpi = 0;
    NSUInteger bh = rdna4_fmt_is_bc(_fmt) ? (r.size.height + 3) / 4 : r.size.height;
    if (r.size.depth > 1 && __builtin_mul_overflow(bpr, bh, &bpi)) {
        RDNA4LOG_WARN("replaceRegion: image stride overflows; refused"); return;
    }
    [self replaceRegion:r mipmapLevel:lvl slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:bpi];
}
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr bytesPerImage:(NSUInteger)bpi fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl slice:(NSUInteger)slice {
    if (!dst) { RDNA4LOG_WARN("getBytes: NULL destination; refused"); return; }
    if (!rdna4_region_ok(self, r, lvl, slice, "getBytes")) return;
    BOOL bc = rdna4_fmt_is_bc(_fmt);
    NSUInteger bw = bc ? (r.size.width + 3) / 4 : r.size.width;
    NSUInteger bh = bc ? (r.size.height + 3) / 4 : r.size.height;
    NSUInteger rowBytes = 0;
    if (__builtin_mul_overflow(bw, (NSUInteger)_fmt->bpp, &rowBytes)) return;
    if ((_is1D || _texel) && bpr < rowBytes) bpr = rowBytes;
    rdna4_texture_transfer transfer;
    if (!rdna4_texture_transfer_layout(bw, bh, r.size.depth,
            _fmt->bpp, bpr, bpi, &transfer) ||
        !rdna4_texture_transfer_pointer(dst, transfer.span)) {
        RDNA4LOG_WARN("getBytes: CPU row/image layout is too small or overflows; refused"); return;
    }
    if (_texel) {
        if (![_hostBuf contents]) { RDNA4LOG_WARN("getBytes: Private texture buffer; refused"); return; }
        memcpy(dst, (const uint8_t *)[_hostBuf contents] + _hoff + r.origin.x * _fmt->bpp, rowBytes);
        return;
    }
    if ([self rdna4IsIOS] || [self rdna4BufLinear]) {   // 11h.6: contents are current in the IOSurface / buffer memory once the writing command buffer has completed (or synchronizeResource: for Managed)
        if ([self rdna4VramSurfCached]) rdna4_vs_flush_entry_sync([self rdna4VramSurfId]);
        const uint8_t *base = [self rdna4IBase]; size_t stride = [self rdna4IOSBytesPerRow];
        for (NSUInteger y = 0; y < r.size.height; y++) memcpy((uint8_t *)dst + y * bpr, base + (r.origin.y + y) * stride + r.origin.x * _fmt->bpp, rowBytes);
        return;
    }
    if ([self storageMode] == MTLStorageModePrivate) { RDNA4LOG_WARN("getBytes: texture %p is Private: CPU access refused (no NSError channel; no-op)", (__bridge void *)self); return; }
    const VkImageAspectFlags copyAsp = (VkImageAspectFlags)[self rdna4CopyAspect];
    if (!copyAsp) { RDNA4LOG_WARN("getBytes: combined depth+stencil CPU transfer unsupported; refused"); return; }
    const uint32_t copyMip = [self rdna4MipLevel:lvl];
    const uint32_t copyLayer = [self rdna4Slice:slice];
    NSUInteger nz = r.size.depth;
#ifdef VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME
    if (garnet_radv_v021_hic_should_use_read([self rdna4HostTransferEnabled] ? 1 : 0,
                                             RDNA4R.hostImageCopy ? 1 : 0,
                                             (uint64_t)transfer.packed_bytes,
                                             RDNA4R.hicReadMaxBytes)) {
        uint32_t memRowLen = 0u, memImgH = 0u;
        uint64_t hicPacked = 0ull;
        if (garnet_radv_v021_hic_compute_memory_strides(
                (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)nz,
                _fmt->bpp, bc ? 1 : 0, (uint64_t)bpr, (uint64_t)bpi,
                &memRowLen, &memImgH, &hicPacked)) {
            VkImageLayout curLay = VK_IMAGE_LAYOUT_UNDEFINED;
            if (rdna4_hic_ensure_layout(self, &curLay)) {
                const VkImageToMemoryCopyEXT region = {
                    .sType = VK_STRUCTURE_TYPE_IMAGE_TO_MEMORY_COPY_EXT,
                    .pHostPointer = dst,
                    .memoryRowLength = memRowLen,
                    .memoryImageHeight = memImgH,
                    .imageSubresource = { copyAsp, copyMip, copyLayer, 1u },
                    .imageOffset = { (int32_t)r.origin.x, (int32_t)r.origin.y, (int32_t)r.origin.z },
                    .imageExtent = { (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)nz },
                };
                const VkCopyImageToMemoryInfoEXT info = {
                    .sType = VK_STRUCTURE_TYPE_COPY_IMAGE_TO_MEMORY_INFO_EXT,
                    .srcImage = [self vkImage],
                    .srcImageLayout = curLay,
                    .regionCount = 1u,
                    .pRegions = &region,
                };
                const VkResult hvr = RDNA4R.copyImageToMemory(RDNA4R.dev, &info);
                if (hvr == VK_SUCCESS) {
                    [self rdna4SetLastWriterWasGfxAttachment:NO];
                    RDNA4LOGR("getBytes(HIC): %lux%lux%lu level %lu (%llu B): ok",
                              (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)nz,
                              (unsigned long)lvl, (unsigned long long)hicPacked);
                    return;
                }
                RDNA4LOG_WARN("getBytes(HIC): vkCopyImageToMemoryEXT = %d; falling back to GPU DMA", hvr);
            }
        }
    }
#endif
    NSError *err = nil;
    RDNA4Buffer *stg = [[RDNA4Buffer alloc] initWithDevice:_dev length:transfer.packed_bytes options:(MTLResourceStorageModeShared | RDNA4_OPT_NOZERO) error:&err];
    if (!stg) { RDNA4LOG_ERR("getBytes: staging buffer failed: %s", err.localizedDescription.UTF8String); return; }
    VkImageLayout was = [self layout];
    BOOL ok = rdna4_oneshot(&err, ^(VkCommandBuffer cmd) {
        const VkImageLayout srcLay = rdna4_use_layout(self, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        if ([self layout] == srcLay) rdna4_full_barrier(cmd);
        rdna4_tex_to(cmd, self, srcLay);
        VkBufferImageCopy bic = { .bufferOffset = [stg rdna4VkOffset], .imageSubresource = { copyAsp, copyMip, copyLayer, 1 }, .imageOffset = { (int32_t)r.origin.x, (int32_t)r.origin.y, (int32_t)r.origin.z },
            .imageExtent = { (uint32_t)r.size.width, (uint32_t)r.size.height, (uint32_t)nz } };
        vkCmdCopyImageToBuffer(cmd, [self vkImage], srcLay, [stg vkBuffer], 1, &bic);
        VkMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT };
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
        if (was != VK_IMAGE_LAYOUT_UNDEFINED) rdna4_tex_to(cmd, self, was);
        [self rdna4SetLastWriterWasGfxAttachment:NO];
    }, NULL);
    if (ok) for (NSUInteger z = 0; z < nz; z++) for (NSUInteger y = 0; y < bh; y++)
        memcpy((uint8_t *)dst + z * bpi + y * bpr, (const uint8_t *)[stg contents] + (z * bh + y) * rowBytes, rowBytes);
    RDNA4LOGR("getBytes: %lux%lux%lu level %lu: %s", (unsigned long)r.size.width, (unsigned long)r.size.height, (unsigned long)nz, (unsigned long)lvl, ok ? "ok" : err.localizedDescription.UTF8String);
}
- (void)getBytes:(void *)dst bytesPerRow:(NSUInteger)bpr fromRegion:(MTLRegion)r mipmapLevel:(NSUInteger)lvl {
    NSUInteger bpi = 0;
    NSUInteger bh = rdna4_fmt_is_bc(_fmt) ? (r.size.height + 3) / 4 : r.size.height;
    if (r.size.depth > 1 && __builtin_mul_overflow(bpr, bh, &bpi)) {
        RDNA4LOG_WARN("getBytes: image stride overflows; refused"); return;
    }
    [self getBytes:dst bytesPerRow:bpr bytesPerImage:bpi fromRegion:r mipmapLevel:lvl slice:0];
}
- (VkImage)vkImage { return _root ? [_root vkImage] : (_hpBacking ? [_hpBacking image] : _img); }
- (VkImageView)vkView { return _view; }
- (uint32_t)rdna4Layers { return rdna4td_nlayers((unsigned)_layers); }
- (uint32_t)rdna4ImageLayers { return _root ? [_root rdna4ImageLayers] : rdna4td_nlayers((unsigned)_layers); }
- (uint32_t)rdna4Levels { return _root ? [_root rdna4Levels] : (uint32_t)(_levels ? _levels : 1); }
- (uint32_t)rdna4MipLevel:(NSUInteger)level { return _baseLevel + (uint32_t)level; }
- (uint32_t)rdna4Slice:(NSUInteger)slice { return rdna4td_base_layer(_is3D, (NSUInteger)_baseSlice + slice); }
- (unsigned)rdna4Aspects { return rdna4dp_barrier_aspect(_root ? [_root rdna4Aspects] : _aspects); }
- (BOOL)rdna4IsDS { return (_root ? [_root rdna4Aspects] : _aspects) != 0 && (_root ? [_root rdna4Aspects] : _aspects) != RDNA4DP_ASP_COLOR; }
- (BOOL)rdna4IsUInt { return _fmt != NULL && (_fmt->flags & RDNA4F_UINT) != 0; }
- (BOOL)rdna4IsSInt { return _fmt != NULL && (_fmt->flags & RDNA4F_SINT) != 0; }
- (unsigned)rdna4UIntBits { unsigned rgb = 16, a = 16; rdna4_int_bits(_pf, &rgb, &a); return rgb; }
- (void)rdna4IntBitsRGB:(unsigned *)rgb alpha:(unsigned *)alpha { unsigned r = 16, a = 16; rdna4_int_bits(_pf, &r, &a); if (rgb) *rgb = r; if (alpha) *alpha = a; }
- (BOOL)rdna4IsView { return _root != nil; }
- (NSUInteger)rdna4Samples { return _root ? [_root rdna4Samples] : (_samples ? _samples : 1); }
- (unsigned)rdna4CopyAspect { return [self rdna4IsDS] ? rdna4dp_copy_aspect([self rdna4Aspects]) : RDNA4DP_ASP_COLOR; }
- (VkFormat)vkFormat { return _fmt->vk; }
- (uint32_t)bytesPerPixel { return _fmt->bpp; }
- (VkImageLayout)layout { return _root ? [_root layout] : _iosLinear ? VK_IMAGE_LAYOUT_GENERAL : _vramSurfCached ? rdna4_vs_get_layout(_vramSurfId) : _layout; }
- (void)setLayout:(VkImageLayout)l { if (_root) [_root setLayout:l]; else if (_vramSurfCached) rdna4_vs_set_layout(_vramSurfId, l); else if (!_iosLinear) _layout = l; }
- (BOOL)rdna4LastWriterWasGfxAttachment {
    RDNA4Texture *root = [self rdna4ImageRoot];
    return atomic_load_explicit(&root->_lastWriterWasGfxAttachment, memory_order_acquire) != 0;
}
- (void)rdna4SetLastWriterWasGfxAttachment:(BOOL)written {
    RDNA4Texture *root = [self rdna4ImageRoot];
    atomic_store_explicit(&root->_lastWriterWasGfxAttachment, written ? 1u : 0u, memory_order_release);
}
- (BOOL)rdna4HostTransferEnabled {
    RDNA4Texture *root = [self rdna4ImageRoot];
    return root->_hostTransferEnabled && _fmt && root->_fmt && _fmt->vk == root->_fmt->vk;
}
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (MTLTextureType)textureType { return _texel ? MTLTextureTypeTextureBuffer : (MTLTextureType)rdna4td_mtl_type(_tdk); }
- (MTLPixelFormat)pixelFormat { return _pf; }
- (NSUInteger)width { return _w; }
- (NSUInteger)height { return _h; }
- (NSUInteger)depth { return _is3D ? _depth : 1; }
- (NSUInteger)mipmapLevelCount { return _levels ? _levels : 1; }
- (NSUInteger)sampleCount { return [self rdna4Samples]; }
- (NSUInteger)arrayLength { return rdna4td_array_length(_tdk, (unsigned)_layers); }
- (NSUInteger)usage { return _usage; }
- (BOOL)isFramebufferOnly { return NO; }
- (NSUInteger)firstMipmapInTail {
    if (!_root) return 0;
    RDNA4Texture *root = [self rdna4ImageRoot];
    if (![root isSparse]) return 0;
    NSUInteger rootFirst = [root firstMipmapInTail];
    if (_baseLevel >= rootFirst) return 0;
    NSUInteger rel = rootFirst - _baseLevel;
    NSUInteger lv = [self mipmapLevelCount];
    return rel < lv ? rel : lv;
}
- (NSUInteger)tailSizeInBytes {
    if (!_root) return 0;
    RDNA4Texture *root = [self rdna4ImageRoot];
    if (![root isSparse]) return 0;
    NSUInteger rootFirst = [root firstMipmapInTail];
    return (_baseLevel + [self mipmapLevelCount] > rootFirst) ? [root tailSizeInBytes] : 0;
}
- (BOOL)isSparse { return _root ? [[self rdna4ImageRoot] isSparse] : NO; }
- (BOOL)allowGPUOptimizedContents { return YES; }
- (id)parentTexture { return _root; }
- (NSUInteger)parentRelativeLevel { return _root ? _baseLevel - _root->_baseLevel : 0; }
- (NSUInteger)parentRelativeSlice { return _parentSlice; }
- (id)buffer { return _root ? [_root buffer] : (_texelOwnedBuffer ? nil : _hostBuf); }
- (NSUInteger)bufferOffset { return _root ? [_root bufferOffset] : _hoff; }
- (NSUInteger)bufferBytesPerRow { return _root ? [_root bufferBytesPerRow] : (_hostBuf ? _ibpr : 0); }
- (IOSurfaceRef)iosurface { return _root ? [_root iosurface] : _ios; }
- (NSUInteger)iosurfacePlane { return _root ? [_root iosurfacePlane] : _iosPlane; }
- (NSUInteger)allocatedSize { return _hpHeap ? _hpSize : (_root ? [_root allocatedSize] : _size); }
- (NSUInteger)resourceOptions { return _opts; }
- (MTLStorageMode)storageMode { return (MTLStorageMode)((_opts >> 4) & 0xF); }
- (MTLCPUCacheMode)cpuCacheMode { return (MTLCPUCacheMode)(_opts & 0xF); }
- (MTLHazardTrackingMode)hazardTrackingMode { return (MTLHazardTrackingMode)((_opts >> 8) & 0x3); }
// ---- gap census: MTLResource / MTLTexture surface sent by QuartzCore, SkyLight and Metal ----
// Unify texture uniqueIdentifier & gpuResourceID to the ABI v4 Set-1 Bindless Resource ID.
RDNA4_RESOURCE_SPI_CUSTOM_UID_NO_COMPLETE(_dev ? (rdna4_v4_texture_resource_id(self) ?: rdna4_resource_uid(&_uid)) : rdna4_resource_uid(&_uid))
- (void)rdna4CommitBegin {
    RDNA4Texture *root = [self rdna4ImageRoot];
    garnet_res_begin(&root->_inFlight);
    if (root->_hostBuf) [root->_hostBuf rdna4CommitBegin];
}
- (void)rdna4CommitEnd {
    RDNA4Texture *root = [self rdna4ImageRoot];
    if (root->_hostBuf) [root->_hostBuf rdna4CommitEnd];
    garnet_res_end(&RDNA4ResWait, &root->_inFlight);
}
- (BOOL)isComplete {
    RDNA4Texture *root = [self rdna4ImageRoot];
    if (!garnet_res_is_complete(&root->_inFlight)) return NO;
    return !root->_hostBuf || [root->_hostBuf isComplete];
}
- (BOOL)isWriteComplete { return [self isComplete]; }
- (void)waitUntilComplete {
    RDNA4Texture *root = [self rdna4ImageRoot];
    garnet_res_wait(&RDNA4ResWait, &root->_inFlight);
    if (root->_hostBuf) [root->_hostBuf waitUntilComplete];
}
- (MTLTextureSwizzleChannels)rdna4Swizzle { return _swz; }
- (uint32_t)rdna4V4HeapIdx { return atomic_load_explicit(&_v4HeapIdx, memory_order_acquire); }
- (uint64_t)rdna4V4ResId { return atomic_load_explicit(&_v4ResId, memory_order_acquire); }
- (void)rdna4SetV4HeapIdx:(uint32_t)idx resId:(uint64_t)resId {
    atomic_store_explicit(&_v4HeapIdx, idx, memory_order_release);
    atomic_store_explicit(&_v4ResId, resId, memory_order_release);
}
- (uint32_t)rdna4V4LevelBase { return atomic_load_explicit(&_v4LevelBase, memory_order_acquire); }
- (uint32_t)rdna4V4LevelRunId { return _v4LevelRunId; }
- (void)rdna4SetV4LevelBase:(uint32_t)base runId:(uint32_t)runId {
    _v4LevelRunId = runId;
    atomic_store_explicit(&_v4LevelBase, base, memory_order_release);
}
- (id)rootResource { return _root ? [_root rootResource] : self; }
- (BOOL)isShareable { return NO; }
- (id)newSharedTextureHandle { RDNA4_ONCE("newSharedTextureHandle: shared texture handles are not implemented; nil"); return nil; }
- (id)remoteStorageTexture { return nil; }
- (id)newRemoteTextureViewForDevice:(id)d { (void)d; return nil; }
- (MTLTextureSwizzleChannels)swizzle { return _swz; }
- (BOOL)isCompressed { return rdna4_fmt_is_bc(_fmt); }
- (BOOL)isDrawable { return NO; }
- (void)didModifyData {}
- (BOOL)canGenerateMipmapLevels { return _levels > 1; }
- (void)generateMipmapLevel:(NSUInteger)l slice:(NSUInteger)s { (void)l; (void)s; }
- (uint32_t)swizzleKey { return rdna4swz_key(rdna4_swz_from_mtl(_swz)); }
- (NSUInteger)numFaces { return 1; }
- (NSUInteger)resourceIndex { return 0; }
- (void *)virtualAddress { return ([self rdna4IsIOS] || [self rdna4BufLinear]) ? (void *)[self rdna4IBase] : NULL; }
// Views expose mip and slice ranges of 2D, array and cube textures, with optional format reinterpretation and swizzle.
// A format change requires MTLTextureUsagePixelFormatView; host coherency tracks the shared root, not each view.
- (id)rdna4View:(MTLPixelFormat)pf type:(MTLTextureType)tt levels:(NSRange)lv slices:(NSRange)sl swizzle:(MTLTextureSwizzleChannels)sw {
    NSUInteger count = [self mipmapLevelCount];
    if (!lv.length || lv.location >= count || lv.length > count - lv.location) {
        RDNA4LOG_WARN("newTextureView: type %lu levels %lu+%lu slices %lu+%lu: mip range outside the parent; nil", (unsigned long)tt, (unsigned long)lv.location,
                      (unsigned long)lv.length, (unsigned long)sl.location, (unsigned long)sl.length); return nil; }
    NSError *e = nil; RDNA4Texture *v = [[RDNA4Texture alloc] initViewOf:self pixelFormat:pf type:tt levels:lv slices:sl swizzle:sw error:&e];
    if (!v) RDNA4LOG_WARN("newTextureView: refused: %s", e.localizedDescription.UTF8String);
    return v;
}
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pf {
    return [self rdna4View:pf type:[self textureType] levels:NSMakeRange(0, [self mipmapLevelCount]) slices:NSMakeRange(0, [self rdna4Layers]) swizzle:(MTLTextureSwizzleChannels){ MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha }];
}
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt levels:(NSRange)lv slices:(NSRange)sl {
    return [self rdna4View:pf type:tt levels:lv slices:sl swizzle:(MTLTextureSwizzleChannels){ MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha }];
}
- (id)newTextureViewWithPixelFormat:(MTLPixelFormat)pf textureType:(MTLTextureType)tt levels:(NSRange)lv slices:(NSRange)sl swizzle:(MTLTextureSwizzleChannels)sw {
    return [self rdna4View:pf type:tt levels:lv slices:sl swizzle:sw];
}
- (instancetype)initViewOf:(RDNA4Texture *)root pixelFormat:(MTLPixelFormat)pf type:(MTLTextureType)type
                     levels:(NSRange)levels slices:(NSRange)slices swizzle:(MTLTextureSwizzleChannels)swz error:(NSError **)err {
    self = [super init]; if (!self) return nil;
    #define VFAIL(code, ...) do { if (err) *err = rdna4_err(code, [NSString stringWithFormat:__VA_ARGS__]); return nil; } while (0)
    if (!root) VFAIL(92, @"a view needs a parent texture");
    if ([root rdna4IsTexel]) VFAIL(98, @"texture buffers do not support image views");
    rdna4td_view_t view;
    if (!rdna4td_view_map(root->_tdk, [root rdna4Layers], (unsigned long)type, (unsigned long)slices.location, (unsigned long)slices.length, &view))
        VFAIL(98, @"texture type %lu with slice range %lu+%lu is not a compatible view of type %lu", (unsigned long)root.textureType,
              (unsigned long)slices.location, (unsigned long)slices.length, (unsigned long)type);
    RDNA4Texture *imageRoot = root; while (imageRoot->_root) imageRoot = imageRoot->_root;
    if ((view.kind == RDNA4TD_K_CUBE || view.kind == RDNA4TD_K_CUBEARRAY) && !(imageRoot->_imageFlags & VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT))
        VFAIL(98, @"the parent image was not created as cube-compatible");
    if (view.kind == RDNA4TD_K_CUBEARRAY && !RDNA4R.cubeArray) VFAIL(98, @"RADV does not support cube-array image views");
    const RDNA4Fmt *f = rdna4_fmt(pf);
    unsigned viewAspects = root->_aspects;
    if (root->_aspects) {   // bundle 10 + Metal 2 F29: Depth32Float_Stencil8 allows X32_Stencil8 sampling views; other DS reinterpretation stays refused
        if (root->_pf == MTLPixelFormatDepth32Float_Stencil8 && pf == MTLPixelFormatX32_Stencil8) {
            f = root->_fmt;
            viewAspects = RDNA4DP_ASP_STENCIL;
        } else if (pf != root->_pf) {
            VFAIL(101, @"pixel-format views of a depth/stencil texture (%lu -> %lu) are not supported", (unsigned long)root->_pf, (unsigned long)pf);
        } else {
            f = root->_fmt;
        }
    }
    if (!f) VFAIL(94, @"view pixel format %lu not supported", (unsigned long)pf);
    if (!root->_aspects && pf != root->_pf) {
        if (rdna4_fmt_is_bc(f) != rdna4_fmt_is_bc(root->_fmt)) VFAIL(95, @"cannot reinterpret between block-compressed and uncompressed formats (%lu -> %lu)", (unsigned long)root->_pf, (unsigned long)pf);
        if (f->bpp != root->_fmt->bpp) VFAIL(95, @"view pixel format %lu has %u bytes per pixel, the texture has %u", (unsigned long)pf, f->bpp, root->_fmt->bpp);
        if (!rdna4td_view_format_allowed((unsigned long)root->_pf, (unsigned long)pf,
                                         (unsigned long)root->_usage,
                                         (imageRoot->_imageFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) ? 1 : 0))
            VFAIL(96, @"the texture was not created with MTLTextureUsagePixelFormatView or mutable format support");
        if (imageRoot->_vramSurfCached) {
            uint32_t rootBase = (uint32_t)imageRoot->_fmt->vk;
            const uint32_t rootFam = garnet_vs_format_family((uint32_t)imageRoot->_fmt->vk, &rootBase, NULL, NULL);
            if (!garnet_vs_format_compatible(rootFam, rootBase, (uint32_t)f->vk))
                VFAIL(96, @"view pixel format %lu is not in the cached VRAM image's mutable format list", (unsigned long)pf);
        }
    }
    _root = root; _baseLevel = [root rdna4MipLevel:levels.location]; _baseSlice = [root rdna4Slice:slices.location]; _parentSlice = (uint32_t)slices.location; _dev = root->_dev;
    _imageFlags = imageRoot->_imageFlags; _tdk = view.kind; _layers = view.layersIvar; _samples = imageRoot->_samples;
    _w = MAX((NSUInteger)1, root->_w >> levels.location); _h = MAX((NSUInteger)1, root->_h >> levels.location);
    _pf = pf; _fmt = f; _usage = root->_usage; _opts = root->_opts;
    rdna4swz_t composed;
    if (!rdna4swz_compose(rdna4_swz_from_mtl(root->_swz), rdna4_swz_from_mtl(swz), &composed))
        VFAIL(97, @"bad swizzle");
    const char *swzWhy = NULL;
    if (!rdna4swz_check(composed, (unsigned long)root->_usage, 0, 1, &swzWhy))
        VFAIL(97, @"%s", swzWhy);
    if ([imageRoot rdna4Samples] > 1 && !rdna4swz_is_identity(composed))
        VFAIL(97, @"non-identity swizzle is unsupported on multisample texture views");
    _swz = rdna4_swz_to_mtl(composed);
    if (root->_is3D) VFAIL(99, @"views of 3D textures are not implemented");
    VkComponentMapping vcm = rdna4_view_map(f, _swz);   // composes the client swizzle with the format's own (A8: (0,0,0,R))
    // Attachments and storage images require identity mapping, including views.
    _levels = levels.length; _depth = 1; _aspects = viewAspects; _viewSwz = !rdna4_is_identity_map(&vcm);
    int viewExtSt = 0;
    const RDNA4Fmt *viewStFmt = (!viewAspects && !rdna4_fmt_is_bc(f) && _samples <= 1)
        ? rdna4_storage_fmt(pf, f, &viewExtSt) : NULL;
    _hasStorageUsage = [imageRoot rdna4HasStorageUsage] && viewStFmt != NULL &&
        (!viewExtSt || (imageRoot->_imageFlags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) != 0);
    VkImage rootImg = [root vkImage];
    if (!rootImg) {
        NSError *rebuildError = nil;
        if ([root rdna4RebuildRetiredBacking:&rebuildError]) rootImg = [root vkImage];
        if (!rootImg) VFAIL(98, @"parent texture image backing has been retired: %@",
            rebuildError.localizedDescription ?: @"could not be rebuilt");
    }
    VkImageViewCreateInfo vc = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = rootImg, .viewType = (VkImageViewType)view.viewType, .format = f->vk,
        .components = vcm, .subresourceRange = { viewAspects ? rdna4dp_view_aspect(viewAspects) : VK_IMAGE_ASPECT_COLOR_BIT,
            _baseLevel, (uint32_t)_levels, _baseSlice, rdna4td_nlayers(view.layersIvar) } };
    VkResult r = rdna4_create_image_view(&vc, imageRoot->_vkUsage, imageRoot->_imageFlags, f, &_view);
    if (r != VK_SUCCESS) VFAIL(98, @"vkCreateImageView = %d", r);
    _viewHpBacking = imageRoot->_hpBacking;
    [_viewHpBacking addView:_view];
    [[self rdna4ResourceHeap] rdna4TrackResource:self];
    RDNA4LOGR("RDNA4Texture view %p of %p: pf %lu -> %lu (vk format %d -> %d), swizzle %u%u%u%u", (__bridge void *)self, (__bridge void *)root, (unsigned long)root->_pf, (unsigned long)pf, root->_fmt->vk, f->vk,
           swz.red, swz.green, swz.blue, swz.alpha);
    #undef VFAIL
    return self;
}
@end

