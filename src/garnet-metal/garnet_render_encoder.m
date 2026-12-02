/*
 * garnet_render_encoder.m - Production RDNA4RenderEncoder ObjC ABI shell over
 * core/gm_render_compute_encode and core/gm_binding_encode: real VkRenderPass /
 * VkFramebuffer lifecycle, dynamic state 3, backing_gen draw-state deduplication,
 * ABI v4 Set-0 binding, indexed & indirect draws, read-only NoCopy enforcement,
 * and occlusion query pool state machine.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"

typedef struct {
    rdna4dc_enc dc;
} RDNA4RenderEncCache;

static VkAttachmentLoadOp gm_mtl_load_op(MTLLoadAction a) {
    switch (a) {
    case MTLLoadActionLoad:  return VK_ATTACHMENT_LOAD_OP_LOAD;
    case MTLLoadActionClear: return VK_ATTACHMENT_LOAD_OP_CLEAR;
    default:                 return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    }
}

static VkAttachmentStoreOp gm_mtl_store_op(MTLStoreAction a, BOOL hasResolve) {
    return gm_store_action_vk((uint32_t)a, hasResolve ? true : false);
}

@implementation RDNA4RenderEncoder

+ (void)load {
    const char *n[] = { "MTLRenderCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4RenderEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d {
    self = [super init];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    gm_draw_cache_reset(&_dc);
    _dynDirty = GARNET_DYN_ALL;
    _cull = VK_CULL_MODE_NONE;
    _front = VK_FRONT_FACE_CLOCKWISE;
    _rtW = (uint32_t)(d.renderTargetWidth ?: 0);
    _rtH = (uint32_t)(d.renderTargetHeight ?: 0);
    _rtLayers = (uint32_t)(d.renderTargetArrayLength ?: 1);

    if (!cb || ![cb rdna4EnsureRecording]) return self;
    _cmd = [cb vk];

    BOOL colorRO[8] = { NO };
    uint32_t colorCount = 0u;
    VkAttachmentDescription atts[17];
    VkImageView views[17];
    VkClearValue clears[17];
    VkAttachmentReference colorRefs[8];
    VkAttachmentReference resolveRefs[8];
    uint32_t nAtts = 0u;
    BOOL hasResolve = NO;

    for (NSUInteger i = 0; i < 8; ++i) {
        colorRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
        resolveRefs[i] = (VkAttachmentReference){ VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
        MTLRenderPassColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca.texture || ![ca.texture isKindOfClass:RDNA4Texture.class]) continue;
        RDNA4Texture *t = (RDNA4Texture *)ca.texture;
        colorRO[i] = t->_hostReadOnly;
        if (colorRO[i]) _hostWriteDropped = YES;
        colorCount = (uint32_t)(i + 1u);
        [cb rdna4Retain:t];
        [cb rdna4IOWritten:t];
        if (!_rtW) _rtW = (uint32_t)(t->_w >> ca.level ?: 1);
        if (!_rtH) _rtH = (uint32_t)(t->_h >> ca.level ?: 1);

        const RDNA4Fmt *f = rdna4_fmt(t->_pf);
        if (!f || t->_view == VK_NULL_HANDLE) continue;
        rdna4_tex_to(_cmd, t, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

        uint32_t ci = nAtts++;
        atts[ci] = (VkAttachmentDescription){
            .format = f->vk,
            .samples = (VkSampleCountFlagBits)(t->_samples ?: 1),
            .loadOp = gm_mtl_load_op(ca.loadAction),
            .storeOp = gm_mtl_store_op(ca.storeAction, ca.resolveTexture != nil),
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        views[ci] = t->_view;
        double rgba[4] = { ca.clearColor.red, ca.clearColor.green, ca.clearColor.blue, ca.clearColor.alpha };
        memset(&clears[ci], 0, sizeof(clears[ci]));
        if (!gm_intfmt_clear_value((uint32_t)t->_pf, rgba, &clears[ci].color)) {
            clears[ci].color.float32[0] = (float)rgba[0];
            clears[ci].color.float32[1] = (float)rgba[1];
            clears[ci].color.float32[2] = (float)rgba[2];
            clears[ci].color.float32[3] = (float)rgba[3];
        }
        colorRefs[i] = (VkAttachmentReference){ ci, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };

        if (ca.resolveTexture && [ca.resolveTexture isKindOfClass:RDNA4Texture.class]) {
            RDNA4Texture *rt = (RDNA4Texture *)ca.resolveTexture;
            if (rt->_hostReadOnly) _hostWriteDropped = YES;
            [cb rdna4Retain:rt];
            [cb rdna4IOWritten:rt];
            const RDNA4Fmt *rf = rdna4_fmt(rt->_pf);
            if (rf && rt->_view != VK_NULL_HANDLE) {
                rdna4_tex_to(_cmd, rt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                uint32_t ri = nAtts++;
                atts[ri] = (VkAttachmentDescription){
                    .format = rf->vk,
                    .samples = VK_SAMPLE_COUNT_1_BIT,
                    .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                };
                views[ri] = rt->_view;
                memset(&clears[ri], 0, sizeof(clears[ri]));
                resolveRefs[i] = (VkAttachmentReference){ ri, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
                hasResolve = YES;
            }
        }
    }

    RDNA4Texture *depthTex = (d.depthAttachment.texture && [d.depthAttachment.texture isKindOfClass:RDNA4Texture.class])
                             ? (RDNA4Texture *)d.depthAttachment.texture : nil;
    RDNA4Texture *stencilTex = (d.stencilAttachment.texture && [d.stencilAttachment.texture isKindOfClass:RDNA4Texture.class])
                               ? (RDNA4Texture *)d.stencilAttachment.texture : nil;
    BOOL depthRO = depthTex ? depthTex->_hostReadOnly : NO;
    BOOL stencilRO = stencilTex ? stencilTex->_hostReadOnly : NO;
    if (depthRO || stencilRO) _hostWriteDropped = YES;

    if (_hostWriteDropped) {
        [_cb rdna4Fail:rdna4_err(60, @"read-only NoCopy render target attachment rejected")];
        return self;
    }
    if (!gm_render_validate_attachments(&cb->_core, (const bool *)colorRO, colorCount, depthRO ? true : false, stencilRO ? true : false)) {
        [_cb rdna4Fail:rdna4_err(60, @"read-only render attachment rejected")];
        return self;
    }

    VkAttachmentReference dsRef = { VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_UNDEFINED };
    RDNA4Texture *dsTex = depthTex ?: stencilTex;
    if (dsTex) {
        [cb rdna4Retain:dsTex];
        if (!_rtW) _rtW = (uint32_t)(dsTex->_w ?: 1);
        if (!_rtH) _rtH = (uint32_t)(dsTex->_h ?: 1);
        const RDNA4Fmt *dsf = rdna4_fmt(dsTex->_pf);
        if (dsf && dsTex->_view != VK_NULL_HANDLE) {
            rdna4_tex_to(_cmd, dsTex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
            uint32_t di = nAtts++;
            bool hasDepth = (depthTex != nil);
            bool hasStencil = (stencilTex != nil);
            atts[di] = (VkAttachmentDescription){
                .format = dsf->vk,
                .samples = (VkSampleCountFlagBits)(dsTex->_samples ?: 1),
                .loadOp = gm_continuation_load_op(hasDepth, gm_mtl_load_op(d.depthAttachment.loadAction)),
                .storeOp = hasDepth ? gm_mtl_store_op(d.depthAttachment.storeAction, NO) : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .stencilLoadOp = gm_continuation_load_op(hasStencil, gm_mtl_load_op(d.stencilAttachment.loadAction)),
                .stencilStoreOp = hasStencil ? gm_mtl_store_op(d.stencilAttachment.storeAction, NO) : VK_ATTACHMENT_STORE_OP_DONT_CARE,
                .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            };
            views[di] = dsTex->_view;
            clears[di].depthStencil.depth = (float)d.depthAttachment.clearDepth;
            clears[di].depthStencil.stencil = d.stencilAttachment.clearStencil;
            dsRef = (VkAttachmentReference){ di, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        }
    }

    if (d.visibilityResultBuffer && [d.visibilityResultBuffer isKindOfClass:RDNA4Buffer.class]) {
        _visBuf = (RDNA4Buffer *)d.visibilityResultBuffer;
        [cb rdna4Retain:_visBuf];
        gm_occ_init(&_occ, (uint64_t)_visBuf->_len);
        if (RDNA4R.ok && RDNA4R.coreDev.vk.create_query_pool) {
            VkQueryPoolCreateInfo qci = {
                .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                .queryType = VK_QUERY_TYPE_OCCLUSION,
                .queryCount = GM_OCC_MAX_QUERIES,
            };
            if (RDNA4R.coreDev.vk.create_query_pool(RDNA4R.dev, &qci, NULL, &_occPool) == VK_SUCCESS) {
                [cb rdna4DeferQueryPool:_occPool];
                if (RDNA4R.coreDev.vk.cmd_reset_query_pool) {
                    RDNA4R.coreDev.vk.cmd_reset_query_pool(_cmd, _occPool, 0u, GM_OCC_MAX_QUERIES);
                }
            }
        }
    }

    if (!_rtW) _rtW = 1u;
    if (!_rtH) _rtH = 1u;

    if (RDNA4R.ok && nAtts > 0u && RDNA4R.coreDev.vk.create_render_pass && RDNA4R.coreDev.vk.create_framebuffer) {
        VkSubpassDescription sub = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = colorCount,
            .pColorAttachments = colorCount ? colorRefs : NULL,
            .pResolveAttachments = (colorCount && hasResolve) ? resolveRefs : NULL,
            .pDepthStencilAttachment = (dsRef.attachment != VK_ATTACHMENT_UNUSED) ? &dsRef : NULL,
        };
        VkRenderPassCreateInfo rpci = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = nAtts,
            .pAttachments = atts,
            .subpassCount = 1u,
            .pSubpasses = &sub,
        };
        if (RDNA4R.coreDev.vk.create_render_pass(RDNA4R.dev, &rpci, NULL, &_rp) == VK_SUCCESS) {
            VkFramebufferCreateInfo fbci = {
                .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                .renderPass = _rp,
                .attachmentCount = nAtts,
                .pAttachments = views,
                .width = _rtW,
                .height = _rtH,
                .layers = _rtLayers ? _rtLayers : 1u,
            };
            if (RDNA4R.coreDev.vk.create_framebuffer(RDNA4R.dev, &fbci, NULL, &_fb) == VK_SUCCESS) {
                [cb rdna4DeferFramebuffer:_fb renderPass:_rp];
                VkRenderPassBeginInfo rpbi = {
                    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                    .renderPass = _rp,
                    .framebuffer = _fb,
                    .renderArea = { { 0, 0 }, { _rtW, _rtH } },
                    .clearValueCount = nAtts,
                    .pClearValues = clears,
                };
                if (RDNA4R.coreDev.vk.cmd_begin_render_pass) {
                    RDNA4R.coreDev.vk.cmd_begin_render_pass(_cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
                    _inPass = YES;
                }
            } else {
                [cb rdna4DeferFramebuffer:VK_NULL_HANDLE renderPass:_rp];
            }
        }
    }

    MTLViewport defVp = { 0.0, 0.0, (double)_rtW, (double)_rtH, 0.0, 1.0 };
    MTLScissorRect defSr = { 0, 0, _rtW, _rtH };
    [self setViewport:defVp];
    [self setScissorRect:defSr];
    return self;
}

- (id)device { return _dev; }
- (void)setLineWidth:(float)w { (void)w; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pso {
    if (![pso isKindOfClass:RDNA4RenderPipelineState.class]) return;
    RDNA4RenderPipelineState *rp = (RDNA4RenderPipelineState *)pso;
    _pso = rp;
    [_cb rdna4Retain:rp];
    VkPipeline vkp = [rp vkPipeline];
    RDNA4RenderEncCache localSc = { 0 }, *sc = &localSc;
    if (!rdna4dc_enc_pipe_same(&sc->dc, (uint64_t)(uintptr_t)vkp)) {
        _dynDirty = GARNET_DYN_ALL;
        if (gm_draw_cache_bind_pipeline(&_dc, vkp) && _cmd != VK_NULL_HANDLE && RDNA4R.ok &&
            RDNA4R.coreDev.vk.cmd_bind_pipeline) {
            RDNA4R.coreDev.vk.cmd_bind_pipeline(_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkp);
        }
    }
}

- (void)setViewport:(MTLViewport)vp {
    _vp = vp;
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_viewport) {
        VkViewport vkv = {
            .x = (float)vp.originX,
            .y = (float)(vp.originY + vp.height),
            .width = (float)vp.width,
            .height = -(float)vp.height,
            .minDepth = (float)vp.znear,
            .maxDepth = (float)vp.zfar,
        };
        RDNA4R.coreDev.vk.cmd_set_viewport(_cmd, 0u, 1u, &vkv);
    }
}

- (void)setViewports:(const MTLViewport *)vps count:(NSUInteger)count {
    if (!vps || !count) return;
    _vp = vps[0];
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_viewport) {
        NSUInteger n = count > 16 ? 16 : count;
        VkViewport vkvs[16];
        for (NSUInteger i = 0; i < n; ++i) {
            vkvs[i] = (VkViewport){
                .x = (float)vps[i].originX,
                .y = (float)(vps[i].originY + vps[i].height),
                .width = (float)vps[i].width,
                .height = -(float)vps[i].height,
                .minDepth = (float)vps[i].znear,
                .maxDepth = (float)vps[i].zfar,
            };
        }
        RDNA4R.coreDev.vk.cmd_set_viewport(_cmd, 0u, (uint32_t)n, vkvs);
    }
}

- (void)setScissorRect:(MTLScissorRect)rect {
    _sr = rect;
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_scissor) {
        VkRect2D sc = { { (int32_t)rect.x, (int32_t)rect.y }, { (uint32_t)rect.width, (uint32_t)rect.height } };
        RDNA4R.coreDev.vk.cmd_set_scissor(_cmd, 0u, 1u, &sc);
    }
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (!rects || !count) return;
    _sr = rects[0];
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_scissor) {
        NSUInteger n = count > 16 ? 16 : count;
        VkRect2D scs[16];
        for (NSUInteger i = 0; i < n; ++i) {
            scs[i] = (VkRect2D){ { (int32_t)rects[i].x, (int32_t)rects[i].y },
                                 { (uint32_t)rects[i].width, (uint32_t)rects[i].height } };
        }
        RDNA4R.coreDev.vk.cmd_set_scissor(_cmd, 0u, (uint32_t)n, scs);
    }
}

- (void)setCullMode:(MTLCullMode)mode {
    _dynDirty |= GARNET_DYN_RAST;
    VkCullModeFlags cull = (mode == MTLCullModeFront) ? VK_CULL_MODE_FRONT_BIT :
                           (mode == MTLCullModeBack) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    _cull = cull;
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE && RDNA4R.cmdSetCullMode) {
        RDNA4R.cmdSetCullMode(cmd, cull);
    }
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    _dynDirty |= GARNET_DYN_RAST;
    VkFrontFace front = (winding == MTLWindingClockwise) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    _front = front;
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE && RDNA4R.cmdSetFrontFace) {
        RDNA4R.cmdSetFrontFace(cmd, front);
    }
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)mode {
    _dynDirty |= GARNET_DYN_RAST;
    _fillLine = (mode == MTLTriangleFillModeLines);
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE && RDNA4R.cmdSetPolygonMode) {
        RDNA4R.cmdSetPolygonMode(cmd, _fillLine ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    }
}

- (void)setDepthClipMode:(MTLDepthClipMode)mode {
    _dynDirty |= GARNET_DYN_RAST;
    _depthClamp = (mode == MTLDepthClipModeClamp);
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE && RDNA4R.cmdSetDepthClampEnable) {
        RDNA4R.cmdSetDepthClampEnable(cmd, _depthClamp ? VK_TRUE : VK_FALSE);
    }
}

- (void)setDepthBias:(float)depthBias slopeScale:(float)slopeScale clamp:(float)clamp {
    _bias[0] = depthBias;
    _bias[1] = clamp;
    _bias[2] = slopeScale;
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_depth_bias) {
        RDNA4R.coreDev.vk.cmd_set_depth_bias(_cmd, depthBias, clamp, slopeScale);
    }
}

- (void)setBlendColorRed:(float)r green:(float)g blue:(float)b alpha:(float)a {
    _blend[0] = r; _blend[1] = g; _blend[2] = b; _blend[3] = a;
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_blend_constants) {
        RDNA4R.coreDev.vk.cmd_set_blend_constants(_cmd, _blend);
    }
}

- (void)setStencilReferenceValue:(uint32_t)ref {
    [self setStencilFrontReferenceValue:ref backReferenceValue:ref];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontRef backReferenceValue:(uint32_t)backRef {
    _sref[0] = frontRef;
    _sref[1] = backRef;
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_stencil_reference) {
        RDNA4R.coreDev.vk.cmd_set_stencil_reference(_cmd, VK_STENCIL_FACE_FRONT_BIT, frontRef);
        RDNA4R.coreDev.vk.cmd_set_stencil_reference(_cmd, VK_STENCIL_FACE_BACK_BIT, backRef);
    }
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)ds {
    _dynDirty |= GARNET_DYN_STENCIL_M | GARNET_DYN_DS_OP;
    if (![ds isKindOfClass:RDNA4DepthStencilState.class]) return;
    _dsState = (RDNA4DepthStencilState *)ds;
    [_cb rdna4Retain:_dsState];
    VkCommandBuffer cmd = _cmd;
    if (cmd == VK_NULL_HANDLE) return;
    const gm_depth_stencil_state_t *st = [_dsState rdna4State];
    if (RDNA4R.cmdSetDepthTestEnable) RDNA4R.cmdSetDepthTestEnable(cmd, st->depth_test_enable ? VK_TRUE : VK_FALSE);
    if (RDNA4R.cmdSetStencilOp) {
        RDNA4R.cmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT,
                               st->front.failOp, st->front.passOp, st->front.depthFailOp, st->front.compareOp);
        RDNA4R.cmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT,
                               st->back.failOp, st->back.passOp, st->back.depthFailOp, st->back.compareOp);
    }
    if (RDNA4R.ok && RDNA4R.coreDev.vk.cmd_set_stencil_compare_mask && RDNA4R.coreDev.vk.cmd_set_stencil_write_mask) {
        RDNA4R.coreDev.vk.cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, st->front.compareMask);
        RDNA4R.coreDev.vk.cmd_set_stencil_compare_mask(cmd, VK_STENCIL_FACE_BACK_BIT, st->back.compareMask);
        RDNA4R.coreDev.vk.cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_FRONT_BIT, st->front.writeMask);
        RDNA4R.coreDev.vk.cmd_set_stencil_write_mask(cmd, VK_STENCIL_FACE_BACK_BIT, st->back.writeMask);
    }
}

- (void)setVisibilityResultMode:(MTLVisibilityResultMode)mode offset:(NSUInteger)offset {
    if (_occPool == VK_NULL_HANDLE) return;
    uint32_t endIdx = 0u;
    if (gm_occ_end(&_occ, &endIdx) && RDNA4R.coreDev.vk.cmd_end_query) {
        RDNA4R.coreDev.vk.cmd_end_query(_cmd, _occPool, endIdx);
    }
    gm_vis_mode_t m = (mode == MTLVisibilityResultModeBoolean) ? GM_VIS_MODE_BOOLEAN :
                      (mode == MTLVisibilityResultModeCounting) ? GM_VIS_MODE_COUNTING : GM_VIS_MODE_DISABLED;
    (void)gm_occ_set(&_occ, m, (uint64_t)offset);
}

/* ---- Vertex stage bindings ---- */
- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b) {
        [_cb rdna4Retain:b];
        [b rdna4NotePreEncodeWrite:NO optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_vslots, (uint32_t)idx, b, (uint64_t)off);
}

