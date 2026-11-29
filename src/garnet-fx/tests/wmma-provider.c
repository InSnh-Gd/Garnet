#include "wmma-provider.h"

#include <stdlib.h>

static garnet_fx_vk_host_t host;
static wmma_dispatch_t configuration;
static PFN_vkCmdBindPipeline bind_pipeline;
static PFN_vkCmdBindDescriptorSets bind_sets;
static PFN_vkCmdDispatch dispatch_groups;

VkResult wmma_configure(const wmma_dispatch_t *dispatch) {
    for (uint32_t index = 0; index < host.matrix_count; ++index) {
        const VkCooperativeMatrixPropertiesKHR *row = &host.matrix_rows[index];
        if (row->scope != VK_SCOPE_SUBGROUP_KHR || row->saturatingAccumulation ||
            row->MSize != dispatch->tile || row->NSize != dispatch->tile || row->KSize != dispatch->tile ||
            row->AType != dispatch->type || row->BType != dispatch->type ||
            row->CType != VK_COMPONENT_TYPE_FLOAT32_KHR || row->ResultType != VK_COMPONENT_TYPE_FLOAT32_KHR) continue;
        configuration = *dispatch;
        return VK_SUCCESS;
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

static void *create(const garnet_fx_vk_host_t *device, const garnet_fx_effect_desc_t *desc) {
    (void)desc;
    if (device->device != host.device || !configuration.pipeline) return NULL;
    wmma_dispatch_t *effect = malloc(sizeof(*effect));
    if (effect) *effect = configuration;
    return effect;
}

static VkResult encode(void *state, VkCommandBuffer command, const garnet_fx_frame_t *frame,
                       garnet_fx_submission_t *submission) {
    (void)frame;
    const wmma_dispatch_t *effect = state;
    bind_pipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, effect->pipeline);
    bind_sets(command, VK_PIPELINE_BIND_POINT_COMPUTE, effect->layout, 0, 1, &effect->descriptors, 0, NULL);
    dispatch_groups(command, effect->groups, 1, 1);
    *submission = (garnet_fx_submission_t){0};
    return VK_SUCCESS;
}

VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *device, garnet_fx_provider_t *out) {
    if (device->abi_version != GARNET_FX_PROVIDER_ABI_VERSION || device->struct_size != sizeof(*device) ||
        out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION || out->struct_size != sizeof(*out))
        return VK_ERROR_INITIALIZATION_FAILED;
    bind_pipeline = (PFN_vkCmdBindPipeline)device->get_device_proc_addr(device->device, "vkCmdBindPipeline");
    bind_sets = (PFN_vkCmdBindDescriptorSets)device->get_device_proc_addr(device->device, "vkCmdBindDescriptorSets");
    dispatch_groups = (PFN_vkCmdDispatch)device->get_device_proc_addr(device->device, "vkCmdDispatch");
    if (!bind_pipeline || !bind_sets || !dispatch_groups) return VK_ERROR_INITIALIZATION_FAILED;
    host = *device;
    out->create_temporal_upscaler = create;
    out->encode_temporal_upscaler = encode;
    out->destroy = free;
    return VK_SUCCESS;
}
