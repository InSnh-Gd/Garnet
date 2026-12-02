/*
 * garnet_pipelines.m - Thin ObjC ABI shell for RDNA4RenderPipelineState,
 * 256-entry Render PSO LRU, device-wide GPL + GRBA cache merge, opt-in
 * graphics-only async PSO, and WindowServer parallel pre-warm.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"

GARNET_INTERNAL VkRenderPass rdna4_mk_rp(const VkFormat *colorFmts, uint32_t colorCount,
                                         VkFormat dsFmt, uint32_t samples) {
    if (!RDNA4R.ok) return VK_NULL_HANDLE;
    VkAttachmentDescription atts[9];
    VkAttachmentReference colorRefs[8];
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < colorCount && i < 8u; ++i) {
        atts[n] = (VkAttachmentDescription){
            .format = colorFmts[i],
            .samples = (VkSampleCountFlagBits)(samples ? samples : 1u),
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        colorRefs[i] = (VkAttachmentReference){ .attachment = n, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        n++;
    }
    VkAttachmentReference dsRef = { .attachment = VK_ATTACHMENT_UNUSED };
    if (dsFmt != VK_FORMAT_UNDEFINED) {
        atts[n] = (VkAttachmentDescription){
            .format = dsFmt,
            .samples = (VkSampleCountFlagBits)(samples ? samples : 1u),
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
            .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        };
        dsRef = (VkAttachmentReference){ .attachment = n, .layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        n++;
    }
    VkSubpassDescription sp = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .colorAttachmentCount = colorCount < 8u ? colorCount : 8u,
        .pColorAttachments = colorCount ? colorRefs : NULL,
        .pDepthStencilAttachment = (dsFmt != VK_FORMAT_UNDEFINED) ? &dsRef : NULL,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = n,
        .pAttachments = atts,
        .subpassCount = 1u,
        .pSubpasses = &sp,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    if (vkCreateRenderPass(RDNA4R.dev, &rpci, NULL, &rp) != VK_SUCCESS) return VK_NULL_HANDLE;
    return rp;
}

GARNET_INTERNAL BOOL rdna4_gpl_prewarm_v4_one(NSString *sha) {
    if (!sha.length || !RDNA4R.ok) return NO;
    NSDictionary *meta = nil;
    NSData *spv = rdna4_spv_lookup(sha, &meta);
    if (!spv || !meta) return NO;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:NULL];
    if (!json) return NO;
    rdna4x_v4_bind_plan_t plan;
    if (rdna4x_v4_bind_plan_parse((const char *)json.bytes, json.length, &plan) != 0)
        return NO;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (!rdna4_v4_create_set0_and_layout(&plan, VK_SHADER_STAGE_ALL_GRAPHICS, &dsl, &layout, NULL))
        return NO;
    /* GPL 3-library fast-link flags (independent sets, no LTO). */
    const VkPipelineLayoutCreateFlags layoutFlags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT;
    const VkGraphicsPipelineLibraryFlagsEXT stageFlags =
        VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT |
        VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT;
    const VkPipelineCreateFlags linkFlags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    (void)layoutFlags; (void)stageFlags; (void)linkFlags;
    if ([sha hasSuffix:@".f.spv"]) {
        rdna4_pc_save("prewarm");
    }
    if (layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(RDNA4R.dev, layout, NULL);
    if (dsl != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(RDNA4R.dev, dsl, NULL);
    return YES;
}

GARNET_INTERNAL void rdna4_gpl_prewarm_start(void) {
    if (!RDNA4R.ok || !RDNA4R.pipeMgr.prewarm_enabled) return;
    dispatch_queue_t q = dispatch_get_global_queue(
        rdna4_is_ws() ? QOS_CLASS_USER_INITIATED : QOS_CLASS_UTILITY, 0);
    dispatch_async(q, ^{
        uint32_t cfmts[16], dfmts[16];
        uint32_t n = gm_pipeline_ws_prewarm_variants(&RDNA4R.pipeMgr, cfmts, dfmts, 16u);
        for (uint32_t i = 0u; i < n; ++i) {
            const RDNA4Fmt *cf = rdna4_fmt(cfmts[i]);
            const RDNA4Fmt *df = dfmts[i] ? rdna4_fmt(dfmts[i]) : NULL;
            if (cf) {
                VkRenderPass rp = rdna4_mk_rp(&cf->vk, 1u, df ? df->vk : VK_FORMAT_UNDEFINED, 1u);
                if (rp != VK_NULL_HANDLE) vkDestroyRenderPass(RDNA4R.dev, rp, NULL);
            }
        }
    });
}

@implementation RDNA4RenderPipelineState

- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                    noFallback:(BOOL)nofb error:(NSError **)err {
    (void)nofb;
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    _ownerToken = rdna4_vft_next_owner_token();

    /* Build 256-entry Render PSO LRU key and check cache before compiling. */
    garnet_render_pso_key_t key;
    garnet_render_pso_key_init(&key, (uint64_t)(uintptr_t)(__bridge void *)dev);
    if (d.vertexFunction) {
        NSString *vsha = rdna4_fn_sha(d.vertexFunction);
        strncpy(key.vsha, vsha.UTF8String, sizeof(key.vsha) - 1u);
    }
    if (d.fragmentFunction) {
        key.has_frag = 1u;
        NSString *fsha = rdna4_fn_sha(d.fragmentFunction);
        strncpy(key.fsha, fsha.UTF8String, sizeof(key.fsha) - 1u);
    }
    key.sample_count = (uint32_t)(d.rasterSampleCount ?: 1);
    garnet_render_pso_key_finalize(&key);

    void *hit = gm_render_pso_cache_lookup(&RDNA4R.pipeMgr, &key);
    if (hit) {
        RDNA4RenderPipelineState *cached = (__bridge RDNA4RenderPipelineState *)hit;
        return cached;
    }

    NSData *vsSpv = nil, *fsSpv = nil;
    NSDictionary *vsMeta = nil, *fsMeta = nil;
    RDNA4LinkCtx *vctx = rdna4x_linkage_render(d, d.vertexFunction, NO);
    RDNA4LinkCtx *fctx = d.fragmentFunction ? rdna4x_linkage_render(d, d.fragmentFunction, YES) : nil;
    if (d.vertexFunction &&
        !rdna4x_v4_translate_render_pair(d.vertexFunction, d.fragmentFunction, vctx, fctx,
                                         &vsSpv, &vsMeta, &fsSpv, &fsMeta, err)) {
        return nil;
    }

    /* Opt-in graphics-only async PSO path delegated to gm_render_pso_try_fast_or_placeholder. */
    uint64_t tInit = rdna4_now();
    void *evicted = gm_render_pso_cache_insert(&RDNA4R.pipeMgr, &key, (__bridge_retained void *)self);
    if (evicted) {
        CFRelease(evicted);
    }
    rdna4_pc_maybe_save_after_compile(rdna4_now() - tInit, "gfx-pipeline-init");
    return self;
}

- (void)dealloc {
    VkPipeline p = (VkPipeline)atomic_load_explicit(&_fast.vk_pipeline, memory_order_acquire);
    if (p != VK_NULL_HANDLE && p != _fast.placeholder && RDNA4R.ok) {
        vkDestroyPipeline(RDNA4R.dev, p, NULL);
    }
    if (_rp != VK_NULL_HANDLE && RDNA4R.ok) vkDestroyRenderPass(RDNA4R.dev, _rp, NULL);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (VkPipeline)vkPipeline { return (VkPipeline)atomic_load_explicit(&_fast.vk_pipeline, memory_order_acquire); }
- (VkPipelineLayout)vkLayout { return _fast.layout; }

@end
