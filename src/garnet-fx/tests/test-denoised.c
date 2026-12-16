#define _POSIX_C_SOURCE 200809L

#include "garnet_fx_denoised.h"
#include "garnet_fx_loader.h"
#include "garnet_spatial_denoise_spv.h"
#include "garnet_temporal_denoise_spv.h"

#include <assert.h>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(garnet_fx_temporal_denoise_ubo_t) == 192u, "std140 UBO size mismatch");
_Static_assert(offsetof(garnet_fx_temporal_denoise_ubo_t, flags) == 24u, "flags offset mismatch");
_Static_assert(offsetof(garnet_fx_temporal_denoise_ubo_t, motion_scale) == 32u, "motion_scale offset mismatch");
_Static_assert(offsetof(garnet_fx_temporal_denoise_ubo_t, view_to_clip) == 64u, "view_to_clip offset mismatch");
_Static_assert(offsetof(garnet_fx_temporal_denoise_ubo_t, world_to_view) == 128u, "world_to_view offset mismatch");

_Static_assert(sizeof(garnet_fx_spatial_denoise_ubo_t) == 112u, "spatial std140 UBO size mismatch");
_Static_assert(offsetof(garnet_fx_spatial_denoise_ubo_t, flags) == 8u, "spatial flags offset mismatch");
_Static_assert(offsetof(garnet_fx_spatial_denoise_ubo_t, depth_sigma) == 16u, "spatial depth_sigma offset mismatch");
_Static_assert(offsetof(garnet_fx_spatial_denoise_ubo_t, albedo_epsilon) == 32u, "spatial albedo_epsilon offset mismatch");
_Static_assert(offsetof(garnet_fx_spatial_denoise_ubo_t, view_to_clip) == 48u, "spatial view_to_clip offset mismatch");

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL stub_gipa(VkInstance instance, const char *name) {
    (void)instance;
    (void)name;
    return NULL;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL stub_gdpa(VkDevice device, const char *name) {
    (void)device;
    (void)name;
    return NULL;
}

static bool near_f(float a, float b, float eps) {
    return fabsf(a - b) <= eps;
}

static void test_priority_negotiation(void) {
    /* WindowServer is always excluded. */
    assert(garnet_fx_denoised_select_route(1, NULL, true, true) == GARNET_FX_DENOISED_ROUTE_NONE);
    assert(garnet_fx_denoised_select_route(1, "auto", true, true) == GARNET_FX_DENOISED_ROUTE_NONE);
    assert(garnet_fx_denoised_select_route(1, "fsr4", true, true) == GARNET_FX_DENOISED_ROUTE_NONE);
    assert(garnet_fx_denoised_select_route(1, "fsr3", false, true) == GARNET_FX_DENOISED_ROUTE_NONE);
    assert(garnet_fx_denoised_select_route(1, "apple", true, true) == GARNET_FX_DENOISED_ROUTE_NONE);

    /* Explicit apple override routes to Apple fallback. */
    assert(garnet_fx_denoised_select_route(0, "apple", true, true) == GARNET_FX_DENOISED_ROUTE_APPLE);
    assert(garnet_fx_denoised_select_route(0, "apple", false, false) == GARNET_FX_DENOISED_ROUTE_APPLE);

    /* Priority 1: external denoised provider wins under unset/"auto"/"fsr4". */
    assert(garnet_fx_denoised_select_route(0, NULL, true, true) == GARNET_FX_DENOISED_ROUTE_PROVIDER);
    assert(garnet_fx_denoised_select_route(0, "", true, true) == GARNET_FX_DENOISED_ROUTE_PROVIDER);
    assert(garnet_fx_denoised_select_route(0, "auto", true, true) == GARNET_FX_DENOISED_ROUTE_PROVIDER);
    assert(garnet_fx_denoised_select_route(0, "fsr4", true, true) == GARNET_FX_DENOISED_ROUTE_PROVIDER);
    assert(garnet_fx_denoised_select_route(0, "auto", true, false) == GARNET_FX_DENOISED_ROUTE_PROVIDER);

    /* Priority 2: built-in temporal pre-blend -> FSR 3.1.6 cascade when provider lacks denoised. */
    assert(garnet_fx_denoised_select_route(0, NULL, false, true) == GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE);
    assert(garnet_fx_denoised_select_route(0, "auto", false, true) == GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE);
    assert(garnet_fx_denoised_select_route(0, "fsr4", false, true) == GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE);
    assert(garnet_fx_denoised_select_route(0, "fsr3", true, true) == GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE);
    assert(garnet_fx_denoised_select_route(0, "fsr3", false, true) == GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE);
    assert(garnet_fx_denoised_select_route(0, "fsr3", true, false) == GARNET_FX_DENOISED_ROUTE_NONE);

    /* Fail-closed when neither tier is available or backend string is unknown. */
    assert(garnet_fx_denoised_select_route(0, "auto", false, false) == GARNET_FX_DENOISED_ROUTE_NONE);
    assert(garnet_fx_denoised_select_route(0, "unknown", true, true) == GARNET_FX_DENOISED_ROUTE_NONE);
}

static void test_provider_passthrough(const char *fixture_dir) {
    const VkCooperativeMatrixPropertiesKHR matrix = {
        .sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR,
        .MSize = 16, .NSize = 16, .KSize = 16,
        .AType = VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT,
        .BType = VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT,
        .CType = VK_COMPONENT_TYPE_FLOAT32_KHR,
        .ResultType = VK_COMPONENT_TYPE_FLOAT32_KHR,
        .scope = VK_SCOPE_SUBGROUP_KHR,
    };
    const garnet_fx_vk_host_t host = {
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2,
        .struct_size = (uint32_t)sizeof(host),
        .instance = (VkInstance)(uintptr_t)1,
        .physical_device = (VkPhysicalDevice)(uintptr_t)2,
        .device = (VkDevice)(uintptr_t)3,
        .queue = (VkQueue)(uintptr_t)4,
        .queue_family = 7,
        .get_instance_proc_addr = stub_gipa,
        .get_device_proc_addr = stub_gdpa,
        .matrix_count = 1,
        .matrix_rows = &matrix,
        .vk_api_version = VK_API_VERSION_1_4,
        .subgroup_size = 32u,
        .min_subgroup_size = 32u,
        .max_subgroup_size = 64u,
        .host_features = GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8 |
                         GARNET_FX_HOST_FEAT_BF16_DOT_PRODUCT |
                         GARNET_FX_HOST_FEAT_COOP_MATRIX_MAINT1 |
                         GARNET_FX_HOST_FEAT_REPLICATED_COMPOSITES |
                         GARNET_FX_HOST_FEAT_RAY_QUERY,
    };

    char path[4096];
    garnet_fx_loaded_provider_t loaded = {0};

    /* Provider without denoised entrypoints falls back to Priority 2 and must not set DENOISED_UPSCALER. */
    assert(snprintf(path, sizeof(path), "%s/valid.provider", fixture_dir) > 0);
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", path, 1) == 0);
    assert(garnet_fx_provider_load(&host, &loaded));
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) == 0u);
    assert(!garnet_fx_provider_has_denoised(&loaded.ops));
    assert(garnet_fx_denoised_select_route(0, "auto", garnet_fx_provider_has_denoised(&loaded.ops), true) ==
           GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE);
    garnet_fx_provider_unload(&loaded);

    /* Provider advertising GARNET_FX_PROV_CAP_DENOISED_UPSCALER without entrypoints fails closed at load. */
    assert(snprintf(path, sizeof(path), "%s/fake-denoised-cap.provider", fixture_dir) > 0);
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", path, 1) == 0);
    assert(!garnet_fx_provider_load(&host, &loaded));
    assert(!loaded.handle);

    /* Provider with denoised entrypoints advertises DENOISED_UPSCALER, wins at Priority 1,
     * and receives full G-buffer zero-copy. */
    assert(snprintf(path, sizeof(path), "%s/denoised.provider", fixture_dir) > 0);
    assert(setenv("GARNET_FSR4_PROVIDER_PATH", path, 1) == 0);
    assert(garnet_fx_provider_load(&host, &loaded));
    assert((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) != 0u);
    assert(garnet_fx_provider_has_denoised(&loaded.ops));
    assert(garnet_fx_denoised_select_route(0, "auto", garnet_fx_provider_has_denoised(&loaded.ops), true) ==
           GARNET_FX_DENOISED_ROUTE_PROVIDER);

    /* Backward compatibility: ABI v1/v2 denoised ops with provider_capabilities == 0 still report
     * has_denoised == true, whereas DENOISED_UPSCALER cap without entrypoints reports false. */
    garnet_fx_provider_t compat_ops = loaded.ops;
    compat_ops.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_1;
    compat_ops.struct_size = GARNET_FX_PROVIDER_V1_SIZE;
    compat_ops.provider_capabilities = 0u;
    assert(garnet_fx_provider_has_denoised(&compat_ops));
    compat_ops.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2;
    compat_ops.struct_size = (uint32_t)sizeof(compat_ops);
    compat_ops.provider_capabilities = GARNET_FX_PROV_CAP_DENOISED_UPSCALER;
    compat_ops.create_denoised_upscaler = NULL;
    assert(!garnet_fx_provider_has_denoised(&compat_ops));

    garnet_fx_effect_desc_t desc = {
        .input_extent = {960, 540},
        .output_extent = {1920, 1080},
        .color_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .depth_format = VK_FORMAT_D32_SFLOAT,
        .motion_format = VK_FORMAT_R16G16_SFLOAT,
        .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .reactive_mask_format = VK_FORMAT_R8_UNORM,
        .diffuse_albedo_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .specular_albedo_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .normal_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .roughness_format = VK_FORMAT_R8_UNORM,
        .specular_hit_distance_format = VK_FORMAT_R16_SFLOAT,
        .denoise_strength_mask_format = VK_FORMAT_R8_UNORM,
        .transparency_overlay_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .hdr = VK_TRUE,
        .reversed_depth = VK_TRUE,
        .struct_size = (uint32_t)sizeof(desc),
        .effect_flags = GARNET_FX_EFFECT_METAL4_TIMELINE,
        .min_input_scale = 1.0f,
        .max_input_scale = 1.0f,
    };
    void *fx = loaded.ops.create_denoised_upscaler(&host, &desc);
    assert(fx != NULL);

    garnet_fx_frame_t frame = {
        .color = {.image = (VkImage)(uintptr_t)10, .extent = {960, 540}},
        .depth = {.image = (VkImage)(uintptr_t)11, .extent = {960, 540}},
        .motion = {.image = (VkImage)(uintptr_t)12, .extent = {960, 540}},
        .diffuse_albedo = {.image = (VkImage)(uintptr_t)13, .extent = {960, 540}},
        .specular_albedo = {.image = (VkImage)(uintptr_t)14, .extent = {960, 540}},
        .normal = {.image = (VkImage)(uintptr_t)15, .extent = {960, 540}},
        .roughness = {.image = (VkImage)(uintptr_t)16, .extent = {960, 540}},
        .specular_hit_distance = {.image = (VkImage)(uintptr_t)17, .extent = {960, 540}},
        .denoise_strength_mask = {.image = (VkImage)(uintptr_t)18, .extent = {960, 540}},
        .transparency_overlay = {.image = (VkImage)(uintptr_t)19, .extent = {960, 540}},
        .output = {.image = (VkImage)(uintptr_t)20, .extent = {1920, 1080}},
        .input_content_extent = {960, 540},
        .jitter_x = 0.25f,
        .jitter_y = -0.25f,
        .motion_scale_x = 960.0f,
        .motion_scale_y = 540.0f,
        .pre_exposure = 1.0f,
        .delta_time_seconds = 1.0f / 60.0f,
        .reset = VK_TRUE,
        .struct_size = (uint32_t)sizeof(frame),
        .frame_id = 0u,
    };
    frame.view_to_clip[0] = frame.view_to_clip[5] = frame.view_to_clip[10] = frame.view_to_clip[15] = 1.0f;
    frame.world_to_view[0] = frame.world_to_view[5] = frame.world_to_view[10] = frame.world_to_view[15] = 1.0f;

    garnet_fx_submission_t sub = {0};
    assert(loaded.ops.encode_denoised_upscaler(fx, (VkCommandBuffer)(uintptr_t)1, &frame, &sub) == VK_SUCCESS);
    assert(sub.release != NULL);
    sub.release(sub.context);

    /* Missing G-buffer image must fail closed in denoised provider fixture. */
    frame.normal.image = VK_NULL_HANDLE;
    frame.frame_id = 1u;
    assert(loaded.ops.encode_denoised_upscaler(fx, (VkCommandBuffer)(uintptr_t)1, &frame, &sub) != VK_SUCCESS);

    loaded.ops.destroy(fx);
    garnet_fx_provider_unload(&loaded);
    assert(!garnet_fx_provider_has_denoised(&loaded.ops));
}

