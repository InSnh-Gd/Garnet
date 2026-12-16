#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_fsr3_metal.h"
#ifdef GARNET_BUILTIN_FSR3
#import <CommonCrypto/CommonDigest.h>
#endif
#include "../garnet-fx/garnet_fx_denoised.h"
#include "../garnet-fx/garnet_fx_loader.h"
#include "../garnet-fx/garnet_mlfg.h"
#include "../garnet-fx/garnet_plugin_host.h"

#ifdef GARNET_BUILTIN_FSR3
typedef struct { const char *path; const char *sha; } GarnetFSR3Module;
#if __has_include("garnet_fsr3_manifest.inc")
#include "garnet_fsr3_manifest.inc"
#else
#ifndef GARNET_FSR3_SDK
#define GARNET_FSR3_SDK "disabled"
#endif
#ifndef GARNET_FSR3_DXC
#define GARNET_FSR3_DXC "none"
#endif
static const GarnetFSR3Module garnet_fsr3_modules[] = { { NULL, NULL } };
#endif

static const GarnetFSR3Module *garnet_fsr3_module(const char *path) {
    for (NSUInteger index = 0; index < sizeof garnet_fsr3_modules / sizeof *garnet_fsr3_modules; ++index)
        if (garnet_fsr3_modules[index].path && !strcmp(garnet_fsr3_modules[index].path, path))
            return &garnet_fsr3_modules[index];
    return NULL;
}

static NSString *garnet_fsr3_resource_path(void) {
    return [[[NSBundle bundleForClass:GarnetDevice.class] resourcePath] stringByAppendingPathComponent:@"fsr3"];
}

