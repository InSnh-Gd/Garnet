#ifndef GARNET_FX_DENOISED_H
#define GARNET_FX_DENOISED_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "garnet_fx_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GARNET_FX_DENOISED_ROUTE_NONE = 0,
    GARNET_FX_DENOISED_ROUTE_APPLE = 1,
    GARNET_FX_DENOISED_ROUTE_PROVIDER = 2,
    GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE = 3,
} garnet_fx_denoised_route_t;

enum {
    GARNET_FX_DENOISE_FLAG_RESET           = 1u << 0,
    GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH  = 1u << 1,
    GARNET_FX_DENOISE_FLAG_HAS_NORMAL      = 1u << 2,
    GARNET_FX_DENOISE_FLAG_NORMAL_UNORM    = 1u << 3,
    GARNET_FX_DENOISE_FLAG_HAS_MASK        = 1u << 4,
    GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE = 1u << 5,
};

typedef struct {
    uint32_t render_size[2];
    uint32_t prev_render_size[2];
    uint32_t history_extent[2];
    uint32_t flags;
    float pre_exposure;
    float motion_scale[2];
    float jitter_offset[2];
    float blend_alpha_max;
    float variance_gamma;
    float depth_threshold;
    float normal_threshold;
    float view_to_clip[16];
    float world_to_view[16];
} garnet_fx_temporal_denoise_ubo_t;

static inline garnet_fx_denoised_route_t garnet_fx_denoised_select_route(
    int is_ws, const char *backend, bool provider_has_denoised, bool builtin_available) {
    if (is_ws) return GARNET_FX_DENOISED_ROUTE_NONE;
    if (!backend || !backend[0] || strcmp(backend, "auto") == 0 || strcmp(backend, "fsr4") == 0) {
        if (provider_has_denoised) return GARNET_FX_DENOISED_ROUTE_PROVIDER;
        return builtin_available ? GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE : GARNET_FX_DENOISED_ROUTE_NONE;
    }
    if (strcmp(backend, "fsr3") == 0) {
        return builtin_available ? GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE : GARNET_FX_DENOISED_ROUTE_NONE;
    }
    if (strcmp(backend, "apple") == 0) {
        return GARNET_FX_DENOISED_ROUTE_APPLE;
    }
    return GARNET_FX_DENOISED_ROUTE_NONE;
}

static inline bool garnet_fx_denoised_color_format_valid(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return true;
    default:
        return false;
    }
}

static inline bool garnet_fx_denoised_normal_format_valid(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
    case VK_FORMAT_R32G32B32A32_SFLOAT:
    case VK_FORMAT_R8G8B8A8_SNORM:
    case VK_FORMAT_R16G16B16A16_SNORM:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_R16G16_SFLOAT:
    case VK_FORMAT_R16G16_SNORM:
        return true;
    default:
        return false;
    }
}

static inline bool garnet_fx_denoised_normal_format_is_unorm(VkFormat format) {
    return format == VK_FORMAT_R8G8B8A8_UNORM || format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
}

static inline bool garnet_fx_denoised_scalar_format_valid(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R8_UNORM:
    case VK_FORMAT_R16_UNORM:
    case VK_FORMAT_R16_SFLOAT:
    case VK_FORMAT_R32_SFLOAT:
        return true;
    default:
        return false;
    }
}

static inline bool garnet_fx_denoised_roughness_format_valid(VkFormat format) {
    return garnet_fx_denoised_scalar_format_valid(format) ||
           format == VK_FORMAT_R8G8B8A8_UNORM ||
           format == VK_FORMAT_R16G16B16A16_SFLOAT;
}

