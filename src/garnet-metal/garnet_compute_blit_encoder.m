/*
 * garnet_compute_blit_encoder.m - Production RDNA4ComputeEncoder (real ABI v4
 * _v4Plan binding, non-uniform dispatchThreads region splitting, specialized
 * rdna4V4PipelineForLocal: dispatch, WMMA Conv2D & gm_wmma_dispatch_hook fast
 * paths, RT triangle trace dispatch, O(1) buffer-only residency fast path, Private
 * indirect dispatch, serial dispatch barriers, counter sampling, ICB execute)
 * and RDNA4BlitEncoder (full buffer/texture copies with blit options & multi-slice/mip,
 * mipmap generation chain, real VRAM->GTT synchronizeResource:, counter sampling &
 * GPU resolveCounters:, and fail-closed read-only NoCopy destination rejection).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_mps_wmma_spv.h"
#include <string.h>

typedef struct {
    uint32_t gbase[3];
    uint32_t local[3];
    uint32_t groups[3];
} GMComputeRegion;

/* Decompose a Metal thread grid (threads[0..2]) against nominal threadgroup size
 * (nom[0..2]) into 1..8 uniform-workgroup regions so non-uniform dispatchThreads:
 * never executes out-of-bounds lanes on Vulkan. */
static uint32_t gm_decompose_compute_grid(const uint32_t threads[3], const uint32_t nom[3],
                                          GMComputeRegion out[8]) {
    uint32_t nSeg[3];
    uint32_t segBase[3][2];
    uint32_t segLocal[3][2];
    uint32_t segGroups[3][2];

    for (uint32_t d = 0u; d < 3u; ++d) {
        uint32_t t = threads[d];
        uint32_t l = nom[d] ? nom[d] : 1u;
        uint32_t full = t / l;
        uint32_t rem = t % l;
        nSeg[d] = 0u;
        if (full > 0u) {
            segBase[d][nSeg[d]] = 0u;
            segLocal[d][nSeg[d]] = l;
            segGroups[d][nSeg[d]] = full;
            nSeg[d]++;
        }
        if (rem > 0u) {
            segBase[d][nSeg[d]] = full;
            segLocal[d][nSeg[d]] = rem;
            segGroups[d][nSeg[d]] = 1u;
            nSeg[d]++;
        }
        if (nSeg[d] == 0u) return 0u;
    }

    uint32_t count = 0u;
    for (uint32_t iz = 0u; iz < nSeg[2]; ++iz) {
        for (uint32_t iy = 0u; iy < nSeg[1]; ++iy) {
            for (uint32_t ix = 0u; ix < nSeg[0]; ++ix) {
                GMComputeRegion *r = &out[count++];
                r->gbase[0] = segBase[0][ix];     r->gbase[1] = segBase[1][iy];     r->gbase[2] = segBase[2][iz];
                r->local[0] = segLocal[0][ix];    r->local[1] = segLocal[1][iy];    r->local[2] = segLocal[2][iz];
                r->groups[0] = segGroups[0][ix];  r->groups[1] = segGroups[1][iy];  r->groups[2] = segGroups[2][iz];
            }
        }
    }
    return count;
}

/* ---- Native GFX12 WMMA Conv2D pipeline cache (fail-closed, opt-in via GARNET_MPS_WMMA) ---- */
typedef struct {
    pthread_mutex_t mu;
    VkDevice dev;
    VkShaderModule sm;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipes[2][3][GARNET_MPS_EPI_COUNT];
    BOOL failed;
} GMConvWmmaCache;

static GMConvWmmaCache g_convWmma = { .mu = PTHREAD_MUTEX_INITIALIZER };

static VkPipeline gm_conv_wmma_pipeline(uint32_t splitBf16, uint32_t convPath,
                                        uint32_t epilogue, VkPipelineLayout *layoutOut) {
    if (layoutOut) *layoutOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || splitBf16 >= 2u || convPath >= 3u || epilogue >= GARNET_MPS_EPI_COUNT)
        return VK_NULL_HANDLE;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_shader_module || !vk->create_descriptor_set_layout ||
        !vk->create_pipeline_layout || !vk->create_compute_pipelines)
        return VK_NULL_HANDLE;

    pthread_mutex_lock(&g_convWmma.mu);
    if (g_convWmma.dev != RDNA4R.dev) {
        memset(g_convWmma.pipes, 0, sizeof(g_convWmma.pipes));
        g_convWmma.sm = VK_NULL_HANDLE;
        g_convWmma.dsl = VK_NULL_HANDLE;
        g_convWmma.pl = VK_NULL_HANDLE;
        g_convWmma.dev = VK_NULL_HANDLE;
        g_convWmma.failed = NO;
    }
    if (!g_convWmma.failed && g_convWmma.pl == VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = sizeof(garnet_mps_conv2d_wmma_spv),
            .pCode = garnet_mps_conv2d_wmma_spv,
        };
        VkDescriptorSetLayoutBinding bnds[5];
        for (uint32_t i = 0u; i < 5u; ++i) {
            bnds[i] = (VkDescriptorSetLayoutBinding){
                .binding = i,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                .descriptorCount = 1u,
                .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            };
        }
        VkDescriptorSetLayoutCreateInfo dci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR,
            .bindingCount = 5u,
            .pBindings = bnds,
        };
        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0u,
            .size = (uint32_t)sizeof(garnet_mps_wmma_push_t),
        };
        if (vk->create_shader_module(RDNA4R.dev, &smci, NULL, &g_convWmma.sm) == VK_SUCCESS &&
            vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &g_convWmma.dsl) == VK_SUCCESS) {
            VkPipelineLayoutCreateInfo lci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1u,
                .pSetLayouts = &g_convWmma.dsl,
                .pushConstantRangeCount = 1u,
                .pPushConstantRanges = &pcr,
            };
            if (vk->create_pipeline_layout(RDNA4R.dev, &lci, NULL, &g_convWmma.pl) == VK_SUCCESS) {
                g_convWmma.dev = RDNA4R.dev;
            } else {
                g_convWmma.failed = YES;
            }
        } else {
            g_convWmma.failed = YES;
        }
    }

    VkPipeline pipe = VK_NULL_HANDLE;
    if (!g_convWmma.failed && g_convWmma.pl != VK_NULL_HANDLE) {
        pipe = g_convWmma.pipes[splitBf16][convPath][epilogue];
        if (pipe == VK_NULL_HANDLE) {
            const uint32_t vals[3] = { splitBf16, convPath, epilogue };
            const VkSpecializationMapEntry ents[3] = {
                { 0u, 0u, 4u }, { 1u, 4u, 4u }, { 2u, 8u, 4u },
            };
            const VkSpecializationInfo si = { 3u, ents, sizeof(vals), vals };
            VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
                .requiredSubgroupSize = 32u,
            };
            VkComputePipelineCreateInfo ci = {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                    .pNext = &sgCi,
                    .flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT,
                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                    .module = g_convWmma.sm,
                    .pName = "main",
                    .pSpecializationInfo = &si,
                },
                .layout = g_convWmma.pl,
            };
            if (vk->create_compute_pipelines(RDNA4R.dev, RDNA4R.pc, 1u, &ci, NULL, &pipe) == VK_SUCCESS) {
                g_convWmma.pipes[splitBf16][convPath][epilogue] = pipe;
            } else {
                pipe = VK_NULL_HANDLE;
            }
        }
        if (layoutOut) *layoutOut = g_convWmma.pl;
    }
    pthread_mutex_unlock(&g_convWmma.mu);
    return pipe;
}

static inline BOOL gm_bufs_may_alias(RDNA4Buffer *a, RDNA4Buffer *b) {
    if (!a || !b) return NO;
    if (a == b) return YES;
    if (a->_hpHeap == nil || a->_hpHeap != b->_hpHeap) return NO;
    const uint64_t a0 = (uint64_t)a->_hpOff;
    const uint64_t b0 = (uint64_t)b->_hpOff;
    const uint64_t al = (uint64_t)a->_len;
    const uint64_t bl = (uint64_t)b->_len;
    if (al == 0ull || bl == 0ull || a0 > UINT64_MAX - al || b0 > UINT64_MAX - bl) return YES;
    return !(a0 + al <= b0 || b0 + bl <= a0) ? YES : NO;
}