- (void)setVertexBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setVertexBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < GM_STAGE_MAX_BUFS) _vslots.bufs[idx].offset = (uint64_t)off;
}

- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setVertexBuffer:b offset:off atIndex:idx];
    }
}

- (void)setVertexTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_TEXS) return;
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (t) [_cb rdna4Retain:t];
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    _vslots.tex_res_ids[idx] = rid;
    if (idx < 64u) {
        if (rid) _vslots.tex_mask_lo |= (1ull << idx);
        else _vslots.tex_mask_lo &= ~(1ull << idx);
    } else {
        if (rid) _vslots.tex_mask_hi |= (1ull << (idx - 64u));
        else _vslots.tex_mask_hi &= ~(1ull << (idx - 64u));
    }
}

- (void)setVertexTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setVertexSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_SAMPS) return;
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? s->_v4ResId : 0ull;
    _vslots.samp_res_ids[idx] = rid;
    if (rid) _vslots.samp_mask |= (1u << idx);
    else _vslots.samp_mask &= ~(1u << idx);
}

- (void)setVertexSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVertexSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

/* ---- Fragment stage bindings ---- */
- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b) {
        [_cb rdna4Retain:b];
        [b rdna4NotePreEncodeWrite:NO optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_fslots, (uint32_t)idx, b, (uint64_t)off);
}