static void test_descriptor_validation(void) {
    garnet_fx_effect_desc_t desc = {
        .input_extent = {1280, 720},
        .output_extent = {2560, 1440},
        .color_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .depth_format = VK_FORMAT_D32_SFLOAT,
        .motion_format = VK_FORMAT_R16G16_SFLOAT,
        .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .reactive_mask_format = VK_FORMAT_R8_UNORM,
        .diffuse_albedo_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .specular_albedo_format = VK_FORMAT_R8G8B8A8_UNORM,
        .normal_format = VK_FORMAT_R8G8B8A8_SNORM,
        .roughness_format = VK_FORMAT_R8_UNORM,
        .specular_hit_distance_format = VK_FORMAT_R16_SFLOAT,
        .denoise_strength_mask_format = VK_FORMAT_R8_UNORM,
        .transparency_overlay_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .effect_flags = GARNET_FX_EFFECT_DYNAMIC_RESOLUTION,
        .min_input_scale = 0.5f,
        .max_input_scale = 1.0f,
    };

    assert(garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    assert(garnet_fx_denoised_validate_desc(&desc, 16384u, true));

    /* Built-in cascade accepts sRGB/11-11-10 color inputs as long as output is RGBA16F. */
    desc.color_format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    assert(garnet_fx_denoised_validate_desc(&desc, 16384u, true));
    desc.color_format = VK_FORMAT_B8G8R8A8_SRGB;
    assert(garnet_fx_denoised_validate_desc(&desc, 16384u, true));
    desc.color_format = VK_FORMAT_R16G16B16A16_SFLOAT;

    /* Built-in cascade requires RGBA16F output; provider allows RGBA8 output. */
    desc.output_format = VK_FORMAT_R8G8B8A8_UNORM;
    assert(garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, true));
    desc.output_format = VK_FORMAT_R16G16B16A16_SFLOAT;

    /* Fail-closed checks on bad dimensions, formats, and dynamic scales. */
    assert(!garnet_fx_denoised_validate_desc(NULL, 16384u, true));
    assert(!garnet_fx_denoised_validate_desc(&desc, 0u, true));

    desc.input_extent.width = 0u;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.input_extent.width = 3000u;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.input_extent.width = 1280u;

    assert(!garnet_fx_denoised_validate_desc(&desc, 2048u, false));

    desc.depth_format = VK_FORMAT_R8_UINT;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.depth_format = VK_FORMAT_D32_SFLOAT;

    desc.normal_format = VK_FORMAT_R8_UINT;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.normal_format = VK_FORMAT_R16G16B16A16_SFLOAT;

    desc.denoise_strength_mask_format = VK_FORMAT_R8G8B8A8_UNORM;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.denoise_strength_mask_format = VK_FORMAT_R8_UNORM;

    desc.min_input_scale = 1.5f;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.min_input_scale = 0.0f;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
    desc.min_input_scale = NAN;
    assert(!garnet_fx_denoised_validate_desc(&desc, 16384u, false));
}

