#ifndef GARNET_FX_PROVIDER_H
#define GARNET_FX_PROVIDER_H

#include <stddef.h>
#include <vulkan/vulkan_core.h>

#define GARNET_FX_PROVIDER_ABI_VERSION_1 1u
#define GARNET_FX_PROVIDER_ABI_VERSION_2 2u
#define GARNET_FX_PROVIDER_ABI_VERSION   GARNET_FX_PROVIDER_ABI_VERSION_2

#ifdef __cplusplus
extern "C" {
#endif

/* Enabled VkDevice feature/extension bits actually turned ON by the host. */
enum {
    GARNET_FX_HOST_FEAT_COOP_MATRIX                      = 1ull << 0,  /* VK_KHR_cooperative_matrix (compute) */
    GARNET_FX_HOST_FEAT_FP8_COOP_MATRIX                  = 1ull << 1,  /* VK_EXT_shader_float8 + shaderFloat8 + FP8 coopmat */
    GARNET_FX_HOST_FEAT_BF16_COOP_MATRIX                 = 1ull << 2,  /* VK_KHR_shader_bfloat16 + BF16 coopmat */
    GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL              = 1ull << 3,  /* Vulkan 1.2 vulkanMemoryModel */
    GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE = 1ull << 4,  /* Vulkan 1.2 vulkanMemoryModelDeviceScope */
    GARNET_FX_HOST_FEAT_VARIABLE_POINTERS                = 1ull << 5,  /* Vulkan 1.1 variablePointers + variablePointersStorageBuffer */
    GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_LINEAR       = 1ull << 6,  /* VK_KHR_compute_shader_derivatives (Linear) */
    GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_QUADS        = 1ull << 7,  /* VK_KHR_compute_shader_derivatives (Quads) */
    GARNET_FX_HOST_FEAT_SUBGROUP_SIZE_CONTROL            = 1ull << 8,  /* Vulkan 1.3 subgroupSizeControl + computeFullSubgroups */
    GARNET_FX_HOST_FEAT_SHADER_FLOAT16                   = 1ull << 9,  /* shaderFloat16 + storageBuffer16BitAccess */
    GARNET_FX_HOST_FEAT_SHADER_INT8                      = 1ull << 10, /* shaderInt8 + storageBuffer8BitAccess */
    GARNET_FX_HOST_FEAT_SHADER_INT_DOT_PRODUCT           = 1ull << 11, /* Vulkan 1.3 shaderIntegerDotProduct */
    GARNET_FX_HOST_FEAT_SYNCHRONIZATION2                 = 1ull << 12, /* Vulkan 1.3 synchronization2 (vkCmdPipelineBarrier2) */
    GARNET_FX_HOST_FEAT_BUFFER_DEVICE_ADDRESS            = 1ull << 13, /* Vulkan 1.2 bufferDeviceAddress */
    GARNET_FX_HOST_FEAT_PUSH_DESCRIPTOR                  = 1ull << 14, /* VK_KHR_push_descriptor */
    GARNET_FX_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS        = 1ull << 15, /* ExtendedFormats + Read/WriteWithoutFormat */
    GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT              = 1ull << 16, /* Vulkan 1.2 scalarBlockLayout */
    GARNET_FX_HOST_FEAT_MAINTENANCE4                     = 1ull << 17, /* Vulkan 1.3 maintenance4 */
    GARNET_FX_HOST_FEAT_BF16_DOT_PRODUCT                 = 1ull << 18, /* VK_KHR_shader_bfloat16 shaderBFloat16DotProduct */
    GARNET_FX_HOST_FEAT_COOP_MATRIX_MAINT1               = 1ull << 19, /* VK_EXT_cooperative_matrix_maintenance1 */
    GARNET_FX_HOST_FEAT_REPLICATED_COMPOSITES            = 1ull << 20, /* VK_EXT_shader_replicated_composites */
    GARNET_FX_HOST_FEAT_RAY_QUERY                        = 1ull << 21, /* VK_KHR_ray_query */
};

/* Required host bitmask for full-speed RDNA 4 FP8 FSR 4.1 execution. */
#define GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8 ( \
    GARNET_FX_HOST_FEAT_COOP_MATRIX | \
    GARNET_FX_HOST_FEAT_FP8_COOP_MATRIX | \
    GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL | \
    GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE | \
    GARNET_FX_HOST_FEAT_VARIABLE_POINTERS | \
    GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_LINEAR | \
    GARNET_FX_HOST_FEAT_SUBGROUP_SIZE_CONTROL | \
    GARNET_FX_HOST_FEAT_SHADER_FLOAT16 | \
    GARNET_FX_HOST_FEAT_SHADER_INT8 | \
    GARNET_FX_HOST_FEAT_SYNCHRONIZATION2 | \
    GARNET_FX_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS | \
    GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT | \
    GARNET_FX_HOST_FEAT_MAINTENANCE4)