static BOOL gm_try_mps_conv_wmma(const garnet_mps_wmma_kernel_info_t *kinfo,
                                 const RDNA4StageState *st, id dev,
                                 VkCommandBuffer cmd, const uint32_t grid[3], BOOL exact) {
    if (!kinfo || !kinfo->eligible || exact || !st || cmd == VK_NULL_HANDLE) return NO;
    const gm_wmma_policy_t *pol = &RDNA4R.pipeMgr.wmma_policy;
    const garnet_mps_wmma_mode_t mode = pol->conv_fp32_mode;
    if (!pol->enabled || pol->is_ws || mode == GARNET_MPS_WMMA_OFF) return NO;
    if (!RDNA4R.ok || !RDNA4R.coreDev.feats.cooperative_matrix ||
        !RDNA4R.pushDescExt || RDNA4R.maxPushDesc < 5u ||
        !RDNA4R.coreDev.vk.cmd_push_descriptor_set ||
        !RDNA4R.coreDev.vk.cmd_push_constants || !RDNA4R.coreDev.vk.cmd_bind_pipeline ||
        !RDNA4R.coreDev.vk.cmd_dispatch)
        return NO;

    const rdna4dc_matrix_caps *mcaps = rdna4_device_caps().metal3.matrix;
    if (!garnet_mps_wmma_device_caps_ok(mcaps, RDNA4R.subgroupSizeControl ? 1 : 0,
                                        RDNA4R.computeFullSubgroups ? 1 : 0,
                                        RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
                                        RDNA4R.shaderFloat16 ? 1 : 0,
                                        RDNA4R.lim.maxComputeWorkGroupInvocations))
        return NO;

    if (!((st->bufMask >> 26u) & 1u) || !st->buf[26].b) return NO;
    const uint8_t *p26 = (const uint8_t *)[st->buf[26].b contents];
    if (!p26 || st->buf[26].off > st->buf[26].len || st->buf[26].len - st->buf[26].off < 176ull) return NO;

    const uint8_t *p23 = NULL;
    size_t len23 = 0u;
    if (kinfo->has_buf23) {
        if (!((st->bufMask >> 23u) & 1u) || !st->buf[23].b) return NO;
        p23 = (const uint8_t *)[st->buf[23].b contents];
        if (!p23 || st->buf[23].off > st->buf[23].len || st->buf[23].len - st->buf[23].off < kinfo->buf23_min_bytes)
            return NO;
        p23 += st->buf[23].off;
        len23 = (size_t)(st->buf[23].len - st->buf[23].off);
    }

    int sIdx = kinfo->src_slot, wIdx = kinfo->wt_slot, oIdx = kinfo->out_slot;
    int bIdx = kinfo->bias_slot, rIdx = kinfo->res_slot;
    if (sIdx < 0 || sIdx >= 31 || !((st->bufMask >> sIdx) & 1u) || !st->buf[sIdx].b || st->buf[sIdx].vkBuf == VK_NULL_HANDLE) return NO;
    if (wIdx < 0 || wIdx >= 31 || !((st->bufMask >> wIdx) & 1u) || !st->buf[wIdx].b || st->buf[wIdx].vkBuf == VK_NULL_HANDLE) return NO;
    if (oIdx < 0 || oIdx >= 31 || !((st->bufMask >> oIdx) & 1u) || !st->buf[oIdx].b || st->buf[oIdx].vkBuf == VK_NULL_HANDLE) return NO;
    if (st->buf[oIdx].b->_hostReadOnly) return NO;
    if (gm_bufs_may_alias(st->buf[oIdx].b, st->buf[sIdx].b) ||
        gm_bufs_may_alias(st->buf[oIdx].b, st->buf[wIdx].b)) return NO;
    if (bIdx >= 0) {
        if (bIdx >= 31 || !((st->bufMask >> bIdx) & 1u) || !st->buf[bIdx].b || st->buf[bIdx].vkBuf == VK_NULL_HANDLE) return NO;
        if (gm_bufs_may_alias(st->buf[oIdx].b, st->buf[bIdx].b)) return NO;
    }
    if (rIdx >= 0) {
        if (rIdx >= 31 || !((st->bufMask >> rIdx) & 1u) || !st->buf[rIdx].b || st->buf[rIdx].vkBuf == VK_NULL_HANDLE) return NO;
        if (st->buf[rIdx].b != st->buf[oIdx].b && gm_bufs_may_alias(st->buf[oIdx].b, st->buf[rIdx].b)) return NO;
    }

    uint32_t align = (uint32_t)(RDNA4R.lim.minStorageBufferOffsetAlignment > 4u
        ? RDNA4R.lim.minStorageBufferOffsetAlignment : 16u);
    if ((align & (align - 1u)) != 0u) return NO;
    const uint64_t srcVkOff  = (uint64_t)[st->buf[sIdx].b rdna4VkOffset];
    const uint64_t wtVkOff   = (uint64_t)[st->buf[wIdx].b rdna4VkOffset];
    const uint64_t outVkOff  = (uint64_t)[st->buf[oIdx].b rdna4VkOffset];
    const uint64_t biasVkOff = bIdx >= 0 ? (uint64_t)[st->buf[bIdx].b rdna4VkOffset] : 0ull;
    const uint64_t resVkOff  = rIdx >= 0 ? (uint64_t)[st->buf[rIdx].b rdna4VkOffset] : 0ull;
    if (((srcVkOff | wtVkOff | outVkOff | biasVkOff | resVkOff) & ((uint64_t)align - 1ull)) != 0ull)
        return NO;
    garnet_mps_wmma_dispatch_in_t din = {
        .buf26 = p26 + st->buf[26].off,
        .buf26_len = (size_t)(st->buf[26].len - st->buf[26].off),
        .buf23 = p23, .buf23_len = len23,
        .orig_grid_y = grid[1], .orig_grid_z = grid[2],
        .src_off = st->buf[sIdx].off, .src_len = st->buf[sIdx].len,
        .wt_off = st->buf[wIdx].off, .wt_len = st->buf[wIdx].len,
        .out_off = st->buf[oIdx].off, .out_len = st->buf[oIdx].len,
        .bias_off = bIdx >= 0 ? st->buf[bIdx].off : 0ull, .bias_len = bIdx >= 0 ? st->buf[bIdx].len : 0ull,
        .res_off = rIdx >= 0 ? st->buf[rIdx].off : 0ull, .res_len = rIdx >= 0 ? st->buf[rIdx].len : 0ull,
        .src_id = (uintptr_t)(__bridge void *)st->buf[sIdx].b,
        .wt_id = (uintptr_t)(__bridge void *)st->buf[wIdx].b,
        .out_id = (uintptr_t)(__bridge void *)st->buf[oIdx].b,
        .bias_id = bIdx >= 0 ? (uintptr_t)(__bridge void *)st->buf[bIdx].b : 0u,
        .res_id = rIdx >= 0 ? (uintptr_t)(__bridge void *)st->buf[rIdx].b : 0u,
        .min_ssbo_align = align,
    };
    garnet_mps_wmma_dispatch_out_t dout;
    if (!garnet_mps_wmma_prepare_dispatch(kinfo, mode, &din, &dout)) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    RDNA4Buffer *zeroBuf = rdna4_dummy_buffer(dev);
    if ((!zeroBuf || [zeroBuf vkBuffer] == VK_NULL_HANDLE) && (bIdx < 0 || rIdx < 0)) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = gm_conv_wmma_pipeline(dout.spec_split_bf16, dout.spec_conv_path, dout.spec_epilogue, &pl);
    if (pipe == VK_NULL_HANDLE || pl == VK_NULL_HANDLE) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    VkDescriptorBufferInfo dbi[5] = {
        { st->buf[sIdx].vkBuf, srcVkOff + dout.src_desc_off, st->buf[sIdx].len - dout.src_desc_off },
        { st->buf[wIdx].vkBuf, wtVkOff + dout.wt_desc_off, st->buf[wIdx].len - dout.wt_desc_off },
        { st->buf[oIdx].vkBuf, outVkOff + dout.out_desc_off, st->buf[oIdx].len - dout.out_desc_off },
        { bIdx >= 0 ? st->buf[bIdx].vkBuf : [zeroBuf vkBuffer],
          bIdx >= 0 ? (biasVkOff + dout.bias_desc_off) : [zeroBuf rdna4VkOffset],
          bIdx >= 0 ? (st->buf[bIdx].len - dout.bias_desc_off) : (VkDeviceSize)zeroBuf->_len },
        { rIdx >= 0 ? st->buf[rIdx].vkBuf : [zeroBuf vkBuffer],
          rIdx >= 0 ? (resVkOff + dout.res_desc_off) : [zeroBuf rdna4VkOffset],
          rIdx >= 0 ? (st->buf[rIdx].len - dout.res_desc_off) : (VkDeviceSize)zeroBuf->_len },
    };
    VkWriteDescriptorSet writes[5];
    for (uint32_t i = 0u; i < 5u; ++i) {
        writes[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = i,
            .descriptorCount = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &dbi[i],
        };
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    vk->cmd_bind_pipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vk->cmd_push_descriptor_set(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 5u, writes);
    vk->cmd_push_constants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, (uint32_t)sizeof(dout.pc), &dout.pc);
    vk->cmd_dispatch(cmd, dout.grid_x, dout.grid_y, dout.grid_z);
    RDNA4R.pipeMgr.wmma_dispatches++;
    return YES;
}

@implementation RDNA4ComputeEncoder

+ (void)load {
    const char *n[] = { "MTLComputeCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4ComputeEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    return [self initWithCommandBuffer:cb dispatchType:MTLDispatchTypeSerial];
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb dispatchType:(MTLDispatchType)dispatchType {
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    _dispatchType = dispatchType;
    _set0Dirty = YES;
    _pendingSerialBarrier = NO;
    gm_draw_dirty_init(&_dd);
    if (cb && [cb rdna4EnsureRecording]) _vkCmd = [cb vk];
    return self;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLComputePassDescriptor *)d {
    MTLDispatchType dt = (d && [d respondsToSelector:@selector(dispatchType)]) ? d.dispatchType : MTLDispatchTypeSerial;
    self = [self initWithCommandBuffer:cb dispatchType:dt];
    if (!self || !d) return self;
    for (NSUInteger i = 0; i < 4; ++i) {
        MTLComputePassSampleBufferAttachmentDescriptor *att = d.sampleBufferAttachments[i];
        if (!att || !att.sampleBuffer) continue;
        if (att.startOfEncoderSampleIndex != MTLCounterDontSample) {
            [self sampleCountersInBuffer:att.sampleBuffer atSampleIndex:att.startOfEncoderSampleIndex withBarrier:NO];
        }
    }
    return self;
}

- (void)rdna4OwnResource:(id)object kind:(uint32_t)kind fragment:(BOOL)fragment index:(NSUInteger)index {
    (void)kind; (void)fragment; (void)index;
    if (object) [_cb rdna4Retain:object];
}

- (void)rdna4SnapshotResources {}
- (void)rdna4ResetComputeCache {
    _set0Dirty = YES;
    _boundPipe = VK_NULL_HANDLE;
    gm_draw_dirty_on_subcb_rollover(&_dd);
}

- (void)rdna4SetV4DirectArguments:(const rdna4mtl4_arguments *)args {
    if (!args) return;
    for (uint32_t i = 0; i < args->buffers && i < GM_STAGE_MAX_BUFS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_ADDRESS, i, &bnd) && bnd.value != 0ull &&
            (bnd.kind == RDNA4MTL4_ADDRESS || bnd.kind == RDNA4MTL4_ADDRESS_STRIDED || bnd.kind == RDNA4MTL4_BUFFER_RESOURCE)) {
            VkDeviceSize off = 0u;
            RDNA4Buffer *resolved = rdna4_mtl4_lookup_buffer(_dev, bnd.value, 1ull, &off);
            if (resolved) {
                [self setBuffer:(id<MTLBuffer>)resolved offset:(NSUInteger)off atIndex:i];
            } else {
                _slots.bufs[i].gpu_va = bnd.value;
                _slots.bufs[i].offset = 0ull;
                _slots.buf_mask |= (1u << i);
                _set0Dirty = YES;
            }
        }
    }
    for (uint32_t i = 0; i < args->textures && i < GM_STAGE_MAX_TEXS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_TEXTURE, i, &bnd) &&
            bnd.kind == RDNA4MTL4_TEXTURE && bnd.value != 0ull) {
            RDNA4Texture *t = rdna4_v4_lookup_texture(bnd.value, _dev);
            if (t) [self setTexture:(id<MTLTexture>)t atIndex:i];
        }
    }
    for (uint32_t i = 0; i < args->samplers && i < GM_STAGE_MAX_SAMPS; ++i) {
        rdna4mtl4_binding bnd = {0};
        if (rdna4mtl4_argument_read(args, RDNA4MTL4_SAMPLER, i, &bnd) &&
            bnd.kind == RDNA4MTL4_SAMPLER && bnd.value != 0ull) {
            RDNA4SamplerState *s = rdna4_v4_lookup_sampler(bnd.value, _dev);
            if (s) [self setSamplerState:(id<MTLSamplerState>)s atIndex:i];
        }
    }
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (MTLDispatchType)dispatchType { return _dispatchType; }

- (void)setComputePipelineState:(id<MTLComputePipelineState>)pso {
    RDNA4ComputePipelineState *next = [pso isKindOfClass:RDNA4ComputePipelineState.class]
                                    ? (RDNA4ComputePipelineState *)pso : nil;
    if (next != _pso) {
        _set0Dirty = YES;
        _boundPipe = VK_NULL_HANDLE;
        VkPipelineLayout nextLayout = next ? ([next layout] ?: [next vkLayout]) : VK_NULL_HANDLE;
        gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, nextLayout);
    }
    _pso = next;
    if (_pso) [_cb rdna4Retain:_pso];
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (b && !b->_isRingChunk) {
        /* If an earlier dispatch in this encoder wrote a buffer-backed 2D texture backed by b,
         * flush image -> parentBuf before b is read/written directly as a compute buffer. */
        if (_bufTexDirty.count && _vkCmd != VK_NULL_HANDLE) {
            NSMutableArray *flushed = nil;
            for (RDNA4Texture *bt in _bufTexDirty) {
                if (bt && bt->_parentBuf == b && bt->_gpuDirty) {
                    if (_dispatchedAny && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier pre = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                            _vkCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT, 0u, 1u, &pre, 0u, NULL, 0u, NULL);
                    }
                    (void)rdna4_ios_writeback_ex(_vkCmd, bt, YES);
                    if (!flushed) flushed = [NSMutableArray array];
                    [flushed addObject:bt];
                }
            }
            if (flushed) [_bufTexDirty removeObjectsInArray:flushed];
        }
        [_cb rdna4Retain:b];
        [b rdna4NotePreEncodeWrite:YES optimalTex:NO];
        [_cb rdna4TouchManaged:b];
    }
    rdna4_stage_set_buf(&_slots, (uint32_t)idx, b, (uint64_t)off);
    if (idx < 31u) {
        if (b) {
            _st.buf[idx].b = b;
            _st.buf[idx].buf = [b vkBuffer];
            _st.buf[idx].vkBuf = [b vkBuffer];
            _st.buf[idx].off = (uint64_t)off;
            _st.buf[idx].len = (uint64_t)b->_len;
            _st.buf[idx].va = [b rdna4InternalGpuAddress];
            _st.buf[idx].gen = [b rdna4BackingGen];
            _st.buf[idx].ro = b->_hostReadOnly;
            _st.bufMask |= (1u << idx);
            if (b->_hostReadOnly) _st.roBufMask |= (1u << idx);
            else _st.roBufMask &= ~(1u << idx);
        } else {
            memset(&_st.buf[idx], 0, sizeof(_st.buf[idx]));
            _st.bufMask &= ~(1u << idx);
            _st.roBufMask &= ~(1u << idx);
        }
    }
    _set0Dirty = YES;
}

- (void)setBuffer:(id<MTLBuffer>)buf offset:(NSUInteger)off attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) _bufStrides[idx] = (uint32_t)stride;
    [self setBuffer:buf offset:off atIndex:idx];
}

- (void)setBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:range.location + i];
    }
}

- (void)setBuffers:(const id<MTLBuffer> *)bufs offsets:(const NSUInteger *)offs
  attributeStrides:(const NSUInteger *)strides withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        NSUInteger slot = range.location + i;
        if (strides && slot < 31u) _bufStrides[slot] = (uint32_t)strides[i];
        [self setBuffer:bufs ? bufs[i] : nil offset:offs ? offs[i] : 0 atIndex:slot];
    }
}

- (void)setBufferOffset:(NSUInteger)off atIndex:(NSUInteger)idx {
    if (idx < GM_STAGE_MAX_BUFS) {
        if (_slots.bufs[idx].offset != (uint64_t)off) {
            _slots.bufs[idx].offset = (uint64_t)off;
            _st.buf[idx].off = (uint64_t)off;
            _set0Dirty = YES;
        }
    }
}