- (void)setFragmentBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setFragmentBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < GM_STAGE_MAX_BUFS) _fslots.bufs[idx].offset = (uint64_t)off;
}

- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setFragmentBuffer:b offset:off atIndex:idx];
    }
}

- (void)setFragmentTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_TEXS) return;
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (t) [_cb rdna4Retain:t];
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    _fslots.tex_res_ids[idx] = rid;
    if (idx < 64u) {
        if (rid) _fslots.tex_mask_lo |= (1ull << idx);
        else _fslots.tex_mask_lo &= ~(1ull << idx);
    } else {
        if (rid) _fslots.tex_mask_hi |= (1ull << (idx - 64u));
        else _fslots.tex_mask_hi &= ~(1ull << (idx - 64u));
    }
}

- (void)setFragmentTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setFragmentSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_SAMPS) return;
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? s->_v4ResId : 0ull;
    _fslots.samp_res_ids[idx] = rid;
    if (rid) _fslots.samp_mask |= (1u << idx);
    else _fslots.samp_mask &= ~(1u << idx);
}

- (void)setFragmentSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setFragmentSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

/* Derive writable storage-buffer slot mask from the stage's ABI v4 binding plan so
 * read-only NoCopy vertex/uniform inputs work while read-only storage writes fail closed. */
