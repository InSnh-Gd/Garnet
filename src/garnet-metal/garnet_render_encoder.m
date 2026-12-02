/*
 * garnet_render_encoder.m - Thin ObjC ABI shell over core/gm_render_compute_encode
 * and core/gm_binding_encode for RDNA4RenderEncoder: dynamic state 3, backing_gen
 * draw-state deduplication, read-only NoCopy attachment & stage enforcement, and
 * occlusion query delegation.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"

typedef struct {
    rdna4dc_enc dc;
} RDNA4RenderEncCache;

@implementation RDNA4RenderEncoder

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb descriptor:(MTLRenderPassDescriptor *)d {
    self = [super init];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    _cmd = cb ? [cb vk] : VK_NULL_HANDLE;
    gm_draw_cache_reset(&_dc);
    _dynDirty = GARNET_DYN_ALL;
    _inPass = YES;

    BOOL colorRO[8] = { NO };
    uint32_t colorCount = 0u;
    for (NSUInteger i = 0; i < 8; ++i) {
        MTLRenderPassColorAttachmentDescriptor *att = d.colorAttachments[i];
        if (att.texture && [att.texture isKindOfClass:RDNA4Texture.class]) {
            RDNA4Texture *t = (RDNA4Texture *)att.texture;
            colorRO[i] = t->_hostReadOnly;
            if (colorRO[i]) _hostWriteDropped = YES;
            colorCount = (uint32_t)(i + 1u);
            [cb rdna4IOWritten:t];
        }
    }
    if (_hostWriteDropped) {
        [_cb rdna4Fail:rdna4_err(60, @"read-only NoCopy render target attachment rejected")];
        return self;
    }
    if (!gm_render_validate_attachments(&cb->_core, (const bool *)colorRO, colorCount, false, false)) {
        [_cb rdna4Fail:rdna4_err(60, @"read-only render attachment rejected")];
    }
    return self;
}

- (id)device { return _dev; }

- (void)setLineWidth:(float)w { (void)w; }

- (void)setRenderPipelineState:(id<MTLRenderPipelineState>)pso {
    if (![pso isKindOfClass:RDNA4RenderPipelineState.class]) return;
    RDNA4RenderPipelineState *rp = (RDNA4RenderPipelineState *)pso;
    VkPipeline vkp = [rp vkPipeline];
    RDNA4RenderEncCache localSc = { 0 }, *sc = &localSc;
    if (!rdna4dc_enc_pipe_same(&sc->dc, (uint64_t)(uintptr_t)vkp)) {
        _dynDirty = GARNET_DYN_ALL;
        if (gm_draw_cache_bind_pipeline(&_dc, vkp) && _cmd != VK_NULL_HANDLE && RDNA4R.ok) {
            vkCmdBindPipeline(_cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkp);
        }
    }
}

- (void)setCullMode:(MTLCullMode)mode {
    _dynDirty |= GARNET_DYN_RAST;
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE && RDNA4R.cmdSetCullMode) {
        VkCullModeFlags cull = (mode == MTLCullModeFront) ? VK_CULL_MODE_FRONT_BIT :
                               (mode == MTLCullModeBack) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        RDNA4R.cmdSetCullMode(cmd, cull);
    }
}

- (void)setFrontFacingWinding:(MTLWinding)winding {
    _dynDirty |= GARNET_DYN_RAST;
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE && RDNA4R.cmdSetFrontFace) {
        VkFrontFace front = (winding == MTLWindingClockwise) ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        RDNA4R.cmdSetFrontFace(cmd, front);
    }
}

- (void)setDepthStencilState:(id<MTLDepthStencilState>)ds {
    _dynDirty |= GARNET_DYN_STENCIL_M | GARNET_DYN_DS_OP;
    VkCommandBuffer cmd = _cmd;
    if (![ds isKindOfClass:RDNA4DepthStencilState.class] || cmd == VK_NULL_HANDLE) return;
    const gm_depth_stencil_state_t *st = [(RDNA4DepthStencilState *)ds rdna4State];
    if (RDNA4R.cmdSetDepthTestEnable) RDNA4R.cmdSetDepthTestEnable(cmd, st->depth_test_enable ? VK_TRUE : VK_FALSE);
    if (RDNA4R.cmdSetStencilOp) {
        RDNA4R.cmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT,
                               st->front.failOp, st->front.passOp, st->front.depthFailOp, st->front.compareOp);
    }
}

- (void)setVertexBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b) {
        [b rdna4NotePreEncodeWrite:NO optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_vslots, (uint32_t)idx, b, (uint64_t)off);
}

- (void)setFragmentBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b) {
        [b rdna4NotePreEncodeWrite:NO optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_fslots, (uint32_t)idx, b, (uint64_t)off);
}

- (BOOL)rdna4PrepareDrawTopology:(VkPrimitiveTopology)topo {
    VkCommandBuffer cmd = _cmd;
    if (cmd != VK_NULL_HANDLE) {
        if (RDNA4R.cmdSetPrimitiveTopology) RDNA4R.cmdSetPrimitiveTopology(cmd, topo);
        if (RDNA4R.cmdSetPrimitiveRestartEnable) RDNA4R.cmdSetPrimitiveRestartEnable(cmd, VK_FALSE);
        if (RDNA4R.cmdSetPolygonMode) RDNA4R.cmdSetPolygonMode(cmd, VK_POLYGON_MODE_FILL);
        if (RDNA4R.cmdSetDepthClampEnable) RDNA4R.cmdSetDepthClampEnable(cmd, VK_FALSE);
    }
    BOOL roV = gm_stage_has_readonly_write(&_vslots, 0u) ? YES : NO;
    BOOL roF = gm_stage_has_readonly_write(&_fslots, 0u) ? YES : NO;
    if (roV || roF) {
        [_cb rdna4Fail:rdna4_err(61, @"read-only NoCopy render stage write rejected")];
        return NO;
    }
    gm_stage_sync_backing_gen(&_vslots, &_dc, GM_DIRTY_VSTAGE);
    gm_stage_sync_backing_gen(&_fslots, &_dc, GM_DIRTY_FSTAGE);
    return YES;
}

- (void)drawPrimitives:(MTLPrimitiveType)type vertexStart:(NSUInteger)start vertexCount:(NSUInteger)count {
    if (![self rdna4PrepareDrawTopology:rdna4_topo(type)]) return;
    gm_render_record_draw(&RDNA4R.coreDev, &_cb->_core, &_dc, &_vslots, &_fslots,
                          0u, 0u, _dc.bound_pipe, _cmd,
                          (uint32_t)count, 1u, (uint32_t)start, 0u);
}

- (void)endEncoding {
    _inPass = NO;
}

@end
