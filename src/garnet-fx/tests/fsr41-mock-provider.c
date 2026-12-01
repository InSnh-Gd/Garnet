/* Clean-room MIT ABI v2 FSR 4.1 mock provider (zero proprietary weights/assets). */
#include "fsr41-mock-provider.h"

#include <stdlib.h>

typedef struct {
    fsr41_mock_dispatch_t dispatch;
    int is_interpolator;
    void *paired_upscaler;
    uint64_t expected_frame_id;
    uint64_t tune_key;
    uint64_t tune_val;
} fsr41_mock_effect_t;

typedef struct {
    uint64_t frame_id;
    uint32_t *counter;
} fsr41_mock_sub_t;

static garnet_fx_vk_host_t g_host;
static fsr41_mock_dispatch_t g_config;
static PFN_vkCmdBindPipeline g_bind_pipeline;
static PFN_vkCmdBindDescriptorSets g_bind_sets;
static PFN_vkCmdDispatch g_dispatch;
static PFN_vkCmdPipelineBarrier2 g_barrier2;

static void fsr41_mock_release(void *ctx) {
    fsr41_mock_sub_t *sub = (fsr41_mock_sub_t *)ctx;
    if (!sub) return;
    if (sub->counter) (*sub->counter)++;
    free(sub);
}

VkResult fsr41_mock_configure(const fsr41_mock_dispatch_t *dispatch) {
    if (!dispatch || !dispatch->pipeline || !dispatch->layout || !dispatch->groups_x || !dispatch->groups_y)
        return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t i = 0; i < g_host.matrix_count; ++i) {
        const VkCooperativeMatrixPropertiesKHR *r = &g_host.matrix_rows[i];
        if (r->scope == VK_SCOPE_SUBGROUP_KHR && !r->saturatingAccumulation &&
            r->MSize == 16 && r->NSize == 16 && r->KSize == 16 &&
            r->AType == VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT &&
            r->BType == VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT &&
            r->CType == VK_COMPONENT_TYPE_FLOAT32_KHR &&
            r->ResultType == VK_COMPONENT_TYPE_FLOAT32_KHR) {
            g_config = *dispatch;
            return VK_SUCCESS;
        }
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

static void *fsr41_mock_create_up(const garnet_fx_vk_host_t *device, const garnet_fx_effect_desc_t *desc) {
    if (!device || !desc || device->device != g_host.device || !g_config.pipeline ||
        desc->struct_size != sizeof(*desc))
        return NULL;
    fsr41_mock_effect_t *fx = calloc(1, sizeof(*fx));
    if (!fx) return NULL;
    fx->dispatch = g_config;
    return fx;
}

static void *fsr41_mock_create_fg(const garnet_fx_vk_host_t *device, const garnet_fx_effect_desc_t *desc) {
    if (!device || !desc || device->device != g_host.device || !g_config.pipeline ||
        desc->struct_size != sizeof(*desc))
        return NULL;
    if ((desc->effect_flags & GARNET_FX_EFFECT_PAIRED_SCALER) && !desc->paired_upscaler_effect)
        return NULL;
    fsr41_mock_effect_t *fx = calloc(1, sizeof(*fx));
    if (!fx) return NULL;
    fx->dispatch = g_config;
    fx->is_interpolator = 1;
    fx->paired_upscaler = desc->paired_upscaler_effect;
    return fx;
}

static VkResult fsr41_mock_encode(void *state, VkCommandBuffer command, const garnet_fx_frame_t *frame,
                                  garnet_fx_submission_t *submission) {
    fsr41_mock_effect_t *fx = (fsr41_mock_effect_t *)state;
    if (!fx || !command || !frame || !submission || frame->struct_size != sizeof(*frame))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (frame->frame_id != fx->expected_frame_id)
        return VK_ERROR_INITIALIZATION_FAILED;
    fx->expected_frame_id++;
    if (g_barrier2) {
        const VkMemoryBarrier2 barrier = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        };
        const VkDependencyInfo dep = {
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &barrier,
        };
        g_barrier2(command, &dep);
    }
    g_bind_pipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, fx->dispatch.pipeline);
    g_bind_sets(command, VK_PIPELINE_BIND_POINT_COMPUTE, fx->dispatch.layout, 0, 1, &fx->dispatch.descriptors, 0, NULL);
    g_dispatch(command, fx->dispatch.groups_x, fx->dispatch.groups_y, 1u);
    fsr41_mock_sub_t *sub = calloc(1, sizeof(*sub));
    if (!sub) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sub->frame_id = frame->frame_id;
    *submission = (garnet_fx_submission_t){ .context = sub, .release = fsr41_mock_release };
    return VK_SUCCESS;
}

static VkResult fsr41_mock_tune(void *state, uint64_t key, uint64_t u64, const void *ptr) {
    fsr41_mock_effect_t *fx = (fsr41_mock_effect_t *)state;
    (void)ptr;
    if (!fx || !key) return VK_ERROR_INITIALIZATION_FAILED;
    fx->tune_key = key;
    fx->tune_val = u64;
    return VK_SUCCESS;
}

VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *device, garnet_fx_provider_t *out) {
    if (!device || !out ||
        device->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || device->struct_size != sizeof(*device) ||
        out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || out->struct_size != sizeof(*out))
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if ((device->host_features & GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8) != GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    g_bind_pipeline = (PFN_vkCmdBindPipeline)device->get_device_proc_addr(device->device, "vkCmdBindPipeline");
    g_bind_sets = (PFN_vkCmdBindDescriptorSets)device->get_device_proc_addr(device->device, "vkCmdBindDescriptorSets");
    g_dispatch = (PFN_vkCmdDispatch)device->get_device_proc_addr(device->device, "vkCmdDispatch");
    g_barrier2 = (PFN_vkCmdPipelineBarrier2)device->get_device_proc_addr(device->device, "vkCmdPipelineBarrier2");
    if (!g_bind_pipeline || !g_bind_sets || !g_dispatch || !g_barrier2)
        return VK_ERROR_INITIALIZATION_FAILED;
    g_host = *device;
    *out = (garnet_fx_provider_t){
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2,
        .struct_size = (uint32_t)sizeof(*out),
        .create_temporal_upscaler = fsr41_mock_create_up,
        .encode_temporal_upscaler = fsr41_mock_encode,
        .create_frame_interpolator = fsr41_mock_create_fg,
        .encode_frame_interpolator = fsr41_mock_encode,
        .destroy = free,
        .provider_capabilities = GARNET_FX_PROV_CAP_FP8_WMMA | GARNET_FX_PROV_CAP_PAIRED_SCALER |
                                 GARNET_FX_PROV_CAP_DYNAMIC_RESOLUTION | GARNET_FX_PROV_CAP_METAL4_FX,
        .provider_version_id = 0x80040102u,
        .provider_name = "garnet-cleanroom-fsr41-fp8-mock",
        .configure = fsr41_mock_tune,
    };
    return VK_SUCCESS;
}