static void test_spv_header_invariants(const char *dump_path, const char *spatial_dump_path) {
    assert(garnet_temporal_denoise_spv_bytes > 0u);
    assert(garnet_temporal_denoise_spv_bytes < 8192u);
    assert((garnet_temporal_denoise_spv_bytes % 4u) == 0u);
    assert(garnet_temporal_denoise_spv_bytes == sizeof(garnet_temporal_denoise_spv));
    /* SPIR-V magic number and header invariants. */
    assert(garnet_temporal_denoise_spv[0] == 0x07230203u);
    assert(garnet_temporal_denoise_spv[1] >= 0x00010300u);
    assert(garnet_temporal_denoise_spv[3] > 0u); /* bound */
    assert(garnet_temporal_denoise_spv[4] == 0u); /* reserved schema */

    if (dump_path && dump_path[0]) {
        FILE *f = fopen(dump_path, "wb");
        assert(f != NULL);
        assert(fwrite(garnet_temporal_denoise_spv, 1u, garnet_temporal_denoise_spv_bytes, f) ==
               garnet_temporal_denoise_spv_bytes);
        assert(fclose(f) == 0);
    }

    assert(garnet_spatial_denoise_spv_bytes > 0u);
    assert(garnet_spatial_denoise_spv_bytes < 16384u);
    assert((garnet_spatial_denoise_spv_bytes % 4u) == 0u);
    assert(garnet_spatial_denoise_spv_bytes == sizeof(garnet_spatial_denoise_spv));
    assert(garnet_spatial_denoise_spv[0] == 0x07230203u);
    assert(garnet_spatial_denoise_spv[1] >= 0x00010300u);
    assert(garnet_spatial_denoise_spv[3] > 0u);
    assert(garnet_spatial_denoise_spv[4] == 0u);

    if (spatial_dump_path && spatial_dump_path[0]) {
        FILE *f = fopen(spatial_dump_path, "wb");
        assert(f != NULL);
        assert(fwrite(garnet_spatial_denoise_spv, 1u, garnet_spatial_denoise_spv_bytes, f) ==
               garnet_spatial_denoise_spv_bytes);
        assert(fclose(f) == 0);
    }
}

