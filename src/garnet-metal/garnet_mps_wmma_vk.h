#ifndef GARNET_MPS_WMMA_VK_H
#define GARNET_MPS_WMMA_VK_H

/*
 * garnet_mps_wmma_vk.h - Vulkan pipeline cache & push-descriptor dispatch bridge
 * for RDNA 4 GFX12 native WMMA `AMDConvolution::ndArrayConvolution2DAMD_NHWC`.
 *
 * Included ONLY from garnet_compute_blit_encoder.m so the embedded SPIR-V lives
 * in a single translation unit. Every failure mode returns NO (fail-closed) so
 * the caller falls through transparently to the standard translated compute PSO.
 */

#include "garnet_mps_wmma.h"
#include "garnet_mps_wmma_spv.h"

typedef struct {
    pthread_mutex_t mu;
    VkDevice dev;
    VkShaderModule sm;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout pl;
    VkPipeline pipes[2][3][GARNET_MPS_EPI_COUNT];
    BOOL failed;
} rdna4_mps_wmma_vk_state_t;

static rdna4_mps_wmma_vk_state_t rdna4_mps_wmma_vk = {
    .mu = PTHREAD_MUTEX_INITIALIZER,
};

static inline garnet_mps_wmma_mode_t rdna4_mps_wmma_mode_latched(void) {
    static _Atomic int latched = -1;
    int v = atomic_load_explicit(&latched, memory_order_acquire);
    if (__builtin_expect(v >= 0, 1)) return (garnet_mps_wmma_mode_t)v;
    const garnet_mps_wmma_mode_t m = garnet_mps_wmma_parse_mode(
        rdna4_is_ws() ? 1 : 0, garnet_getenv("GARNET_MPS_WMMA", NULL));
    atomic_store_explicit(&latched, (int)m, memory_order_release);
    if (m != GARNET_MPS_WMMA_OFF) {
        RDNA4LOG("mps-wmma: enabled mode=%s (opt-in via GARNET_MPS_WMMA)",
                 m == GARNET_MPS_WMMA_FP32_SPLIT ? "fp32-split" : "bf16-fast");
    }
    return m;
}

static inline BOOL rdna4_mps_wmma_runtime_caps_ok(void) {
    if (!RDNA4R.ok || !RDNA4R.dev) return NO;
    if (!RDNA4R.pushDescExt || !RDNA4R.cmdPushDescSet || RDNA4R.maxPushDesc < 5u) return NO;
    const rdna4dc_matrix_caps *mcaps = rdna4_device_caps().metal3.matrix;
    return garnet_mps_wmma_device_caps_ok(
        mcaps,
        RDNA4R.subgroupSizeControl ? 1 : 0,
        RDNA4R.computeFullSubgroups ? 1 : 0,
        RDNA4R.minSubgroupSize,
        RDNA4R.maxSubgroupSize,
        RDNA4R.shaderFloat16 ? 1 : 0,
        RDNA4R.lim.maxComputeWorkGroupInvocations) ? YES : NO;
}

static void rdna4_mps_wmma_reset_locked(void) {
    if (rdna4_mps_wmma_vk.dev != VK_NULL_HANDLE) {
        for (uint32_t s = 0u; s < 2u; ++s)
            for (uint32_t c = 0u; c < 3u; ++c)
                for (uint32_t e = 0u; e < GARNET_MPS_EPI_COUNT; ++e)
                    rdna4_mps_wmma_vk.pipes[s][c][e] = VK_NULL_HANDLE;
    }
    rdna4_mps_wmma_vk.sm = VK_NULL_HANDLE;
    rdna4_mps_wmma_vk.dsl = VK_NULL_HANDLE;
    rdna4_mps_wmma_vk.pl = VK_NULL_HANDLE;
    rdna4_mps_wmma_vk.dev = VK_NULL_HANDLE;
    rdna4_mps_wmma_vk.failed = NO;
}

