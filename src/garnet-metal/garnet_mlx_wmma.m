/*
 * garnet_mlx_wmma.m - Native RDNA 4 (GFX12) Wave32 16x16x16 cooperative-matrix
 * fast path for MLX Metal 3 dense FP16/BF16 GEMM (`steel_gemm_fused_*`).
 *
 * Fail-closed: default ON outside WindowServer (`GARNET_MLX_WMMA=0` kill-switch),
 * never active in WindowServer (M4EX06), falls back transparently to the
 * translated compute pipeline on any cap/binding/shape/epilogue mismatch.
 */
#include "garnet_commands_internal.h"
#include "garnet_mlx_wmma.h"
#include "mlx-wmma/garnet_mlx_wmma_spv.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

static struct {
    pthread_mutex_t       mu;
    VkDevice              dev;
    VkShaderModule        sm[2]; /* 0 = FP16, 1 = BF16 */
    VkDescriptorSetLayout dsl;
    VkPipelineLayout      pl;
    VkPipeline            pipes[2][2][2][2]; /* [dtype_idx][trans_a][trans_b][aligned] */
    BOOL                  layoutFailed;
    BOOL                  smFailed[2];
} g_mlxWmma = { .mu = PTHREAD_MUTEX_INITIALIZER };

static inline BOOL gm_mlx_bufs_may_alias(RDNA4Buffer *a, RDNA4Buffer *b) {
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

static BOOL gm_mlx_wmma_policy_enabled(void) {
    if (RDNA4R.coreDev.is_ws) return NO;
    static BOOL s_checked = NO;
    static BOOL s_enabled = NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const char *env = (RDNA4R.coreDev.plat.getenv_fn)
            ? RDNA4R.coreDev.plat.getenv_fn(RDNA4R.coreDev.plat.ctx, "GARNET_MLX_WMMA")
            : getenv("GARNET_MLX_WMMA");
        s_enabled = gm_mlx_wmma_parse_enabled(RDNA4R.coreDev.is_ws, env) ? YES : NO;
        s_checked = YES;
    });
    return s_checked ? s_enabled : NO;
}