- (void)setBufferOffset:(NSUInteger)off attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) _bufStrides[idx] = (uint32_t)stride;
    [self setBufferOffset:off atIndex:idx];
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)len atIndex:(NSUInteger)idx {
    RDNA4Buffer *b = nil;
    NSUInteger off = 0;
    if ([_cb rdna4Bytes:bytes length:len buffer:&b offset:&off]) {
        [self setBuffer:b offset:off atIndex:idx];
    }
}

- (void)setBytes:(const void *)bytes length:(NSUInteger)len attributeStride:(NSUInteger)stride atIndex:(NSUInteger)idx {
    if (idx < 31u) _bufStrides[idx] = (uint32_t)stride;
    [self setBytes:bytes length:len atIndex:idx];
}

- (void)setTexture:(id<MTLTexture>)tex atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_TEXS) return;
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (t) {
        [_cb rdna4Retain:t];
        RDNA4Texture *root = t;
        while (root && root->_parentTex) root = root->_parentTex;
        if (root && root->_parentBuf && ![root rdna4IsTexel]) {
            [_cb rdna4TouchManaged:root->_parentBuf];
        }
        rdna4_tex_sync_host_upload(_vkCmd, t);
        if (t->_usage & MTLTextureUsageShaderWrite) {
            [_cb rdna4IOWritten:t];
            if (root && root->_parentBuf && ![root rdna4IsTexel] && !root->_hostReadOnly) {
                if (!_bufTexDirty) _bufTexDirty = [NSMutableArray array];
                if (![_bufTexDirty containsObject:root]) [_bufTexDirty addObject:root];
            }
            rdna4_tex_to_compute(_vkCmd, t, VK_IMAGE_LAYOUT_GENERAL);
        } else {
            rdna4_tex_to_compute(_vkCmd, t, rdna4_use_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
        }
    }
    uint64_t rid = t ? rdna4_v4_texture_resource_id(t) : 0ull;
    _slots.tex_res_ids[idx] = rid;
    if (t) {
        const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
        _slots.tex_meta[idx] = (gm_stage_tex_meta_t){
            .levels       = (uint32_t)(t->_mips ?: 1),
            .level_base   = rdna4_v4_texture_level_base(t),
            .int_channels = rdna4x_v4_query_int_channels(xl, (uint32_t)t->_pf),
            .bicubic      = rdna4x_v4_query_bicubic_texels(xl, (uint32_t)t->_pf, t->_swizzlePacked),
        };
        if (t->_usage & MTLTextureUsageShaderWrite) {
            rdna4_tex_mark_written(t);
        }
    } else {
        memset(&_slots.tex_meta[idx], 0, sizeof(_slots.tex_meta[idx]));
    }
    _st.tex[idx] = t;
    if (idx < 64u) {
        if (rid) { _slots.tex_mask_lo |= (1ull << idx); _st.texMaskLo |= (1ull << idx); }
        else { _slots.tex_mask_lo &= ~(1ull << idx); _st.texMaskLo &= ~(1ull << idx); }
    } else {
        if (rid) { _slots.tex_mask_hi |= (1ull << (idx - 64u)); _st.texMaskHi |= (1ull << (idx - 64u)); }
        else { _slots.tex_mask_hi &= ~(1ull << (idx - 64u)); _st.texMaskHi &= ~(1ull << (idx - 64u)); }
    }
    _set0Dirty = YES;
}

- (void)setTextures:(const id<MTLTexture> *)texs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setTexture:texs ? texs[i] : nil atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)samp atIndex:(NSUInteger)idx {
    if (idx >= GM_STAGE_MAX_SAMPS) return;
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) [_cb rdna4Retain:s];
    uint64_t rid = s ? [s rdna4ResourceId] : 0ull;
    _slots.samp_res_ids[idx] = rid;
    _st.smp[idx] = s;
    if (rid) { _slots.samp_mask |= (1u << idx); _st.smpMask |= (1u << idx); }
    else { _slots.samp_mask &= ~(1u << idx); _st.smpMask &= ~(1u << idx); }
    _set0Dirty = YES;
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samps withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setSamplerState:samps ? samps[i] : nil atIndex:range.location + i];
    }
}

- (void)setSamplerState:(id<MTLSamplerState>)samp lodMinClamp:(float)lodMin lodMaxClamp:(float)lodMax atIndex:(NSUInteger)idx {
    RDNA4SamplerState *s = [samp isKindOfClass:RDNA4SamplerState.class] ? (RDNA4SamplerState *)samp : nil;
    if (s) s = [s rdna4BindingWithLODMinClamp:lodMin lodMaxClamp:lodMax error:NULL] ?: s;
    [self setSamplerState:(id<MTLSamplerState>)s atIndex:idx];
}

- (void)setSamplerStates:(const id<MTLSamplerState> *)samps lodMinClamps:(const float *)lodMins
            lodMaxClamps:(const float *)lodMaxs withRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        float mn = lodMins ? lodMins[i] : 0.0f;
        float mx = lodMaxs ? lodMaxs[i] : 1000.0f;
        [self setSamplerState:samps ? samps[i] : nil lodMinClamp:mn lodMaxClamp:mx atIndex:range.location + i];
    }
}

- (void)setVisibleFunctionTable:(id<MTLVisibleFunctionTable>)vft atBufferIndex:(NSUInteger)idx {
    if (idx >= 31u) return;
    if (vft) {
        [_cb rdna4Retain:vft];
        [_cb rdna4MarkIndirectArgbufOrRT];
        if ([vft respondsToSelector:@selector(rdna4BackingBuffer)]) {
            id buf = ((id (*)(id, SEL))objc_msgSend)(vft, @selector(rdna4BackingBuffer));
            [self setBuffer:buf offset:0 atIndex:idx];
            return;
        }
    }
    [self setBuffer:nil offset:0 atIndex:idx];
}

- (void)setVisibleFunctionTables:(const id<MTLVisibleFunctionTable> *)vfts withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setVisibleFunctionTable:vfts ? vfts[i] : nil atBufferIndex:range.location + i];
    }
}

- (void)setIntersectionFunctionTable:(id<MTLIntersectionFunctionTable>)ift atBufferIndex:(NSUInteger)idx {
    if (idx >= 31u) return;
    _ift[idx] = ift;
    if (ift) {
        _iftMask |= (1u << idx);
        [_cb rdna4Retain:ift];
        [_cb rdna4MarkIndirectArgbufOrRT];
        if ([ift respondsToSelector:@selector(rdna4BackingBuffer)]) {
            id buf = ((id (*)(id, SEL))objc_msgSend)(ift, @selector(rdna4BackingBuffer));
            [self setBuffer:buf offset:0 atIndex:idx];
            return;
        }
    } else {
        _iftMask &= ~(1u << idx);
    }
    [self setBuffer:nil offset:0 atIndex:idx];
}

- (void)setIntersectionFunctionTables:(const id<MTLIntersectionFunctionTable> *)ifts withBufferRange:(NSRange)range {
    for (NSUInteger i = 0; i < range.length; ++i) {
        [self setIntersectionFunctionTable:ifts ? ifts[i] : nil atBufferIndex:range.location + i];
    }
}

- (void)setAccelerationStructure:(id<MTLAccelerationStructure>)as atBufferIndex:(NSUInteger)idx {
    if (idx >= 31u) return;
    _accel[idx] = as;
    if (as) [_cb rdna4UseResource:as usage:MTLResourceUsageRead];
    _set0Dirty = YES;
}

- (void)setThreadgroupMemoryLength:(NSUInteger)length atIndex:(NSUInteger)idx {
    if (idx < 32u) {
        _tgMemLen[idx] = (uint32_t)length;
        _tgMemLengths[idx] = length;
        _slots.tg_lengths[idx] = (uint32_t)length;
        if (idx + 1u > _slots.tg_count) _slots.tg_count = (uint32_t)(idx + 1u);
    }
}

- (void)setStageInRegion:(MTLRegion)region {
    _stageInRegion = region;
    _hasStageInRegion = YES;
}

- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height { (void)width; (void)height; }

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class] || !_cb || _vkCmd == VK_NULL_HANDLE) return;
    [(RDNA4CounterSampleBuffer *)sampleBuffer rdna4SampleOnCommandBuffer:_cb
                                                         vkCommandBuffer:_vkCmd
                                                             sampleIndex:sampleIndex
                                                                 barrier:barrier
                                                              stageFlags:VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                                                     who:"compute"];
}

- (BOOL)rdna4FlushNativePM4Compute {
    if (!_pm4Active) return NO;
    /* Finalize the PM4 IB and enqueue it into the CB's ordered segment list so
     * execution happens strictly at [cb commit] in Metal encoder order (never during encoding). */
    BOOL queued = NO;
    if (_cb && gm_pm4_compute_encoder_finalize(&_pm4Enc) == GM_PM4_OK) {
        queued = [_cb rdna4QueuePM4IB:_pm4Enc.buf length:_pm4Enc.len_dw
                                 hwIp:RDNA4N_HW_IP_COMPUTE ctxId:RDNA4R.pm4CtxId isKgq:NO];
    }
    gm_pm4_compute_encoder_destroy(&_pm4Enc);
    _pm4Active = NO;
    return queued;
}

/* Core ABI v4 compute dispatch engine (handles native GFX12 compute PM4 on dedicated
 * compute queue with per-pass RADV fallback, uniform/non-uniform dispatchThreads:,
 * indirect dispatch, RT triangle trace, TensorMatrix WMMA, and MPS Conv2D WMMA). */