static BOOL rdna4_mps_wmma_ensure_base_locked(void) {
    if (rdna4_mps_wmma_vk.dev != RDNA4R.dev)
        rdna4_mps_wmma_reset_locked();
    if (rdna4_mps_wmma_vk.failed) return NO;
    if (rdna4_mps_wmma_vk.pl != VK_NULL_HANDLE) return YES;

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(garnet_mps_conv2d_wmma_spv),
        .pCode = garnet_mps_conv2d_wmma_spv,
    };
    if (vkCreateShaderModule(RDNA4R.dev, &smci, NULL, &rdna4_mps_wmma_vk.sm) != VK_SUCCESS) {
        rdna4_mps_wmma_vk.failed = YES;
        RDNA4LOG_WARN("mps-wmma: vkCreateShaderModule failed; falling back to translated shaders");
        return NO;
    }

    VkDescriptorSetLayoutBinding bindings[5];
    for (uint32_t i = 0u; i < 5u; ++i) {
        bindings[i] = (VkDescriptorSetLayoutBinding){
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
        .pBindings = bindings,
    };
    if (vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, &rdna4_mps_wmma_vk.dsl) != VK_SUCCESS) {
        vkDestroyShaderModule(RDNA4R.dev, rdna4_mps_wmma_vk.sm, NULL);
        rdna4_mps_wmma_vk.sm = VK_NULL_HANDLE;
        rdna4_mps_wmma_vk.failed = YES;
        return NO;
    }

    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0u,
        .size = (uint32_t)sizeof(garnet_mps_wmma_push_t),
    };
    VkPipelineLayoutCreateInfo plci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1u,
        .pSetLayouts = &rdna4_mps_wmma_vk.dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pcr,
    };
    if (vkCreatePipelineLayout(RDNA4R.dev, &plci, NULL, &rdna4_mps_wmma_vk.pl) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(RDNA4R.dev, rdna4_mps_wmma_vk.dsl, NULL);
        vkDestroyShaderModule(RDNA4R.dev, rdna4_mps_wmma_vk.sm, NULL);
        rdna4_mps_wmma_vk.dsl = VK_NULL_HANDLE;
        rdna4_mps_wmma_vk.sm = VK_NULL_HANDLE;
        rdna4_mps_wmma_vk.failed = YES;
        return NO;
    }

    rdna4_mps_wmma_vk.dev = RDNA4R.dev;
    return YES;
}

static VkPipeline rdna4_mps_wmma_get_pipeline(uint32_t split_bf16, uint32_t conv_path,
                                              uint32_t epilogue, VkPipelineLayout *outLayout) {
    if (split_bf16 >= 2u || conv_path >= 3u || epilogue >= GARNET_MPS_EPI_COUNT) return VK_NULL_HANDLE;
    pthread_mutex_lock(&rdna4_mps_wmma_vk.mu);
    if (!rdna4_mps_wmma_ensure_base_locked()) {
        pthread_mutex_unlock(&rdna4_mps_wmma_vk.mu);
        return VK_NULL_HANDLE;
    }
    VkPipeline p = rdna4_mps_wmma_vk.pipes[split_bf16][conv_path][epilogue];
    if (p == VK_NULL_HANDLE) {
        const uint32_t specVals[3] = { split_bf16, conv_path, epilogue };
        const VkSpecializationMapEntry specEntries[3] = {
            { .constantID = 0u, .offset = 0u, .size = 4u },
            { .constantID = 1u, .offset = 4u, .size = 4u },
            { .constantID = 2u, .offset = 8u, .size = 4u },
        };
        const VkSpecializationInfo si = {
            .mapEntryCount = 3u,
            .pMapEntries = specEntries,
            .dataSize = sizeof(specVals),
            .pData = specVals,
        };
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
                .module = rdna4_mps_wmma_vk.sm,
                .pName = "main",
                .pSpecializationInfo = &si,
            },
            .layout = rdna4_mps_wmma_vk.pl,
        };
        if (vkCreateComputePipelines(RDNA4R.dev, RDNA4R.pc, 1u, &ci, NULL, &p) == VK_SUCCESS && p != VK_NULL_HANDLE) {
            rdna4_mps_wmma_vk.pipes[split_bf16][conv_path][epilogue] = p;
            RDNA4LOG("mps-wmma: compiled GFX12 WMMA Conv2D variant (split=%u path=%u epi=%u)",
                     split_bf16, conv_path, epilogue);
        } else {
            p = VK_NULL_HANDLE;
            RDNA4LOG_WARN("mps-wmma: vkCreateComputePipelines failed (split=%u path=%u epi=%u); falling back",
                          split_bf16, conv_path, epilogue);
        }
    }
    if (outLayout) *outLayout = rdna4_mps_wmma_vk.pl;
    pthread_mutex_unlock(&rdna4_mps_wmma_vk.mu);
    return p;
}

static inline BOOL rdna4_mps_wmma_slot_ok(const RDNA4StageState *st, int slot,
                                          RDNA4Buffer **outBuf, uint64_t *outOff, uint64_t *outLen) {
    if (slot < 0 || slot >= 31 || !((st->bufMask >> (uint32_t)slot) & 1u)) return NO;
    RDNA4Buffer *b = st->buf[slot].b;
    if (!b || !st->buf[slot].vkBuf) return NO;
    *outBuf = b;
    *outOff = (uint64_t)st->buf[slot].off;
    *outLen = (uint64_t)st->buf[slot].len;
    return YES;
}