static void test_temporal_denoise_math_oracle(void) {
    /* Right-handed reversed-Z infinite perspective projection (near = 0.1). */
    const float proj_rev_z[16] = {
        1.0f, 0.0f, 0.0f,  0.0f,
        0.0f, 1.0f, 0.0f,  0.0f,
        0.0f, 0.0f, 0.0f, -1.0f,
        0.0f, 0.0f, 0.1f,  0.0f,
    };
    const float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    assert(garnet_fx_denoised_matrix_is_perspective(proj_rev_z));
    assert(!garnet_fx_denoised_matrix_is_perspective(identity));
    assert(near_f(garnet_fx_denoised_linear_depth(1.0f, proj_rev_z, true), -0.1f, 1.0e-5f));
    assert(near_f(garnet_fx_denoised_linear_depth(0.01f, proj_rev_z, true), -10.0f, 1.0e-4f));

    garnet_fx_temporal_denoise_ubo_t ubo;
    garnet_fx_denoised_fill_ubo(&ubo, (VkExtent2D){1280, 720}, (VkExtent2D){1280, 720}, (VkExtent2D){1280, 720},
                                1.0f, 1.0f, 0.25f, -0.25f, 1.0f, proj_rev_z, identity,
                                false, true, true, VK_FORMAT_R16G16B16A16_SFLOAT, true);
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH) != 0u);
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_HAS_NORMAL) != 0u);
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_NORMAL_UNORM) == 0u);
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_HAS_MASK) != 0u);
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE) != 0u);

    const float n_front[3] = {0.0f, 0.0f, 1.0f};
    const float n_side[3] = {1.0f, 0.0f, 0.0f};
    const float n_grazing[3] = {0.98f, 0.0f, 0.199f};

    /* Matching depth, matching normal, mask = 0.0 -> full mild temporal accumulation (0.80). */
    float w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                                0.01f, 0.01f, n_front, n_front, 0.0f);
    assert(near_f(w, 0.80f, 1.0e-5f));

    /* Denoise strength mask opt-out: 0.5 -> half weight, 1.0 -> complete bypass (0.0). */
    w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                          0.01f, 0.01f, n_front, n_front, 0.5f);
    assert(near_f(w, 0.40f, 1.0e-5f));
    w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                          0.01f, 0.01f, n_front, n_front, 1.0f);
    assert(near_f(w, 0.0f, 1.0e-6f));

    /* Depth disocclusion jump (10m vs 20m -> 50% relative error) -> rejected (0.0). */
    w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                          0.01f, 0.005f, n_front, n_front, 0.0f);
    assert(near_f(w, 0.0f, 1.0e-6f));

    /* Sky <-> foreground mismatch -> rejected (0.0). */
    w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                          0.0f, 0.01f, n_front, n_front, 0.0f);
    assert(near_f(w, 0.0f, 1.0e-6f));

    /* Normal disocclusion (perpendicular normals) -> rejected (0.0). */
    w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                          0.01f, 0.01f, n_front, n_side, 0.0f);
    assert(near_f(w, 0.0f, 1.0e-6f));

    /* Grazing angle widens effective depth threshold so moderate depth delta survives. */
    float w_front_delta = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                                            0.01f, 0.009f, n_front, n_front, 0.0f);
    float w_graze_delta = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                                            0.01f, 0.009f, n_grazing, n_grazing, 0.0f);
    assert(w_graze_delta > w_front_delta);
    assert(w_graze_delta > 0.75f);

    /* Out-of-bounds motion vector -> rejected (0.0). */
    w = garnet_fx_denoised_compute_weight(&ubo, 1.0f, 1.0f, -10.0f, 0.0f,
                                          0.01f, 0.01f, n_front, n_front, 0.0f);
    assert(near_f(w, 0.0f, 1.0e-6f));

    /* Reset flag bypasses history completely regardless of matching geometry. */
    ubo.flags |= GARNET_FX_DENOISE_FLAG_RESET;
    w = garnet_fx_denoised_compute_weight(&ubo, 640.0f, 360.0f, 0.0f, 0.0f,
                                          0.01f, 0.01f, n_front, n_front, 0.0f);
    assert(near_f(w, 0.0f, 1.0e-6f));

    /* Nil mask & UNORM normal format UBO handling + NaN sanitization. */
    garnet_fx_denoised_fill_ubo(&ubo, (VkExtent2D){640, 360}, (VkExtent2D){0, 0}, (VkExtent2D){1280, 720},
                                NAN, 1.0f, NAN, 0.0f, -1.0f, NULL, NULL,
                                false, false, true, VK_FORMAT_R8G8B8A8_UNORM, false);
    assert(ubo.prev_render_size[0] == 640u && ubo.prev_render_size[1] == 360u);
    assert(near_f(ubo.motion_scale[0], 1.0f, 1.0e-6f));
    assert(near_f(ubo.pre_exposure, 1.0f, 1.0e-6f));
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_NORMAL_UNORM) != 0u);
    assert((ubo.flags & GARNET_FX_DENOISE_FLAG_HAS_MASK) == 0u);
    w = garnet_fx_denoised_compute_weight(&ubo, 100.0f, 100.0f, 0.0f, 0.0f,
                                          0.5f, 0.5f, n_front, n_front, 1.0f);
    assert(near_f(w, 0.80f, 1.0e-5f)); /* Mask value ignored when HAS_MASK == 0 */

    /* 3x3 neighborhood variance clamp removes outlier ghosting while preserving valid history. */
    float samples[9][3];
    for (int i = 0; i < 9; ++i) {
        float v = 0.5f + ((i % 3) - 1) * 0.05f;
        samples[i][0] = v;
        samples[i][1] = 0.25f;
        samples[i][2] = 0.75f;
    }
    const float ghost[3] = {5.0f, -1.0f, 0.76f};
    float clamped[3] = {0};
    garnet_fx_denoised_variance_clamp(samples, ghost, 1.25f, clamped);
    assert(clamped[0] < 0.60f && clamped[0] > 0.50f);
    assert(near_f(clamped[1], 0.25f, 1.0e-5f));
    assert(near_f(clamped[2], 0.75f, 1.0e-5f));
}

