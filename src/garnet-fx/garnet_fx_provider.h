#ifndef GARNET_FX_PROVIDER_H
#define GARNET_FX_PROVIDER_H

#include <vulkan/vulkan_core.h>

#define GARNET_FX_PROVIDER_ABI_VERSION 1u

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    VkInstance instance;
    VkPhysicalDevice physical_device;
    VkDevice device;
    VkQueue queue;
    uint32_t queue_family;
    uint32_t queue_index;
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
    uint32_t matrix_count;
    const VkCooperativeMatrixPropertiesKHR *matrix_rows;
} garnet_fx_vk_host_t;

typedef struct {
    VkExtent2D input_extent;
    VkExtent2D output_extent;
    VkFormat color_format;
    VkFormat depth_format;
    VkFormat motion_format;
    VkFormat output_format;
    VkFormat reactive_mask_format;
    VkFormat ui_format;
    VkFormat diffuse_albedo_format;
    VkFormat specular_albedo_format;
    VkFormat normal_format;
    VkFormat roughness_format;
    VkFormat specular_hit_distance_format;
    VkFormat denoise_strength_mask_format;
    VkFormat transparency_overlay_format;
    VkBool32 hdr;
    VkBool32 reversed_depth;
    VkBool32 auto_exposure;
} garnet_fx_effect_desc_t;

typedef struct {
    VkImage image;
    VkImageView view;
    VkFormat format;
    VkImageLayout layout;
    VkExtent2D extent;
} garnet_fx_image_t;

typedef struct {
    garnet_fx_image_t color;
    garnet_fx_image_t previous_color;
    garnet_fx_image_t depth;
    garnet_fx_image_t motion;
    garnet_fx_image_t reactive_mask;
    garnet_fx_image_t exposure;
    garnet_fx_image_t ui;
    garnet_fx_image_t diffuse_albedo;
    garnet_fx_image_t specular_albedo;
    garnet_fx_image_t normal;
    garnet_fx_image_t roughness;
    garnet_fx_image_t specular_hit_distance;
    garnet_fx_image_t denoise_strength_mask;
    garnet_fx_image_t transparency_overlay;
    garnet_fx_image_t output;
    VkExtent2D input_content_extent;
    float jitter_x, jitter_y;
    float motion_scale_x, motion_scale_y;
    float pre_exposure;
    float delta_time_seconds;
    float view_to_clip[16];
    float world_to_view[16];
    VkBool32 ui_already_composited;
    VkBool32 reset;
} garnet_fx_frame_t;

typedef struct {
    void *context;
    void (*release)(void *);
} garnet_fx_submission_t;

typedef void *(*garnet_fx_create_fn)(const garnet_fx_vk_host_t *, const garnet_fx_effect_desc_t *);
typedef VkResult (*garnet_fx_encode_fn)(void *, VkCommandBuffer, const garnet_fx_frame_t *, garnet_fx_submission_t *);

typedef struct {
    uint32_t abi_version;
    uint32_t struct_size;
    garnet_fx_create_fn create_temporal_upscaler;
    garnet_fx_encode_fn encode_temporal_upscaler;
    garnet_fx_create_fn create_denoised_upscaler;
    garnet_fx_encode_fn encode_denoised_upscaler;
    garnet_fx_create_fn create_frame_interpolator;
    garnet_fx_encode_fn encode_frame_interpolator;
    void (*destroy)(void *);
} garnet_fx_provider_t;

typedef VkResult (*garnet_fx_provider_init_fn)(const garnet_fx_vk_host_t *, garnet_fx_provider_t *);
VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out);

#ifdef __cplusplus
}
#endif
#endif