static VkResult garnet_fsr3_load(void *context, const char *path, void *data, size_t *size) {
    int root = *(const int *)context;
    const GarnetFSR3Module *module = garnet_fsr3_module(path);
    if (!module) return VK_ERROR_INITIALIZATION_FAILED;
    char directory[32];
    const char *slash = strchr(module->path, '/');
    size_t length = (size_t)(slash - module->path);
    memcpy(directory, module->path, length);
    directory[length] = '\0';
    int folder = openat(root, directory, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
    if (folder < 0) return VK_ERROR_INITIALIZATION_FAILED;
    int file = openat(folder, slash + 1, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    close(folder);
    if (file < 0) return VK_ERROR_INITIALIZATION_FAILED;
    struct stat info;
    BOOL valid = fstat(file, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
        (uint64_t)info.st_size <= *size && (info.st_size & 3) == 0;
    size_t readBytes = 0;
    while (valid && readBytes < (size_t)info.st_size) {
        ssize_t bytes = read(file, (uint8_t *)data + readBytes, (size_t)info.st_size - readBytes);
        if (bytes < 0 && errno == EINTR) continue;
        if (bytes <= 0) { valid = NO; break; }
        readBytes += (size_t)bytes;
    }
    close(file);
    if (!valid) return VK_ERROR_INITIALIZATION_FAILED;
    uint8_t digest[CC_SHA256_DIGEST_LENGTH];
    char hex[CC_SHA256_DIGEST_LENGTH * 2 + 1];
    CC_SHA256(data, (CC_LONG)readBytes, digest);
    rdna4x_hex(hex, digest, sizeof digest);
    if (strcmp(hex, module->sha)) return VK_ERROR_INITIALIZATION_FAILED;
    *size = readBytes;
    return VK_SUCCESS;
}

static void garnet_fsr3_recorded(void *context, const char *path) {
    (void)context;
    const GarnetFSR3Module *module = garnet_fsr3_module(path);
    RDNA4LOG("FSR 3.1 recorded %s SHA-256 %s", module->path, module->sha);
}
#endif

static void garnet_fsr4_provider_log(void *context, uint32_t level, const char *message) {
    (void)context;
    if (!message || !message[0]) return;
    if (level == GARNET_FX_LOG_ERROR) RDNA4LOG_ERR("FSR4 provider: %s", message);
    else if (level == GARNET_FX_LOG_WARN) RDNA4LOG_WARN("FSR4 provider: %s", message);
    else RDNA4LOG("FSR4 provider: %s", message);
}

#ifdef GARNET_BUILTIN_FSR3
static BOOL garnet_fsr3_formats_available(const VkFormat *formats, NSUInteger count) {
    for (NSUInteger index = 0; index < count; ++index) {
        VkFormatProperties features;
        vkGetPhysicalDeviceFormatProperties(RDNA4R.pd, formats[index], &features);
        const VkFormatFeatureFlags flags = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
        if ((features.optimalTilingFeatures & flags) != flags) return NO;
        if (formats[index] == VK_FORMAT_R32_UINT && !(features.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT))
            return NO;
    }
    return YES;
}

static BOOL garnet_fsr3_available(BOOL interpolation) {
    if (rdna4_is_ws() || !rdna4_radv_open(NULL) || !(RDNA4R.vulkan14Paths & RDNA4G_VK14_FSR3) ||
        (interpolation && !RDNA4R.fsrSearchWave)) return NO;
    const VkFormat required[] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32_UINT, VK_FORMAT_R16G16_SFLOAT,
        VK_FORMAT_R8_UNORM, VK_FORMAT_R32_SFLOAT};
    const VkFormat upscale[] = {VK_FORMAT_R16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32G32_SFLOAT};
    const VkFormat framegen[] = {VK_FORMAT_R8_UINT, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R16G16_SINT};
    if (!garnet_fsr3_formats_available(required, sizeof required / sizeof *required) ||
        !(interpolation ? garnet_fsr3_formats_available(framegen, sizeof framegen / sizeof *framegen) :
                          garnet_fsr3_formats_available(upscale, sizeof upscale / sizeof *upscale))) return NO;
    int root = open(garnet_fsr3_resource_path().fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
    if (root < 0) return NO;
    close(root);
    return YES;
}

static BOOL garnet_fsr3_descriptor_supported(const garnet_fx_effect_desc_t *desc, BOOL interpolation) {
    if (!desc || desc->output_format != VK_FORMAT_R16G16B16A16_SFLOAT) return NO;
    if (interpolation) {
        if (desc->color_format != VK_FORMAT_R16G16B16A16_SFLOAT) return NO;
        return desc->ui_format == VK_FORMAT_UNDEFINED ||
            desc->ui_format == VK_FORMAT_R8G8B8A8_UNORM ||
            desc->ui_format == VK_FORMAT_R16G16B16A16_SFLOAT;
    }
    return desc->color_format == VK_FORMAT_R16G16B16A16_SFLOAT ||
        desc->color_format == VK_FORMAT_R8G8B8A8_UNORM ||
        desc->color_format == VK_FORMAT_B8G8R8A8_UNORM;
}
#else
static BOOL garnet_fsr3_available(BOOL interpolation) {
    (void)interpolation;
    return NO;
}
#endif

static uint64_t garnet_fsr4_host_features(const rdna4dc_matrix_caps *matrix) {
    uint64_t feats = 0ull;
    const gm_vk_features_t *coreFeats = &RDNA4R.coreDev.feats;
    if (matrix && matrix->count) feats |= GARNET_FX_HOST_FEAT_COOP_MATRIX;
    if (matrix && (matrix->types & RDNA4DC_MATRIX_FP8)) feats |= GARNET_FX_HOST_FEAT_FP8_COOP_MATRIX;
    if (matrix && (matrix->types & RDNA4DC_MATRIX_BF16)) feats |= GARNET_FX_HOST_FEAT_BF16_COOP_MATRIX;
    if (RDNA4R.vulkanMemoryModel) feats |= GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL;
    if (RDNA4R.vulkanMemoryModelDeviceScope) feats |= GARNET_FX_HOST_FEAT_VULKAN_MEMORY_MODEL_DEVICE_SCOPE;
    if (RDNA4R.variablePointers) feats |= GARNET_FX_HOST_FEAT_VARIABLE_POINTERS;
    if (RDNA4R.computeDerivativesLinear) feats |= GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_LINEAR;
    if (RDNA4R.computeDerivativesQuads) feats |= GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_QUADS;
    if (RDNA4R.subgroupSizeControl && RDNA4R.computeFullSubgroups) feats |= GARNET_FX_HOST_FEAT_SUBGROUP_SIZE_CONTROL;
    if (RDNA4R.shaderFloat16 && RDNA4R.storageBuffer16BitAccess) feats |= GARNET_FX_HOST_FEAT_SHADER_FLOAT16;
    if (RDNA4R.shaderInt8 && RDNA4R.storageBuffer8BitAccess) feats |= GARNET_FX_HOST_FEAT_SHADER_INT8;
    if (RDNA4R.shaderIntegerDotProduct) feats |= GARNET_FX_HOST_FEAT_SHADER_INT_DOT_PRODUCT;
    if (RDNA4R.synchronization2) feats |= GARNET_FX_HOST_FEAT_SYNCHRONIZATION2;
    if (RDNA4R.bufferAddress) feats |= GARNET_FX_HOST_FEAT_BUFFER_DEVICE_ADDRESS;
    if (RDNA4R.pushDescExt) feats |= GARNET_FX_HOST_FEAT_PUSH_DESCRIPTOR;
    if (RDNA4R.storageImageExtFormats && RDNA4R.storageImageReadWithoutFormat && RDNA4R.storageImageWriteWithoutFormat)
        feats |= GARNET_FX_HOST_FEAT_STORAGE_IMAGE_EXT_FORMATS;
    if (RDNA4R.scalarBlockLayout) feats |= GARNET_FX_HOST_FEAT_SCALAR_BLOCK_LAYOUT;
    if (RDNA4R.maintenance4) feats |= GARNET_FX_HOST_FEAT_MAINTENANCE4;
    if (coreFeats->shader_bfloat16_dot_product)
        feats |= GARNET_FX_HOST_FEAT_BF16_DOT_PRODUCT;
    if (coreFeats->cooperative_matrix_maintenance1)
        feats |= GARNET_FX_HOST_FEAT_COOP_MATRIX_MAINT1;
    if (coreFeats->shader_replicated_composites)
        feats |= GARNET_FX_HOST_FEAT_REPLICATED_COMPOSITES;
    if (RDNA4R.rayQuery && coreFeats->ray_query)
        feats |= GARNET_FX_HOST_FEAT_RAY_QUERY;
    return feats;
}

static garnet_fx_vk_host_t garnet_fsr4_host;

GARNET_INTERNAL garnet_fx_resolved_config_t garnet_fx_process_config(void) {
    static garnet_fx_resolved_config_t cached;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSBundle *mainBundle = [NSBundle mainBundle];
        const char *bundleId = mainBundle.bundleIdentifier ? mainBundle.bundleIdentifier.UTF8String : "";
        const char *prog = getprogname() ?: "";
        cached = garnet_fx_config_load_for_process(rdna4_is_ws() ? true : false, bundleId, prog);
    });
    return cached;
}

static BOOL garnet_fx_ensure_vk_host(const rdna4dc_matrix_caps **matrixOut) {
    if (!rdna4_radv_open(NULL)) return NO;
    const rdna4dc_matrix_caps *matrix = rdna4_metal3_caps().matrix;
    if (matrixOut) *matrixOut = matrix;
    static VkCooperativeMatrixPropertiesKHR rows[RDNA4DC_MATRIX_MAX_ROWS];
    static dispatch_once_t hostOnce;
    dispatch_once(&hostOnce, ^{
        const VkComponentTypeKHR components[] = {VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR,
            VK_COMPONENT_TYPE_BFLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT,
            VK_COMPONENT_TYPE_SINT8_KHR, VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_SINT32_KHR, VK_COMPONENT_TYPE_UINT32_KHR};
        const size_t rowCount = (matrix && matrix->count <= RDNA4DC_MATRIX_MAX_ROWS) ? matrix->count : 0u;
        for (size_t index = 0; index < rowCount; ++index) {
            const rdna4dc_matrix_row *row = &matrix->rows[index];
            rows[index] = (VkCooperativeMatrixPropertiesKHR){
                .sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR,
                .MSize = row->m_size, .NSize = row->n_size, .KSize = row->k_size,
                .AType = components[__builtin_ctz(row->a_type)], .BType = components[__builtin_ctz(row->b_type)],
                .CType = components[__builtin_ctz(row->c_type)], .ResultType = components[__builtin_ctz(row->result_type)],
                .saturatingAccumulation = row->saturating, .scope = VK_SCOPE_SUBGROUP_KHR};
        }
        garnet_fsr4_host = (garnet_fx_vk_host_t){
            .abi_version = GARNET_FX_PROVIDER_ABI_VERSION,
            .struct_size = (uint32_t)sizeof(garnet_fsr4_host),
            .instance = RDNA4R.inst,
            .physical_device = RDNA4R.pd,
            .device = RDNA4R.dev,
            .queue = RDNA4R.q,
            .queue_family = RDNA4R.qfi,
            .get_instance_proc_addr = rdna4_gipa,
            .get_device_proc_addr = vkGetDeviceProcAddr,
            .matrix_count = (uint32_t)rowCount,
            .matrix_rows = rowCount ? rows : NULL,
            .vk_api_version = RDNA4R.vkApiVersion,
            .subgroup_size = RDNA4R.subgroupSize,
            .min_subgroup_size = RDNA4R.minSubgroupSize,
            .max_subgroup_size = RDNA4R.maxSubgroupSize,
            .host_features = garnet_fsr4_host_features(matrix),
            .max_push_descriptors = RDNA4R.pushDescExt ? RDNA4R.maxPushDesc : 0u,
            .log_message = garnet_fsr4_provider_log,
            .log_context = NULL,
        };
    });
    return YES;
}

/* Deferred .garnetfx v1 plugin loader: dlopen runs on first interpolator creation,
 * gated dynamically by plugin->required_host_features (never hardcoded to FP8). */
static const garnet_fx_provider_t *garnet_v1_fg_plugin_provider(const garnet_fx_resolved_config_t *cfg) {
    if (!cfg || !cfg->plugin_id[0]) return NULL;
    if (!garnet_fx_ensure_vk_host(NULL)) return NULL;
    static garnet_loaded_fg_plugin_t loadedPlugin;
    static garnet_fx_provider_t adapterOps;
    static BOOL pluginReady = NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        garnet_plugin_load_opts_t opts = {
            .plugins_dir = NULL,
            .host_features = garnet_fsr4_host.host_features,
            .required_capabilities = GARNET_FG_CAP_ENGINE_ASSISTED,
        };
        garnet_plugin_load_status_t st = garnet_plugin_fg_load(cfg->plugin_id, &opts, &loadedPlugin);
        if (st == GARNET_PLUGIN_LOAD_OK && garnet_plugin_fg_init_provider(&loadedPlugin, &adapterOps)) {
            pluginReady = YES;
            RDNA4LOG("MetalFX external plugin active: id=%s caps=0x%x req_feats=0x%llx host_feats=0x%llx",
                loadedPlugin.plugin_id, loadedPlugin.vtable->capabilities,
                (unsigned long long)loadedPlugin.vtable->required_host_features,
                (unsigned long long)garnet_fsr4_host.host_features);
        } else {
            RDNA4LOG("MetalFX external plugin '%s' unavailable (status=%d: %s); falling back to built-in backend",
                cfg->plugin_id, (int)st, loadedPlugin.last_error[0] ? loadedPlugin.last_error : "rejected");
            garnet_plugin_fg_unload(&loadedPlugin);
        }
    });
    return pluginReady ? &adapterOps : NULL;
}

