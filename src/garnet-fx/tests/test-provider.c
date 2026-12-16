#define _POSIX_C_SOURCE 200809L
#include "garnet_fx_loader.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_instance_proc(VkInstance instance, const char *name) {
    (void)instance;
    (void)name;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL get_device_proc(VkDevice device, const char *name) {
    (void)device;
    (void)name;
    return NULL;
}

static void select_fixture(const char *directory, const char *name) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s.provider", directory, name);
    assert(length > 0 && (size_t)length < sizeof(path));
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", path, 1) == 0);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    /* ABI v1/v2 prefix byte-offset invariants & strictly additive ray-regeneration capability bits. */
    assert(GARNET_FX_PROVIDER_ABI_VERSION == GARNET_FX_PROVIDER_ABI_VERSION_2);
    assert(GARNET_FX_VK_HOST_V1_SIZE == 80u);
    assert(sizeof(garnet_fx_vk_host_t) == 128u);
    assert(GARNET_FX_EFFECT_DESC_V1_SIZE == 80u);
    assert(GARNET_FX_FRAME_V1_SIZE == 648u);
    assert(GARNET_FX_PROVIDER_V1_SIZE == 64u);
    assert(sizeof(garnet_fx_provider_t) == 88u);

    const uint64_t additive_host_bits =
        GARNET_FX_HOST_FEAT_BF16_DOT_PRODUCT |
        GARNET_FX_HOST_FEAT_COOP_MATRIX_MAINT1 |
        GARNET_FX_HOST_FEAT_REPLICATED_COMPOSITES |
        GARNET_FX_HOST_FEAT_RAY_QUERY;
    assert(GARNET_FX_HOST_FEAT_BF16_DOT_PRODUCT == (1ull << 18));
    assert(GARNET_FX_HOST_FEAT_COOP_MATRIX_MAINT1 == (1ull << 19));
    assert(GARNET_FX_HOST_FEAT_REPLICATED_COMPOSITES == (1ull << 20));
    assert(GARNET_FX_HOST_FEAT_RAY_QUERY == (1ull << 21));
    assert((additive_host_bits & GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8) == 0ull);
    assert(GARNET_FX_PROV_CAP_DENOISED_UPSCALER == (1u << 7));
    assert((GARNET_FX_PROV_CAP_DENOISED_UPSCALER &
            (GARNET_FX_PROV_CAP_FP8_WMMA | GARNET_FX_PROV_CAP_INT8_DOT |
             GARNET_FX_PROV_CAP_PAIRED_SCALER | GARNET_FX_PROV_CAP_DYNAMIC_RESOLUTION |
             GARNET_FX_PROV_CAP_METAL4_FX | GARNET_FX_PROV_CAP_MULTI_FRAME_GEN |
             GARNET_FX_PROV_CAP_COLOR_ONLY_FG)) == 0u);

    const VkCooperativeMatrixPropertiesKHR matrix = {
        .sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR,
        .MSize = 16, .NSize = 16, .KSize = 16,
        .AType = VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT,
        .BType = VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT,
        .CType = VK_COMPONENT_TYPE_FLOAT32_KHR,
        .ResultType = VK_COMPONENT_TYPE_FLOAT32_KHR,
        .scope = VK_SCOPE_SUBGROUP_KHR,
    };
    garnet_fx_vk_host_t host = {
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2,
        .struct_size = (uint32_t)sizeof(host),
        .instance = (VkInstance)(uintptr_t)1,
        .physical_device = (VkPhysicalDevice)(uintptr_t)2,
        .device = (VkDevice)(uintptr_t)3,
        .queue = (VkQueue)(uintptr_t)4,
        .queue_family = 7,
        .get_instance_proc_addr = get_instance_proc,
        .get_device_proc_addr = get_device_proc,
        .matrix_count = 1,
        .matrix_rows = &matrix,
        .vk_api_version = VK_API_VERSION_1_4,
        .subgroup_size = 32u,
        .min_subgroup_size = 32u,
        .max_subgroup_size = 64u,
        .host_features = GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8 | GARNET_FX_HOST_FEAT_SHADER_INT_DOT_PRODUCT |
                         GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_QUADS | additive_host_bits,
    };

    garnet_fx_loaded_provider_t loaded = {0};
    assert(unsetenv("GARNET_FSR4_PROVIDER_PATH") == 0);
    assert(!garnet_fx_provider_load(&host, &loaded));
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", "valid.provider", 1) == 0);
    assert(!garnet_fx_provider_load(&host, &loaded));

    const char *unusable[] = {"missing", "invalid", "symlink", "no-symbol", "wrong-version", "wrong-size", "incomplete", "fake-denoised-cap"};
    for (size_t index = 0; index < sizeof(unusable) / sizeof(*unusable); ++index) {
        select_fixture(argv[1], unusable[index]);
        assert(!garnet_fx_provider_load(&host, &loaded));
        assert(!loaded.handle && !loaded.ops.create_temporal_upscaler);
    }

    /* Fail-closed host checks: NULL get_instance_proc_addr, truncated struct_size, bad abi_version, missing required feature bits. */
    select_fixture(argv[1], "valid");
    host.get_instance_proc_addr = NULL;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.get_instance_proc_addr = get_instance_proc;

    host.struct_size = GARNET_FX_VK_HOST_V1_SIZE;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.struct_size = (uint32_t)sizeof(host);

    host.abi_version = 3u;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;

    host.host_features &= ~GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.host_features |= GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE;

    host.host_features &= ~GARNET_FX_HOST_FEAT_VARIABLE_POINTERS;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.host_features |= GARNET_FX_HOST_FEAT_VARIABLE_POINTERS;

    host.matrix_count = 0;
    assert(!garnet_fx_provider_load(&host, &loaded));
    host.matrix_count = 1;

    /* ABI v2 handshake pass + paired scaler + configure + monotonic frame_id + camera matrices + exact-once release. */
    assert(garnet_fx_provider_load(&host, &loaded));
    assert(loaded.ops.abi_version == GARNET_FX_PROVIDER_ABI_VERSION_2);
    assert(loaded.ops.struct_size == sizeof(garnet_fx_provider_t));
    assert(loaded.ops.provider_name && strcmp(loaded.ops.provider_name, "garnet-fixture-v2") == 0);
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_PAIRED_SCALER) != 0);
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) == 0);
    assert(!loaded.ops.create_denoised_upscaler);
    assert(!garnet_fx_provider_load(&host, &loaded));

    const garnet_fx_effect_desc_t up_desc = {
        .input_extent = {960, 540},
        .output_extent = {1440, 810},
        .struct_size = (uint32_t)sizeof(garnet_fx_effect_desc_t),
        .effect_flags = GARNET_FX_EFFECT_DYNAMIC_RESOLUTION | GARNET_FX_EFFECT_METAL4_TIMELINE,
        .color_transfer = GARNET_FX_TRANSFER_LINEAR_HDR,
        .quality_hint = GARNET_FX_QUALITY_QUALITY,
        .min_input_scale = 0.5f,
        .max_input_scale = 1.0f,
    };
    void *upscaler = loaded.ops.create_temporal_upscaler(&host, &up_desc);
    assert(upscaler);
    assert(loaded.ops.configure && loaded.ops.configure(upscaler, 1u, 42u, NULL) == VK_SUCCESS);

    const garnet_fx_effect_desc_t fg_desc = {
        .input_extent = {960, 540},
        .output_extent = {1440, 810},
        .struct_size = (uint32_t)sizeof(garnet_fx_effect_desc_t),
        .effect_flags = GARNET_FX_EFFECT_PAIRED_SCALER | GARNET_FX_EFFECT_METAL4_TIMELINE,
        .paired_upscaler_effect = upscaler,
    };
    void *interp = loaded.ops.create_frame_interpolator(&host, &fg_desc);
    assert(interp);

    for (uint64_t fid = 0; fid < 3u; ++fid) {
        garnet_fx_frame_t frame = {
            .output.image = (VkImage)(uintptr_t)1,
            .output.extent = {1440, 810},
            .delta_time_seconds = 1.0f / 60.0f,
            .reset = (fid == 0u) ? VK_TRUE : VK_FALSE,
            .struct_size = (uint32_t)sizeof(garnet_fx_frame_t),
            .frame_id = fid,
            .near_plane = 0.1f,
            .far_plane = 1000.0f,
            .vertical_fov_radians = 1.0472f,
            .aspect_ratio = 16.0f / 9.0f,
            .view_space_to_meters = 1.0f,
            .interpolation_rect = {{0, 0}, {1440, 810}},
        };
        frame.view_to_clip[0] = frame.view_to_clip[5] = frame.view_to_clip[10] = frame.view_to_clip[15] = 1.0f;
        frame.world_to_view[0] = frame.world_to_view[5] = frame.world_to_view[10] = frame.world_to_view[15] = 1.0f;
        garnet_fx_submission_t sub_up = {0}, sub_fg = {0};
        assert(loaded.ops.encode_temporal_upscaler(upscaler, (VkCommandBuffer)(uintptr_t)1, &frame, &sub_up) == VK_SUCCESS);
        assert(sub_up.release != NULL);
        sub_up.release(sub_up.context);
        assert(loaded.ops.encode_frame_interpolator(interp, (VkCommandBuffer)(uintptr_t)1, &frame, &sub_fg) == VK_SUCCESS);
        assert(sub_fg.release != NULL);
        sub_fg.release(sub_fg.context);
    }
    loaded.ops.destroy(interp);
    loaded.ops.destroy(upscaler);
    garnet_fx_provider_unload(&loaded);
    assert(!loaded.handle && !loaded.ops.create_temporal_upscaler);

    /* Backwards-compatible ABI v2 -> v1 fallback negotiation against legacy v1 fixture
     * (even when host advertises all additive v2 ray-regeneration/coopmat feature bits). */
    select_fixture(argv[1], "legacy-v1");
    assert((host.host_features & additive_host_bits) == additive_host_bits);
    assert(garnet_fx_provider_load(&host, &loaded));
    assert(loaded.ops.abi_version == GARNET_FX_PROVIDER_ABI_VERSION_1);
    assert(loaded.ops.struct_size == GARNET_FX_PROVIDER_V1_SIZE);
    assert(loaded.ops.provider_capabilities == 0u && loaded.ops.provider_name == NULL && loaded.ops.configure == NULL);
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) == 0u);
    garnet_fx_vk_host_t host_v1 = host;
    host_v1.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_1;
    host_v1.struct_size = GARNET_FX_VK_HOST_V1_SIZE;
    void *legacy_fx = loaded.ops.create_temporal_upscaler(&host_v1, &up_desc);
    assert(legacy_fx);
    const garnet_fx_frame_t legacy_frame = {.output.image = (VkImage)(uintptr_t)1};
    garnet_fx_submission_t legacy_sub = {0};
    assert(loaded.ops.encode_temporal_upscaler(legacy_fx, (VkCommandBuffer)(uintptr_t)1, &legacy_frame, &legacy_sub) == VK_SUCCESS);
    if (legacy_sub.release) legacy_sub.release(legacy_sub.context);
    loaded.ops.destroy(legacy_fx);
    garnet_fx_provider_unload(&loaded);
    assert(!loaded.handle);

    /* ABI v2 denoised provider advertises GARNET_FX_PROV_CAP_DENOISED_UPSCALER and loads cleanly
     * with or without the 4 additive host feature bits (strictly additive compatibility). */
    select_fixture(argv[1], "denoised");
    assert(garnet_fx_provider_load(&host, &loaded));
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) != 0u);
    assert(garnet_fx_provider_has_denoised(&loaded.ops));
    garnet_fx_provider_unload(&loaded);

    host.host_features &= ~additive_host_bits;
    assert(garnet_fx_provider_load(&host, &loaded));
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) != 0u);
    assert(garnet_fx_provider_has_denoised(&loaded.ops));
    garnet_fx_provider_unload(&loaded);
    host.host_features |= additive_host_bits;

    puts("provider ABI v2, v2->v1 fallback, capability validation, paired scaler, lifecycle and unload passed");
    return 0;
}