typedef enum {
    GARNET_FX_LOG_ERROR = 0,
    GARNET_FX_LOG_WARN  = 1,
    GARNET_FX_LOG_INFO  = 2,
    GARNET_FX_LOG_DEBUG = 3,
} garnet_fx_log_level_t;

typedef void (*garnet_fx_log_fn)(void *context, uint32_t level, const char *message);

typedef struct {
    /* --- ABI v1 prefix (byte-identical) --- */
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
    /* --- ABI v2 tail --- */
    uint32_t vk_api_version;       /* Enabled VkApplicationInfo.apiVersion (e.g. VK_API_VERSION_1_4) */
    uint32_t subgroup_size;        /* Default compute subgroup size (32 on RDNA 4) */
    uint32_t min_subgroup_size;    /* VkPhysicalDeviceSubgroupSizeControlProperties.minSubgroupSize */
    uint32_t max_subgroup_size;    /* VkPhysicalDeviceSubgroupSizeControlProperties.maxSubgroupSize */
    uint64_t host_features;        /* Bitmask of GARNET_FX_HOST_FEAT_* actually enabled on host->device */
    uint32_t max_push_descriptors; /* 0 if push_descriptor not enabled */
    uint32_t reserved_u32;
    garnet_fx_log_fn log_message;  /* Optional host diagnostic logger (nullable) */
    void *log_context;
} garnet_fx_vk_host_t;

typedef enum {
    GARNET_FX_TRANSFER_LINEAR_HDR = 0, /* scRGB / linear floating-point */
    GARNET_FX_TRANSFER_SRGB       = 1, /* perceptual sRGB */
    GARNET_FX_TRANSFER_PQ         = 2, /* HDR10 ST.2084 PQ */
} garnet_fx_transfer_t;

typedef enum {
    GARNET_FX_QUALITY_AUTO              = 0,
    GARNET_FX_QUALITY_NATIVE_AA         = 1, /* 1.0x */
    GARNET_FX_QUALITY_QUALITY           = 2, /* ~1.5x */
    GARNET_FX_QUALITY_BALANCED          = 3, /* ~1.7x */
    GARNET_FX_QUALITY_PERFORMANCE       = 4, /* ~2.0x */
    GARNET_FX_QUALITY_ULTRA_PERFORMANCE = 5, /* ~3.0x */
} garnet_fx_quality_t;

enum {
    GARNET_FX_EFFECT_DYNAMIC_RESOLUTION         = 1u << 0,
    GARNET_FX_EFFECT_DEPTH_INFINITE             = 1u << 1,
    GARNET_FX_EFFECT_DISPLAY_RES_MOTION_VECTORS = 1u << 2,
    GARNET_FX_EFFECT_NON_LINEAR_COLORSPACE      = 1u << 3,
    GARNET_FX_EFFECT_PAIRED_SCALER              = 1u << 4, /* paired_upscaler_effect is non-NULL */
    GARNET_FX_EFFECT_METAL4_TIMELINE            = 1u << 5, /* Created via MTL4FX* + MTL4Compiler */
};

