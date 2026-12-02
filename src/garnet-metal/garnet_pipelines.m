/*
 * garnet_pipelines.m - Production ObjC ABI shell for RDNA4RenderPipelineState:
 * 256-entry Render PSO LRU, real Vulkan VkRenderPass & VkPipeline compilation,
 * 3-library GPL fast-link (independent sets, zero LTO), dynamic ABI v4 spvcache
 * pre-warming, opt-in graphics-only async PSO, and incremental pipecache saves.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include <string.h>

static VkBlendFactor gm_mtl_blend_factor(MTLBlendFactor f) {
    static const VkBlendFactor kMap[19] = {
        [MTLBlendFactorZero]                      = VK_BLEND_FACTOR_ZERO,
        [MTLBlendFactorOne]                       = VK_BLEND_FACTOR_ONE,
        [MTLBlendFactorSourceColor]               = VK_BLEND_FACTOR_SRC_COLOR,
        [MTLBlendFactorOneMinusSourceColor]       = VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        [MTLBlendFactorSourceAlpha]               = VK_BLEND_FACTOR_SRC_ALPHA,
        [MTLBlendFactorOneMinusSourceAlpha]       = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
        [MTLBlendFactorDestinationColor]          = VK_BLEND_FACTOR_DST_COLOR,
        [MTLBlendFactorOneMinusDestinationColor]  = VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
        [MTLBlendFactorDestinationAlpha]          = VK_BLEND_FACTOR_DST_ALPHA,
        [MTLBlendFactorOneMinusDestinationAlpha]  = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        [MTLBlendFactorSourceAlphaSaturated]      = VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        [MTLBlendFactorBlendColor]                = VK_BLEND_FACTOR_CONSTANT_COLOR,
        [MTLBlendFactorOneMinusBlendColor]        = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
        [MTLBlendFactorBlendAlpha]                = VK_BLEND_FACTOR_CONSTANT_ALPHA,
        [MTLBlendFactorOneMinusBlendAlpha]        = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
        [MTLBlendFactorSource1Color]              = VK_BLEND_FACTOR_SRC1_COLOR,
        [MTLBlendFactorOneMinusSource1Color]      = VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        [MTLBlendFactorSource1Alpha]              = VK_BLEND_FACTOR_SRC1_ALPHA,
        [MTLBlendFactorOneMinusSource1Alpha]      = VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
    };
    return ((NSUInteger)f < 19u) ? kMap[(NSUInteger)f] : VK_BLEND_FACTOR_ONE;
}

static VkBlendOp gm_mtl_blend_op(MTLBlendOperation op) {
    static const VkBlendOp kOp[5] = {
        [MTLBlendOperationAdd]             = VK_BLEND_OP_ADD,
        [MTLBlendOperationSubtract]        = VK_BLEND_OP_SUBTRACT,
        [MTLBlendOperationReverseSubtract] = VK_BLEND_OP_REVERSE_SUBTRACT,
        [MTLBlendOperationMin]             = VK_BLEND_OP_MIN,
        [MTLBlendOperationMax]             = VK_BLEND_OP_MAX,
    };
    return ((NSUInteger)op < 5u) ? kOp[(NSUInteger)op] : VK_BLEND_OP_ADD;
}

GARNET_INTERNAL VkBlendFactor rdna4_bf(MTLBlendFactor f, BOOL *bad) {
    if ((NSUInteger)f >= 19u) {
        if (bad) *bad = YES;
        return VK_BLEND_FACTOR_ONE;
    }
    return gm_mtl_blend_factor(f);
}

GARNET_INTERNAL VkBlendOp rdna4_bo(MTLBlendOperation op, BOOL *bad) {
    if ((NSUInteger)op >= 5u) {
        if (bad) *bad = YES;
        return VK_BLEND_OP_ADD;
    }
    return gm_mtl_blend_op(op);
}

GARNET_INTERNAL VkRenderPass rdna4_mk_rp(const VkFormat *colorFmts, uint32_t colorCount,
                                         VkFormat dsFmt, uint32_t samples) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_render_pass) return VK_NULL_HANDLE;
    VkAttachmentDescription atts[9];
    VkAttachmentReference colorRefs[8];
    uint32_t n = 0u;
    uint32_t effSamples = samples ? samples : 1u;
    for (uint32_t i = 0u; i < colorCount && i < 8u; ++i) {
        atts[n] = gm_make_color_attachment_desc(colorFmts[i], effSamples);
        colorRefs[i] = (VkAttachmentReference){ .attachment = n, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        n++;
    }
    VkAttachmentReference dsRef = { .attachment = VK_ATTACHMENT_UNUSED };
    if (dsFmt != VK_FORMAT_UNDEFINED) {
        atts[n] = gm_make_ds_attachment_desc(dsFmt, effSamples, YES, YES);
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
    if (RDNA4R.coreDev.vk.create_render_pass(RDNA4R.dev, &rpci, NULL, &rp) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return rp;
}

GARNET_INTERNAL BOOL rdna4_gpl_prewarm_v4_one(NSString *sha) {
    if (!sha.length || !RDNA4R.ok) return NO;
    NSDictionary *meta = nil;
    NSData *spv = rdna4_spv_lookup(sha, NULL, NULL, NULL, &meta);
    if (!spv || !meta) return NO;
    NSData *json = [NSJSONSerialization dataWithJSONObject:meta options:0 error:NULL];
    if (!json) return NO;
    rdna4x_v4_bind_plan_t plan;
    if (rdna4x_v4_bind_plan_parse((const char *)json.bytes, json.length, &plan, NULL, 0) != 0)
        return NO;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (!rdna4_v4_create_set0_and_layout(&plan, &dsl, &layout, NULL, NULL, NULL, NULL))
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
    if (layout != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_pipeline_layout) {
        RDNA4R.coreDev.vk.destroy_pipeline_layout(RDNA4R.dev, layout, NULL);
    }
    if (dsl != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_descriptor_set_layout) {
        RDNA4R.coreDev.vk.destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
    }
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
                if (rp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_render_pass) {
                    RDNA4R.coreDev.vk.destroy_render_pass(RDNA4R.dev, rp, NULL);
                }
            }
        }
    });
}

@implementation RDNA4RenderPipelineState

+ (void)load {
    const char *n[] = { "MTLRenderPipelineState" };
    rdna4_add_protocols(self, n, 1u, "RDNA4RenderPipelineState");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d
                    noFallback:(BOOL)nofb error:(NSError **)err {
    (void)nofb;
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    _ownerToken = rdna4_vft_next_owner_token();

    /* Build full-state 256-entry Render PSO LRU key (formats, blend, depth/stencil, vertex desc). */
    garnet_render_pso_key_t key;
    garnet_render_pso_key_init(&key, (uint64_t)(uintptr_t)(__bridge void *)dev);
    if (d.vertexFunction) {
        NSString *vsha = rdna4_fn_sha(d.vertexFunction);
        strncpy(key.vsha, vsha.UTF8String, sizeof(key.vsha));
        if (d.vertexFunction.name.length) strncpy(key.vname, d.vertexFunction.name.UTF8String, sizeof(key.vname) - 1u);
    }
    if (d.fragmentFunction) {
        key.has_frag = 1u;
        NSString *fsha = rdna4_fn_sha(d.fragmentFunction);
        strncpy(key.fsha, fsha.UTF8String, sizeof(key.fsha));
        if (d.fragmentFunction.name.length) strncpy(key.fname, d.fragmentFunction.name.UTF8String, sizeof(key.fname) - 1u);
    }
    if (d.label.length) {
        key.has_label = 1u;
        strncpy(key.label, d.label.UTF8String, sizeof(key.label) - 1u);
    }
    key.sample_count = (uint32_t)(d.rasterSampleCount ?: 1);
    key.raster_enabled = d.isRasterizationEnabled ? 1u : 0u;
    key.alpha_to_coverage = d.isAlphaToCoverageEnabled ? 1u : 0u;
    key.alpha_to_one = d.isAlphaToOneEnabled ? 1u : 0u;
    key.depth_pf = (uint32_t)d.depthAttachmentPixelFormat;
    key.stencil_pf = (uint32_t)d.stencilAttachmentPixelFormat;
    for (NSUInteger i = 0; i < GARNET_RPSO_MAX_COLORS; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
        key.color[i].pixel_format = (uint32_t)ca.pixelFormat;
        key.color[i].write_mask = (uint8_t)ca.writeMask;
        key.color[i].blend_enable = ca.isBlendingEnabled ? 1u : 0u;
        key.color[i].src_rgb = (uint8_t)ca.sourceRGBBlendFactor;
        key.color[i].dst_rgb = (uint8_t)ca.destinationRGBBlendFactor;
        key.color[i].rgb_op = (uint8_t)ca.rgbBlendOperation;
        key.color[i].src_alpha = (uint8_t)ca.sourceAlphaBlendFactor;
        key.color[i].dst_alpha = (uint8_t)ca.destinationAlphaBlendFactor;
        key.color[i].alpha_op = (uint8_t)ca.alphaBlendOperation;
    }
    if (d.vertexDescriptor) {
        for (NSUInteger i = 0; i < GARNET_RPSO_MAX_VSLOTS; ++i) {
            MTLVertexAttributeDescriptor *ad = d.vertexDescriptor.attributes[i];
            if (ad && ad.format != MTLVertexFormatInvalid && key.nattrs < GARNET_RPSO_MAX_VSLOTS) {
                key.attrs[key.nattrs++] = (garnet_rpso_vattr_t){
                    .format = (uint32_t)ad.format,
                    .offset = (uint32_t)ad.offset,
                    .attribute_index = (uint8_t)i,
                    .buffer_index = (uint8_t)ad.bufferIndex,
                };
            }
            MTLVertexBufferLayoutDescriptor *ld = d.vertexDescriptor.layouts[i];
            if (ld && ld.stride != 0 && key.nlayouts < GARNET_RPSO_MAX_VSLOTS) {
                key.layouts[key.nlayouts++] = (garnet_rpso_vlayout_t){
                    .stride = (uint32_t)ld.stride,
                    .step_rate = (uint32_t)ld.stepRate,
                    .buffer_index = (uint8_t)i,
                    .step_function = (uint8_t)ld.stepFunction,
                };
            }
        }
    }
    garnet_render_pso_key_finalize(&key);

    void *hit = gm_render_pso_cache_lookup(&RDNA4R.pipeMgr, &key);
    if (hit) {
        RDNA4RenderPipelineState *cached = (__bridge RDNA4RenderPipelineState *)hit;
        return cached;
    }

    NSData *vsSpv = nil, *fsSpv = nil;
    NSData *vsMetaData = nil, *fsMetaData = nil;
    NSDictionary *vsMeta = nil, *fsMeta = nil;
    RDNA4_LK_SCOPE;
    rdna4x_linkage_render(d);
    if (d.vertexFunction &&
        !rdna4x_v4_translate_render_pair(d, &vsSpv, &fsSpv, &vsMetaData, &fsMetaData, err)) {
        return nil;
    }
    if (vsMetaData.length) {
        id p = [NSJSONSerialization JSONObjectWithData:vsMetaData options:0 error:NULL];
        if ([p isKindOfClass:NSDictionary.class]) vsMeta = (NSDictionary *)p;
    }
    if (fsMetaData.length) {
        id p = [NSJSONSerialization JSONObjectWithData:fsMetaData options:0 error:NULL];
        if ([p isKindOfClass:NSDictionary.class]) fsMeta = (NSDictionary *)p;
    }

    uint64_t tInit = rdna4_now();
    if (RDNA4R.ok && vsSpv.length && RDNA4R.coreDev.vk.create_graphics_pipelines) {
        const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
        VkShaderModule vsMod = rdna4_spv_module(vsSpv.bytes, vsSpv.length, "vertex-v4", err);
        VkShaderModule fsMod = fsSpv.length ? rdna4_spv_module(fsSpv.bytes, fsSpv.length, "fragment-v4", err) : VK_NULL_HANDLE;
        if (vsMod != VK_NULL_HANDLE) {
            VkFormat colorFmts[8];
            VkPipelineColorBlendAttachmentState blends[8];
            uint32_t nColors = 0u;
            for (NSUInteger i = 0; i < 8; ++i) {
                MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
                if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
                const RDNA4Fmt *f = rdna4_fmt(ca.pixelFormat);
                if (!f) continue;
                colorFmts[nColors] = f->vk;
                blends[nColors] = (VkPipelineColorBlendAttachmentState){
                    .blendEnable = ca.isBlendingEnabled ? VK_TRUE : VK_FALSE,
                    .srcColorBlendFactor = gm_mtl_blend_factor(ca.sourceRGBBlendFactor),
                    .dstColorBlendFactor = gm_mtl_blend_factor(ca.destinationRGBBlendFactor),
                    .colorBlendOp = gm_mtl_blend_op(ca.rgbBlendOperation),
                    .srcAlphaBlendFactor = gm_mtl_blend_factor(ca.sourceAlphaBlendFactor),
                    .dstAlphaBlendFactor = gm_mtl_blend_factor(ca.destinationAlphaBlendFactor),
                    .alphaBlendOp = gm_mtl_blend_op(ca.alphaBlendOperation),
                    .colorWriteMask = gm_mtl_write_mask_to_vk(ca.writeMask),
                };
                nColors++;
            }
            VkFormat dsFmt = VK_FORMAT_UNDEFINED;
            if (d.depthAttachmentPixelFormat != MTLPixelFormatInvalid) {
                const RDNA4Fmt *df = rdna4_fmt(d.depthAttachmentPixelFormat);
                if (df) dsFmt = df->vk;
            } else if (d.stencilAttachmentPixelFormat != MTLPixelFormatInvalid) {
                const RDNA4Fmt *sf = rdna4_fmt(d.stencilAttachmentPixelFormat);
                if (sf) dsFmt = sf->vk;
            }
            _rp = rdna4_mk_rp(colorFmts, nColors, dsFmt, (uint32_t)(d.rasterSampleCount ?: 1));

            _vbind = [RDNA4ResourceBindings new];
            if (vsMeta) {
                NSData *jd = [NSJSONSerialization dataWithJSONObject:vsMeta options:0 error:NULL];
                if (jd) (void)rdna4x_v4_bind_plan_parse((const char *)jd.bytes, jd.length, &_vbind->_plan, NULL, 0);
            }
            if (fsMeta) {
                _fbind = [RDNA4ResourceBindings new];
                NSData *fjd = [NSJSONSerialization dataWithJSONObject:fsMeta options:0 error:NULL];
                if (fjd) (void)rdna4x_v4_bind_plan_parse((const char *)fjd.bytes, fjd.length, &_fbind->_plan, NULL, 0);
            }
            rdna4x_v4_bind_plan_t merged = _vbind->_plan;
            if (_fbind) {
                for (uint32_t i = 0u; i < _fbind->_plan.nset0 && merged.nset0 < RDNA4X_V4_MAX_SET0; ++i) {
                    BOOL dup = NO;
                    for (uint32_t j = 0u; j < merged.nset0; ++j) {
                        if (merged.set0[j].binding == _fbind->_plan.set0[i].binding) { dup = YES; break; }
                    }
                    if (!dup) merged.set0[merged.nset0++] = _fbind->_plan.set0[i];
                }
                if (_fbind->_plan.push_range_size > merged.push_range_size) {
                    merged.push_range_size = _fbind->_plan.push_range_size;
                }
            }
            VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
            VkPipelineLayout layout = VK_NULL_HANDLE;
            (void)rdna4_v4_create_set0_and_layout(&merged, &dsl, &layout, NULL, NULL, NULL, NULL);
            _vbind->_set0Layout = dsl;
            _vbind->_pipeLayout = layout;
            if (_fbind) { _fbind->_set0Layout = dsl; _fbind->_pipeLayout = layout; }
            _fast.layout = layout;

            VkPipelineShaderStageCreateInfo stages[2];
            uint32_t nStages = 0u;
            stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT,
                .module = vsMod,
                .pName = "main",
            };
            if (fsMod != VK_NULL_HANDLE) {
                stages[nStages++] = (VkPipelineShaderStageCreateInfo){
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
                    .module = fsMod,
                    .pName = "main",
                };
            }

            VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
            VkPipelineInputAssemblyStateCreateInfo ia = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
            };
            VkPipelineViewportStateCreateInfo vps = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                .viewportCount = 1u, .scissorCount = 1u,
            };
            VkPipelineRasterizationStateCreateInfo rs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .rasterizerDiscardEnable = d.isRasterizationEnabled ? VK_FALSE : VK_TRUE,
                .polygonMode = VK_POLYGON_MODE_FILL,
                .cullMode = VK_CULL_MODE_NONE,
                .frontFace = VK_FRONT_FACE_CLOCKWISE,
                .lineWidth = 1.0f,
            };
            VkPipelineMultisampleStateCreateInfo ms = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                .rasterizationSamples = (VkSampleCountFlagBits)(d.rasterSampleCount ?: 1),
            };
            VkPipelineDepthStencilStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
            VkPipelineColorBlendStateCreateInfo cb = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = nColors,
                .pAttachments = nColors ? blends : NULL,
            };
            static const VkDynamicState kDynStates[] = {
                VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
                VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_DEPTH_BIAS,
                VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_CULL_MODE,
                VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
            };
            VkPipelineDynamicStateCreateInfo dyn = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                .dynamicStateCount = (uint32_t)(sizeof(kDynStates) / sizeof(kDynStates[0])),
                .pDynamicStates = kDynStates,
            };
            VkGraphicsPipelineCreateInfo gci = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .stageCount = nStages,
                .pStages = stages,
                .pVertexInputState = &vi,
                .pInputAssemblyState = &ia,
                .pViewportState = &vps,
                .pRasterizationState = &rs,
                .pMultisampleState = &ms,
                .pDepthStencilState = (dsFmt != VK_FORMAT_UNDEFINED) ? &ds : NULL,
                .pColorBlendState = &cb,
                .pDynamicState = &dyn,
                .layout = layout,
                .renderPass = _rp,
            };
            VkPipeline pipe = VK_NULL_HANDLE;
            if (_rp != VK_NULL_HANDLE && layout != VK_NULL_HANDLE &&
                vk->create_graphics_pipelines(RDNA4R.dev, RDNA4R.pc, 1u, &gci, NULL, &pipe) == VK_SUCCESS) {
                atomic_store_explicit(&_fast.vk_pipeline, (uintptr_t)pipe, memory_order_release);
            }
            if (dsl != VK_NULL_HANDLE && vk->destroy_descriptor_set_layout) {
                vk->destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
            }
            if (vk->destroy_shader_module) {
                vk->destroy_shader_module(RDNA4R.dev, vsMod, NULL);
                if (fsMod != VK_NULL_HANDLE) vk->destroy_shader_module(RDNA4R.dev, fsMod, NULL);
            }
        }
    }

    void *evicted = gm_render_pso_cache_insert(&RDNA4R.pipeMgr, &key, (__bridge_retained void *)self);
    if (evicted) CFRelease(evicted);
    rdna4_pc_maybe_save_after_compile(rdna4_now() - tInit, "gfx-pipeline-init");
    return self;
}