/* Minimal legacy compat fallback for GARNET_FSR4_PROVIDER_PATH. */
static const garnet_fx_provider_t *garnet_fsr4_provider(void) {
    const garnet_fx_resolved_config_t cfg = garnet_fx_process_config();
    if (cfg.upscaler == GARNET_FX_UPSCALER_OFF && cfg.framegen == GARNET_FX_FRAMEGEN_OFF) return NULL;
    if (!cfg.legacy_fsr4_requested && cfg.framegen != GARNET_FX_FRAMEGEN_AUTO && cfg.upscaler != GARNET_FX_UPSCALER_AUTO)
        return NULL;
    const char *path = getenv("GARNET_FSR4_PROVIDER_PATH");
    if (!path || !path[0]) return NULL;
    const rdna4dc_matrix_caps *matrix = NULL;
    if (!garnet_fx_ensure_vk_host(&matrix) || !matrix || !(matrix->types & RDNA4DC_MATRIX_FP8)) return NULL;
    static garnet_fx_loaded_provider_t loaded;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (garnet_fx_provider_load(&garnet_fsr4_host, &loaded)) {
            RDNA4LOG("MetalFX legacy external provider active: name=%s abi=v%u ver=0x%x caps=0x%x denoised=%u host_feats=0x%llx",
                loaded.ops.provider_name ? loaded.ops.provider_name : "(unnamed)",
                loaded.ops.abi_version, loaded.ops.provider_version_id, loaded.ops.provider_capabilities,
                ((loaded.ops.provider_capabilities & GARNET_FX_PROV_CAP_DENOISED_UPSCALER) ||
                 garnet_fx_provider_has_denoised(&loaded.ops)) ? 1u : 0u,
                (unsigned long long)garnet_fsr4_host.host_features);
        } else {
            RDNA4LOG("MetalFX legacy external provider unavailable or rejected; falling back to built-in backend");
        }
    });
    return loaded.handle ? &loaded.ops : NULL;
}