static inline bool garnet_fx_denoised_validate_desc(const garnet_fx_effect_desc_t *desc,
                                                    uint32_t max_dim,
                                                    bool builtin_cascade) {
    if (!desc || !max_dim) return false;
    if (!desc->input_extent.width || !desc->input_extent.height ||
        desc->input_extent.width > desc->output_extent.width ||
        desc->input_extent.height > desc->output_extent.height ||
        desc->output_extent.width > max_dim || desc->output_extent.height > max_dim)
        return false;
    if (!garnet_fx_denoised_color_format_valid(desc->color_format) ||
        !garnet_fx_denoised_color_format_valid(desc->output_format))
        return false;
    if (builtin_cascade && desc->output_format != VK_FORMAT_R16G16B16A16_SFLOAT)
        return false;
    if (desc->depth_format != VK_FORMAT_D32_SFLOAT && desc->depth_format != VK_FORMAT_R32_SFLOAT)
        return false;
    if (desc->motion_format != VK_FORMAT_R16G16_SFLOAT &&
        (builtin_cascade || desc->motion_format != VK_FORMAT_R32G32_SFLOAT))
        return false;
    if (desc->diffuse_albedo_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_color_format_valid(desc->diffuse_albedo_format))
        return false;
    if (desc->specular_albedo_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_color_format_valid(desc->specular_albedo_format))
        return false;
    if (desc->normal_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_normal_format_valid(desc->normal_format))
        return false;
    if (desc->roughness_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_roughness_format_valid(desc->roughness_format))
        return false;
    if (desc->specular_hit_distance_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_scalar_format_valid(desc->specular_hit_distance_format))
        return false;
    if (desc->denoise_strength_mask_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_scalar_format_valid(desc->denoise_strength_mask_format))
        return false;
    if (desc->transparency_overlay_format != VK_FORMAT_UNDEFINED &&
        !garnet_fx_denoised_color_format_valid(desc->transparency_overlay_format))
        return false;
    if (desc->reactive_mask_format != VK_FORMAT_UNDEFINED) {
        if (builtin_cascade ? desc->reactive_mask_format != VK_FORMAT_R8_UNORM
                            : !garnet_fx_denoised_scalar_format_valid(desc->reactive_mask_format))
            return false;
    }
    if (desc->effect_flags & GARNET_FX_EFFECT_DYNAMIC_RESOLUTION) {
        if (!isfinite(desc->min_input_scale) || !isfinite(desc->max_input_scale) ||
            desc->min_input_scale <= 0.0f || desc->min_input_scale > desc->max_input_scale)
            return false;
    }
    return true;
}

static inline bool garnet_fx_denoised_matrix_is_perspective(const float view_to_clip[16]) {
    if (!view_to_clip) return false;
    for (int i = 0; i < 16; ++i) {
        if (!isfinite(view_to_clip[i])) return false;
    }
    return fabsf(view_to_clip[11]) > 1.0e-5f;
}

