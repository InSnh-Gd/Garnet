/* Standalone mock external ABI v2 provider advertising color-only AFMF + 2x-4x MFG. */
#define VK_NO_PROTOTYPES
#include "garnet_fx_provider.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PFN_vkCmdDispatch cmd_dispatch;
    uint32_t multiplier;
    float phase_t;
    uint64_t expected_frame_id;
} afmf_ext_effect_t;

typedef struct {
    uint32_t sentinel;
} afmf_ext_sub_t;

static void afmf_ext_release(void *ctx) {
    free(ctx);
}

static void *afmf_ext_create(const garnet_fx_vk_host_t *host, const garnet_fx_effect_desc_t *desc) {
    if (!host || !desc || desc->struct_size < sizeof(*desc)) return NULL;
    const char *fail_create = getenv("GARNET_MOCK_EXT_FAIL_CREATE");
    if (fail_create && strcmp(fail_create, "1") == 0) return NULL;
    if (desc->depth_format != VK_FORMAT_UNDEFINED || desc->motion_format != VK_FORMAT_UNDEFINED)
        return NULL;
    PFN_vkCmdDispatch disp = (PFN_vkCmdDispatch)host->get_device_proc_addr(host->device, "vkCmdDispatch");
    if (!disp) return NULL;
    afmf_ext_effect_t *fx = (afmf_ext_effect_t *)calloc(1, sizeof(*fx));
    if (!fx) return NULL;
    fx->cmd_dispatch = disp;
    fx->multiplier = 2u;
    fx->phase_t = 0.5f;
    return fx;
}

static VkResult afmf_ext_configure(void *opaque, uint64_t key, uint64_t u64, const void *ptr) {
    afmf_ext_effect_t *fx = (afmf_ext_effect_t *)opaque;
    if (!fx) return VK_ERROR_INITIALIZATION_FAILED;
    if (key == GARNET_FX_CFG_KEY_INTERP_T_F32) {
        float t = 0.0f;
        if (ptr) {
            memcpy(&t, ptr, sizeof(t));
        } else {
            uint32_t bits = (uint32_t)(u64 & 0xffffffffu);
            memcpy(&t, &bits, sizeof(t));
        }
        if (!isfinite(t) || !(t > 0.0f && t < 1.0f)) return VK_ERROR_INITIALIZATION_FAILED;
        fx->phase_t = t;
        return VK_SUCCESS;
    }
    if (key == GARNET_FX_CFG_KEY_MULTIPLIER_U32) {
        if (u64 < 2ull || u64 > 4ull) return VK_ERROR_INITIALIZATION_FAILED;
        fx->multiplier = (uint32_t)u64;
        return VK_SUCCESS;
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

static VkResult afmf_ext_encode(void *opaque, VkCommandBuffer cmd,
                                const garnet_fx_frame_t *frame, garnet_fx_submission_t *submission) {
    afmf_ext_effect_t *fx = (afmf_ext_effect_t *)opaque;
    if (!fx || !cmd || !frame || frame->struct_size < sizeof(*frame))
        return VK_ERROR_INITIALIZATION_FAILED;

    afmf_ext_sub_t *sub = (afmf_ext_sub_t *)malloc(sizeof(*sub));
    if (!sub) return VK_ERROR_OUT_OF_HOST_MEMORY;
    sub->sentinel = 0xA5A5u;
    if (submission) {
        submission->context = sub;
        submission->release = afmf_ext_release;
    } else {
        free(sub);
    }

    const char *fail_encode = getenv("GARNET_MOCK_EXT_FAIL_ENCODE");
    if (fail_encode && strcmp(fail_encode, "1") == 0)
        return VK_ERROR_DEVICE_LOST;

    if (frame->frame_id != fx->expected_frame_id) return VK_ERROR_INITIALIZATION_FAILED;
    fx->expected_frame_id++;

    /* Encode deterministic sentinel workgroup dimensions encoding (multiplier, quantized phase_t). */
    const uint32_t phase_q = (uint32_t)(fx->phase_t * 1000.0f + 0.5f);
    fx->cmd_dispatch(cmd, 777u, fx->multiplier, phase_q);
    return VK_SUCCESS;
}

static void afmf_ext_destroy(void *opaque) {
    free(opaque);
}

VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out) {
    if (!host || !out) return VK_ERROR_INITIALIZATION_FAILED;
    if (host->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || host->struct_size != sizeof(*host))
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (out->abi_version != GARNET_FX_PROVIDER_ABI_VERSION_2 || out->struct_size != sizeof(*out))
        return VK_ERROR_INCOMPATIBLE_DRIVER;

    memset(out, 0, sizeof(*out));
    out->abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    out->struct_size = (uint32_t)sizeof(*out);
    out->create_frame_interpolator = afmf_ext_create;
    out->encode_frame_interpolator = afmf_ext_encode;
    out->destroy = afmf_ext_destroy;
    out->provider_capabilities = GARNET_FX_PROV_CAP_COLOR_ONLY_FG |
                                 GARNET_FX_PROV_CAP_MULTI_FRAME_GEN |
                                 GARNET_FX_PROV_CAP_FP8_WMMA;
    out->provider_version_id = 0x80010000u;
    out->provider_name = "mock-afmf-ext-v2";
    out->configure = afmf_ext_configure;
    return VK_SUCCESS;
}