static const garnet_fx_provider_t *garnet_mlfg_provider(void) {
    const rdna4dc_matrix_caps *matrix = NULL;
    if (!garnet_fx_ensure_vk_host(&matrix) || !matrix || !matrix->count) return NULL;
    static garnet_fx_provider_t ops;
    static BOOL ready = NO;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        ops = (garnet_fx_provider_t){
            .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2,
            .struct_size = (uint32_t)sizeof(ops),
        };
        if (garnet_mlfg_provider_init(&garnet_fsr4_host, &ops) == VK_SUCCESS) {
            ready = YES;
            RDNA4LOG("MetalFX built-in WMMA ML-FG ready: name=%s fp8=%u caps=0x%x",
                ops.provider_name ? ops.provider_name : "garnet-mlfg-wmma",
                (ops.provider_capabilities & GARNET_FX_PROV_CAP_FP8_WMMA) ? 1u : 0u,
                ops.provider_capabilities);
        }
    });
    return ready ? &ops : NULL;
}

static const garnet_fx_provider_t *garnet_fx_select_provider(GarnetFXEffectKind kind) {
    const garnet_fx_resolved_config_t cfg = garnet_fx_process_config();
    if (kind != GarnetFXEffectFrameInterpolator) {
        if (cfg.upscaler == GARNET_FX_UPSCALER_FSR3) return NULL;
        if (cfg.upscaler != GARNET_FX_UPSCALER_AUTO) return NULL;
        const garnet_fx_provider_t *ext = garnet_fsr4_provider();
        if (kind == GarnetFXEffectTemporalDenoisedScaler)
            return garnet_fx_provider_has_denoised(ext) ? ext : NULL;
        return (ext && ext->create_temporal_upscaler) ? ext : NULL;
    }

    if (cfg.framegen == GARNET_FX_FRAMEGEN_OFF || cfg.framegen == GARNET_FX_FRAMEGEN_FSR3)
        return NULL;

    if (cfg.framegen == GARNET_FX_FRAMEGEN_PLUGIN) {
        const garnet_fx_provider_t *plug = garnet_v1_fg_plugin_provider(&cfg);
        if (plug) return plug;
        /* Automatic silent fallback if external plugin fails LV/quarantine/feature checks. */
        const garnet_fx_provider_t *mlfg = garnet_mlfg_provider();
        if (mlfg && garnet_mlfg_has_trained_weights()) return mlfg;
        return NULL;
    }

    if (cfg.framegen == GARNET_FX_FRAMEGEN_MLFG) {
        const garnet_fx_provider_t *mlfg = garnet_mlfg_provider();
        return mlfg;
    }

    /* AUTO: configured .garnetfx plugin -> legacy FSR4 provider -> trained ML-FG -> built-in FSR 3.1. */
    if (cfg.plugin_id[0]) {
        const garnet_fx_provider_t *plug = garnet_v1_fg_plugin_provider(&cfg);
        if (plug) return plug;
    }
    const garnet_fx_provider_t *ext = garnet_fsr4_provider();
    const BOOL hasExt = (ext && ext->create_frame_interpolator) ? YES : NO;
    const garnet_fx_provider_t *mlfg = garnet_mlfg_provider();
    const rdna4g_fg_backend choice = rdna4g_fg_select(
        cfg.legacy_fsr4_requested ? RDNA4G_METALFX_FSR4 : RDNA4G_METALFX_AUTO,
        hasExt ? 1 : 0, mlfg ? 1 : 0,
        mlfg ? (garnet_mlfg_has_trained_weights() ? 1 : 0) : 0,
        getenv("GARNET_MLFG_ENABLE"),
#ifdef GARNET_BUILTIN_FSR3
        1
#else
        0
#endif
    );
    if (choice == RDNA4G_FG_BACKEND_EXTERNAL) return ext;
    if (choice == RDNA4G_FG_BACKEND_MLFG) return mlfg;
    return NULL;
}

