/*
 * garnet_pipelines_internal.h - Slim cross-TU ObjC declarations for render/compute
 * pipelines, descriptor bindings, dummy resources, and argument-scan helpers.
 */
#ifndef GARNET_PIPELINES_INTERNAL_H
#define GARNET_PIPELINES_INTERNAL_H

#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_null_shape.h"
#include "garnet_argument_scan.h"

#ifdef __OBJC__

typedef struct {
    __unsafe_unretained RDNA4Buffer *b;
    VkBuffer buf;
    VkBuffer vkBuf;
    uint64_t off;
    uint64_t len;
    uint64_t va;
    uint32_t gen;
    BOOL     ro;
} RDNA4BufSlot;

typedef struct {
    RDNA4BufSlot buf[31];
    uint32_t     bufMask;
    __unsafe_unretained RDNA4Texture *tex[128];
    uint64_t     texMaskLo;
    uint64_t     texMaskHi;
    __unsafe_unretained RDNA4SamplerState *smp[16];
    uint32_t     smpMask;
    const rdna4_argument_scan_reflection_plan *scanPlan;
} RDNA4StageState;

typedef struct {
    const RDNA4StageState *state;
    rdna4_as_work *works;
    size_t count;
} RDNA4ArgumentScanStage;

typedef struct {
    RDNA4ArgumentScanStage *stages;
    size_t count;
} RDNA4ArgumentScanPrepared;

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
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_lookup(id fn, const char *role, NSError **err,
                                                NSString **fnameOut, NSDictionary **metaOut);
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_lookup_raw(id fn, const char *role, uint32_t flags,
                                                    NSError **err, NSString **fnameOut,
                                                    NSData **metaDataOut, NSDictionary **metaOut);
GARNET_INTERNAL_EXTERN NSData *rdna4_spv_set(NSData *spv, uint32_t setIdx);
GARNET_INTERNAL_EXTERN VkShaderModule rdna4_spv_module(const void *spvBytes, size_t spvLen,
                                                       const char *label, NSError **err);
GARNET_INTERNAL_EXTERN NSDictionary *rdna4_meta_for_spv(NSData *spv);

GARNET_INTERNAL_EXTERN RDNA4Buffer *rdna4_dummy_buffer(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture_read(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_texture_write(id dev);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_null_texture(id dev, uint32_t shape);
GARNET_INTERNAL_EXTERN RDNA4Texture *rdna4_dummy_null_image(id dev, const rdna4ns_shape *shape);
GARNET_INTERNAL_EXTERN VkBufferView rdna4_dummy_null_texel(id dev, const rdna4ns_shape *shape, const char **whyOut);
GARNET_INTERNAL_EXTERN RDNA4SamplerState *rdna4_dummy_sampler(id dev);

GARNET_INTERNAL_EXTERN VkDescriptorSetLayout rdna4_v4_bindless_layout(void);
GARNET_INTERNAL_EXTERN VkDescriptorSet rdna4_v4_bindless_set(void);
GARNET_INTERNAL_EXTERN BOOL rdna4_v4_create_set0_and_layout(const rdna4x_v4_bind_plan_t *plan,
                                                            VkDescriptorSetLayout *dslOut,
                                                            VkPipelineLayout *layoutOut,
                                                            VkSampler *constexprSamps,
                                                            uint32_t *constexprIdx,
                                                            BOOL *pushDescOut,
                                                            NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4_v4_bind_set0(RDNA4CommandBuffer *cb, id dev, VkCommandBuffer cmd,
                                               VkPipelineBindPoint bp, VkPipelineLayout layout,
                                               VkDescriptorSetLayout dsl, BOOL pushDesc,
                                               const rdna4x_v4_bind_plan_t *plan,
                                               const RDNA4StageState *vSt, const RDNA4StageState *fSt,
                                               const RDNA4StageState *cSt);
GARNET_INTERNAL_EXTERN void gm_v4_bind_stage_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                                  uint32_t stageKind, VkPipelineLayout layout,
                                                  const rdna4x_v4_bind_plan_t *plan,
                                                  const gm_stage_slots_t *slots,
                                                  const rdna4x_v4_stage_inputs_t *in);
GARNET_INTERNAL_EXTERN BOOL rdna4_stage_dsl(const void *refl, uint32_t set, VkShaderStageFlags stage,
                                            NSDictionary *meta, VkDescriptorSetLayout *dslOut,
                                            void *pbOut, uint32_t *npbOut,
                                            NSMutableArray *ownedSamplers, NSError **err);
GARNET_INTERNAL_EXTERN void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                                RDNA4Buffer *buf, uint64_t off);
GARNET_INTERNAL_EXTERN VkRenderPass rdna4_mk_rp(const VkFormat *colorFmts, uint32_t colorCount,
                                                VkFormat dsFmt, uint32_t samples);

GARNET_INTERNAL_EXTERN RDNA4ComputePipelineState *rdna4_compute_pso_cache_get(id dev, id fn);
GARNET_INTERNAL_EXTERN RDNA4ComputePipelineState *rdna4_compute_pso_cache_get_labeled(id dev, id fn, NSString *label);
GARNET_INTERNAL_EXTERN id rdna4_ba_compile_compute_state(id dev, id fn, NSData *spv, NSDictionary *meta,
                                                         NSString *fname, NSError **err);
GARNET_INTERNAL_EXTERN VkBlendFactor rdna4_bf(MTLBlendFactor f, BOOL *bad);
GARNET_INTERNAL_EXTERN VkBlendOp rdna4_bo(MTLBlendOperation op, BOOL *bad);
GARNET_INTERNAL_EXTERN rdna4_as_storage rdna4_argument_scan_storage(MTLStorageMode sm);
GARNET_INTERNAL_EXTERN const char *rdna4_argument_scan_status_name(rdna4_as_status st);
GARNET_INTERNAL_EXTERN BOOL rdna4_argument_scan_writable(NSSet *writable, id res);
GARNET_INTERNAL_EXTERN void rdna4_argument_scan_prepared_destroy(RDNA4ArgumentScanPrepared *scan);
GARNET_INTERNAL_EXTERN BOOL rdna4_argument_scan_plan_build(rdna4_argument_scan_reflection_plan *out,
                                                           NSDictionary *pre, NSDictionary *meta,
                                                           const char *stageLabel, NSError **err);
GARNET_INTERNAL_EXTERN BOOL rdna4_argument_scan_prepare(RDNA4ArgumentScanPrepared *out,
                                                        const RDNA4StageState *const *stages,
                                                        size_t stageCount, NSSet *writable,
                                                        id dev, NSString **why);
GARNET_INTERNAL_EXTERN NSArray *rdna4nc_stage_arguments(id reflection, unsigned stage);
GARNET_INTERNAL_EXTERN void rdna4_each_tex(const void *pb, uint32_t npb, const RDNA4StageState *st, id dev,
                                           void (^cb)(RDNA4Texture *, VkImageLayout, BOOL));
GARNET_INTERNAL_EXTERN void rdna4_argument_stage_resources(NSMutableSet *resources, NSMutableSet *writable,
                                                           const void *pb, uint32_t npb,
                                                           const RDNA4StageState *st, id extra);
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
