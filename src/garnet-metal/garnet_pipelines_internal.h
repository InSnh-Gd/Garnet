/*
 * garnet_pipelines_internal.h - Slim cross-TU ObjC declarations for render/compute
 * pipelines, descriptor bindings, dummy resources, and argument-scan helpers.
 */
#ifndef GARNET_PIPELINES_INTERNAL_H
#define GARNET_PIPELINES_INTERNAL_H

#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"

#ifdef __OBJC__

typedef struct {
    VkBuffer buf;
    uint64_t off;
    uint64_t len;
    uint64_t va;
    uint32_t gen;
    BOOL     ro;
} RDNA4BufSlot;

typedef struct {
    VkPipeline pipe;
    VkPipelineLayout layout;
} RDNA4RenderHandles;

typedef struct {
    uint64_t hash;
    void *pso;
} RDNA4CompPSOCacheSlot;

@interface RDNA4ResourceBindings : NSObject {
@public
    VkDescriptorSetLayout _set0Layout;
    VkPipelineLayout _pipeLayout;
    rdna4x_v4_bind_plan_t _plan;
}
@end

@interface RDNA4RenderPipelineState : _MTLRenderPipelineState {
@public
    id _dev;
    NSString *_lbl;
    gm_render_pso_fast_t _fast;
    RDNA4ResourceBindings *_vbind;
    RDNA4ResourceBindings *_fbind;
    VkRenderPass _rp;
    uint64_t _ownerToken;
}
- (VkPipeline)vkPipeline;
- (VkPipelineLayout)vkLayout;
@end

@interface RDNA4ComputePipelineState : NSObject {
@public
    id _dev;
    NSString *_lbl;
    gm_compute_pso_fast_t _fast;
    RDNA4ResourceBindings *_bind;
    uint32_t _nominalLocal[3];
    BOOL _noop;
    uint64_t _ownerToken;
}
- (VkPipeline)vkPipeline;
- (VkPipelineLayout)vkLayout;
- (const uint32_t *)nominalLocal;
- (BOOL)noop;
- (VkPipeline)rdna4V4PipelineForLocal:(const uint32_t[3])local multiRegion:(uint32_t)flags;
@end

/* Cross-TU pipeline, SPIR-V cache, dummy resource, and binding entry points. */
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_lookup(NSString *sha, NSDictionary **metaOut);
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_lookup_raw(NSString *sha, NSData **metaBytesOut);
GARNET_INTERNAL_EXTERN void rdna4_spv_set(NSString *sha, NSData *spv, NSData *meta);
GARNET_INTERNAL_EXTERN VkShaderModule rdna4_spv_module(NSData *spv, NSError **err);
GARNET_INTERNAL_EXTERN NSDictionary *rdna4_meta_for_spv(NSData *spv);

GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_null_texture(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture_write(id dev);
GARNET_INTERNAL_EXTERN VkImageView rdna4_dummy_null_image(void);
GARNET_INTERNAL_EXTERN VkBufferView rdna4_dummy_null_texel(void);
GARNET_INTERNAL_EXTERN VkSampler rdna4_dummy_sampler(void);

GARNET_INTERNAL_EXTERN VkDescriptorSetLayout rdna4_v4_bindless_layout(void);
GARNET_INTERNAL_EXTERN VkDescriptorSet rdna4_v4_bindless_set(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_v4_create_set0_and_layout(const rdna4x_v4_bind_plan_t *plan,
                                                            VkShaderStageFlags stages,
                                                            VkDescriptorSetLayout *dslOut,
                                                            VkPipelineLayout *layoutOut,
                                                            NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_v4_bind_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                               VkPipelineLayout layout, const rdna4x_v4_bind_plan_t *plan,
                                               const rdna4x_v4_stage_inputs_t *in);
GARNET_INTERNAL_EXTERN VkDescriptorSetLayout rdna4_stage_dsl(uint32_t stage);
GARNET_INTERNAL_EXTERN void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                                RDNA4Buffer *buf, uint64_t off);
GARNET_INTERNAL_EXTERN VkRenderPass rdna4_mk_rp(const VkFormat *colorFmts, uint32_t colorCount,
                                                VkFormat dsFmt, uint32_t samples);

GARNET_INTERNAL_EXTERN id rdna4_compute_pso_cache_get(id dev, id desc, NSError **err);
GARNET_INTERNAL_EXTERN id rdna4_compute_pso_cache_get_labeled(id dev, id desc, NSError **err);
GARNET_INTERNAL_EXTERN id rdna4_ba_compile_compute_state(id dev, MTLComputePipelineDescriptor *desc,
                                                         NSUInteger options, NSError **err);
GARNET_INTERNAL_EXTERN id rdna4_argument_scan_storage(void);
GARNET_INTERNAL_EXTERN void rdna4_gpl_prewarm_start(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_gpl_prewarm_v4_one(NSString *sha);

static inline VkColorComponentFlags gm_mtl_write_mask_to_vk(MTLColorWriteMask mask) {
    VkColorComponentFlags flags = 0u;
    if (mask & MTLColorWriteMaskRed)   flags |= VK_COLOR_COMPONENT_R_BIT;
    if (mask & MTLColorWriteMaskGreen) flags |= VK_COLOR_COMPONENT_G_BIT;
    if (mask & MTLColorWriteMaskBlue)  flags |= VK_COLOR_COMPONENT_B_BIT;
    if (mask & MTLColorWriteMaskAlpha) flags |= VK_COLOR_COMPONENT_A_BIT;
    return flags;
}

static inline VkAttachmentDescription gm_make_color_attachment_desc(VkFormat fmt, uint32_t samples) {
    VkAttachmentDescription d;
    memset(&d, 0, sizeof(d));
    d.format = fmt;
    d.samples = (VkSampleCountFlagBits)samples;
    d.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    d.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    d.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    d.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    d.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    d.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    return d;
}

static inline VkAttachmentDescription gm_make_ds_attachment_desc(VkFormat fmt, uint32_t samples,
                                                                 BOOL hasDepth, BOOL hasStencil) {
    VkAttachmentDescription d;
    memset(&d, 0, sizeof(d));
    d.format = fmt;
    d.samples = (VkSampleCountFlagBits)samples;
    d.loadOp = hasDepth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    d.storeOp = hasDepth ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    d.stencilLoadOp = hasStencil ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    d.stencilStoreOp = hasStencil ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE;
    d.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    d.finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    return d;
}

#endif /* __OBJC__ */

#endif /* GARNET_PIPELINES_INTERNAL_H */