static BOOL garnet_fsr3_denoised_available(void) {
#ifdef GARNET_BUILTIN_FSR3
    const VkFormat extra[] = {VK_FORMAT_R32G32B32A32_SFLOAT};
    return garnet_fsr3_available(NO) && garnet_fsr3_formats_available(extra, sizeof extra / sizeof *extra);
#else
    return NO;
#endif
}

GARNET_INTERNAL BOOL garnet_fx_available(BOOL interpolation) {
    const garnet_fx_resolved_config_t cfg = garnet_fx_process_config();
    if (interpolation && cfg.framegen == GARNET_FX_FRAMEGEN_OFF) return NO;
    if (!interpolation && (cfg.upscaler == GARNET_FX_UPSCALER_OFF || cfg.upscaler == GARNET_FX_UPSCALER_APPLE))
        return NO;
    /* Check built-in availability without calling dlopen() during supportsDevice: queries;
     * external plugin dlopen() stays strictly deferred to first FrameInterpolator creation. */
    if (garnet_fsr3_available(interpolation)) return YES;
    if (interpolation) {
        if (cfg.framegen != GARNET_FX_FRAMEGEN_FSR3 && garnet_mlfg_provider() != NULL) return YES;
        if (cfg.plugin_id[0] &&
            (cfg.framegen == GARNET_FX_FRAMEGEN_PLUGIN || cfg.framegen == GARNET_FX_FRAMEGEN_AUTO) &&
            rdna4_radv_open(NULL)) {
            char bundlePath[1024];
            char rel[GARNET_FX_PLUGIN_ID_MAX + 32u];
            snprintf(rel, sizeof(rel), "Plugins/%s.garnetfx/Contents/manifest.json", cfg.plugin_id);
            struct stat st;
            if (garnet_fx_default_user_path(rel, bundlePath, sizeof(bundlePath)) &&
                rdna4_sb_can_read(bundlePath) && lstat(bundlePath, &st) == 0 && S_ISREG(st.st_mode))
                return YES;
        }
    }
    const garnet_fx_provider_t *legacy = garnet_fsr4_provider();
    return (legacy && (interpolation ? legacy->create_frame_interpolator : legacy->create_temporal_upscaler)) ? YES : NO;
}

GARNET_INTERNAL BOOL garnet_fx_denoised_available(void) {
    const garnet_fx_resolved_config_t cfg = garnet_fx_process_config();
    if (cfg.upscaler == GARNET_FX_UPSCALER_OFF || cfg.upscaler == GARNET_FX_UPSCALER_APPLE)
        return NO;
    const char *mappedBackend = "auto";
    if (cfg.upscaler == GARNET_FX_UPSCALER_FSR3) {
        mappedBackend = "fsr3";
    } else if (cfg.legacy_fsr4_requested) {
        mappedBackend = "fsr4";
    }
    const garnet_fx_provider_t *provider = garnet_fsr4_provider();
    const garnet_fx_denoised_route_t route = garnet_fx_denoised_select_route(
        rdna4_is_ws(), mappedBackend,
        garnet_fx_provider_has_denoised(provider),
        (bool)garnet_fsr3_denoised_available());
    return route == GARNET_FX_DENOISED_ROUTE_PROVIDER ||
           route == GARNET_FX_DENOISED_ROUTE_BUILTIN_CASCADE;
}