static VkPipeline gm_mlx_wmma_pipeline(uint32_t dtypeIdx, uint32_t transA,
                                       uint32_t transB, uint32_t aligned,
                                       VkPipelineLayout *layoutOut) {
    if (dtypeIdx > 1u || transA > 1u || transB > 1u || aligned > 1u) return VK_NULL_HANDLE;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!RDNA4R.ok || RDNA4R.dev == VK_NULL_HANDLE ||
        !vk->create_shader_module || !vk->create_descriptor_set_layout ||
        !vk->create_pipeline_layout || !vk->create_compute_pipelines) {
        return VK_NULL_HANDLE;
    }

    pthread_mutex_lock(&g_mlxWmma.mu);
    if (g_mlxWmma.dev != RDNA4R.dev) {
        memset(g_mlxWmma.pipes, 0, sizeof(g_mlxWmma.pipes));
        g_mlxWmma.sm[0] = VK_NULL_HANDLE;
        g_mlxWmma.sm[1] = VK_NULL_HANDLE;
        g_mlxWmma.dsl = VK_NULL_HANDLE;
        g_mlxWmma.pl = VK_NULL_HANDLE;
        g_mlxWmma.dev = RDNA4R.dev;
        g_mlxWmma.layoutFailed = NO;
        g_mlxWmma.smFailed[0] = NO;
        g_mlxWmma.smFailed[1] = NO;
    }

    if (!g_mlxWmma.layoutFailed && g_mlxWmma.pl == VK_NULL_HANDLE) {
        VkDescriptorSetLayoutBinding bnds[3];
        for (uint32_t i = 0u; i < 3u; ++i) {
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
            .bindingCount = 3u,
            .pBindings = bnds,
        };
        VkPushConstantRange pcr = {
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0u,
            .size = (uint32_t)sizeof(gm_mlx_wmma_push_t),
        };
        if (vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &g_mlxWmma.dsl) == VK_SUCCESS) {
            VkPipelineLayoutCreateInfo lci = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                .setLayoutCount = 1u,
                .pSetLayouts = &g_mlxWmma.dsl,
                .pushConstantRangeCount = 1u,
                .pPushConstantRanges = &pcr,
            };
            if (vk->create_pipeline_layout(RDNA4R.dev, &lci, NULL, &g_mlxWmma.pl) != VK_SUCCESS) {
                g_mlxWmma.layoutFailed = YES;
            }
        } else {
            g_mlxWmma.layoutFailed = YES;
        }
    }

    if (!g_mlxWmma.layoutFailed && !g_mlxWmma.smFailed[dtypeIdx] &&
        g_mlxWmma.sm[dtypeIdx] == VK_NULL_HANDLE) {
        VkShaderModuleCreateInfo smci = {
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = (dtypeIdx == 0u) ? sizeof(garnet_mlx_gemm_wmma_f16_spv)
                                         : sizeof(garnet_mlx_gemm_wmma_bf16_spv),
            .pCode = (dtypeIdx == 0u) ? garnet_mlx_gemm_wmma_f16_spv
                                      : garnet_mlx_gemm_wmma_bf16_spv,
        };
        if (vk->create_shader_module(RDNA4R.dev, &smci, NULL, &g_mlxWmma.sm[dtypeIdx]) != VK_SUCCESS) {
            g_mlxWmma.smFailed[dtypeIdx] = YES;
        }
    }

    VkPipeline pipe = VK_NULL_HANDLE;
    if (!g_mlxWmma.layoutFailed && !g_mlxWmma.smFailed[dtypeIdx] &&
        g_mlxWmma.pl != VK_NULL_HANDLE && g_mlxWmma.sm[dtypeIdx] != VK_NULL_HANDLE) {
        pipe = g_mlxWmma.pipes[dtypeIdx][transA][transB][aligned];
        if (pipe == VK_NULL_HANDLE) {
            const uint32_t vals[3] = { transA, transB, aligned };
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
                    .module = g_mlxWmma.sm[dtypeIdx],
                    .pName = "main",
                    .pSpecializationInfo = &si,
                },
                .layout = g_mlxWmma.pl,
            };
            if (vk->create_compute_pipelines(RDNA4R.dev, RDNA4R.pc, 1u, &ci, NULL, &pipe) == VK_SUCCESS) {
                g_mlxWmma.pipes[dtypeIdx][transA][transB][aligned] = pipe;
            } else {
                pipe = VK_NULL_HANDLE;
            }
        }
        if (layoutOut) *layoutOut = g_mlxWmma.pl;
    }
    pthread_mutex_unlock(&g_mlxWmma.mu);
    return pipe;
}