static void test_spatial_denoise_quality_and_math_oracle(void) {
    /* GARNET_DENOISE_QUALITY env parser: default temporal, explicit spatial, unknown fail-safe. */
    assert(garnet_fx_denoised_parse_quality(NULL) == GARNET_FX_DENOISE_QUALITY_TEMPORAL);
    assert(garnet_fx_denoised_parse_quality("") == GARNET_FX_DENOISE_QUALITY_TEMPORAL);
    assert(garnet_fx_denoised_parse_quality("temporal") == GARNET_FX_DENOISE_QUALITY_TEMPORAL);
    assert(garnet_fx_denoised_parse_quality("spatial") == GARNET_FX_DENOISE_QUALITY_SPATIAL);
    assert(garnet_fx_denoised_parse_quality("bogus") == GARNET_FX_DENOISE_QUALITY_TEMPORAL);

    const float proj_rev_z[16] = {
        1.0f, 0.0f, 0.0f,  0.0f,
        0.0f, 1.0f, 0.0f,  0.0f,
        0.0f, 0.0f, 0.0f, -1.0f,
        0.0f, 0.0f, 0.1f,  0.0f,
    };
    garnet_fx_spatial_denoise_ubo_t subo;
    garnet_fx_spatial_denoise_fill_ubo(&subo, (VkExtent2D){1280, 720}, 1.0f, proj_rev_z, true,
                                       true, true, true, VK_FORMAT_R16G16B16A16_SFLOAT,
                                       true, true, true, true);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_REVERSED_DEPTH) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_DIFFUSE_ALBEDO) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_SPECULAR_ALBEDO) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_NORMAL) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_NORMAL_UNORM) == 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_ROUGHNESS) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_HIT_DIST) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_MASK) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_TRANSPARENCY) != 0u);
    assert((subo.flags & GARNET_FX_SPATIAL_FLAG_HAS_PERSPECTIVE) != 0u);

    /* Albedo demodulation + remodulation round-trip preserves high-frequency albedo texture
     * under shared noisy irradiance and clamps zero albedo safely with epsilon. */
    const float diff_a[3] = {0.8f, 0.2f, 0.0f};
    const float spec_a[3] = {0.04f, 0.04f, 0.0f};
    float eff_a[3] = {0};
    garnet_fx_spatial_effective_albedo(diff_a, true, spec_a, true, subo.albedo_epsilon, eff_a);
    assert(near_f(eff_a[0], 0.84f, 1.0e-5f));
    assert(near_f(eff_a[1], 0.24f, 1.0e-5f));
    assert(near_f(eff_a[2], subo.albedo_epsilon, 1.0e-6f));

    const float irrad[3] = {2.0f, 2.0f, 2.0f};
    const float color[3] = {irrad[0] * eff_a[0], irrad[1] * eff_a[1], irrad[2] * eff_a[2]};
    float demod[3] = {0}, remod[3] = {0};
    garnet_fx_spatial_demodulate(color, eff_a, demod);
    assert(near_f(demod[0], 2.0f, 1.0e-4f) && near_f(demod[1], 2.0f, 1.0e-4f) && near_f(demod[2], 2.0f, 1.0e-4f));
    garnet_fx_spatial_remodulate(demod, eff_a, remod);
    assert(near_f(remod[0], color[0], 1.0e-4f) && near_f(remod[1], color[1], 1.0e-4f));

    /* Missing both albedos falls back to unit albedo (identity demod/remod). */
    float unit_a[3] = {0};
    garnet_fx_spatial_effective_albedo(NULL, false, NULL, false, subo.albedo_epsilon, unit_a);
    assert(near_f(unit_a[0], 1.0f, 1.0e-6f) && near_f(unit_a[1], 1.0f, 1.0e-6f) && near_f(unit_a[2], 1.0f, 1.0e-6f));

    /* Edge-stopping bilateral weights: matching pixel = 1.0, sharp cuts collapse toward 0. */
    const float n0[3] = {0.0f, 0.0f, 1.0f};
    const float n_perp[3] = {1.0f, 0.0f, 0.0f};
    float w_same = garnet_fx_spatial_edge_weight(&subo, 1, 0, 0.01f, 0.01f, n0, n0, 1.0f, 1.0f, 0.4f, 0.4f, 2.0f, 2.0f);
    assert(near_f(w_same, 1.0f, 1.0e-5f));

    /* Depth jump, sky tap, perpendicular normal, roughness jump, and hit-dist contact tightening. */
    float w_depth = garnet_fx_spatial_edge_weight(&subo, 1, 0, 0.01f, 0.005f, n0, n0, 1.0f, 1.0f, 0.4f, 0.4f, 2.0f, 2.0f);
    float w_sky   = garnet_fx_spatial_edge_weight(&subo, 1, 0, 0.01f, 0.0f,   n0, n0, 1.0f, 1.0f, 0.4f, 0.4f, 2.0f, 2.0f);
    float w_norm  = garnet_fx_spatial_edge_weight(&subo, 1, 0, 0.01f, 0.01f,  n0, n_perp, 1.0f, 1.0f, 0.4f, 0.4f, 2.0f, 2.0f);
    float w_rough = garnet_fx_spatial_edge_weight(&subo, 1, 0, 0.01f, 0.01f,  n0, n0, 1.0f, 1.0f, 0.05f, 0.85f, 2.0f, 2.0f);
    float w_hit_far     = garnet_fx_spatial_edge_weight(&subo, 2, 0, 0.01f, 0.01f, n0, n0, 1.0f, 1.0f, 0.2f, 0.2f, 4.0f, 4.0f);
    float w_hit_contact = garnet_fx_spatial_edge_weight(&subo, 2, 0, 0.01f, 0.01f, n0, n0, 1.0f, 1.0f, 0.2f, 0.2f, 0.05f, 0.05f);
    float w_luma  = garnet_fx_spatial_edge_weight(&subo, 1, 0, 0.01f, 0.01f,  n0, n0, 1.0f, 4.0f, 0.4f, 0.4f, 2.0f, 2.0f);
    assert(w_depth < 1.0e-3f);
    assert(near_f(w_sky, 0.0f, 1.0e-6f));
    assert(near_f(w_norm, 0.0f, 1.0e-6f));
    assert(w_rough < 0.01f);
    assert(w_hit_contact < w_hit_far * 0.2f);
    assert(w_luma < 0.05f);

    /* Mask & transparency overlay alpha protection bypasses spatial filtering cleanly. */
    assert(near_f(garnet_fx_spatial_effective_strength(&subo, 0.0f, 0.0f), 1.0f, 1.0e-6f));
    assert(near_f(garnet_fx_spatial_effective_strength(&subo, 0.5f, 0.0f), 0.5f, 1.0e-6f));
    assert(near_f(garnet_fx_spatial_effective_strength(&subo, 1.0f, 0.0f), 0.0f, 1.0e-6f));
    assert(near_f(garnet_fx_spatial_effective_strength(&subo, 0.0f, 1.0f), 0.0f, 1.0e-6f));
    assert(near_f(garnet_fx_spatial_effective_strength(&subo, 0.5f, 0.5f), 0.25f, 1.0e-6f));
}

int main(int argc, char **argv) {
    assert(argc >= 2 && argc <= 4);
    test_priority_negotiation();
    test_provider_passthrough(argv[1]);
    test_descriptor_validation();
    test_spv_header_invariants(argc >= 3 ? argv[2] : NULL, argc >= 4 ? argv[3] : NULL);
    test_temporal_denoise_math_oracle();
    test_spatial_denoise_quality_and_math_oracle();
    puts("MetalFX denoised routing, provider passthrough, temporal+spatial SPIR-V headers, validation, and math oracles passed");
    return 0;
}
