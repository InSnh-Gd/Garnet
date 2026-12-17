#include "garnet_fx_provider.h"

#include <stdlib.h>
#include <string.h>

#ifndef FIXTURE_no_symbol
#ifdef FIXTURE_legacy_v1
static void *create_v1(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    /* Strictly inspect only ABI v1 prefix fields; never read past v1 sizes. */
    return host->matrix_count == 1 && desc->output_extent.width == 1440 ? (void *)host : NULL;
}

static VkResult encode_v1(void *effect, VkCommandBuffer command, const garnet_fx_frame_t *frame, garnet_fx_submission_t *submission) {
    if (!effect || !command || !frame->output.image || !submission) return VK_ERROR_INITIALIZATION_FAILED;
    *submission = (garnet_fx_submission_t){0};
    return VK_SUCCESS;
}

static void destroy_v1(void *effect) { (void)effect; }

VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out) {
    if (host->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_1 || host->struct_size != GARNET_FX_VK_HOST_V1_SIZE ||
        out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_1 || out->struct_size != GARNET_FX_PROVIDER_V1_SIZE)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (host->matrix_count != 1 || host->queue_family != 7 ||
        !host->get_instance_proc_addr || !host->get_device_proc_addr)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    out->abi_version = GARNET_FX_PROVIDER_ABI_VERSION_1;
    out->struct_size = GARNET_FX_PROVIDER_V1_SIZE;
    out->create_temporal_upscaler = create_v1;
    out->encode_temporal_upscaler = encode_v1;
    out->create_denoised_upscaler = NULL;
    out->encode_denoised_upscaler = NULL;
    out->create_frame_interpolator = NULL;
    out->encode_frame_interpolator = NULL;
    out->destroy = destroy_v1;
    return VK_SUCCESS;
}
#else
typedef struct {
    int is_interpolator;
    int is_denoised;
    void *paired_upscaler;
    uint64_t last_frame_id;
    int has_frame;
    uint64_t configured_key;
    uint64_t configured_val;
    int release_count;
} fixture_effect_t;

typedef struct {
    fixture_effect_t *effect;
    int released;
} fixture_sub_t;

static void fixture_release(void *ctx) {
    fixture_sub_t *sub = (fixture_sub_t *)ctx;
    if (!sub) return;
    if (sub->effect) sub->effect->release_count++;
    sub->released++;
    free(sub);
}
static void *create_temporal(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    if (!host || !desc || host->matrix_count != 1 || desc->output_extent.width != 1440 ||
        desc->struct_size != sizeof(*desc))
        return NULL;
    fixture_effect_t *fx = calloc(1, sizeof(*fx));
    return fx;
}

#ifndef FIXTURE_incomplete
static void *create_interp(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    if (!host || !desc || desc->struct_size != sizeof(*desc) || desc->output_extent.width != 1440)
        return NULL;
    if ((desc->effect_flags & GARNET_FX_EFFECT_PAIRED_SCALER) && !desc->paired_upscaler_effect)
        return NULL;
    fixture_effect_t *fx = calloc(1, sizeof(*fx));
    if (!fx) return NULL;
    fx->is_interpolator = 1;
    fx->paired_upscaler = desc->paired_upscaler_effect;
    return fx;
}
#endif

#ifdef FIXTURE_denoised
static void *create_denoised(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    if (!host || !desc || desc->struct_size != sizeof(*desc) ||
        desc->diffuse_albedo_format == VK_FORMAT_UNDEFINED ||
        desc->specular_albedo_format == VK_FORMAT_UNDEFINED ||
        desc->normal_format == VK_FORMAT_UNDEFINED ||
        desc->roughness_format == VK_FORMAT_UNDEFINED ||
        desc->specular_hit_distance_format == VK_FORMAT_UNDEFINED ||
        desc->denoise_strength_mask_format == VK_FORMAT_UNDEFINED ||
        desc->transparency_overlay_format == VK_FORMAT_UNDEFINED)
        return NULL;
    fixture_effect_t *fx = calloc(1, sizeof(*fx));
    if (!fx) return NULL;
    fx->is_denoised = 1;
    return fx;
}
#endif