typedef struct {
    /* --- ABI v1 prefix (byte-identical) --- */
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
    /* --- ABI v2 tail --- */
    uint32_t struct_size;
    uint32_t effect_flags;            /* Bitmask of GARNET_FX_EFFECT_* */
    uint32_t color_transfer;          /* garnet_fx_transfer_t */
    uint32_t quality_hint;            /* garnet_fx_quality_t */
    VkFormat exposure_format;         /* VK_FORMAT_R16_SFLOAT or VK_FORMAT_UNDEFINED */
    float min_input_scale;            /* Dynamic resolution min scale (default 1.0f) */
    float max_input_scale;            /* Dynamic resolution max scale (default 1.0f) */
    uint32_t reserved_u32;
    void *paired_upscaler_effect;     /* Borrowed same-provider upscaler handle for MTLFXFrameInterpolator.scaler */
} garnet_fx_effect_desc_t;

typedef struct {
    VkImage image;
    VkImageView view;
    VkFormat format;
    VkImageLayout layout;
    VkExtent2D extent;
} garnet_fx_image_t;

enum {
    GARNET_FX_DISPATCH_NON_LINEAR_SRGB = 1u << 0,
    GARNET_FX_DISPATCH_NON_LINEAR_PQ   = 1u << 1,
    GARNET_FX_DISPATCH_DEBUG_VIEW      = 1u << 2,
};

typedef struct {
    /* --- ABI v1 prefix (byte-identical) --- */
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
    float view_to_clip[16];           /* Column-major 4x4 projection matrix */
    float world_to_view[16];          /* Column-major 4x4 view matrix */
    VkBool32 ui_already_composited;
    VkBool32 reset;
    /* --- ABI v2 tail --- */
    uint32_t struct_size;
    uint32_t dispatch_flags;          /* Bitmask of GARNET_FX_DISPATCH_* */
    uint64_t frame_id;                /* Monotonic +1/frame counter */
    float near_plane;                 /* > 0.0f */
    float far_plane;                  /* > near_plane */
    float vertical_fov_radians;       /* (0, pi) */
    float aspect_ratio;               /* > 0.0f */
    float view_space_to_meters;       /* Default 1.0f */
    float sharpness;                  /* [0.0f, 1.0f] */
    VkBool32 enable_sharpening;
    VkRect2D interpolation_rect;      /* Default {0, 0, output.extent.width, output.extent.height} */
} garnet_fx_frame_t;

typedef struct {
    void *context;
    void (*release)(void *);
} garnet_fx_submission_t;

typedef void *(*garnet_fx_create_fn)(const garnet_fx_vk_host_t *, const garnet_fx_effect_desc_t *);
typedef VkResult (*garnet_fx_encode_fn)(void *, VkCommandBuffer, const garnet_fx_frame_t *, garnet_fx_submission_t *);
typedef VkResult (*garnet_fx_configure_fn)(void *effect, uint64_t key, uint64_t u64, const void *ptr);

enum {
    GARNET_FX_PROV_CAP_FP8_WMMA           = 1u << 0,
    GARNET_FX_PROV_CAP_INT8_DOT           = 1u << 1,
    GARNET_FX_PROV_CAP_PAIRED_SCALER      = 1u << 2,
    GARNET_FX_PROV_CAP_DYNAMIC_RESOLUTION = 1u << 3,
    GARNET_FX_PROV_CAP_METAL4_FX          = 1u << 4,
    GARNET_FX_PROV_CAP_MULTI_FRAME_GEN    = 1u << 5, /* Arbitrary phase t in (0, 1) / 2x-4x MFG */
    GARNET_FX_PROV_CAP_COLOR_ONLY_FG      = 1u << 6, /* Color-only AFMF without game MV or depth */
    GARNET_FX_PROV_CAP_DENOISED_UPSCALER  = 1u << 7, /* Temporal/spatial denoised upscaling (G-buffer) */
};

/* Standard configure(effect, key, u64, ptr) keys for ABI v2 providers:
 * - GARNET_FX_CFG_KEY_INTERP_T_F32: interpolation phase t in (0.0f, 1.0f), passed as
 *   IEEE-754 float32 bits in the low 32 bits of u64 (when ptr == NULL) or *(const float *)ptr.
 *   Providers must validate (0.0f < t && t < 1.0f) and reject non-finite or out-of-range values.
 * - GARNET_FX_CFG_KEY_MULTIPLIER_U32: frame generation multiplier (2, 3, or 4) in u64.
 */