GARNET_INTERNAL BOOL gm_try_mlx_gemm_wmma(
    const gm_mlx_wmma_kernel_info_t *kinfo,
    const RDNA4StageState *st,
    VkCommandBuffer cmd,
    const uint32_t grid[3],
    BOOL exact) {
    if (!kinfo || !kinfo->eligible || exact || !st || cmd == VK_NULL_HANDLE) return NO;
    if (!gm_mlx_wmma_policy_enabled()) return NO;
    if (!RDNA4R.ok || !RDNA4R.coreDev.feats.cooperative_matrix ||
        !RDNA4R.pushDescExt || RDNA4R.maxPushDesc < 3u ||
        !RDNA4R.coreDev.vk.cmd_push_descriptor_set ||
        !RDNA4R.coreDev.vk.cmd_push_constants ||
        !RDNA4R.coreDev.vk.cmd_bind_pipeline ||
        !RDNA4R.coreDev.vk.cmd_dispatch) {
        return NO;
    }

    const rdna4dc_matrix_caps *mcaps = rdna4_device_caps().metal3.matrix;
    const gm_mlx_wmma_dtype_t dtype = (gm_mlx_wmma_dtype_t)kinfo->dtype;
    if (!gm_mlx_wmma_device_caps_ok(
            mcaps, dtype,
            RDNA4R.subgroupSizeControl ? true : false,
            RDNA4R.computeFullSubgroups ? true : false,
            RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
            RDNA4R.shaderFloat16 ? true : false,
            RDNA4R.coreDev.feats.shader_bfloat16,
            (RDNA4R.coreDev.feats.storage_buffer_16bit || RDNA4R.storageBuffer16BitAccess) ? true : false,
            RDNA4R.lim.maxComputeWorkGroupInvocations)) {
        return NO;
    }

    /* Require bound slots 0 (A), 1 (B), 3 (D), and 4 (GEMMParams). */
    const uint32_t reqMask = (1u << 0u) | (1u << 1u) | (1u << 3u) | (1u << 4u);
    if ((st->bufMask & reqMask) != reqMask) return NO;
    if (!st->buf[0].b || st->buf[0].vkBuf == VK_NULL_HANDLE) return NO;
    if (!st->buf[1].b || st->buf[1].vkBuf == VK_NULL_HANDLE) return NO;
    if (!st->buf[3].b || st->buf[3].vkBuf == VK_NULL_HANDLE) return NO;
    if (!st->buf[4].b) return NO;
    if (st->buf[4].b->_hasManaged && st->buf[4].b->_managed.vram_dirty_for_host) return NO;
    const uint8_t *p4 = (const uint8_t *)[st->buf[4].b contents];
    if (!p4 || st->buf[4].off > st->buf[4].len || st->buf[4].len - st->buf[4].off < 68ull)
        return NO;

    if (st->buf[3].b->_hostReadOnly) return NO;
    if (gm_mlx_bufs_may_alias(st->buf[3].b, st->buf[0].b) ||
        gm_mlx_bufs_may_alias(st->buf[3].b, st->buf[1].b)) {
        return NO;
    }

    uint32_t align = (uint32_t)(RDNA4R.lim.minStorageBufferOffsetAlignment > 4u
        ? RDNA4R.lim.minStorageBufferOffsetAlignment : 16u);
    if ((align & (align - 1u)) != 0u) return NO;

    const uint64_t aVkOff = (uint64_t)[st->buf[0].b rdna4VkOffset];
    const uint64_t bVkOff = (uint64_t)[st->buf[1].b rdna4VkOffset];
    const uint64_t dVkOff = (uint64_t)[st->buf[3].b rdna4VkOffset];
    if (((aVkOff | bVkOff | dVkOff) & ((uint64_t)align - 1ull)) != 0ull) return NO;

    gm_mlx_wmma_dispatch_in_t din = {
        .params_ptr     = p4 + st->buf[4].off,
        .params_len     = (size_t)(st->buf[4].len - st->buf[4].off),
        .orig_grid_x    = grid[0],
        .orig_grid_y    = grid[1],
        .orig_grid_z    = grid[2],
        .a_off          = st->buf[0].off,
        .a_len          = st->buf[0].len,
        .b_off          = st->buf[1].off,
        .b_len          = st->buf[1].len,
        .d_off          = st->buf[3].off,
        .d_len          = st->buf[3].len,
        .a_id           = (uintptr_t)(__bridge void *)st->buf[0].b,
        .b_id           = (uintptr_t)(__bridge void *)st->buf[1].b,
        .d_id           = (uintptr_t)(__bridge void *)st->buf[3].b,
        .min_ssbo_align = align,
        .d_read_only    = st->buf[3].b->_hostReadOnly ? true : false,
    };
    gm_mlx_wmma_dispatch_out_t dout;
    if (!gm_mlx_wmma_prepare_dispatch(kinfo, &din, &dout)) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    const uint32_t dtypeIdx = (dtype == GM_MLX_WMMA_DTYPE_BF16) ? 1u : 0u;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = gm_mlx_wmma_pipeline(dtypeIdx, dout.spec_trans_a,
                                           dout.spec_trans_b, dout.spec_aligned, &pl);
    if (pipe == VK_NULL_HANDLE || pl == VK_NULL_HANDLE) {
        RDNA4R.pipeMgr.wmma_fallbacks++;
        return NO;
    }

    VkDescriptorBufferInfo dbi[3] = {
        { st->buf[0].vkBuf, aVkOff + dout.a_desc_off, st->buf[0].len - dout.a_desc_off },
        { st->buf[1].vkBuf, bVkOff + dout.b_desc_off, st->buf[1].len - dout.b_desc_off },
        { st->buf[3].vkBuf, dVkOff + dout.d_desc_off, st->buf[3].len - dout.d_desc_off },
    };
    VkWriteDescriptorSet writes[3];
    for (uint32_t i = 0u; i < 3u; ++i) {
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
    vk->cmd_push_descriptor_set(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 3u, writes);
    vk->cmd_push_constants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0u, (uint32_t)sizeof(dout.pc), &dout.pc);
    vk->cmd_dispatch(cmd, dout.grid_x, dout.grid_y, dout.grid_z);
    RDNA4R.pipeMgr.wmma_dispatches++;
    return YES;
}
