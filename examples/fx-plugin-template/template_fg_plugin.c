/*
 * Garnet Clean-Room MIT Reference Frame Generation Plugin Template
 *
 * Implements garnet_plugin_v1 + garnet.framegen.v1 with zero hot-path allocations,
 * dynamic required_host_features (non-FP8), and async submission retirement.
 */
#include "garnet_plugin_v1.h"
#include "garnet_framegen_v1.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_interfaces[] = {
    GARNET_FRAMEGEN_INTERFACE_ID,
};

typedef struct template_fg_instance {
    uint32_t input_width;
    uint32_t input_height;
    uint32_t output_width;
    uint32_t output_height;
    uint32_t flags;
    uint32_t multiplier;
    float interp_t;
    void *borrowed_device;
    void *paired_upscaler_handle;
    char resource_dir[512];
    _Atomic uint64_t encoded_frames;
    _Atomic uint64_t retired_submissions;
    uint64_t last_frame_id;
    float last_interp_t;
    uint64_t last_output_image;
} template_fg_instance_t;

static void template_fg_submission_release(void *context) {
    template_fg_instance_t *inst = (template_fg_instance_t *)context;
    if (inst) {
        atomic_fetch_add_explicit(&inst->retired_submissions, 1ull, memory_order_relaxed);
    }
}

static void *template_fg_create(
    const garnet_fg_host_v1_t *host,
    const garnet_fg_create_desc_v1_t *desc
) {
    if (!host || host->struct_size < sizeof(*host) ||
        host->backend_kind != GARNET_GPU_BACKEND_VULKAN_1_4 ||
        !host->vk || host->vk->struct_size < sizeof(*host->vk) ||
        !host->vk->device || !desc || desc->struct_size < sizeof(*desc) ||
        desc->input_width == 0u || desc->input_height == 0u ||
        desc->output_width == 0u || desc->output_height == 0u) {
        return NULL;
    }

    template_fg_instance_t *inst = (template_fg_instance_t *)calloc(1u, sizeof(*inst));
    if (!inst) return NULL;

    inst->input_width            = desc->input_width;
    inst->input_height           = desc->input_height;
    inst->output_width           = desc->output_width;
    inst->output_height          = desc->output_height;
    inst->flags                  = desc->flags;
    inst->multiplier             = desc->max_generated_frames + 1u;
    inst->interp_t               = 0.5f;
    inst->borrowed_device        = host->vk->device;
    inst->paired_upscaler_handle = desc->paired_upscaler_handle;
    if (host->bundle_resource_dir) {
        strncpy(inst->resource_dir, host->bundle_resource_dir, sizeof(inst->resource_dir) - 1u);
    }
    atomic_init(&inst->encoded_frames, 0ull);
    atomic_init(&inst->retired_submissions, 0ull);

    if (host->log_message) {
        host->log_message(host->log_context, GARNET_FG_LOG_INFO,
                          "template-fg: instance created (zero-copy VkDevice borrowed)");
    }
    return inst;
}

/* Hot path: zero allocations, zero locks, zero blocking queue waits. */
static int32_t template_fg_encode(
    void *instance,
    void *native_cmd_buf,
    const garnet_fg_frame_v1_t *frame,
    garnet_fg_submission_v1_t *submission
) {
    template_fg_instance_t *inst = (template_fg_instance_t *)instance;
    if (!inst || !native_cmd_buf || !frame || frame->struct_size < sizeof(*frame)) {
        return GARNET_PLUGIN_ERR_INVALID_ARG;
    }
    if (!(frame->interp_t > 0.0f && frame->interp_t < 1.0f)) {
        return GARNET_PLUGIN_ERR_INVALID_ARG;
    }
    if (frame->output.native_image == 0ull || frame->curr_color.native_image == 0ull) {
        return GARNET_PLUGIN_ERR_INVALID_ARG;
    }

    /* A production plugin records vkCmdBindPipeline/vkCmdDispatch into (VkCommandBuffer)native_cmd_buf. */
    inst->last_frame_id     = frame->frame_id;
    inst->last_interp_t     = frame->interp_t;
    inst->last_output_image = frame->output.native_image;
    atomic_fetch_add_explicit(&inst->encoded_frames, 1ull, memory_order_relaxed);

    if (submission) {
        submission->context = inst;
        submission->release = template_fg_submission_release;
    }
    return GARNET_PLUGIN_OK;
}