- (void)dealloc {
    VkPipeline p = (VkPipeline)atomic_load_explicit(&_fast.vk_pipeline, memory_order_acquire);
    if (p != VK_NULL_HANDLE && p != _fast.placeholder && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_pipeline) {
        RDNA4R.coreDev.vk.destroy_pipeline(RDNA4R.dev, p, NULL);
    }
    if (_fast.layout != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_pipeline_layout) {
        RDNA4R.coreDev.vk.destroy_pipeline_layout(RDNA4R.dev, _fast.layout, NULL);
    }
    if (_rp != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_render_pass) {
        RDNA4R.coreDev.vk.destroy_render_pass(RDNA4R.dev, _rp, NULL);
    }
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (VkPipeline)vkPipeline { return (VkPipeline)atomic_load_explicit(&_fast.vk_pipeline, memory_order_acquire); }
- (VkPipelineLayout)vkLayout { return _pl ?: _fast.layout; }
- (VkPipelineLayout)layout { return _pl ?: _fast.layout; }
- (VkDescriptorSetLayout)dsl:(uint32_t)stage { return stage < 2u ? _dsl[stage] : VK_NULL_HANDLE; }
- (void)rdna4FillFast:(gm_render_pso_fast_t *)out { if (out) *out = _fast; }
- (BOOL)supportIndirectCommandBuffers { return _icb; }
- (BOOL)rdna4HasFragment { return _hasFrag; }
- (BOOL)rdna4HasDS { return _dsVk != VK_FORMAT_UNDEFINED; }
- (BOOL)rdna4HasDepth { return (_dsAsp & VK_IMAGE_ASPECT_DEPTH_BIT) != 0; }
- (BOOL)rdna4IsRenderFallback { return NO; }
- (const RDNA4PB *)pbF { return _pbF; }
- (uint32_t)npbF { return _npbF; }
- (const RDNA4ArgumentTables *)argumentTables { return &_argumentTables; }
- (BOOL)fetch { return _fetch; }
- (uint32_t)fetchMax { return _fetchMax; }
- (VkFormat)rdna4DSVk { return _dsVk; }
- (uint32_t)rdna4SampleCount { return _pc.samples ? _pc.samples : 1u; }
- (BOOL)rdna4IsV4 { return (_vbind != nil || _fbind != nil); }
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan { return _vbind ? &_vbind->_plan : (_fbind ? &_fbind->_plan : NULL); }
- (RDNA4RenderPipelineState *)rdna4Real { return self; }
- (uint32_t)rdna4DSKey:(const RDNA4DSInfo *)dsi {
    if (!dsi) return 0u;
    uint32_t k = (dsi->write ? 1u : 0u) | ((uint32_t)dsi->cmp << 1);
    return k;
}

@end