@interface GarnetFSR3State : NSObject {
@public
#ifdef GARNET_BUILTIN_FSR3
    garnet_fsr3_upscaler *scaler;
    garnet_fsr3_denoised_upscaler *denoised;
    garnet_fsr3_framegen *interpolator;
    int assetRoot;
#endif
    BOOL reversedDepth;
    BOOL ownsFGMutex;
    RDNA4Fence *history;
    const garnet_fx_provider_t *provider;
    void *providedEffect;
    garnet_fx_encode_fn encodeProvided;
    void (*destroyProvided)(void *);
    id pairedOwner;
}
@end

@implementation GarnetFSR3State
- (instancetype)init {
    if ((self = [super init])) {
#ifdef GARNET_BUILTIN_FSR3
        assetRoot = -1;
#endif
    }
    return self;
}
- (void)dealloc {
    if (providedEffect && destroyProvided) destroyProvided(providedEffect);
    pairedOwner = nil;
#ifdef GARNET_BUILTIN_FSR3
    garnet_fsr3_upscaler_destroy(scaler);
    garnet_fsr3_denoised_destroy(denoised);
    garnet_fsr3_framegen_destroy(interpolator);
#endif
    if (ownsFGMutex) garnet_fg_owner_release(GARNET_FG_OWNER_METALFX);
#ifdef GARNET_BUILTIN_FSR3
    if (assetRoot >= 0) close(assetRoot);
#endif
}
@end

#ifdef GARNET_BUILTIN_FSR3
static VkDescriptorSet garnet_fsr3_alloc_set(void *context, VkDescriptorSetLayout layout) {
    return [(__bridge RDNA4CommandBuffer *)context rdna4AllocSet:layout];
}

static VkResult garnet_fsr3_upload(void *context, const void *data, size_t bytes, VkDescriptorBufferInfo *out) {
    RDNA4CommandBuffer *command = (__bridge RDNA4CommandBuffer *)context;
    RDNA4Buffer *buffer;
    NSUInteger offset;
    if (![command rdna4Bytes:data length:bytes buffer:&buffer offset:&offset]) return VK_ERROR_OUT_OF_HOST_MEMORY;
    [command rdna4RetainEncoded:buffer];
    *out = (VkDescriptorBufferInfo){[buffer vkBuffer], [buffer rdna4VkOffset] + offset, bytes};
    return VK_SUCCESS;
}
#endif