- (void)rdna4RecordComputeGrid:(const uint32_t[3])g local:(const uint32_t[3])l
                         exact:(BOOL)exact indirect:(BOOL)indirect
                   indirectBuf:(RDNA4Buffer *)indBuf indirectOff:(NSUInteger)indOff {
    if (!_pso || !_cb || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    RDNA4ComputePipelineState *realPso = [_pso rdna4Real] ?: _pso;
    if ([realPso noop]) return;

    const rdna4x_v4_bind_plan_t *plan = [realPso rdna4IsV4]
        ? [realPso rdna4V4Plan]
        : (realPso->_bind ? &realPso->_bind->_plan : NULL);
    VkPipelineLayout layout = [realPso layout] ?: [realPso vkLayout];
    VkDescriptorSetLayout dsl = [realPso dsl];
    BOOL usePush = [realPso pushDesc];
    if (!plan || layout == VK_NULL_HANDLE) return;

    /* P0 MLX residency fast path: O(1) ZERO-alloc skip when residency sets hold only buffers. */
    if ([_cb rdna4ResidencyNeedsPerDispatchScan]) {
        NSSet *declared = [_cb rdna4ResidencyDeclaredResources];
        for (id res in declared) {
            if ([res isKindOfClass:RDNA4Texture.class]) {
                rdna4_tex_to_compute(_vkCmd, (RDNA4Texture *)res, VK_IMAGE_LAYOUT_GENERAL);
            }
        }
    }

    /* Enforce fail-closed read-only NoCopy buffer write checks against ABI v4 Set-0 plan. */
    uint32_t writeMask = 0u;
    for (uint32_t i = 0u; i < plan->nset0; ++i) {
        if (plan->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER &&
            plan->set0[i].slot_index < GM_STAGE_MAX_BUFS) {
            writeMask |= (1u << plan->set0[i].slot_index);
        }
    }
    uint32_t roMask = 0u;
    for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS; ++i) {
        if (((_slots.buf_mask >> i) & 1u) && _slots.bufs[i].read_only) roMask |= (1u << i);
    }
    if (rdna4nc_stage_writes(writeMask, roMask)) {
        if (gm_stage_has_readonly_write(&_slots, writeMask)) {
            [_cb rdna4Fail:rdna4_err(62, @"read-only NoCopy compute buffer write rejected")];
            return;
        }
    }

    if ([realPso rdna4IsTensorMatrix] &&
        ![realPso rdna4ValidateTensorMatrixBindings:&_st cb:_cb dev:_dev]) {
        return;
    }

    if (gm_stage_sync_backing_gen(&_slots, NULL, 0u)) {
        for (uint32_t i = 0u; i < GM_STAGE_MAX_BUFS; ++i) {
            if ((_slots.buf_mask >> i) & 1u) {
                _st.buf[i].vkBuf = _slots.bufs[i].vk_buf;
                _st.buf[i].buf = _slots.bufs[i].vk_buf;
                _st.buf[i].va = _slots.bufs[i].gpu_va;
                _st.buf[i].gen = _slots.bufs[i].backing_gen;
            }
        }
        _set0Dirty = YES;
    }

    /* 0. Try native GFX12 compute PM4 fast path using Mesa 27 ACO ISA export on dedicated
     * async compute KCQ (GARNET_NATIVE_PM4=0 kill-switch, ICB/RT, or any unsupported SGPR/VA
     * fails closed silently back to Modern RADV). */
    if (!_pm4Fallback && RDNA4R.hotpathRouter.pm4_compute_enabled &&
        RDNA4R.hotpathRouter.dedicated_compute_queue_ok &&
        !_cb->_core.uses_indirect_argbuf_or_rt &&
        [realPso rdna4IsV4] && !realPso->_icb && !realPso->_tracePipeline &&
        !realPso->_tensorMatrix && ![realPso rdna4MpsWmmaInfo]->eligible &&
        !realPso->_fast.wmma.eligible && !plan->uses_bindless_heap &&
        (plan->nset0 == 0u || gm_v4_plan_uses_desc_buf(plan))) {
        uint32_t effLocal[3] = { l[0] ?: 1u, l[1] ?: 1u, l[2] ?: 1u };
        if ([realPso mode] == 0) {
            const uint32_t *fixed = [realPso nominalLocal];
            if (fixed && fixed[0] && fixed[1] && fixed[2]) {
                effLocal[0] = fixed[0]; effLocal[1] = fixed[1]; effLocal[2] = fixed[2];
            }
        }
        uint32_t pm4Groups[3] = { g[0], g[1], g[2] };
        uint32_t pm4Threads[3] = { 0u, 0u, 0u };
        BOOL gridEligible = YES;
        if (!indirect) {
            for (uint32_t d = 0u; d < 3u; ++d) {
                if (exact) {
                    if (g[d] == 0u || (g[d] % effLocal[d]) != 0u) {
                        gridEligible = NO;
                        break;
                    }
                    pm4Threads[d] = g[d];
                    pm4Groups[d] = g[d] / effLocal[d];
                } else {
                    if (g[d] == 0u || __builtin_mul_overflow(g[d], effLocal[d], &pm4Threads[d])) {
                        gridEligible = NO;
                        break;
                    }
                    pm4Groups[d] = g[d];
                }
            }
        }
        const rdna4x_v4_stage_plan_t *spPm4 = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
        if (spPm4 && spPm4->argument_table_size > 0u) gridEligible = NO;

        radv_darwin_compute_pm4_v1 pm4Info;
        uint32_t tgBytes = 0u;
        for (uint32_t i = 0u; i < _slots.tg_count && i < 32u; ++i) tgBytes += _tgMemLen[i];
        if (gridEligible &&
            [realPso rdna4V4PM4ExportForLocal:effLocal multiRegion:NO tgLengths:_tgMemLen tgCount:32u outInfo:&pm4Info] &&
            gm_hotpath_select_compute_aco_route(&RDNA4R.hotpathRouter, &pm4Info, tgBytes, NULL) == GM_ROUTE_PM4_COMPUTE) {
            BOOL acoReady = YES;
            RDNA4Buffer *zbPm4 = rdna4_dummy_buffer(_dev);
            uint64_t zeroAddrPm4 = zbPm4 ? [zbPm4 rdna4InternalGpuAddress] : 0ull;
            rdna4x_v4_stage_inputs_t cinPm4;
            gm_pack_v4_stage_inputs(&_slots, zeroAddrPm4, 0ull, 0ull, &cinPm4);
            const uint32_t *cIdxPm4 = [realPso rdna4V4ConstexprIndices];
            if (cIdxPm4) memcpy(cinPm4.constexpr_samp_idx, cIdxPm4, sizeof(cinPm4.constexpr_samp_idx));
            memcpy(cinPm4.vbuf_stride, _bufStrides, sizeof(cinPm4.vbuf_stride));
            if (_hasStageInRegion) {
                rdna4x_v4_pack_stage_in_region(cinPm4.stage_in_region,
                                               (uint32_t)_stageInRegion.origin.x, (uint32_t)_stageInRegion.origin.y, (uint32_t)_stageInRegion.origin.z,
                                               (uint32_t)_stageInRegion.size.width, (uint32_t)_stageInRegion.size.height, (uint32_t)_stageInRegion.size.depth);
            }
            const uint32_t z3Pm4[3] = { 0u, 0u, 0u };
            rdna4x_v4_pack_dispatch_region(cinPm4.dispatch_region, z3Pm4, effLocal, indirect ? z3Pm4 : pm4Threads, 0u);

            gm_pm4_aco_bindings_t acoBinds;
            memset(&acoBinds, 0, sizeof(acoBinds));
            acoBinds.is_indirect_dispatch = indirect ? true : false;
            acoBinds.is_compute_queue = true;
            acoBinds.grid_size[0] = pm4Groups[0];
            acoBinds.grid_size[1] = pm4Groups[1];
            acoBinds.grid_size[2] = pm4Groups[2];

            if (plan->nset0 > 0u) {
                gm_db_slice_t set0Slice;
                uint32_t set0BufIdx = 0u;
                if (!gm_v4_fill_set0_desc_buf_slice(_dev, dsl, plan, NULL, NULL, &_slots,
                                                    NULL, NULL, &cinPm4, &set0Slice, &set0BufIdx) ||
                    !gm_db_slice_va_matches_hi(&set0Slice, pm4Info.address32_hi)) {
                    acoReady = NO;
                } else {
                    acoBinds.set_vas[0] = (uint64_t)set0Slice.gpu_va;
                    acoBinds.set_valid_mask = 1u;
                }
            }

            if (acoReady && pm4Info.user_sgpr_locs.indirect_descriptors.sgpr_idx >= 0) {
                gm_db_slice_t indDescSlice;
                uint32_t ptrTbl[RADV_DARWIN_COMPUTE_MAX_SETS];
                memset(ptrTbl, 0, sizeof(ptrTbl));
                for (uint32_t s = 0u; s < RADV_DARWIN_COMPUTE_MAX_SETS; ++s) {
                    if ((pm4Info.user_sgpr_locs.descriptor_sets_enabled & (1u << s)) == 0u) continue;
                    if (((acoBinds.set_valid_mask >> s) & 1u) == 0u ||
                        acoBinds.set_vas[s] == 0ull ||
                        (uint32_t)(acoBinds.set_vas[s] >> 32) != pm4Info.address32_hi) {
                        acoReady = NO;
                        break;
                    }
                    ptrTbl[s] = (uint32_t)(acoBinds.set_vas[s] & 0xFFFFFFFFull);
                }
                if (acoReady &&
                    gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, sizeof(ptrTbl), &indDescSlice) &&
                    gm_db_slice_va_matches_hi(&indDescSlice, pm4Info.address32_hi) &&
                    indDescSlice.cpu_ptr != NULL) {
                    memcpy(indDescSlice.cpu_ptr, ptrTbl, sizeof(ptrTbl));
                    acoBinds.indirect_desc_va = (uint64_t)indDescSlice.gpu_va;
                } else {
                    acoReady = NO;
                }
            }

            uint8_t pbufPm4[RDNA4X_V4_MAX_PUSH_BYTES];
            memset(pbufPm4, 0, sizeof(pbufPm4));
            if (acoReady && spPm4 && (spPm4->npush > 0u || spPm4->has_tail_word)) {
                if (rdna4x_v4_pack_stage_push(spPm4, &cinPm4, pbufPm4, sizeof(pbufPm4), NULL, 0u) != 0) {
                    acoReady = NO;
                }
            }
            acoBinds.push_data = pbufPm4;
            acoBinds.push_data_size = (uint32_t)sizeof(pbufPm4);

            if (acoReady && pm4Info.user_sgpr_locs.push_constants.sgpr_idx >= 0) {
                uint32_t pcBytes = pm4Info.push_constant_size
                    ? pm4Info.push_constant_size
                    : (plan->push_range_offset + plan->push_range_size);
                if (pcBytes == 0u) pcBytes = 16u;
                if (pcBytes > sizeof(pbufPm4)) {
                    acoReady = NO;
                } else {
                    gm_db_slice_t pcSlice;
                    if (gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, pcBytes, &pcSlice) &&
                        gm_db_slice_va_matches_hi(&pcSlice, pm4Info.address32_hi) &&
                        pcSlice.cpu_ptr != NULL) {
                        memcpy(pcSlice.cpu_ptr, pbufPm4, pcBytes);
                        acoBinds.push_const_va = (uint64_t)pcSlice.gpu_va;
                    } else {
                        acoReady = NO;
                    }
                }
            }

            if (acoReady && pm4Info.user_sgpr_locs.cs_grid_size.sgpr_idx >= 0 &&
                (pm4Info.flags & RADV_DARWIN_CS_PM4_F_GRID_SIZE_IN_USER_SGPR) == 0u) {
                if (indirect) {
                    uint64_t indVa = indBuf ? ([indBuf rdna4InternalGpuAddress] + (uint64_t)indOff) : 0ull;
                    if (indVa == 0ull || (indVa & 3ull) != 0ull) acoReady = NO;
                    else acoBinds.grid_size_va = indVa;
                } else {
                    gm_db_slice_t gsSlice;
                    if (gm_db_alloc_resource_slice(&RDNA4R.descBufMgr, 16u, &gsSlice) &&
                        gsSlice.cpu_ptr != NULL && gsSlice.gpu_va != 0ull) {
                        memcpy(gsSlice.cpu_ptr, pm4Groups, sizeof(pm4Groups));
                        acoBinds.grid_size_va = (uint64_t)gsSlice.gpu_va;
                    } else {
                        acoReady = NO;
                    }
                }
            }

            if (acoReady) {
                if (!_pm4Active) {
                    if (gm_pm4_compute_encoder_init_growable(
                            &_pm4Enc, RDNA4R.hotpathRouter.gc_version, 256u, 65536u) == GM_PM4_OK) {
                        _pm4Active = YES;
                    }
                }
                if (_pm4Active) {
                    if (_dispatchType == MTLDispatchTypeSerial && _pendingSerialBarrier) {
                        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_BUFFER);
                        _pendingSerialBarrier = NO;
                    }
                    gm_pm4_status_t pst = gm_pm4_compute_set_aco_shader(&_pm4Enc, &pm4Info);
                    if (pst == GM_PM4_OK) {
                        pst = gm_pm4_compute_encode_aco_user_sgprs(&_pm4Enc, &pm4Info, &acoBinds, NULL);
                    }
                    if (pst == GM_PM4_OK) {
                        if (indirect && indBuf && [indBuf rdna4InternalGpuAddress] != 0ull) {
                            pst = gm_pm4_compute_dispatch_indirect(
                                &_pm4Enc, [indBuf rdna4InternalGpuAddress] + (uint64_t)indOff, false);
                        } else if (!indirect) {
                            pst = gm_pm4_compute_dispatch_direct(
                                &_pm4Enc, pm4Groups[0], pm4Groups[1], pm4Groups[2], false);
                        } else {
                            pst = GM_PM4_FALLBACK_RADV;
                        }
                    }
                    if (pst == GM_PM4_OK) {
                        [_cb rdna4Retain:realPso];
                        _set0Dirty = NO;
                        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
                        return;
                    }
                }
            }
            atomic_fetch_add_explicit(&RDNA4R.hotpathRouter.pm4_compute_fallbacks, 1ull, memory_order_relaxed);
        }
    }
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
        _pm4Fallback = YES;
        /* Ensure subsequent RADV dispatches record into a fresh post-PM4 sub-CB. */
        if (_cb && [_cb rdna4EnsureRecording]) {
            _vkCmd = [_cb vk];
            _boundPipe = VK_NULL_HANDLE;
            _set0Dirty = YES;
        }
    }

    /* Emit serial compute barrier between consecutive dispatches in a serial encoder. */
    if (_dispatchType == MTLDispatchTypeSerial && _pendingSerialBarrier) {
        [self rdna4ICBComputeBarrier];
        _pendingSerialBarrier = NO;
    }

    /* 1. Try native GFX12 WMMA fast path (MPS Conv2D or dedicated WMMA kernel) when eligible. */
    if (!indirect && !exact && RDNA4R.coreDev.feats.cooperative_matrix &&
        RDNA4R.pipeMgr.wmma_policy.enabled && !RDNA4R.pipeMgr.wmma_policy.is_ws) {
        const garnet_mps_wmma_kernel_info_t *convInfo =
            (realPso->_fast.wmma.eligible && realPso->_fast.wmma.op_kind == GM_WMMA_OP_CONV_NHWC_FP32)
                ? &realPso->_fast.wmma.conv_info
                : [realPso rdna4MpsWmmaInfo];
        if (gm_try_mps_conv_wmma(convInfo, &_st, _dev, _vkCmd, g, exact)) {
            _boundPipe = VK_NULL_HANDLE;
            gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, VK_NULL_HANDLE);
            _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
            _dispatchedAny = YES;
            _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
            return;
        }
        /* Only enter gm_wmma_dispatch_hook when a dedicated WMMA shader pipeline exists for the classified op;
         * GEMM / NCHW / FP16-NHWC ops without an embedded SPIR-V kernel fall back cleanly to the original shader. */
        if (realPso->_fast.wmma.eligible &&
            realPso->_fast.wmma.op_kind != GM_WMMA_OP_CONV_NHWC_FP32 &&
            realPso->_fast.base_pipeline != VK_NULL_HANDLE &&
            realPso->_fast.layout != VK_NULL_HANDLE) {
            gm_wmma_dispatch_req_t wreq;
            memset(&wreq, 0, sizeof(wreq));
            for (uint32_t i = 0u; i < 5u; ++i) {
                if ((_slots.buf_mask >> i) & 1u) {
                    wreq.bufs[i] = _slots.bufs[i].vk_buf;
                    wreq.offsets[i] = _slots.bufs[i].offset;
                    wreq.lengths[i] = _slots.bufs[i].length;
                    wreq.ids[i] = _slots.bufs[i].buf_id;
                }
            }
            if ((_st.bufMask >> 4u) & 1u && _st.buf[4].b && [_st.buf[4].b contents]) {
                wreq.params_ptr = (const uint8_t *)[_st.buf[4].b contents] + _st.buf[4].off;
                wreq.params_len = (size_t)(_st.buf[4].len > _st.buf[4].off ? (_st.buf[4].len - _st.buf[4].off) : 0ull);
            }
            wreq.grid[0] = g[0]; wreq.grid[1] = g[1]; wreq.grid[2] = g[2];
            wreq.batch = g[2];
            const uint32_t outSlot = (realPso->_fast.wmma.op_kind >= GM_WMMA_OP_GEMM_FP16 &&
                                      realPso->_fast.wmma.op_kind <= GM_WMMA_OP_GEMM_FP32) ? 3u : 2u;
            wreq.d_read_only = ((_slots.buf_mask >> outSlot) & 1u) ? _slots.bufs[outSlot].read_only : false;
            if (gm_wmma_dispatch_hook(&RDNA4R.pipeMgr, &realPso->_fast, &wreq, _vkCmd,
                                      realPso->_fast.base_pipeline, realPso->_fast.layout, NULL)) {
                _boundPipe = VK_NULL_HANDLE;
                gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, VK_NULL_HANDLE);
                _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
                _dispatchedAny = YES;
                _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
                return;
            }
        }
    }

    uint32_t nom[3] = { l[0] ?: 1u, l[1] ?: 1u, l[2] ?: 1u };
    _local[0] = nom[0]; _local[1] = nom[1]; _local[2] = nom[2];

    RDNA4Buffer *zb = rdna4_dummy_buffer(_dev);
    uint64_t zeroAddr = zb ? [zb rdna4InternalGpuAddress] : 0ull;
    rdna4x_v4_stage_inputs_t cin;
    gm_pack_v4_stage_inputs(&_slots, zeroAddr, 0ull, 0ull, &cin);
    const uint32_t *cIdx = [realPso rdna4V4ConstexprIndices];
    if (cIdx) memcpy(cin.constexpr_samp_idx, cIdx, sizeof(cin.constexpr_samp_idx));
    memcpy(cin.vbuf_stride, _bufStrides, sizeof(cin.vbuf_stride));
    if (_hasStageInRegion) {
        rdna4x_v4_pack_stage_in_region(cin.stage_in_region,
                                       (uint32_t)_stageInRegion.origin.x, (uint32_t)_stageInRegion.origin.y, (uint32_t)_stageInRegion.origin.z,
                                       (uint32_t)_stageInRegion.size.width, (uint32_t)_stageInRegion.size.height, (uint32_t)_stageInRegion.size.depth);
    }

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    /* 2. Indirect dispatch or fixed-local-size kernel (e.g., cooperative-matrix WMMA matmul2d). */
    if (indirect || [realPso mode] == 0) {
        const uint32_t z3[3] = { 0u, 0u, 0u };
        uint32_t effLocal[3] = { nom[0], nom[1], nom[2] };
        if ([realPso mode] == 0) {
            const uint32_t *fixed = [realPso nominalLocal];
            if (fixed && fixed[0] && fixed[1] && fixed[2]) {
                effLocal[0] = fixed[0]; effLocal[1] = fixed[1]; effLocal[2] = fixed[2];
            }
        }
        rdna4x_v4_pack_dispatch_region(cin.dispatch_region, z3, effLocal, z3, 0u);
        if (!gm_v4_bind_stage_set0_dirty(_cb, _dev, _vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                         RDNA4X_V4_STAGE_KERNEL, layout, dsl, usePush,
                                         plan, &_slots, &cin, _accel, &_dd)) {
            return;
        }
        VkPipeline pipe = [realPso rdna4V4PipelineForLocal:effLocal multiRegion:NO tgLengths:_tgMemLen tgCount:32u];
        if (pipe == VK_NULL_HANDLE) {
            [_cb rdna4Fail:rdna4_err(63, @"failed to compile ABI v4 compute pipeline variant")];
            return;
        }
        if (pipe != _boundPipe && vk->cmd_bind_pipeline) {
            vk->cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            _boundPipe = pipe;
        }
        _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
        if (indirect) {
            gm_compute_record_indirect_dispatch(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                                [indBuf vkBuffer], (uint64_t)indOff, (uint64_t)indBuf->_len,
                                                indBuf->_sm == MTLStorageModePrivate);
        } else if (vk->cmd_dispatch) {
            uint32_t gx = exact ? (g[0] / effLocal[0] ?: 1u) : g[0];
            uint32_t gy = exact ? (g[1] / effLocal[1] ?: 1u) : g[1];
            uint32_t gz = exact ? (g[2] / effLocal[2] ?: 1u) : g[2];
            vk->cmd_dispatch(_vkCmd, gx, gy, gz);
            _cb->_core.segment_work_mask |= GM_SEG_WORK_COMPUTE;
        }
        _set0Dirty = NO;
        _dispatchedAny = YES;
        _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
        return;
    }

    /* 3. RT triangle trace pipeline fast path (when eligible). */
    uint32_t traceExtent[3] = { 0u, 0u, 0u };
    if ([realPso rdna4TraceExtent:g local:nom exact:exact extent:traceExtent]) {
        const uint32_t z3[3] = { 0u, 0u, 0u };
        const uint32_t one3[3] = { 1u, 1u, 1u };
        rdna4x_v4_pack_dispatch_region(cin.dispatch_region, z3, one3, traceExtent, 0u);
        const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
        uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
        memset(pushBuf, 0, sizeof(pushBuf));
        if (sp && rdna4x_v4_pack_stage_push(sp, &cin, pushBuf, sizeof(pushBuf), NULL, 0u) == 0 &&
            [realPso rdna4V4TraceCommand:_vkCmd cb:_cb dev:_dev stageState:&_st pushBuf:pushBuf extent:traceExtent]) {
            _boundPipe = VK_NULL_HANDLE;
            gm_draw_dirty_on_pipeline_switch(&_dd, VK_NULL_HANDLE, VK_NULL_HANDLE);
            _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
            _dispatchedAny = YES;
            _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
            return;
        }
    }

    /* 4. Standard ABI v4 compute dispatch (uniform or non-uniform dispatchThreads: regions). */
    uint32_t threads[3];
    for (uint32_t d = 0u; d < 3u; ++d) {
        if (exact) {
            threads[d] = g[d];
        } else if (__builtin_mul_overflow(g[d], nom[d], &threads[d])) {
            [_cb rdna4Fail:rdna4_err(63, @"compute dispatch thread count overflow")];
            return;
        }
    }
    GMComputeRegion regs[8];
    uint32_t nr = gm_decompose_compute_grid(threads, nom, regs);
    if (nr == 0u) return;

    const BOOL multiRegion = (nr > 1u);
    for (uint32_t r = 0u; r < nr; ++r) {
        rdna4x_v4_pack_dispatch_region(cin.dispatch_region, regs[r].gbase, nom, threads, 0u);
        if (!gm_v4_bind_stage_set0_dirty(_cb, _dev, _vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                                         RDNA4X_V4_STAGE_KERNEL, layout, dsl, usePush,
                                         plan, &_slots, &cin, _accel, &_dd)) {
            return;
        }
        VkPipeline pipe = [realPso rdna4V4PipelineForLocal:regs[r].local multiRegion:multiRegion
                                                 tgLengths:_tgMemLen tgCount:32u];
        if (pipe == VK_NULL_HANDLE) {
            [_cb rdna4Fail:rdna4_err(63, @"failed to compile ABI v4 compute pipeline variant")];
            return;
        }
        if (pipe != _boundPipe && vk->cmd_bind_pipeline) {
            vk->cmd_bind_pipeline(_vkCmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            _boundPipe = pipe;
        }
        if (vk->cmd_dispatch) {
            vk->cmd_dispatch(_vkCmd, regs[r].groups[0], regs[r].groups[1], regs[r].groups[2]);
        }
    }
    _set0Dirty = NO;
    _dispatchedAny = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_COMPUTE;
    _pendingSerialBarrier = (_dispatchType == MTLDispatchTypeSerial);
}