enum {
    GARNET_FX_CFG_KEY_INTERP_T_F32   = 1u,
    GARNET_FX_CFG_KEY_MULTIPLIER_U32 = 2u,
};

typedef struct {
    /* --- ABI v1 prefix (byte-identical) --- */
    uint32_t abi_version;
    uint32_t struct_size;
    garnet_fx_create_fn create_temporal_upscaler;
    garnet_fx_encode_fn encode_temporal_upscaler;
    garnet_fx_create_fn create_denoised_upscaler;
    garnet_fx_encode_fn encode_denoised_upscaler;
    garnet_fx_create_fn create_frame_interpolator;
    garnet_fx_encode_fn encode_frame_interpolator;
    void (*destroy)(void *);
    /* --- ABI v2 tail --- */
    uint32_t provider_capabilities;   /* Bitmask of GARNET_FX_PROV_CAP_* */
    uint32_t provider_version_id;     /* Encoded major/minor/patch; bit 31 = external/override */
    const char *provider_name;        /* Static ASCII string (e.g. "custom-fsr41-fp8"), nullable */
    garnet_fx_configure_fn configure; /* Optional key-value tuning hook (nullable) */
} garnet_fx_provider_t;

#define GARNET_FX_VK_HOST_V1_SIZE     ((uint32_t)offsetof(garnet_fx_vk_host_t, vk_api_version))
#define GARNET_FX_EFFECT_DESC_V1_SIZE ((uint32_t)offsetof(garnet_fx_effect_desc_t, struct_size))
#define GARNET_FX_FRAME_V1_SIZE       ((uint32_t)offsetof(garnet_fx_frame_t, struct_size))
#define GARNET_FX_PROVIDER_V1_SIZE    ((uint32_t)offsetof(garnet_fx_provider_t, provider_capabilities))

#if defined(__LP64__) || defined(_WIN64)
#if defined(__cplusplus)
#define GARNET_FX_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define GARNET_FX_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif
#ifdef GARNET_FX_STATIC_ASSERT
GARNET_FX_STATIC_ASSERT(GARNET_FX_PROVIDER_ABI_VERSION == 2u, "ABI version must remain 2");
GARNET_FX_STATIC_ASSERT(GARNET_FX_VK_HOST_V1_SIZE == 80u, "garnet_fx_vk_host_t v1 prefix drifted");
GARNET_FX_STATIC_ASSERT(sizeof(garnet_fx_vk_host_t) == 128u, "garnet_fx_vk_host_t v2 size drifted");
GARNET_FX_STATIC_ASSERT(GARNET_FX_EFFECT_DESC_V1_SIZE == 80u, "garnet_fx_effect_desc_t v1 prefix drifted");
GARNET_FX_STATIC_ASSERT(sizeof(garnet_fx_effect_desc_t) == 120u, "garnet_fx_effect_desc_t v2 size drifted");
GARNET_FX_STATIC_ASSERT(GARNET_FX_FRAME_V1_SIZE == 648u, "garnet_fx_frame_t v1 prefix drifted");
GARNET_FX_STATIC_ASSERT(sizeof(garnet_fx_frame_t) == 712u, "garnet_fx_frame_t v2 size drifted");
GARNET_FX_STATIC_ASSERT(GARNET_FX_PROVIDER_V1_SIZE == 64u, "garnet_fx_provider_t v1 prefix drifted");
GARNET_FX_STATIC_ASSERT(sizeof(garnet_fx_provider_t) == 88u, "garnet_fx_provider_t v2 size drifted");
#undef GARNET_FX_STATIC_ASSERT
#endif
#endif

typedef VkResult (*garnet_fx_provider_init_fn)(const garnet_fx_vk_host_t *, garnet_fx_provider_t *);
VkResult garnet_fx_provider_init(const garnet_fx_vk_host_t *host, garnet_fx_provider_t *out);

#ifdef __cplusplus
}
#endif
#endif
