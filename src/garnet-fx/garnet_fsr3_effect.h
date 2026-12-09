#ifndef GARNET_FSR3_EFFECT_H
#define GARNET_FSR3_EFFECT_H

#include "garnet_fsr3_dispatch.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *context;
    VkResult (*load_verified)(void *, const char *, void *, size_t *);
    void (*recorded)(void *, const char *);
} garnet_fsr3_shader_source;

typedef struct {
    VkCommandBuffer command;
    void *context;
    garnet_fsr3_allocate_set_fn allocate_set;
    VkResult (*upload)(void *, const void *, size_t, VkDescriptorBufferInfo *);
} garnet_fsr3_encode_info;

typedef struct {
    VkExtent2D max_render;
    VkExtent2D display;
    bool reversed_depth;
    bool hdr;
    bool auto_exposure;
} garnet_fsr3_effect_config;

typedef struct {
    float x, y;
} garnet_fsr3_coords;

typedef struct {
    garnet_fx_image_t color, depth, motion, output, ui;
    VkExtent2D render_size;
    garnet_fsr3_coords jitter, motion_scale;
    float time_delta_ms, near_plane, far_plane, vertical_fov;
    bool reset, ui_already_composited;
} garnet_fsr3_frame;

typedef struct {
    garnet_fx_image_t normal;
    garnet_fx_image_t denoise_strength_mask;
    garnet_fx_image_t transparency_overlay;
    garnet_fx_image_t diffuse_albedo;
    garnet_fx_image_t specular_albedo;
    garnet_fx_image_t roughness;
    garnet_fx_image_t specular_hit_distance;
    float view_to_clip[16];
    float world_to_view[16];
    bool reversed_depth;
} garnet_fsr3_denoise_inputs;

typedef struct garnet_fsr3_upscaler garnet_fsr3_upscaler;
typedef struct garnet_fsr3_denoised_upscaler garnet_fsr3_denoised_upscaler;
typedef struct garnet_fsr3_framegen garnet_fsr3_framegen;

garnet_fsr3_upscaler *garnet_fsr3_upscaler_create(const garnet_fx_vk_host_t *, const garnet_fsr3_shader_source *,
                                                 const garnet_fsr3_effect_config *);
void garnet_fsr3_upscaler_destroy(garnet_fsr3_upscaler *);
VkResult garnet_fsr3_upscaler_encode(garnet_fsr3_upscaler *, const garnet_fsr3_encode_info *, const garnet_fsr3_frame *,
                                    const garnet_fx_image_t *reactive, const garnet_fx_image_t *exposure, float pre_exposure);

garnet_fsr3_denoised_upscaler *garnet_fsr3_denoised_create(const garnet_fx_vk_host_t *, const garnet_fsr3_shader_source *,
                                                           const garnet_fsr3_effect_config *);
void garnet_fsr3_denoised_destroy(garnet_fsr3_denoised_upscaler *);
VkResult garnet_fsr3_denoised_encode(garnet_fsr3_denoised_upscaler *, const garnet_fsr3_encode_info *,
                                     const garnet_fsr3_frame *, const garnet_fx_image_t *reactive,
                                     const garnet_fx_image_t *exposure, const garnet_fsr3_denoise_inputs *denoise,
                                     float pre_exposure);

garnet_fsr3_framegen *garnet_fsr3_framegen_create(const garnet_fx_vk_host_t *, const garnet_fsr3_shader_source *,
                                                 const garnet_fsr3_effect_config *, uint32_t search_wave, VkFormat color_format);
void garnet_fsr3_framegen_destroy(garnet_fsr3_framegen *);
VkResult garnet_fsr3_framegen_encode(garnet_fsr3_framegen *, const garnet_fsr3_encode_info *, const garnet_fsr3_frame *,
                                    const garnet_fx_image_t *previous);

#ifdef __cplusplus
}

#include <cmath>

static inline bool garnet_fsr3_contains(VkExtent2D max, VkExtent2D size) {
    return size.width && size.height && size.width <= max.width && size.height <= max.height;
}

static inline bool garnet_fsr3_image_covers(const garnet_fx_image_t &image, VkExtent2D size) {
    return image.image && image.view && garnet_fsr3_contains(image.extent, size);
}

static inline bool garnet_fsr3_valid_frame(const garnet_fsr3_effect_config &config, const garnet_fsr3_frame &frame) {
    return garnet_fsr3_contains(config.max_render, frame.render_size) &&
        garnet_fsr3_image_covers(frame.depth, frame.render_size) && garnet_fsr3_image_covers(frame.motion, frame.render_size) &&
        garnet_fsr3_image_covers(frame.output, config.display) && frame.output.format == VK_FORMAT_R16G16B16A16_SFLOAT &&
        std::isfinite(frame.jitter.x) && std::isfinite(frame.jitter.y) &&
        std::isfinite(frame.motion_scale.x) && std::isfinite(frame.motion_scale.y) &&
        std::isfinite(frame.time_delta_ms) && frame.time_delta_ms > 0 &&
        std::isfinite(frame.near_plane) && std::isfinite(frame.far_plane) &&
        frame.near_plane > 0 && frame.far_plane > frame.near_plane &&
        frame.vertical_fov > 0 && frame.vertical_fov < 3.141593f;
}
#endif

#endif