- (void)dispatchThreadgroups:(MTLSize)grid threadsPerThreadgroup:(MTLSize)local {
    if (!grid.width || !grid.height || !grid.depth) return;
    uint32_t g[3] = { (uint32_t)grid.width, (uint32_t)grid.height, (uint32_t)grid.depth };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    [self rdna4RecordComputeGrid:g local:l exact:NO indirect:NO indirectBuf:nil indirectOff:0];
}

- (void)dispatchThreads:(MTLSize)threads threadsPerThreadgroup:(MTLSize)local {
    if (!threads.width || !threads.height || !threads.depth) return;
    uint32_t t[3] = { (uint32_t)threads.width, (uint32_t)threads.height, (uint32_t)threads.depth };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    [self rdna4RecordComputeGrid:t local:l exact:YES indirect:NO indirectBuf:nil indirectOff:0];
}

- (void)dispatchThreadgroupsWithIndirectBuffer:(id<MTLBuffer>)indirectBuffer
                          indirectBufferOffset:(NSUInteger)indirectBufferOffset
                         threadsPerThreadgroup:(MTLSize)local {
    RDNA4Buffer *ib = [indirectBuffer isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)indirectBuffer : nil;
    if (!ib) return;
    [_cb rdna4Retain:ib];
    [_cb rdna4TouchManaged:ib];
    uint32_t g[3] = { 1u, 1u, 1u };
    uint32_t l[3] = { (uint32_t)(local.width ?: 1), (uint32_t)(local.height ?: 1), (uint32_t)(local.depth ?: 1) };
    [self rdna4RecordComputeGrid:g local:l exact:NO indirect:YES indirectBuf:ib indirectOff:indirectBufferOffset];
}

- (void)memoryBarrierWithScope:(MTLBarrierScope)scope {
    (void)scope;
    if (_pm4Active) {
        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_BUFFER);
        _pendingSerialBarrier = NO;
        return;
    }
    [self rdna4ICBComputeBarrier];
    _pendingSerialBarrier = NO;
}

- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count {
    (void)resources; (void)count;
    if (_pm4Active) {
        (void)gm_pm4_compute_emit_barrier(&_pm4Enc, GM_PM4_BARRIER_BUFFER);
        _pendingSerialBarrier = NO;
        return;
    }
    [self rdna4ICBComputeBarrier];
    _pendingSerialBarrier = NO;
}

- (void)updateFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class])
        atomic_store_explicit(&((RDNA4Fence *)fence)->_serial, _cb->_core.cb_id, memory_order_release);
    if (_vkCmd != VK_NULL_HANDLE) rdna4_full_barrier(_vkCmd);
}

- (void)waitForFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class]) (void)rdna4_mtl_fence_take((RDNA4Fence *)fence);
    if (_vkCmd != VK_NULL_HANDLE) rdna4_full_barrier(_vkCmd);
}

- (void)useResource:(id<MTLResource>)resource usage:(MTLResourceUsage)usage {
    [_cb rdna4UseResource:resource usage:usage];
}

- (void)useResources:(const id<MTLResource> *)resources count:(NSUInteger)count usage:(MTLResourceUsage)usage {
    for (NSUInteger i = 0; i < count; ++i) [_cb rdna4UseResource:resources[i] usage:usage];
}

- (void)useHeap:(id<MTLHeap>)heap {
    if (heap) { [_cb rdna4Retain:heap]; [_cb rdna4MarkGlobalManagedDrain]; }
}

- (void)useHeaps:(const id<MTLHeap> *)heaps count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self useHeap:heaps[i]];
}