static uint32_t gm_render_stage_write_mask(const RDNA4ResourceBindings *bind, uint32_t stageKind) {
    uint32_t mask = 0u;
    if (!bind) return 0u;
    const rdna4x_v4_bind_plan_t *pl = &bind->_plan;
    for (uint32_t i = 0u; i < pl->nset0; ++i) {
        if (pl->set0[i].slot_stage == stageKind &&
            pl->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
            pl->set0[i].slot_index < GM_STAGE_MAX_BUFS) {
            mask |= (1u << pl->set0[i].slot_index);
        }
    }
    return mask;
}

/* ---- Draw preparation & execution ---- */
- (BOOL)rdna4PrepareDrawTopology:(VkPrimitiveTopology)topo {
    if (!_cb || _cmd == VK_NULL_HANDLE) return NO;
    VkCommandBuffer cmd = _cmd;
    if (RDNA4R.cmdSetPrimitiveTopology) RDNA4R.cmdSetPrimitiveTopology(cmd, topo);
    if (RDNA4R.cmdSetPrimitiveRestartEnable) RDNA4R.cmdSetPrimitiveRestartEnable(cmd, VK_FALSE);
    if (RDNA4R.cmdSetPolygonMode) RDNA4R.cmdSetPolygonMode(cmd, _fillLine ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL);
    if (RDNA4R.cmdSetDepthClampEnable) RDNA4R.cmdSetDepthClampEnable(cmd, _depthClamp ? VK_TRUE : VK_FALSE);

    uint32_t vWriteMask = _pso ? gm_render_stage_write_mask(_pso->_vbind, RDNA4X_V4_STAGE_VERTEX) : 0u;
    uint32_t fWriteMask = _pso ? gm_render_stage_write_mask(_pso->_fbind, RDNA4X_V4_STAGE_FRAGMENT) : 0u;
    BOOL roV = gm_stage_has_readonly_write(&_vslots, vWriteMask) ? YES : NO;
    BOOL roF = gm_stage_has_readonly_write(&_fslots, fWriteMask) ? YES : NO;
    if (roV || roF) {
        [_cb rdna4Fail:rdna4_err(61, @"read-only NoCopy render stage write rejected")];
        return NO;
    }
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    gm_stage_sync_backing_gen(&_vslots, &_dc, GM_DIRTY_VSTAGE);
    gm_stage_sync_backing_gen(&_fslots, &_dc, GM_DIRTY_FSTAGE);

    if (_pso && _pso->_vbind && [_pso vkLayout] != VK_NULL_HANDLE) {
        rdna4x_v4_stage_inputs_t vin;
        gm_pack_v4_stage_inputs(&_vslots, 0ull, 0ull, 0ull, &vin);
        gm_v4_bind_stage_set0(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, RDNA4X_V4_STAGE_VERTEX,
                              [_pso vkLayout], &_pso->_vbind->_plan, &_vslots, &vin);
    }
    if (_pso && _pso->_fbind && [_pso vkLayout] != VK_NULL_HANDLE) {
        rdna4x_v4_stage_inputs_t fin;
        gm_pack_v4_stage_inputs(&_fslots, 0ull, 0ull, 0ull, &fin);
        gm_v4_bind_stage_set0(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, RDNA4X_V4_STAGE_FRAGMENT,
                              [_pso vkLayout], &_pso->_fbind->_plan, &_fslots, &fin);
    }
    if (_occPool != VK_NULL_HANDLE) {
        uint32_t beginIdx = 0u;
        if (gm_occ_on_draw(&_occ, &beginIdx) && RDNA4R.coreDev.vk.cmd_begin_query) {
            VkQueryControlFlags qf = (_occ.mode == GM_VIS_MODE_COUNTING) ? VK_QUERY_CONTROL_PRECISE_BIT : 0u;
            RDNA4R.coreDev.vk.cmd_begin_query(cmd, _occPool, beginIdx, qf);
        }
    }
    return YES;
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:1 baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount {
    [self drawPrimitives:type vertexStart:start vertexCount:count instanceCount:instCount baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start
           vertexCount:(NSUInteger)count instanceCount:(NSUInteger)instCount baseInstance:(NSUInteger)baseInst {
    if (![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    uint32_t vWriteMask = _pso ? gm_render_stage_write_mask(_pso->_vbind, RDNA4X_V4_STAGE_VERTEX) : 0u;
    uint32_t fWriteMask = _pso ? gm_render_stage_write_mask(_pso->_fbind, RDNA4X_V4_STAGE_FRAGMENT) : 0u;
    gm_render_record_draw(&RDNA4R.coreDev, &_cb->_core, &_dc, &_vslots, &_fslots,
                          vWriteMask, fWriteMask, _dc.bound_pipe, _cmd,
                          (uint32_t)count, (uint32_t)instCount, (uint32_t)start, (uint32_t)baseInst);
}

- (void)drawPrimitives:(MTLPrimitiveType)type indirectBuffer:(id<MTLBuffer>)indirectBuffer
  indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib || ![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4TouchManaged:ib];
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDIRECT;
    if (RDNA4R.coreDev.vk.cmd_draw_indirect) {
        RDNA4R.coreDev.vk.cmd_draw_indirect(_cmd, [ib vkBuffer], (VkDeviceSize)indirectBufferOffset, 1u, 16u);
    }
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:type indexCount:indexCount indexType:indexType indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset instanceCount:1 baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:type indexCount:indexCount indexType:indexType indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset instanceCount:instanceCount baseVertex:0 baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType indexBuffer:(id<MTLBuffer>)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex baseInstance:(NSUInteger)baseInstance {
    RDNA4Buffer *ib = [indexBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indexBuffer : nil;
    if (!ib || ![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4TouchManaged:ib];
    VkIndexType vkit = (indexType == MTLIndexTypeUInt32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    uint32_t gen = [ib rdna4BackingGen];
    if (gm_draw_cache_bind_ib(&_dc, [ib vkBuffer], (uint64_t)indexBufferOffset, gen, vkit) &&
        RDNA4R.coreDev.vk.cmd_bind_index_buffer) {
        RDNA4R.coreDev.vk.cmd_bind_index_buffer(_cmd, [ib vkBuffer], (VkDeviceSize)indexBufferOffset, vkit);
    }
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDEX;
    if (RDNA4R.coreDev.vk.cmd_draw_indexed) {
        RDNA4R.coreDev.vk.cmd_draw_indexed(_cmd, (uint32_t)indexCount, (uint32_t)instanceCount,
                                           0u, (int32_t)baseVertex, (uint32_t)baseInstance);
    }
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)type indexType:(MTLIndexType)indexType
                  indexBuffer:(id<MTLBuffer>)indexBuffer indexBufferOffset:(NSUInteger)indexBufferOffset
               indirectBuffer:(id<MTLBuffer>)indirectBuffer indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    RDNA4Buffer *ib = [indexBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indexBuffer : nil;
    RDNA4Buffer *ind = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib || !ind || ![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4Retain:ind];
    [_cb rdna4TouchManaged:ib];
    [_cb rdna4TouchManaged:ind];
    VkIndexType vkit = (indexType == MTLIndexTypeUInt32) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
    if (gm_draw_cache_bind_ib(&_dc, [ib vkBuffer], (uint64_t)indexBufferOffset, [ib rdna4BackingGen], vkit) &&
        RDNA4R.coreDev.vk.cmd_bind_index_buffer) {
        RDNA4R.coreDev.vk.cmd_bind_index_buffer(_cmd, [ib vkBuffer], (VkDeviceSize)indexBufferOffset, vkit);
    }
    _cb->_core.segment_work_mask |= GM_SEG_WORK_RENDER_DRAW | GM_SEG_WORK_RENDER_INDEX | GM_SEG_WORK_RENDER_INDIRECT;
    if (RDNA4R.coreDev.vk.cmd_draw_indexed_indirect) {
        RDNA4R.coreDev.vk.cmd_draw_indexed_indirect(_cmd, [ind vkBuffer], (VkDeviceSize)indirectBufferOffset, 1u, 20u);
    }
}

/* ---- Synchronization, residency, and debug ---- */
- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [_cb rdna4UseResource:resource usage:usage];
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    [_cb rdna4UseResource:resource usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [_cb rdna4UseResource:resources[i] usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count
               usage:(MTLResourceUsage)usage stages:(MTLRenderStages)stages {
    (void)stages;
    [self useResources:resources count:count usage:usage];
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (heap) { [_cb rdna4Retain:heap]; [_cb rdna4MarkIndirectAddressing]; }
}

- (void)useHeap:(id<MTLHeap>)heap stages:(MTLRenderStages)stages {
    (void)stages;
    [self useHeap:heap];
}

- (void)updateFence:(id<MTLFence>)fence afterStages:(MTLRenderStages)stages {
    (void)stages;
    if ([fence isKindOfClass:RDNA4Fence.class]) {
        atomic_store_explicit(&((RDNA4Fence *)fence)->_serial, _cb->_core.cb_id, memory_order_release);
    }
}

- (void)waitForFence:(id<MTLFence>)fence beforeStages:(MTLRenderStages)stages {
    (void)stages;
    if ([fence isKindOfClass:RDNA4Fence.class]) (void)rdna4_mtl_fence_take((RDNA4Fence *)fence);
}

- (void)textureBarrier {
    if (_cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT,
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(_cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                               VK_DEPENDENCY_BY_REGION_BIT, 1u, &mb, 0u, NULL, 0u, NULL);
    }
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    (void)scope; (void)after; (void)before;
    [self textureBarrier];
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before {
    (void)resources; (void)count;
    [self memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures afterStages:after beforeStages:before];
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }

- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index {
    (void)kind; (void)fragment; (void)index;
    if (object) [_cb rdna4Retain:object];
}

- (void)rdna4NeedTex:(RDNA4Texture *)t layout:(VkImageLayout)l writable:(BOOL)writable {
    if (!t) return;
    [self rdna4Need:t layout:l];
    if (writable) [_cb rdna4IOWritten:t];
}

- (void)rdna4Need:(RDNA4Texture *)t layout:(VkImageLayout)l {
    if (!t) return;
    [_cb rdna4Retain:t];
    if (_cmd != VK_NULL_HANDLE && t->_img != VK_NULL_HANDLE) {
        rdna4_tex_to_compute(_cmd, t, l);
    }
}

- (void)rdna4EndPass {
    if (_inPass && _cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_end_render_pass) {
        RDNA4R.coreDev.vk.cmd_end_render_pass(_cmd);
    }
    _inPass = NO;
}

- (void)rdna4BeginPass {
    if (!_inPass && _cmd != VK_NULL_HANDLE && _rp != VK_NULL_HANDLE && _fb != VK_NULL_HANDLE &&
        RDNA4R.ok && RDNA4R.coreDev.vk.cmd_begin_render_pass) {
        VkRenderPassBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = _rp,
            .framebuffer = _fb,
            .renderArea = { { 0, 0 }, { _rtW ?: 1u, _rtH ?: 1u } },
        };
        RDNA4R.coreDev.vk.cmd_begin_render_pass(_cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
        _inPass = YES;
    }
}

- (void)rdna4SyncResourceSegment {}
- (void)rdna4SnapshotResources {}
- (void)rdna4OccDraw {}

- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args fragment:(BOOL)fragment {
    if (!args) return;
    gm_stage_slots_t *sl = fragment ? &_fslots : &_vslots;
    for (uint32_t i = 0; i < args->buffers && i < GM_STAGE_MAX_BUFS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &bnd) && bnd.value != 0ull &&
            (bnd.kind == RDNA4MTL4_ADDRESS || bnd.kind == RDNA4MTL4_ADDRESS_STRIDED || bnd.kind == RDNA4MTL4_BUFFER_RESOURCE)) {
            sl->bufs[i].gpu_va = bnd.value;
            sl->bufs[i].offset = 0ull;
            sl->buf_mask |= (1u << i);
        }
    }
    for (uint32_t i = 0; i < args->textures && i < GM_STAGE_MAX_TEXS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &bnd) &&
            bnd.kind == RDNA4MTL4_TEXTURE && bnd.value != 0ull) {
            RDNA4Texture *t = rdna4_v4_lookup_texture(bnd.value, _dev);
            if (t) {
                if (fragment) [self setFragmentTexture:(id<MTLTexture>)t atIndex:i];
                else [self setVertexTexture:(id<MTLTexture>)t atIndex:i];
            }
        }
    }
    for (uint32_t i = 0; i < args->samplers && i < GM_STAGE_MAX_SAMPS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &bnd) &&
            bnd.kind == RDNA4MTL4_SAMPLER && bnd.value != 0ull) {
            RDNA4SamplerState *s = rdna4_v4_lookup_sampler(bnd.value, _dev);
            if (s) {
                if (fragment) [self setFragmentSamplerState:(id<MTLSamplerState>)s atIndex:i];
                else [self setVertexSamplerState:(id<MTLSamplerState>)s atIndex:i];
            }
        }
    }
}

- (void)endEncoding {
    if (_occPool != VK_NULL_HANDLE) {
        uint32_t endIdx = 0u;
        if (gm_occ_end(&_occ, &endIdx) && RDNA4R.coreDev.vk.cmd_end_query) {
            RDNA4R.coreDev.vk.cmd_end_query(_cmd, _occPool, endIdx);
        }
    }
    if (_inPass && _cmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_end_render_pass) {
        RDNA4R.coreDev.vk.cmd_end_render_pass(_cmd);
    }
    _inPass = NO;

    /* Copy occlusion query results to _visBuf outside render pass. */
    if (_occPool != VK_NULL_HANDLE && _visBuf && _occ.used_queries > 0u &&
        RDNA4R.coreDev.vk.cmd_copy_query_pool_results) {
        for (uint32_t i = 0u; i < _occ.used_queries; ++i) {
            RDNA4R.coreDev.vk.cmd_copy_query_pool_results(
                _cmd, _occPool, _occ.slots[i].query_idx, 1u,
                [_visBuf vkBuffer], (VkDeviceSize)_occ.slots[i].dst_offset, 8u,
                VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        }
    }
}

@end