static inline void garnet_fx_denoised_fill_ubo(garnet_fx_temporal_denoise_ubo_t *ubo,
                                               VkExtent2D render_size,
                                               VkExtent2D prev_render_size,
                                               VkExtent2D history_extent,
                                               float motion_scale_x,
                                               float motion_scale_y,
                                               float jitter_x,
                                               float jitter_y,
                                               float pre_exposure,
                                               const float view_to_clip[16],
                                               const float world_to_view[16],
                                               bool reset,
                                               bool reversed_depth,
                                               bool has_normal,
                                               VkFormat normal_format,
                                               bool has_mask) {
    static const float identity[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    memset(ubo, 0, sizeof(*ubo));
    ubo->render_size[0] = render_size.width;
    ubo->render_size[1] = render_size.height;
    ubo->prev_render_size[0] = prev_render_size.width ? prev_render_size.width : render_size.width;
    ubo->prev_render_size[1] = prev_render_size.height ? prev_render_size.height : render_size.height;
    ubo->history_extent[0] = history_extent.width;
    ubo->history_extent[1] = history_extent.height;
    ubo->pre_exposure = (isfinite(pre_exposure) && pre_exposure > 0.0f) ? pre_exposure : 1.0f;
    ubo->motion_scale[0] = isfinite(motion_scale_x) ? motion_scale_x : 1.0f;
    ubo->motion_scale[1] = isfinite(motion_scale_y) ? motion_scale_y : 1.0f;
    ubo->jitter_offset[0] = isfinite(jitter_x) ? jitter_x : 0.0f;
    ubo->jitter_offset[1] = isfinite(jitter_y) ? jitter_y : 0.0f;
    ubo->blend_alpha_max = 0.80f;
    ubo->variance_gamma = 1.25f;
    ubo->depth_threshold = 0.05f;
    ubo->normal_threshold = 0.85f;

    bool v2c_valid = view_to_clip != NULL;
    for (int i = 0; v2c_valid && i < 16; ++i) v2c_valid = isfinite(view_to_clip[i]);
    bool w2v_valid = world_to_view != NULL;
    for (int i = 0; w2v_valid && i < 16; ++i) w2v_valid = isfinite(world_to_view[i]);
    memcpy(ubo->view_to_clip, v2c_valid ? view_to_clip : identity, sizeof(ubo->view_to_clip));
    memcpy(ubo->world_to_view, w2v_valid ? world_to_view : identity, sizeof(ubo->world_to_view));

    uint32_t flags = 0u;
    if (reset) flags |= GARNET_FX_DENOISE_FLAG_RESET;
    if (reversed_depth) flags |= GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH;
    if (has_normal) {
        flags |= GARNET_FX_DENOISE_FLAG_HAS_NORMAL;
        if (garnet_fx_denoised_normal_format_is_unorm(normal_format))
            flags |= GARNET_FX_DENOISE_FLAG_NORMAL_UNORM;
    }
    if (has_mask) flags |= GARNET_FX_DENOISE_FLAG_HAS_MASK;
    if (garnet_fx_denoised_matrix_is_perspective(ubo->view_to_clip))
        flags |= GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE;
    ubo->flags = flags;
}

/* Pure-C reference math matching garnet_temporal_denoise.comp for offline verification. */
static inline float garnet_fx_denoised_smoothstep(float e0, float e1, float x) {
    if (e1 <= e0) return x < e0 ? 0.0f : 1.0f;
    float t = (x - e0) / (e1 - e0);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    return t * t * (3.0f - 2.0f * t);
}

static inline bool garnet_fx_denoised_is_sky(float d, bool reversed_depth) {
    return reversed_depth ? (d <= 1.0e-6f) : (d >= 1.0f - 1.0e-6f);
}

static inline float garnet_fx_denoised_linear_depth(float d, const float view_to_clip[16], bool has_perspective) {
    if (!has_perspective) return d;
    const float p22 = view_to_clip[10];
    const float p23 = view_to_clip[11];
    const float p32 = view_to_clip[14];
    const float p33 = view_to_clip[15];
    const float denom = d * p23 - p22;
    if (fabsf(denom) <= 1.0e-6f) return 1.0e6f;
    return (p32 - d * p33) / denom;
}

static inline float garnet_fx_denoised_compute_weight(const garnet_fx_temporal_denoise_ubo_t *ubo,
                                                      float px, float py,
                                                      float mv_x, float mv_y,
                                                      float cur_depth, float prev_depth,
                                                      const float cur_normal[3], const float prev_normal[3],
                                                      float denoise_mask) {
    if (!ubo || (ubo->flags & GARNET_FX_DENOISE_FLAG_RESET) != 0u) return 0.0f;
    const float prev_px = (px + 0.5f) + mv_x * ubo->motion_scale[0];
    const float prev_py = (py + 0.5f) + mv_y * ubo->motion_scale[1];
    if (!isfinite(prev_px) || !isfinite(prev_py) ||
        prev_px < 0.0f || prev_py < 0.0f ||
        prev_px >= (float)ubo->render_size[0] || prev_py >= (float)ubo->render_size[1])
        return 0.0f;

    const bool reversed = (ubo->flags & GARNET_FX_DENOISE_FLAG_REVERSED_DEPTH) != 0u;
    const bool persp = (ubo->flags & GARNET_FX_DENOISE_FLAG_HAS_PERSPECTIVE) != 0u;
    const bool has_normal = (ubo->flags & GARNET_FX_DENOISE_FLAG_HAS_NORMAL) != 0u;
    const bool has_mask = (ubo->flags & GARNET_FX_DENOISE_FLAG_HAS_MASK) != 0u;

    const bool cur_sky = garnet_fx_denoised_is_sky(cur_depth, reversed);
    const bool prev_sky = garnet_fx_denoised_is_sky(prev_depth, reversed);
    if (cur_sky != prev_sky) return 0.0f;

    float grazing = 1.0f;
    float normal_conf = 1.0f;
    if (has_normal && cur_normal && prev_normal) {
        float cl = sqrtf(cur_normal[0] * cur_normal[0] + cur_normal[1] * cur_normal[1] + cur_normal[2] * cur_normal[2]);
        float pl = sqrtf(prev_normal[0] * prev_normal[0] + prev_normal[1] * prev_normal[1] + prev_normal[2] * prev_normal[2]);
        if (cl > 1.0e-4f && pl > 1.0e-4f) {
            float cn[3] = {cur_normal[0] / cl, cur_normal[1] / cl, cur_normal[2] / cl};
            float pn[3] = {prev_normal[0] / pl, prev_normal[1] / pl, prev_normal[2] / pl};
            float ndot = cn[0] * pn[0] + cn[1] * pn[1] + cn[2] * pn[2];
            normal_conf = garnet_fx_denoised_smoothstep(ubo->normal_threshold - 0.15f, ubo->normal_threshold + 0.05f, ndot);
            /* Column-major 3x3 world_to_view * cn: view-space Z is row 2 */
            float vz = ubo->world_to_view[2] * cn[0] + ubo->world_to_view[6] * cn[1] + ubo->world_to_view[10] * cn[2];
            grazing = fabsf(vz);
            if (grazing < 0.15f) grazing = 0.15f;
            if (grazing > 1.0f) grazing = 1.0f;
        }
    }

    float depth_conf = 1.0f;
    if (!cur_sky) {
        const float zc = garnet_fx_denoised_linear_depth(cur_depth, ubo->view_to_clip, persp);
        const float zp = garnet_fx_denoised_linear_depth(prev_depth, ubo->view_to_clip, persp);
        const float azc = fabsf(zc), azp = fabsf(zp);
        float denom = azc > azp ? azc : azp;
        if (denom < 1.0e-4f) denom = 1.0e-4f;
        const float rel_err = fabsf(zc - zp) / denom;
        const float eff_thresh = ubo->depth_threshold / grazing;
        depth_conf = 1.0f - garnet_fx_denoised_smoothstep(eff_thresh * 0.5f, eff_thresh * 2.0f, rel_err);
    }

    float mask_scale = 1.0f;
    if (has_mask) {
        float opt_out = isfinite(denoise_mask) ? denoise_mask : 0.0f;
        if (opt_out < 0.0f) opt_out = 0.0f;
        if (opt_out > 1.0f) opt_out = 1.0f;
        mask_scale = 1.0f - opt_out;
    }

    return ubo->blend_alpha_max * depth_conf * normal_conf * mask_scale;
}

static inline void garnet_fx_denoised_variance_clamp(const float samples_rgb[9][3],
                                                     const float history_rgb[3],
                                                     float gamma,
                                                     float out_rgb[3]) {
    float sum[3] = {0.0f, 0.0f, 0.0f};
    float sum_sq[3] = {0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 9; ++i) {
        for (int c = 0; c < 3; ++c) {
            float s = samples_rgb[i][c];
            if (s < 0.0f) s = 0.0f;
            if (s > 65504.0f) s = 65504.0f;
            sum[c] += s;
            sum_sq[c] += s * s;
        }
    }
    for (int c = 0; c < 3; ++c) {
        const float mu = sum[c] / 9.0f;
        float var = (sum_sq[c] / 9.0f) - mu * mu;
        if (var < 0.0f) var = 0.0f;
        const float sigma = sqrtf(var) * gamma;
        float lo = mu - sigma;
        if (lo < 0.0f) lo = 0.0f;
        const float hi = mu + sigma;
        float h = history_rgb[c];
        if (h < 0.0f) h = 0.0f;
        if (h > 65504.0f) h = 65504.0f;
        if (h < lo) h = lo;
        if (h > hi) h = hi;
        out_rgb[c] = h;
    }
}

#ifdef __cplusplus
}
#endif

#endif