- (void)rdna4ICBComputeBarrier {
    if (_vkCmd == VK_NULL_HANDLE || !RDNA4R.ok || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (!icb) return;
    [_cb rdna4MarkIndirectArgbufOrRT];
    if ([icb respondsToSelector:@selector(rdna4ExecuteComputeOnEncoder:range:)]) {
        ((void (*)(id, SEL, id, NSRange))objc_msgSend)(icb, @selector(rdna4ExecuteComputeOnEncoder:range:), self, range);
    }
}

- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
           indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (!icb || !indirectRangeBuffer) return;
    [_cb rdna4MarkIndirectArgbufOrRT];
    if ([icb respondsToSelector:@selector(rdna4ExecuteComputeICBGPU:indirectBuffer:offset:)]) {
        ((void (*)(id, SEL, id, id, NSUInteger))objc_msgSend)(
            icb, @selector(rdna4ExecuteComputeICBGPU:indirectBuffer:offset:),
            self, indirectRangeBuffer, indirectBufferOffset);
    }
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_pm4Active) {
        (void)[self rdna4FlushNativePM4Compute];
    }
    if (_dispatchedAny && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                             VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                             VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
            _vkCmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
            0u, 1u, &mb, 0u, NULL, 0u, NULL);
        for (uint32_t i = 0u; i < GM_STAGE_MAX_TEXS; ++i) {
            RDNA4Texture *t = _st.tex[i];
            if (t && (t->_usage & MTLTextureUsageShaderWrite)) {
                rdna4_tex_mark_written(t);
            }
        }
        if (_bufTexDirty.count) {
            for (RDNA4Texture *bt in _bufTexDirty) {
                if (bt && bt->_parentBuf && ![bt rdna4IsTexel] && !bt->_hostReadOnly) {
                    (void)rdna4_ios_writeback_ex(_vkCmd, bt, YES);
                    [_cb rdna4TouchManaged:bt->_parentBuf];
                }
            }
            [_bufTexDirty removeAllObjects];
        }
    }
    [super endEncoding];
}

- (void)dealloc {
    if (_pm4Active) {
        gm_pm4_compute_encoder_destroy(&_pm4Enc);
        _pm4Active = NO;
    }
}

@end

@implementation RDNA4BlitEncoder

+ (void)load {
    const char *n[] = { "MTLBlitCommandEncoder", "MTLCommandEncoder" };
    rdna4_add_protocols(self, n, 2u, "RDNA4BlitEncoder");
}

- (instancetype)initWithCB:(RDNA4CommandBuffer *)cb {
    self = [super initWithCommandBuffer:cb];
    if (!self) return nil;
    _cb = cb;
    _dev = cb ? [cb device] : nil;
    if (cb && [cb rdna4EnsureRecording]) _vkCmd = [cb vk];
    return self;
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb blit:(BOOL)blit {
    (void)blit;
    return [self initWithCB:cb];
}

- (instancetype)initWithCommandBuffer:(RDNA4CommandBuffer *)cb descriptor:(MTLBlitPassDescriptor *)d {
    self = [self initWithCB:cb];
    if (!self || !d) return self;
    for (NSUInteger i = 0; i < 4; ++i) {
        MTLBlitPassSampleBufferAttachmentDescriptor *att = d.sampleBufferAttachments[i];
        if (!att || !att.sampleBuffer) continue;
        if (att.startOfEncoderSampleIndex != MTLCounterDontSample) {
            [self sampleCountersInBuffer:att.sampleBuffer atSampleIndex:att.startOfEncoderSampleIndex withBarrier:NO];
        }
    }
    return self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }

static VkImageAspectFlags gm_blit_aspect(const RDNA4Fmt *f, MTLBlitOption options) {
    if (options & MTLBlitOptionDepthFromDepthStencil) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (options & MTLBlitOptionStencilFromDepthStencil) return VK_IMAGE_ASPECT_STENCIL_BIT;
    return f ? f->copyAspect : VK_IMAGE_ASPECT_COLOR_BIT;
}

/* Dedicated SDMA transfer queue pool for >= 1 MiB Private-to-Private buffer copies. */
typedef struct {
    pthread_mutex_t mu;
    VkDevice        dev;
    uint32_t        qfi;
    VkCommandPool   pool;
    VkCommandBuffer cmd;
    VkFence         fence;
    BOOL            failed;
} GMSdmaTransferPool;

static GMSdmaTransferPool g_sdmaXfer = { .mu = PTHREAD_MUTEX_INITIALIZER };

typedef struct {
    VkSemaphore waitSem;
    uint64_t    waitVal;
    BOOL        deviceLost;
} GMSdmaTransferReqCtx;

static BOOL gm_sdma_blit_env_disabled(void) {
    const char *v = garnet_getenv("GARNET_SDMA_BLIT", NULL);
    return (v && (strcmp(v, "0") == 0 || strcmp(v, "off") == 0 || strcmp(v, "false") == 0)) ? YES : NO;
}

static BOOL gm_sdma_select_queue_wait(RDNA4CommandQueue *q, VkSemaphore *waitSemOut, uint64_t *waitValOut) {
    *waitSemOut = VK_NULL_HANDLE;
    *waitValOut = 0ull;
    if (!q || !q->_schedReady) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    const uint64_t gfxSeq = atomic_load_explicit(&q->_sched.gfx_signal_seq, memory_order_acquire);
    const uint64_t compSeq = atomic_load_explicit(&q->_sched.compute_signal_seq, memory_order_acquire);
    BOOL gfxPending = (gfxSeq > 0ull);
    BOOL compPending = (compSeq > 0ull);
    if (!gfxPending && !compPending) return YES;
    if (!RDNA4R.coreDev.feats.timeline_semaphore) return NO;
    if (gfxPending && vk->get_semaphore_counter_value && q->_sched.gfx_timeline != VK_NULL_HANDLE) {
        uint64_t cur = 0ull;
        if (vk->get_semaphore_counter_value(RDNA4R.dev, q->_sched.gfx_timeline, &cur) == VK_SUCCESS && cur >= gfxSeq) {
            gfxPending = NO;
        }
    }
    if (compPending && vk->get_semaphore_counter_value && q->_sched.compute_timeline != VK_NULL_HANDLE) {
        uint64_t cur = 0ull;
        if (vk->get_semaphore_counter_value(RDNA4R.dev, q->_sched.compute_timeline, &cur) == VK_SUCCESS && cur >= compSeq) {
            compPending = NO;
        }
    }
    if (!gfxPending && !compPending) return YES;
    /* A single wait semaphore cannot serialize against both gfx and compute timelines simultaneously. */
    if (gfxPending && compPending) return NO;
    if (gfxPending) {
        if (q->_sched.gfx_timeline == VK_NULL_HANDLE) return NO;
        *waitSemOut = q->_sched.gfx_timeline;
        *waitValOut = gfxSeq;
        return YES;
    }
    if (q->_sched.compute_timeline == VK_NULL_HANDLE) return NO;
    *waitSemOut = q->_sched.compute_timeline;
    *waitValOut = compSeq;
    return YES;
}

static int gm_sdma_transfer_chunk_cb(void *ctx,
                                     VkBuffer src, uint64_t src_off,
                                     VkBuffer dst, uint64_t dst_off,
                                     uint64_t chunk_size,
                                     uint64_t seg_index,
                                     uint64_t seg_total) {
    (void)seg_total;
    GMSdmaTransferReqCtx *rc = (GMSdmaTransferReqCtx *)ctx;
    if (!rc || !RDNA4R.ok || !RDNA4R.coreDev.ok ||
        !RDNA4R.coreDev.async_transfer_on ||
        RDNA4R.transferQ == VK_NULL_HANDLE ||
        RDNA4R.transferQfi == RDNA4R.qfi ||
        gm_vk_is_quarantined(&RDNA4R.coreDev)) {
        return -EAGAIN;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_command_pool || !vk->allocate_command_buffers ||
        !vk->begin_command_buffer || !vk->end_command_buffer ||
        !vk->cmd_copy_buffer || !vk->create_fence ||
        !vk->wait_for_fences || !vk->reset_fences || !vk->queue_submit) {
        return -EAGAIN;
    }

    pthread_mutex_lock(&g_sdmaXfer.mu);
    if (g_sdmaXfer.dev != RDNA4R.dev || g_sdmaXfer.qfi != RDNA4R.transferQfi) {
        g_sdmaXfer.dev = VK_NULL_HANDLE;
        g_sdmaXfer.qfi = 0u;
        g_sdmaXfer.pool = VK_NULL_HANDLE;
        g_sdmaXfer.cmd = VK_NULL_HANDLE;
        g_sdmaXfer.fence = VK_NULL_HANDLE;
        g_sdmaXfer.failed = NO;
    }
    if (!g_sdmaXfer.failed && g_sdmaXfer.cmd == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = RDNA4R.transferQfi,
        };
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        if (vk->create_command_pool(RDNA4R.dev, &pci, NULL, &pool) == VK_SUCCESS && pool != VK_NULL_HANDLE) {
            VkCommandBufferAllocateInfo ai = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = pool,
                .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount = 1u,
            };
            VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            if (vk->allocate_command_buffers(RDNA4R.dev, &ai, &cmd) == VK_SUCCESS && cmd != VK_NULL_HANDLE &&
                vk->create_fence(RDNA4R.dev, &fci, NULL, &fence) == VK_SUCCESS && fence != VK_NULL_HANDLE) {
                g_sdmaXfer.dev = RDNA4R.dev;
                g_sdmaXfer.qfi = RDNA4R.transferQfi;
                g_sdmaXfer.pool = pool;
                g_sdmaXfer.cmd = cmd;
                g_sdmaXfer.fence = fence;
            } else {
                if (fence != VK_NULL_HANDLE && vk->destroy_fence) vk->destroy_fence(RDNA4R.dev, fence, NULL);
                if (cmd != VK_NULL_HANDLE && vk->free_command_buffers) vk->free_command_buffers(RDNA4R.dev, pool, 1u, &cmd);
                if (vk->destroy_command_pool) vk->destroy_command_pool(RDNA4R.dev, pool, NULL);
                g_sdmaXfer.failed = YES;
            }
        } else {
            g_sdmaXfer.failed = YES;
        }
    }
    if (g_sdmaXfer.failed || g_sdmaXfer.cmd == VK_NULL_HANDLE || g_sdmaXfer.fence == VK_NULL_HANDLE) {
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EAGAIN;
    }

    if (vk->reset_fences(RDNA4R.dev, 1u, &g_sdmaXfer.fence) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EAGAIN;
    }
    if (vk->reset_command_buffer && vk->reset_command_buffer(g_sdmaXfer.cmd, 0u) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EAGAIN;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vk->begin_command_buffer(g_sdmaXfer.cmd, &bi) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EAGAIN;
    }
    VkBufferCopy region = {
        .srcOffset = src_off,
        .dstOffset = dst_off,
        .size = chunk_size,
    };
    vk->cmd_copy_buffer(g_sdmaXfer.cmd, src, dst, 1u, &region);
    if (vk->end_command_buffer(g_sdmaXfer.cmd) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EAGAIN;
    }

    VkSemaphore waitSem = (seg_index == 0ull) ? rc->waitSem : VK_NULL_HANDLE;
    uint64_t waitVal = (seg_index == 0ull) ? rc->waitVal : 0ull;
    VkResult sr = gm_sdma_blit_submit_transfer(&RDNA4R.coreDev, g_sdmaXfer.cmd,
                                               waitSem, waitVal,
                                               VK_NULL_HANDLE, 0ull, g_sdmaXfer.fence);
    if (sr != VK_SUCCESS) {
        if (sr == VK_ERROR_DEVICE_LOST) {
            rc->deviceLost = YES;
            g_sdmaXfer.failed = YES;
        }
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EIO;
    }

    /* Wait for transfer completion before returning so later encoders in this CB never race on dst. */
    VkResult wr = vk->wait_for_fences(RDNA4R.dev, 1u, &g_sdmaXfer.fence, VK_TRUE, UINT64_C(10000000000));
    if (wr != VK_SUCCESS) {
        g_sdmaXfer.failed = YES;
        if (wr == VK_ERROR_DEVICE_LOST) {
            gm_vk_quarantine(&RDNA4R.coreDev, wr);
            rc->deviceLost = YES;
        }
        pthread_mutex_unlock(&g_sdmaXfer.mu);
        return -EIO;
    }
    pthread_mutex_unlock(&g_sdmaXfer.mu);
    return 0;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
              toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff size:(NSUInteger)size {
    RDNA4Buffer *sb = [src isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)src : nil;
    RDNA4Buffer *db = [dst isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)dst : nil;
    if (!sb || !db) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(63, @"read-only NoCopy blit copy destination rejected")];
        return;
    }
    const BOOL cbClean = (_cb != nil &&
                          _cb->_core.segment_work_mask == 0u &&
                          !_blittedAny &&
                          _cb->_retained.count == 0u &&
                          _cb->_eventSegments.count == 0u &&
                          _cb->_pendingEventWaits.count == 0u);
    [_cb rdna4Retain:sb];
    [_cb rdna4Retain:db];
    [sb rdna4NotePreEncodeWrite:NO optimalTex:NO];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:sb];
    [_cb rdna4TouchManaged:db];
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    const BOOL envDisabled = gm_sdma_blit_env_disabled();
    const gm_sdma_blit_caps_t sdmaCaps = gm_sdma_blit_caps_from_device(
        &RDNA4R.coreDev, RDNA4R.sdmaRingFlags, envDisabled ? true : false);
    const gm_sdma_copy_req_t copyReq = {
        .src           = [sb vkBuffer],
        .src_off       = (uint64_t)soff,
        .src_len       = (uint64_t)sb->_len,
        .dst           = [db vkBuffer],
        .dst_off       = (uint64_t)doff,
        .dst_len       = (uint64_t)db->_len,
        .copy_size     = (uint64_t)size,
        .dst_read_only = db->_hostReadOnly ? true : false,
        .src_host_only = (sb->_mem.hostImported && !sb->_mem.devLocal) ? true : false,
        .dst_host_only = (db->_mem.hostImported && !db->_mem.devLocal) ? true : false,
    };
    /* Only offload onto transferQ when this CB has no prior encoded work and both buffers are
     * Private (eliminating both intra-CB GPU races and pre-commit CPU visibility hazards). */
    GMSdmaTransferReqCtx xferCtx = { .waitSem = VK_NULL_HANDLE, .waitVal = 0ull, .deviceLost = NO };
    gm_sdma_async_chunk_fn asyncFn = NULL;
    if (cbClean && !envDisabled &&
        RDNA4R.ok && RDNA4R.coreDev.async_transfer_on &&
        RDNA4R.transferQ != VK_NULL_HANDLE && RDNA4R.transferQfi != RDNA4R.qfi &&
        [_cb->_q isKindOfClass:RDNA4CommandQueue.class] &&
        sb->_sm == MTLStorageModePrivate && db->_sm == MTLStorageModePrivate &&
        [sb rdna4VkOffset] == 0u && [db rdna4VkOffset] == 0u &&
        !(sb->_hasManaged && [sb rdna4ManagedHasDirty]) &&
        !(db->_hasManaged && [db rdna4ManagedHasDirty]) &&
        gm_sdma_select_queue_wait(_cb->_q, &xferCtx.waitSem, &xferCtx.waitVal)) {
        asyncFn = gm_sdma_transfer_chunk_cb;
    }
    (void)gm_sdma_blit_record_copy(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                   &sdmaCaps, &copyReq, asyncFn,
                                   asyncFn ? &xferCtx : NULL, NULL, NULL);
    if (xferCtx.deviceLost) {
        [_cb rdna4Fail:rdna4_err(52, @"SDMA transfer queue device lost")];
    }
    _blittedAny = YES;
}