static int32_t template_fg_configure(
    void *instance,
    uint64_t key,
    uint64_t u64_value,
    const void *ptr_value
) {
    template_fg_instance_t *inst = (template_fg_instance_t *)instance;
    if (!inst) return GARNET_PLUGIN_ERR_INVALID_ARG;

    if (key == GARNET_FG_CFG_INTERP_T_F32) {
        float t = 0.5f;
        if (ptr_value) memcpy(&t, ptr_value, sizeof(t));
        else { uint32_t bits = (uint32_t)u64_value; memcpy(&t, &bits, sizeof(t)); }
        if (!(t > 0.0f && t < 1.0f)) return GARNET_PLUGIN_ERR_INVALID_ARG;
        inst->interp_t = t;
        return GARNET_PLUGIN_OK;
    }
    if (key == GARNET_FG_CFG_MULTIPLIER_U32) {
        if (u64_value < 2u || u64_value > 4u) return GARNET_PLUGIN_ERR_INVALID_ARG;
        inst->multiplier = (uint32_t)u64_value;
        return GARNET_PLUGIN_OK;
    }
    return GARNET_PLUGIN_ERR_UNSUPPORTED;
}

static void template_fg_destroy(void *instance) {
    free(instance);
}

static const garnet_framegen_v1_t k_framegen_vtable = {
    .struct_size = (uint32_t)sizeof(garnet_framegen_v1_t),
    .abi_version = GARNET_FRAMEGEN_ABI_V1,
    .capabilities =
        GARNET_FG_CAP_ENGINE_ASSISTED |
        GARNET_FG_CAP_COLOR_ONLY |
        GARNET_FG_CAP_MULTI_FRAME |
        GARNET_FG_CAP_FP16_HDR |
        GARNET_FG_CAP_BGRA8_SDR,
    .reserved_u32 = 0u,
    /* Deliberately requires only FP16 shaders (no FP8 WMMA) to verify dynamic feature gating. */
    .required_host_features = GARNET_FG_HOST_FEAT_SHADER_FLOAT16,
    .create    = template_fg_create,
    .encode    = template_fg_encode,
    .destroy   = template_fg_destroy,
    .configure = template_fg_configure,
};

static int32_t template_describe(garnet_plugin_descriptor_v1_t *out) {
    if (!out || out->struct_size < sizeof(*out)) return GARNET_PLUGIN_ERR_INVALID_ARG;
    out->struct_size     = (uint32_t)sizeof(*out);
    out->abi_version     = GARNET_PLUGIN_ABI_V1;
    out->plugin_id       = "org.garnet.example.template-fg";
    out->display_name    = "Garnet Reference Template Frame Generator";
    out->version_string  = "1.0.0";
    out->vendor          = "Garnet Project";
    out->interface_count = (uint32_t)(sizeof(k_interfaces) / sizeof(k_interfaces[0]));
    out->reserved_u32    = 0u;
    out->interface_ids   = k_interfaces;
    return GARNET_PLUGIN_OK;
}

static const void *template_query_interface(
    const char *interface_id,
    uint32_t min_version,
    uint32_t max_version
) {
    if (!interface_id) return NULL;
    if (strcmp(interface_id, GARNET_FRAMEGEN_INTERFACE_ID) == 0 &&
        min_version <= GARNET_FRAMEGEN_ABI_V1 &&
        max_version >= GARNET_FRAMEGEN_ABI_V1) {
        return &k_framegen_vtable;
    }
    return NULL;
}

static const garnet_plugin_entry_v1_t k_plugin_entry = {
    .struct_size     = (uint32_t)sizeof(garnet_plugin_entry_v1_t),
    .abi_version     = GARNET_PLUGIN_ABI_V1,
    .describe        = template_describe,
    .query_interface = template_query_interface,
};

GARNET_PLUGIN_EXPORT const garnet_plugin_entry_v1_t *garnet_plugin_get_entry_v1(void) {
    return &k_plugin_entry;
}