/*
 * Attempts to dispatch an eligible `AMDConvolution::ndArrayConvolution2DAMD_NHWC`
 * compute call via the native GFX12 WMMA implicit-GEMM shader.
 * Returns YES iff the dispatch was recorded; NO means zero commands were emitted
 * and the caller MUST fall through to the standard translated compute pipeline.
 */
static BOOL rdna4_mps_wmma_try_dispatch(
    const garnet_mps_wmma_kernel_info_t *kinfo,
    const RDNA4StageState *st,
    RDNA4CommandBuffer *cb,
    VkCommandBuffer cmd,
    id dev,
    const uint32_t grid[3],
    BOOL exact,
    BOOL isConcurrent,
    BOOL *pendingSerialBarrier) {
    if (!kinfo || !kinfo->eligible || exact) return NO;
    const garnet_mps_wmma_mode_t mode = rdna4_mps_wmma_mode_latched();
    if (mode == GARNET_MPS_WMMA_OFF) return NO;
    if (!rdna4_mps_wmma_runtime_caps_ok()) return NO;

    /* Buffer 26 (and Buffer 23 when stitched) must be CPU-mapped (`setBytes:` / Shared). */
    RDNA4Buffer *b26 = nil, *b23 = nil;
    uint64_t off26 = 0ull, len26 = 0ull, off23 = 0ull, len23 = 0ull;
    if (!rdna4_mps_wmma_slot_ok(st, 26, &b26, &off26, &len26)) return NO;
    const uint8_t *p26 = (const uint8_t *)[b26 contents];
    if (!p26 || off26 > len26 || len26 - off26 < 176ull) return NO;

    const uint8_t *p23 = NULL;
    size_t avail23 = 0u;
    if (kinfo->has_buf23) {
        if (!rdna4_mps_wmma_slot_ok(st, 23, &b23, &off23, &len23)) return NO;
        p23 = (const uint8_t *)[b23 contents];
        if (!p23 || off23 > len23 || len23 - off23 < (uint64_t)kinfo->buf23_min_bytes) return NO;
        p23 += off23;
        avail23 = (size_t)(len23 - off23);
    }

    RDNA4Buffer *srcBuf = nil, *wtBuf = nil, *outBuf = nil, *biasBuf = nil, *resBuf = nil;
    uint64_t srcOff = 0, srcLen = 0, wtOff = 0, wtLen = 0, outOff = 0, outLen = 0;
    uint64_t biasOff = 0, biasLen = 0, resOff = 0, resLen = 0;

    if (!rdna4_mps_wmma_slot_ok(st, kinfo->src_slot, &srcBuf, &srcOff, &srcLen)) return NO;
    if (!rdna4_mps_wmma_slot_ok(st, kinfo->wt_slot,  &wtBuf,  &wtOff,  &wtLen))  return NO;
    if (!rdna4_mps_wmma_slot_ok(st, kinfo->out_slot, &outBuf, &outOff, &outLen)) return NO;
    if ([outBuf rdna4HostReadOnly]) return NO;
    if ([outBuf rdna4ResourceAliases:srcBuf] || [outBuf rdna4ResourceAliases:wtBuf]) return NO;

    if (kinfo->bias_slot >= 0) {
        if (!rdna4_mps_wmma_slot_ok(st, kinfo->bias_slot, &biasBuf, &biasOff, &biasLen)) return NO;
        if ([outBuf rdna4ResourceAliases:biasBuf]) return NO;
    }
    if (kinfo->res_slot >= 0) {
        if (!rdna4_mps_wmma_slot_ok(st, kinfo->res_slot, &resBuf, &resOff, &resLen)) return NO;
        /* Distinct heap-aliased buffers cannot guarantee safe 1:1 in-place mapping;
         * identical buffer (resBuf == outBuf) is validated strictly in prepare_dispatch. */
        if (resBuf != outBuf && [outBuf rdna4ResourceAliases:resBuf]) return NO;
    }

    const uint32_t align = (uint32_t)(RDNA4R.lim.minStorageBufferOffsetAlignment > 4u
        ? RDNA4R.lim.minStorageBufferOffsetAlignment : 16u);
    if ((align & (align - 1u)) != 0u) return NO;

    /* Ensure backing sub-allocation offsets are already aligned to minStorageBufferOffsetAlignment. */
    const uint64_t srcVkOff  = (uint64_t)st->buf[kinfo->src_slot].vkOff;
    const uint64_t wtVkOff   = (uint64_t)st->buf[kinfo->wt_slot].vkOff;
    const uint64_t outVkOff  = (uint64_t)st->buf[kinfo->out_slot].vkOff;
    const uint64_t biasVkOff = kinfo->bias_slot >= 0 ? (uint64_t)st->buf[kinfo->bias_slot].vkOff : 0ull;
    const uint64_t resVkOff  = kinfo->res_slot  >= 0 ? (uint64_t)st->buf[kinfo->res_slot].vkOff  : 0ull;
    if (((srcVkOff | wtVkOff | outVkOff | biasVkOff | resVkOff) & ((uint64_t)align - 1ull)) != 0ull)
        return NO;

    const garnet_mps_wmma_dispatch_in_t din = {
        .buf26 = p26 + off26,
        .buf26_len = (size_t)(len26 - off26),
        .buf23 = p23,
        .buf23_len = avail23,
        .orig_grid_y = grid[1],
        .orig_grid_z = grid[2],
        .src_off = srcOff,   .src_len = srcLen,
        .wt_off = wtOff,     .wt_len = wtLen,
        .out_off = outOff,   .out_len = outLen,
        .bias_off = biasOff, .bias_len = biasLen,
        .res_off = resOff,   .res_len = resLen,
        .src_id  = (uintptr_t)(__bridge void *)srcBuf,
        .wt_id   = (uintptr_t)(__bridge void *)wtBuf,
        .out_id  = (uintptr_t)(__bridge void *)outBuf,
        .bias_id = (uintptr_t)(__bridge void *)biasBuf,
        .res_id  = (uintptr_t)(__bridge void *)resBuf,
        .min_ssbo_align = align,
        .allow_small = 0u,
    };

    garnet_mps_wmma_dispatch_out_t dout;
    if (!garnet_mps_wmma_prepare_dispatch(kinfo, mode, &din, &dout)) return NO;

    RDNA4Buffer *zeroBuf = nil;
    if (!biasBuf || !resBuf) {
        zeroBuf = rdna4_v4_zero_buffer(dev, NULL);
        if (!zeroBuf || ![zeroBuf vkBuffer]) return NO;
    }

    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = rdna4_mps_wmma_get_pipeline(dout.spec_split_bf16, dout.spec_conv_path,
                                                  dout.spec_epilogue, &pl);
    if (pipe == VK_NULL_HANDLE || pl == VK_NULL_HANDLE) return NO;

    const VkDescriptorBufferInfo dbi[5] = {
        { .buffer = st->buf[kinfo->src_slot].vkBuf,
          .offset = srcVkOff + dout.src_desc_off,
          .range  = srcLen - dout.src_desc_off },
        { .buffer = st->buf[kinfo->wt_slot].vkBuf,
          .offset = wtVkOff + dout.wt_desc_off,
          .range  = wtLen - dout.wt_desc_off },
        { .buffer = st->buf[kinfo->out_slot].vkBuf,
          .offset = outVkOff + dout.out_desc_off,
          .range  = outLen - dout.out_desc_off },
        { .buffer = biasBuf ? st->buf[kinfo->bias_slot].vkBuf : [zeroBuf vkBuffer],
          .offset = biasBuf ? (biasVkOff + dout.bias_desc_off) : [zeroBuf rdna4VkOffset],
          .range  = biasBuf ? (biasLen - dout.bias_desc_off) : [zeroBuf length] },
        { .buffer = resBuf ? st->buf[kinfo->res_slot].vkBuf : [zeroBuf vkBuffer],
          .offset = resBuf ? (resVkOff + dout.res_desc_off) : [zeroBuf rdna4VkOffset],
          .range  = resBuf ? (resLen - dout.res_desc_off) : [zeroBuf length] },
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

    const BOOL needSerial = garnet_comp_needs_pre_barrier(
        isConcurrent ? GARNET_COMP_DISPATCH_CONCURRENT : GARNET_COMP_DISPATCH_SERIAL,
        (pendingSerialBarrier && *pendingSerialBarrier) ? 1 : 0, 0) != 0;
    if (needSerial || [cb rdna4HasPendingBarrierForComputeConcurrent:isConcurrent]) {
        [cb rdna4FlushPendingBarrierForCompute:cmd forceCompute:needSerial concurrent:isConcurrent];
        if (pendingSerialBarrier) *pendingSerialBarrier = NO;
    }

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    RDNA4R.cmdPushDescSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 5u, writes);
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u,
                       (uint32_t)sizeof(dout.pc), &dout.pc);
    vkCmdDispatch(cmd, dout.grid_x, dout.grid_y, dout.grid_z);
    return YES;
}

#endif /* GARNET_MPS_WMMA_VK_H */