- (void)fillBuffer:(id<MTLBuffer>)buf range:(NSRange)range value:(uint8_t)val {
    RDNA4Buffer *db = [buf isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)buf : nil;
    if (!db) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(64, @"read-only NoCopy blit fill destination rejected")];
        return;
    }
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    _cb->_core.segment_work_mask &= ~GARNET_SEG_DIRTY_MANAGED_SYNC;
    if (((range.location & 3u) != 0u || (range.length & 3u) != 0u) && range.length > 0u) {
        uint8_t pat8[8];
        memset(pat8, val, sizeof(pat8));
        RDNA4Buffer *stgBuf = nil;
        NSUInteger stgOff = 0u;
        if ([_cb rdna4Bytes:pat8 length:sizeof(pat8) buffer:&stgBuf offset:&stgOff] && stgBuf) {
            gm_blit_record_fill_buffer_staged(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                                              [db vkBuffer], (uint64_t)range.location, (uint64_t)db->_len,
                                              db->_hostReadOnly ? true : false, (uint64_t)range.length, val,
                                              [stgBuf vkBuffer], (uint64_t)stgOff);
            _blittedAny = YES;
            return;
        }
    }
    gm_blit_record_fill_buffer(&RDNA4R.coreDev, &_cb->_core, _vkCmd,
                               [db vkBuffer], (uint64_t)range.location, (uint64_t)db->_len,
                               db->_hostReadOnly ? true : false, (uint64_t)range.length, val);
    _blittedAny = YES;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin options:(MTLBlitOption)options {
    RDNA4Buffer *sb = [src isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!sb || !dt || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(dt->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(65, @"read-only NoCopy blit texture destination rejected")];
        return;
    }
    [_cb rdna4Retain:sb];
    [_cb rdna4Retain:dt];
    [_cb rdna4TouchManaged:sb];
    [_cb rdna4IOWritten:dt];
    {
        RDNA4Texture *droot = dt;
        while (droot && droot->_parentTex) droot = droot->_parentTex;
        if (droot && droot->_parentBuf && ![droot rdna4IsTexel] && !droot->_hostReadOnly) {
            if (!_bufTexDirty) _bufTexDirty = [NSMutableArray array];
            if (![_bufTexDirty containsObject:droot]) [_bufTexDirty addObject:droot];
        }
    }
    const RDNA4Fmt *f = rdna4_fmt(dt->_pf);
    uint32_t bpp = (f && f->bpp) ? f->bpp : 4u;
    uint32_t bd = (f && f->blockDim) ? f->blockDim : 1u;
    VkImageLayout dstLay = rdna4_use_layout(dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rdna4_tex_to(_vkCmd, dt, dstLay);
    VkBufferImageCopy bic = {
        .bufferOffset = (VkDeviceSize)soff,
        .bufferRowLength = bpr ? (uint32_t)((bpr / bpp) * bd) : 0u,
        .bufferImageHeight = (bpr && bpi) ? (uint32_t)((bpi / bpr) * bd) : 0u,
        .imageSubresource = {
            .aspectMask = gm_blit_aspect(f, options),
            .mipLevel = (uint32_t)(level + dt->_parentLevel),
            .baseArrayLayer = (uint32_t)(slice + dt->_parentSlice),
            .layerCount = 1u,
        },
        .imageOffset = { (int32_t)origin.x, (int32_t)origin.y, (int32_t)origin.z },
        .imageExtent = { (uint32_t)(size.width ?: 1), (uint32_t)(size.height ?: 1), (uint32_t)(size.depth ?: 1) },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_buffer_to_image) {
        RDNA4R.coreDev.vk.cmd_copy_buffer_to_image(_vkCmd, [sb vkBuffer], dt->_img, dstLay, 1u, &bic);
    }
    rdna4_tex_mark_written(dt);
    _blittedAny = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromBuffer:(id<MTLBuffer>)src sourceOffset:(NSUInteger)soff
     sourceBytesPerRow:(NSUInteger)bpr sourceBytesPerImage:(NSUInteger)bpi
            sourceSize:(MTLSize)size toTexture:(id<MTLTexture>)dst
      destinationSlice:(NSUInteger)slice destinationLevel:(NSUInteger)level
     destinationOrigin:(MTLOrigin)origin {
    [self copyFromBuffer:src sourceOffset:soff sourceBytesPerRow:bpr sourceBytesPerImage:bpi
              sourceSize:size toTexture:dst destinationSlice:slice destinationLevel:level
       destinationOrigin:origin options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi
                options:(MTLBlitOption)options {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Buffer *db = [dst isKindOfClass:RDNA4Buffer.class] ? (RDNA4Buffer *)dst : nil;
    if (!st || !db || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(66, @"read-only NoCopy blit readback buffer destination rejected")];
        return;
    }
    [_cb rdna4Retain:st];
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    const RDNA4Fmt *f = rdna4_fmt(st->_pf);
    uint32_t bpp = (f && f->bpp) ? f->bpp : 4u;
    uint32_t bd = (f && f->blockDim) ? f->blockDim : 1u;
    {
        RDNA4Texture *sroot = st;
        while (sroot && sroot->_parentTex) sroot = sroot->_parentTex;
        if (sroot && sroot->_parentBuf && ![sroot rdna4IsTexel]) {
            [_cb rdna4TouchManaged:sroot->_parentBuf];
        }
    }
    rdna4_tex_sync_host_upload(_vkCmd, st);
    VkImageLayout srcLay = rdna4_use_layout(st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    rdna4_tex_to(_vkCmd, st, srcLay);
    VkBufferImageCopy bic = {
        .bufferOffset = (VkDeviceSize)doff,
        .bufferRowLength = bpr ? (uint32_t)((bpr / bpp) * bd) : 0u,
        .bufferImageHeight = (bpr && bpi) ? (uint32_t)((bpi / bpr) * bd) : 0u,
        .imageSubresource = {
            .aspectMask = gm_blit_aspect(f, options),
            .mipLevel = (uint32_t)(level + st->_parentLevel),
            .baseArrayLayer = (uint32_t)(slice + st->_parentSlice),
            .layerCount = 1u,
        },
        .imageOffset = { (int32_t)origin.x, (int32_t)origin.y, (int32_t)origin.z },
        .imageExtent = { (uint32_t)(size.width ?: 1), (uint32_t)(size.height ?: 1), (uint32_t)(size.depth ?: 1) },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_image_to_buffer) {
        RDNA4R.coreDev.vk.cmd_copy_image_to_buffer(_vkCmd, st->_img, srcLay, [db vkBuffer], 1u, &bic);
    }
    _blittedAny = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)slice sourceLevel:(NSUInteger)level
           sourceOrigin:(MTLOrigin)origin sourceSize:(MTLSize)size
               toBuffer:(id<MTLBuffer>)dst destinationOffset:(NSUInteger)doff
 destinationBytesPerRow:(NSUInteger)bpr destinationBytesPerImage:(NSUInteger)bpi {
    [self copyFromTexture:src sourceSlice:slice sourceLevel:level sourceOrigin:origin sourceSize:size
                 toBuffer:dst destinationOffset:doff destinationBytesPerRow:bpr
 destinationBytesPerImage:bpi options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice
       destinationLevel:(NSUInteger)dLevel destinationOrigin:(MTLOrigin)dOrigin
                options:(MTLBlitOption)options {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(dt->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(67, @"read-only NoCopy texture-to-texture destination rejected")];
        return;
    }
    [_cb rdna4Retain:st];
    [_cb rdna4Retain:dt];
    [_cb rdna4IOWritten:dt];
    {
        RDNA4Texture *sroot = st;
        while (sroot && sroot->_parentTex) sroot = sroot->_parentTex;
        if (sroot && sroot->_parentBuf && ![sroot rdna4IsTexel]) {
            [_cb rdna4TouchManaged:sroot->_parentBuf];
        }
        RDNA4Texture *droot = dt;
        while (droot && droot->_parentTex) droot = droot->_parentTex;
        if (droot && droot->_parentBuf && ![droot rdna4IsTexel] && !droot->_hostReadOnly) {
            if (!_bufTexDirty) _bufTexDirty = [NSMutableArray array];
            if (![_bufTexDirty containsObject:droot]) [_bufTexDirty addObject:droot];
        }
    }
    const RDNA4Fmt *sf = rdna4_fmt(st->_pf);
    const RDNA4Fmt *df = rdna4_fmt(dt->_pf);
    rdna4_tex_sync_host_upload(_vkCmd, st);
    BOOL sameImg = (st->_img == dt->_img);
    VkImageLayout srcLay = sameImg
        ? VK_IMAGE_LAYOUT_GENERAL : rdna4_use_layout(st, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageLayout dstLay = sameImg
        ? VK_IMAGE_LAYOUT_GENERAL : rdna4_use_layout(dt, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    rdna4_tex_to(_vkCmd, st, srcLay);
    if (!sameImg) rdna4_tex_to(_vkCmd, dt, dstLay);
    VkImageCopy ic = {
        .srcSubresource = { gm_blit_aspect(sf, options), (uint32_t)(sLevel + st->_parentLevel), (uint32_t)(sSlice + st->_parentSlice), 1u },
        .srcOffset = { (int32_t)sOrigin.x, (int32_t)sOrigin.y, (int32_t)sOrigin.z },
        .dstSubresource = { gm_blit_aspect(df, options), (uint32_t)(dLevel + dt->_parentLevel), (uint32_t)(dSlice + dt->_parentSlice), 1u },
        .dstOffset = { (int32_t)dOrigin.x, (int32_t)dOrigin.y, (int32_t)dOrigin.z },
        .extent = { (uint32_t)(size.width ?: 1), (uint32_t)(size.height ?: 1), (uint32_t)(size.depth ?: 1) },
    };
    if (RDNA4R.coreDev.vk.cmd_copy_image) {
        RDNA4R.coreDev.vk.cmd_copy_image(_vkCmd, st->_img, srcLay, dt->_img, dstLay, 1u, &ic);
    }
    rdna4_tex_mark_written(dt);
    _blittedAny = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
           sourceOrigin:(MTLOrigin)sOrigin sourceSize:(MTLSize)size
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice
       destinationLevel:(NSUInteger)dLevel destinationOrigin:(MTLOrigin)dOrigin {
    [self copyFromTexture:src sourceSlice:sSlice sourceLevel:sLevel sourceOrigin:sOrigin sourceSize:size
                toTexture:dst destinationSlice:dSlice destinationLevel:dLevel
        destinationOrigin:dOrigin options:MTLBlitOptionNone];
}

- (void)copyFromTexture:(id<MTLTexture>)src sourceSlice:(NSUInteger)sSlice sourceLevel:(NSUInteger)sLevel
              toTexture:(id<MTLTexture>)dst destinationSlice:(NSUInteger)dSlice destinationLevel:(NSUInteger)dLevel
             sliceCount:(NSUInteger)sliceCount levelCount:(NSUInteger)levelCount {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt || !sliceCount || !levelCount) return;
    for (NSUInteger sl = 0; sl < sliceCount; ++sl) {
        for (NSUInteger lv = 0; lv < levelCount; ++lv) {
            NSUInteger srcMip = sLevel + lv;
            MTLSize sz = MTLSizeMake((st->_w >> srcMip) ?: 1, (st->_h >> srcMip) ?: 1, (st->_d >> srcMip) ?: 1);
            [self copyFromTexture:src sourceSlice:(sSlice + sl) sourceLevel:srcMip
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:sz
                        toTexture:dst destinationSlice:(dSlice + sl) destinationLevel:(dLevel + lv)
                destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionNone];
        }
    }
}

- (void)copyFromTexture:(id<MTLTexture>)src toTexture:(id<MTLTexture>)dst {
    RDNA4Texture *st = [src isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)src : nil;
    RDNA4Texture *dt = [dst isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)dst : nil;
    if (!st || !dt) return;
    NSUInteger mips = st->_mips < dt->_mips ? st->_mips : dt->_mips;
    NSUInteger arr = st->_arr < dt->_arr ? st->_arr : dt->_arr;
    [self copyFromTexture:src sourceSlice:0 sourceLevel:0
                toTexture:dst destinationSlice:0 destinationLevel:0
               sliceCount:arr levelCount:mips];
}

- (void)generateMipmapsForTexture:(id<MTLTexture>)tex {
    RDNA4Texture *t = [tex isKindOfClass:RDNA4Texture.class] ? (RDNA4Texture *)tex : nil;
    if (!t || t->_mips <= 1 || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (!RDNA4R.coreDev.vk.cmd_blit_image || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    if (rdna4nc_drop_write(t->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(68, @"read-only NoCopy mipmap generation rejected")];
        return;
    }
    [_cb rdna4Retain:t];
    const RDNA4Fmt *f = rdna4_fmt(t->_pf);
    VkImageAspectFlags asp = f ? f->barrierAspect : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout dstLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    VkImageLayout srcLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkImageLayout endLay = rdna4_use_layout(t, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    rdna4_tex_to(_vkCmd, t, dstLay);

    int32_t mw = (int32_t)(t->_w ?: 1), mh = (int32_t)(t->_h ?: 1), md = (int32_t)(t->_d ?: 1);
    for (uint32_t lv = 1u; lv < (uint32_t)t->_mips; ++lv) {
        VkImageMemoryBarrier toSrc = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = dstLay,
            .newLayout = srcLay,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = t->_img,
            .subresourceRange = { asp, lv - 1u, 1u, 0u, (uint32_t)(t->_arr ?: 1) },
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                               VK_PIPELINE_STAGE_TRANSFER_BIT, 0u,
                                               0u, NULL, 0u, NULL, 1u, &toSrc);
        int32_t nw = mw > 1 ? mw / 2 : 1;
        int32_t nh = mh > 1 ? mh / 2 : 1;
        int32_t nd = md > 1 ? md / 2 : 1;
        VkImageBlit blit = {
            .srcSubresource = { asp, lv - 1u, 0u, (uint32_t)(t->_arr ?: 1) },
            .srcOffsets = { { 0, 0, 0 }, { mw, mh, md } },
            .dstSubresource = { asp, lv, 0u, (uint32_t)(t->_arr ?: 1) },
            .dstOffsets = { { 0, 0, 0 }, { nw, nh, nd } },
        };
        RDNA4R.coreDev.vk.cmd_blit_image(_vkCmd, t->_img, srcLay,
                                         t->_img, dstLay,
                                         1u, &blit, VK_FILTER_LINEAR);
        mw = nw; mh = nh; md = nd;
    }
    VkImageMemoryBarrier lastToSrc = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = dstLay,
        .newLayout = endLay,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->_img,
        .subresourceRange = { asp, (uint32_t)(t->_mips - 1u), 1u, 0u, (uint32_t)(t->_arr ?: 1) },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 0u, NULL, 0u, NULL, 1u, &lastToSrc);
    VkImageMemoryBarrier prevToRead = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = srcLay,
        .newLayout = endLay,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = t->_img,
        .subresourceRange = { asp, 0u, (uint32_t)(t->_mips - 1u), 0u, (uint32_t)(t->_arr ?: 1) },
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(_vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                           VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                           0u, 0u, NULL, 0u, NULL, 1u, &prevToRead);
    RDNA4Texture *root = t;
    while (root && root->_parentTex) root = root->_parentTex;
    if (root) root->_layout = endLay;
    t->_layout = endLay;
    rdna4_tex_mark_written(t);
    _blittedAny = YES;
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)synchronizeResource:(id<MTLResource>)res {
    if ([res isKindOfClass:RDNA4Buffer.class]) {
        RDNA4Buffer *b = (RDNA4Buffer *)res;
        if (b->_hasManaged && b->_managed.managed_dual && b->_managed.vram_dirty_for_host) {
            [_cb rdna4Retain:b];
            if (_vkCmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_copy_buffer &&
                b->_managed.vram_buf != VK_NULL_HANDLE && b->_managed.shadow_buf != VK_NULL_HANDLE) {
                /* Coalesced pre-transfer GPU-write -> TRANSFER_READ barrier (prevents stale L2 read). */
                if (!(_cb->_core.segment_work_mask & GARNET_SEG_DIRTY_MANAGED_SYNC)) {
                    if (RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
                        VkMemoryBarrier preMb = {
                            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                        };
                        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
                            _vkCmd,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0u, 1u, &preMb, 0u, NULL, 0u, NULL);
                    }
                    _cb->_core.segment_work_mask |= GARNET_SEG_DIRTY_MANAGED_SYNC;
                    _hasDirtyManagedSync = YES;
                }
                VkBufferCopy region = { .srcOffset = 0u, .dstOffset = 0u, .size = b->_managed.length };
                RDNA4R.coreDev.vk.cmd_copy_buffer(_vkCmd, b->_managed.vram_buf, b->_managed.shadow_buf, 1u, &region);
                gm_emit_transfer_to_host_barrier(_vkCmd);
                _cb->_core.segment_work_mask |= GM_SEG_WORK_BLIT;
            }
            b->_managed.vram_dirty_for_host = false;
            /* Defer write-then-sync demotion until CB completion so vram_buf stays live through this DMA copy. */
            [_cb rdna4NoteSyncDemote:b];
        }
    }
}

- (void)synchronizeTexture:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)slice; (void)level;
    [self synchronizeResource:tex];
}

- (void)sampleCountersInBuffer:(id<MTLCounterSampleBuffer>)sampleBuffer
                 atSampleIndex:(NSUInteger)sampleIndex
                   withBarrier:(BOOL)barrier {
    if (![sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class] || !_cb || _vkCmd == VK_NULL_HANDLE) return;
    [(RDNA4CounterSampleBuffer *)sampleBuffer rdna4SampleOnCommandBuffer:_cb
                                                         vkCommandBuffer:_vkCmd
                                                             sampleIndex:sampleIndex
                                                                 barrier:barrier
                                                              stageFlags:VK_PIPELINE_STAGE_TRANSFER_BIT
                                                                     who:"blit"];
}

- (void)resolveCounters:(id<MTLCounterSampleBuffer>)sampleBuffer
                inRange:(NSRange)range
      destinationBuffer:(id<MTLBuffer>)destinationBuffer
      destinationOffset:(NSUInteger)destinationOffset {
    RDNA4CounterSampleBuffer *csb = [sampleBuffer isKindOfClass:RDNA4CounterSampleBuffer.class]
        ? (RDNA4CounterSampleBuffer *)sampleBuffer : nil;
    RDNA4Buffer *db = [destinationBuffer isKindOfClass:RDNA4Buffer.class]
        ? (RDNA4Buffer *)destinationBuffer : nil;
    if (!csb || !db || _vkCmd == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (rdna4nc_drop_write(db->_hostReadOnly ? 1 : 0)) {
        [_cb rdna4Fail:rdna4_err(69, @"read-only NoCopy counter resolve destination rejected")];
        return;
    }
    if (!rdna4cnt_range_ok((uint64_t)csb->_state.sample_count, (uint64_t)range.location, (uint64_t)range.length)) {
        [_cb rdna4Fail:rdna4_err(69, @"resolveCounters: range out of bounds")];
        return;
    }
    uint64_t needBytes = (uint64_t)range.length * sizeof(uint64_t);
    if ((uint64_t)destinationOffset > (uint64_t)db->_len ||
        needBytes > (uint64_t)db->_len - (uint64_t)destinationOffset) {
        [_cb rdna4Fail:rdna4_err(69, @"resolveCounters: destination buffer too small")];
        return;
    }
    [_cb rdna4Retain:csb];
    [_cb rdna4Retain:db];
    [db rdna4NotePreEncodeWrite:YES optimalTex:NO];
    [_cb rdna4TouchManaged:db];
    if (csb->_qp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.cmd_copy_query_pool_results) {
        RDNA4R.coreDev.vk.cmd_copy_query_pool_results(
            _vkCmd, csb->_qp, (uint32_t)range.location, (uint32_t)range.length,
            [db vkBuffer], (VkDeviceSize)destinationOffset, sizeof(uint64_t),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    }
    _cb->_core.segment_work_mask = (_cb->_core.segment_work_mask & ~GARNET_SEG_DIRTY_MANAGED_SYNC) | GM_SEG_WORK_BLIT;
}

- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForGPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)tex; (void)slice; (void)level;
}
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex { (void)tex; }
- (void)optimizeContentsForCPUAccess:(id<MTLTexture>)tex slice:(NSUInteger)slice level:(NSUInteger)level {
    (void)tex; (void)slice; (void)level;
}

- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    if (icb && [icb respondsToSelector:@selector(resetWithRange:)]) {
        ((void (*)(id, SEL, NSRange))objc_msgSend)(icb, @selector(resetWithRange:), range);
    }
}

- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source sourceRange:(NSRange)sourceRange
                      destination:(id<MTLIndirectCommandBuffer>)destination destinationIndex:(NSUInteger)destinationIndex {
    (void)source; (void)sourceRange; (void)destination; (void)destinationIndex;
}

- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)icb withRange:(NSRange)range {
    (void)icb; (void)range;
}

- (void)updateFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class])
        atomic_store_explicit(&((RDNA4Fence *)fence)->_serial, _cb->_core.cb_id, memory_order_release);
    if (_vkCmd != VK_NULL_HANDLE) rdna4_full_barrier(_vkCmd);
}