@implementation GarnetFSR3Context {
    id<MTLDevice> _device;
#ifdef GARNET_BUILTIN_FSR3
    garnet_fsr3_effect_config _config;
#endif
    garnet_fx_effect_desc_t _descriptor;
    GarnetFXEffectKind _kind;
    GarnetFSR3Context *_pairedScalerContext;
    GarnetFSR3State *_state;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device config:(garnet_fsr3_effect_config)config
                     descriptor:(garnet_fx_effect_desc_t)descriptor kind:(GarnetFXEffectKind)kind
            pairedScalerContext:(GarnetFSR3Context *)pairedScalerContext {
    if (!(self = [super init])) return nil;
    _device = device;
#ifdef GARNET_BUILTIN_FSR3
    _config = config;
#endif
    _descriptor = descriptor;
    _kind = kind;
    _pairedScalerContext = pairedScalerContext;
    _state = [self rdna4CreateState:config.reversed_depth];
    return _state ? self : nil;
}

- (void *)rdna4ProvidedEffectForProvider:(const garnet_fx_provider_t **)providerOut {
    @synchronized (self) {
        if (providerOut) *providerOut = _state ? _state->provider : NULL;
        return _state ? _state->providedEffect : NULL;
    }
}

- (GarnetFSR3State *)rdna4CreateState:(BOOL)reversedDepth {
    GarnetFSR3State *state = [GarnetFSR3State new];
    if (!state) return nil;
    state->history = [[RDNA4Fence alloc] initWithDevice:_device];
    if (!state->history) return nil;
    state->reversedDepth = reversedDepth;
    if (_kind == GarnetFXEffectFrameInterpolator) {
        /* Prevent double interpolation if VK_LAYER_GARNET_afmf already owns framegen. */
        if (!garnet_fg_owner_acquire(GARNET_FG_OWNER_METALFX)) {
            RDNA4LOG_WARN("MetalFX frame interpolation skipped: AFMF already owns frame generation in this process");
            return nil;
        }
        state->ownsFGMutex = YES;
    }
    const garnet_fx_provider_t *provider = garnet_fx_select_provider(_kind);
    if (provider) {
        garnet_fx_create_fn create = NULL;
        garnet_fx_encode_fn encodeFn = NULL;
        if (_kind == GarnetFXEffectFrameInterpolator) {
            create = provider->create_frame_interpolator;
            encodeFn = provider->encode_frame_interpolator;
        } else if (_kind == GarnetFXEffectTemporalDenoisedScaler) {
            create = provider->create_denoised_upscaler;
            encodeFn = provider->encode_denoised_upscaler;
        } else {
            create = provider->create_temporal_upscaler;
            encodeFn = provider->encode_temporal_upscaler;
        }
        garnet_fx_effect_desc_t desc = _descriptor;
        desc.reversed_depth = reversedDepth;
        desc.struct_size = provider->abi_version >= GARNET_FX_PROVIDER_ABI_VERSION_2
            ? (uint32_t)sizeof(desc) : GARNET_FX_EFFECT_DESC_V1_SIZE;
        desc.paired_upscaler_effect = NULL;
        desc.effect_flags &= ~GARNET_FX_EFFECT_PAIRED_SCALER;
        id pairedOwner = nil;
        if (_kind == GarnetFXEffectFrameInterpolator && _pairedScalerContext &&
            provider->abi_version >= GARNET_FX_PROVIDER_ABI_VERSION_2 &&
            (provider->provider_capabilities & GARNET_FX_PROV_CAP_PAIRED_SCALER)) {
            const garnet_fx_provider_t *pairedProv = NULL;
            void *pairedEffect = [_pairedScalerContext rdna4ProvidedEffectForProvider:&pairedProv];
            if (pairedEffect && pairedProv == provider) {
                desc.paired_upscaler_effect = pairedEffect;
                desc.effect_flags |= GARNET_FX_EFFECT_PAIRED_SCALER;
                pairedOwner = _pairedScalerContext;
            }
        }
        garnet_fx_vk_host_t hostArg = garnet_fsr4_host;
        if (provider->abi_version == GARNET_FX_PROVIDER_ABI_VERSION_1) {
            hostArg.abi_version = GARNET_FX_PROVIDER_ABI_VERSION_1;
            hostArg.struct_size = GARNET_FX_VK_HOST_V1_SIZE;
        }
        if (create && encodeFn && provider->destroy && (state->providedEffect = create(&hostArg, &desc))) {
            state->provider = provider;
            state->encodeProvided = encodeFn;
            state->destroyProvided = provider->destroy;
            state->pairedOwner = pairedOwner;
            return state;
        }
    }
#ifdef GARNET_BUILTIN_FSR3
    if (_kind == GarnetFXEffectTemporalDenoisedScaler) {
        if (!garnet_fx_denoised_validate_desc(&_descriptor, RDNA4R.lim.maxImageDimension2D, true) ||
            !garnet_fsr3_denoised_available())
            return nil;
    } else {
        const BOOL interpolation = (_kind == GarnetFXEffectFrameInterpolator);
        if (!garnet_fsr3_descriptor_supported(&_descriptor, interpolation) || !garnet_fsr3_available(interpolation))
            return nil;
    }
    state->assetRoot = open(garnet_fsr3_resource_path().fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
    if (state->assetRoot < 0) return nil;
    const garnet_fx_vk_host_t host = {.instance = RDNA4R.inst, .physical_device = RDNA4R.pd, .device = RDNA4R.dev,
        .get_instance_proc_addr = rdna4_gipa, .get_device_proc_addr = vkGetDeviceProcAddr};
    const garnet_fsr3_shader_source shaders = {&state->assetRoot, garnet_fsr3_load, getenv("GARNET_VERBOSE") ? garnet_fsr3_recorded : NULL};
    _config.reversed_depth = reversedDepth;
    if (_kind == GarnetFXEffectFrameInterpolator) {
        state->interpolator = garnet_fsr3_framegen_create(&host, &shaders, &_config, RDNA4R.fsrSearchWave, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!state->interpolator) return nil;
    } else if (_kind == GarnetFXEffectTemporalDenoisedScaler) {
        state->denoised = garnet_fsr3_denoised_create(&host, &shaders, &_config);
        if (!state->denoised) return nil;
    } else {
        state->scaler = garnet_fsr3_upscaler_create(&host, &shaders, &_config);
        if (!state->scaler) return nil;
    }
    RDNA4LOG("FSR 3.1 SDK %s DXC %s", GARNET_FSR3_SDK, GARNET_FSR3_DXC);
    return state;
#else
    return nil;
#endif
}

- (VkResult)encode:(RDNA4CommandBuffer *)commandBuffer bindings:(const GarnetFXImageBinding *)bindings
             count:(NSUInteger)count fence:(id<MTLFence>)fence frame:(garnet_fsr3_frame)frame
             extra:(const GarnetFXFrameExtra *)extra reversedDepth:(BOOL)reversedDepth
       preExposure:(float)preExposure {
    @synchronized (self) {
        const NSUInteger expectedCount = (_kind == GarnetFXEffectTemporalDenoisedScaler) ? 13u : 6u;
        if (count != expectedCount) return VK_ERROR_INITIALIZATION_FAILED;
        BOOL recreated = NO;
        RDNA4FenceCheckpoint *checkpoint = _state ? [_state->history rdna4WaitCheckpoint] : nil;
        if (checkpoint && atomic_load_explicit(&checkpoint->state, memory_order_acquire) == RDNA4FenceCheckpointFailed)
            _state = nil;
        if (!_state || _state->reversedDepth != reversedDepth) {
            _state = [self rdna4CreateState:reversedDepth];
            if (!_state) return VK_ERROR_INITIALIZATION_FAILED;
            recreated = YES;
        }
        GarnetFSR3State *state = _state;
        const bool effectiveReset = frame.reset || recreated;
        const GarnetFXFrameExtra extraCopy = extra ? *extra : (GarnetFXFrameExtra){0};
        VkResult result = [commandBuffer rdna4EncodeFX:bindings count:count fence:fence history:state->history owner:state
            record:^VkResult(VkCommandBuffer command, const garnet_fx_image_t *images, garnet_fx_submission_t *submission) {
                if (state->providedEffect) {
                    const BOOL isV2 = state->provider && state->provider->abi_version >= GARNET_FX_PROVIDER_ABI_VERSION_2;
                    garnet_fx_frame_t provided = {
                        .color = images[0], .depth = images[1], .motion = images[2], .output = images[3],
                        .input_content_extent = frame.render_size,
                        .jitter_x = frame.jitter.x, .jitter_y = frame.jitter.y,
                        .motion_scale_x = frame.motion_scale.x, .motion_scale_y = frame.motion_scale.y,
                        .pre_exposure = preExposure,
                        .delta_time_seconds = frame.time_delta_ms / 1000.0f,
                        .ui_already_composited = frame.ui_already_composited,
                        .reset = effectiveReset,
                    };
                    if (_kind == GarnetFXEffectFrameInterpolator) {
                        provided.previous_color = images[4];
                        provided.ui = images[5];
                    } else if (_kind == GarnetFXEffectTemporalDenoisedScaler) {
                        provided.reactive_mask = images[4];
                        provided.exposure = images[5];
                        provided.diffuse_albedo = images[6];
                        provided.specular_albedo = images[7];
                        provided.normal = images[8];
                        provided.roughness = images[9];
                        provided.specular_hit_distance = images[10];
                        provided.denoise_strength_mask = images[11];
                        provided.transparency_overlay = images[12];
                    } else {
                        provided.reactive_mask = images[4];
                        provided.exposure = images[5];
                    }
                    memcpy(provided.view_to_clip, extraCopy.view_to_clip, sizeof(provided.view_to_clip));
                    memcpy(provided.world_to_view, extraCopy.world_to_view, sizeof(provided.world_to_view));
                    if (isV2) {
                        provided.struct_size = (uint32_t)sizeof(provided);
                        provided.dispatch_flags = extraCopy.dispatch_flags;
                        provided.frame_id = extraCopy.frame_id;
                        provided.near_plane = frame.near_plane;
                        provided.far_plane = frame.far_plane;
                        provided.vertical_fov_radians = frame.vertical_fov;
                        provided.aspect_ratio = extraCopy.aspect_ratio;
                        provided.view_space_to_meters = extraCopy.view_space_to_meters > 0.0f
                            ? extraCopy.view_space_to_meters : 1.0f;
                        provided.sharpness = extraCopy.sharpness;
                        provided.enable_sharpening = extraCopy.enable_sharpening;
                        provided.interpolation_rect = extraCopy.interpolation_rect.extent.width
                            ? extraCopy.interpolation_rect
                            : (VkRect2D){{0, 0}, images[3].extent};
                    }
                    return state->encodeProvided(state->providedEffect, command, &provided, submission);
                }
#ifdef GARNET_BUILTIN_FSR3
                garnet_fsr3_frame parameters = frame;
                parameters.reset = effectiveReset;
                parameters.color = images[0];
                parameters.depth = images[1];
                parameters.motion = images[2];
                parameters.output = images[3];
                const garnet_fsr3_encode_info info = {command, (__bridge void *)commandBuffer, garnet_fsr3_alloc_set, garnet_fsr3_upload};
                if (state->interpolator) {
                    parameters.ui = images[5];
                    return garnet_fsr3_framegen_encode(state->interpolator, &info, &parameters, &images[4]);
                }
                if (state->denoised) {
                    garnet_fsr3_denoise_inputs denoise = {
                        .normal = images[8],
                        .denoise_strength_mask = images[11],
                        .transparency_overlay = images[12],
                        .diffuse_albedo = images[6],
                        .specular_albedo = images[7],
                        .roughness = images[9],
                        .specular_hit_distance = images[10],
                        .reversed_depth = (bool)reversedDepth,
                    };
                    memcpy(denoise.view_to_clip, extraCopy.view_to_clip, sizeof(denoise.view_to_clip));
                    memcpy(denoise.world_to_view, extraCopy.world_to_view, sizeof(denoise.world_to_view));
                    return garnet_fsr3_denoised_encode(state->denoised, &info, &parameters, &images[4], &images[5],
                                                       &denoise, preExposure);
                }
                return garnet_fsr3_upscaler_encode(state->scaler, &info, &parameters, &images[4], &images[5], preExposure);
#else
                return VK_ERROR_FEATURE_NOT_PRESENT;
#endif
            }];
        if (result != VK_SUCCESS) _state = nil;
        return result;
    }
}
@end