static VkResult encode_common(void *effect, VkCommandBuffer command, const garnet_fx_frame_t *frame, garnet_fx_submission_t *submission) {
    fixture_effect_t *fx = (fixture_effect_t *)effect;
    if (!fx || !command || !frame || !frame->output.image || !submission || frame->struct_size != sizeof(*frame))
        return VK_ERROR_INITIALIZATION_FAILED;
    if (fx->has_frame && frame->frame_id != fx->last_frame_id + 1u)
        return VK_ERROR_INITIALIZATION_FAILED;
    if (fx->is_interpolator) {
        if (frame->near_plane <= 0.0f || frame->far_plane <= frame->near_plane ||
            frame->vertical_fov_radians <= 0.0f || frame->aspect_ratio <= 0.0f ||
            frame->view_to_clip[0] == 0.0f || frame->world_to_view[0] == 0.0f)
            return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (fx->is_denoised) {
        if (!frame->color.image || !frame->depth.image || !frame->motion.image ||
            !frame->diffuse_albedo.image || !frame->specular_albedo.image ||
            !frame->normal.image || !frame->roughness.image ||
            !frame->specular_hit_distance.image || !frame->denoise_strength_mask.image ||
            !frame->transparency_overlay.image ||
            frame->view_to_clip[0] == 0.0f || frame->world_to_view[0] == 0.0f)
            return VK_ERROR_INITIALIZATION_FAILED;
    }
    fx->last_frame_id = frame->frame_id;
    fx->has_frame = 1;
    fixture_sub_t *sub = calloc(1, sizeof(*sub));
    if (!sub) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sub->effect = fx;
    *submission = (garnet_fx_submission_t){ .context = sub, .release = fixture_release };
    return VK_SUCCESS;
}

static VkResult configure_fx(void *effect, uint64_t key, uint64_t u64, const void *ptr) {
    fixture_effect_t *fx = (fixture_effect_t *)effect;
    (void)ptr;
    if (!fx || !key) return VK_ERROR_INITIALIZATION_FAILED;
    fx->configured_key = key;
    fx->configured_val = u64;
    return VK_SUCCESS;
}

static void destroy_fx(void *effect) {
    free(effect);
}

#ifdef FIXTURE_wrong_version
#define FIXTURE_VERSION 3u
#else
#define FIXTURE_VERSION GARNET_FX_PROVIDER_ABI_VERSION_2
#endif
#ifdef FIXTURE_wrong_size
#define FIXTURE_SIZE (sizeof(garnet_fx_provider_t) - sizeof(void *))
#else
#define FIXTURE_SIZE sizeof(garnet_fx_provider_t)
#endif

VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out) {
    if (host->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || host->struct_size != sizeof(*host) ||
        out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || out->struct_size != sizeof(*out) ||
        host->matrix_count != 1 || host->matrix_rows[0].MSize != 16 ||
        host->matrix_rows[0].NSize != 16 || host->matrix_rows[0].KSize != 16 ||
        host->matrix_rows[0].AType != VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT ||
        host->matrix_rows[0].BType != VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT ||
        host->matrix_rows[0].ResultType != VK_COMPONENT_TYPE_FLOAT32_KHR ||
        host->queue_family != 7 || !host->get_instance_proc_addr || !host->get_device_proc_addr ||
        host->vk_api_version < VK_API_VERSION_1_4 || host->subgroup_size != 32u ||
        (host->host_features & GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8) != GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    *out = (garnet_fx_provider_t){
        .abi_version = FIXTURE_VERSION,
        .struct_size = (uint32_t)FIXTURE_SIZE,
        .create_temporal_upscaler = create_temporal,
#ifdef FIXTURE_incomplete
        .encode_denoised_upscaler = encode_common,
#elif defined(FIXTURE_denoised)
        .encode_temporal_upscaler = encode_common,
        .create_denoised_upscaler = create_denoised,
        .encode_denoised_upscaler = encode_common,
        .create_frame_interpolator = create_interp,
        .encode_frame_interpolator = encode_common,
#else
        .encode_temporal_upscaler = encode_common,
        .create_frame_interpolator = create_interp,
        .encode_frame_interpolator = encode_common,
#endif
        .destroy = destroy_fx,
        .provider_capabilities = GARNET_FX_PROV_CAP_FP8_WMMA | GARNET_FX_PROV_CAP_PAIRED_SCALER |
                                 GARNET_FX_PROV_CAP_DYNAMIC_RESOLUTION | GARNET_FX_PROV_CAP_METAL4_FX
#if defined(FIXTURE_denoised) || defined(FIXTURE_fake_denoised_cap)
                                 | GARNET_FX_PROV_CAP_DENOISED_UPSCALER
#endif
                                 ,
        .provider_version_id = 0x80040102u,
        .provider_name = "garnet-fixture-v2",
        .configure = configure_fx,
    };
    return VK_SUCCESS;
}
#endif
#endif