- (void)waitForFence:(id<MTLFence>)fence {
    if ([fence isKindOfClass:RDNA4Fence.class]) (void)rdna4_mtl_fence_take((RDNA4Fence *)fence);
    if (_vkCmd != VK_NULL_HANDLE) rdna4_full_barrier(_vkCmd);
}

- (void)pushDebugGroup:(NSString *)string { (void)string; }
- (void)popDebugGroup {}
- (void)insertDebugSignpost:(NSString *)string { (void)string; }
- (void)endEncoding {
    if (_ended) return;
    _ended = YES;
    if (_blittedAny && _vkCmd != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.cmd_pipeline_barrier) {
        VkMemoryBarrier mb = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                             VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                             VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT,
        };
        RDNA4R.coreDev.vk.cmd_pipeline_barrier(
            _vkCmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
            0u, 1u, &mb, 0u, NULL, 0u, NULL);
        if (_bufTexDirty.count) {
            for (RDNA4Texture *bt in _bufTexDirty) {
                if (bt && bt->_parentBuf && ![bt rdna4IsTexel] && !bt->_hostReadOnly) {
                    (void)rdna4_ios_writeback_ex(_vkCmd, bt, YES);
                    [_cb rdna4TouchManaged:bt->_parentBuf];
                }
            }
            [_bufTexDirty removeAllObjects];
        }
    }
    [super endEncoding];
}

@end
