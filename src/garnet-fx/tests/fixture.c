#include "garnet_fx_provider.h"

#ifndef FIXTURE_no_symbol
static void *create(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    return host->matrix_count == 1 && desc->output_extent.width == 1440 ? (void *)host : NULL;
}

static VkResult encode(void *effect, VkCommandBuffer command, const garnet_fx_frame_t *frame, garnet_fx_submission_t *submission) {
    if (!effect || !command || !frame->output.image || !submission) return VK_ERROR_INITIALIZATION_FAILED;
    *submission = (garnet_fx_submission_t){0};
    return VK_SUCCESS;
}

static void destroy(void *effect) { (void)effect; }

#ifdef FIXTURE_wrong_version
#define FIXTURE_VERSION 2
#else
#define FIXTURE_VERSION GARNET_FX_PROVIDER_ABI_VERSION
#endif
#ifdef FIXTURE_wrong_size
#define FIXTURE_SIZE (sizeof(garnet_fx_provider_t) - sizeof(void *))
#else
#define FIXTURE_SIZE sizeof(garnet_fx_provider_t)
#endif

VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out) {
    if (host->abi_version != GARNET_FX_PROVIDER_ABI_VERSION || host->struct_size != sizeof(*host) ||
        out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION || out->struct_size != sizeof(*out) ||
        host->matrix_count != 1 || host->matrix_rows[0].MSize != 16 ||
        host->matrix_rows[0].NSize != 16 || host->matrix_rows[0].KSize != 16 ||
        host->matrix_rows[0].AType != VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT ||
        host->matrix_rows[0].BType != VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT ||
        host->matrix_rows[0].ResultType != VK_COMPONENT_TYPE_FLOAT32_KHR ||
        host->queue_family != 7 || !host->get_device_proc_addr)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    *out = (garnet_fx_provider_t){
        .abi_version = FIXTURE_VERSION,
        .struct_size = FIXTURE_SIZE,
        .create_temporal_upscaler = create,
#ifdef FIXTURE_incomplete
        .encode_denoised_upscaler = encode,
#else
        .encode_temporal_upscaler = encode,
#endif
        .destroy = destroy,
    };
    return VK_SUCCESS;
}
#endif
