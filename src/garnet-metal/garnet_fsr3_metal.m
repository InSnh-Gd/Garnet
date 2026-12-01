#include "garnet_metal_internal.h"
#include "garnet_fsr3_metal.h"
#include "../garnet-fx/garnet_fx_loader.h"

typedef struct { const char *path; const char *sha; } GarnetFSR3Module;
#include "garnet_fsr3_manifest.inc"

static const GarnetFSR3Module *garnet_fsr3_module(const char *path) {
    for (NSUInteger index = 0; index < sizeof garnet_fsr3_modules / sizeof *garnet_fsr3_modules; ++index)
        if (!strcmp(garnet_fsr3_modules[index].path, path)) return &garnet_fsr3_modules[index];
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

static garnet_fx_vk_host_t garnet_fsr4_host;

static const garnet_fx_provider_t *garnet_fsr4_provider(void) {
    const rdna4g_metalfx_mode mode = rdna4g_metalfx_route(
        rdna4_is_ws(), getenv("GARNET_METALFX_BACKEND"), getenv("GARNET_METALFX_FRAMEGEN"));
    if (mode != RDNA4G_METALFX_AUTO && mode != RDNA4G_METALFX_FSR4) return NULL;
    const char *path = getenv("GARNET_FSR4_PROVIDER_PATH");
    if (!path || !path[0] || !rdna4_radv_open(NULL)) return NULL;
    const rdna4dc_matrix_caps *matrix = rdna4_metal3_caps().matrix;
    if (!matrix || !(matrix->types & RDNA4DC_MATRIX_FP8)) return NULL;
    static garnet_fx_loaded_provider_t loaded;
    static VkCooperativeMatrixPropertiesKHR rows[RDNA4DC_MATRIX_MAX_ROWS];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        const VkComponentTypeKHR components[] = {VK_COMPONENT_TYPE_FLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT32_KHR,
            VK_COMPONENT_TYPE_BFLOAT16_KHR, VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT,
            VK_COMPONENT_TYPE_SINT8_KHR, VK_COMPONENT_TYPE_UINT8_KHR, VK_COMPONENT_TYPE_SINT32_KHR, VK_COMPONENT_TYPE_UINT32_KHR};
        for (size_t index = 0; index < matrix->count; ++index) {
            const rdna4dc_matrix_row *row = &matrix->rows[index];
            rows[index] = (VkCooperativeMatrixPropertiesKHR){
                .sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR,
                .MSize = row->m_size, .NSize = row->n_size, .KSize = row->k_size,
                .AType = components[__builtin_ctz(row->a_type)], .BType = components[__builtin_ctz(row->b_type)],
                .CType = components[__builtin_ctz(row->c_type)], .ResultType = components[__builtin_ctz(row->result_type)],
                .saturatingAccumulation = row->saturating, .scope = VK_SCOPE_SUBGROUP_KHR};
        }
        garnet_fsr4_host = (garnet_fx_vk_host_t){.abi_version = GARNET_FX_PROVIDER_ABI_VERSION,
            .struct_size = sizeof(garnet_fsr4_host), .instance = RDNA4R.inst, .physical_device = RDNA4R.pd,
            .device = RDNA4R.dev, .queue = RDNA4R.q, .queue_family = RDNA4R.qfi,
            .get_instance_proc_addr = rdna4_gipa, .get_device_proc_addr = vkGetDeviceProcAddr,
            .matrix_count = (uint32_t)matrix->count, .matrix_rows = rows};
        (void)garnet_fx_provider_load(&garnet_fsr4_host, &loaded);
    });
    return loaded.handle ? &loaded.ops : NULL;
}

GARNET_INTERNAL BOOL garnet_fx_available(BOOL interpolation) {
    const garnet_fx_provider_t *provider = garnet_fsr4_provider();
    return (provider && (interpolation ? provider->create_frame_interpolator : provider->create_temporal_upscaler)) ||
        garnet_fsr3_available(interpolation);
}

@interface GarnetFSR3State : NSObject {
@public
    garnet_fsr3_upscaler *scaler;
    garnet_fsr3_framegen *interpolator;
    BOOL reversedDepth;
    int assetRoot;
    RDNA4Fence *history;
    void *providedEffect;
    garnet_fx_encode_fn encodeProvided;
    void (*destroyProvided)(void *);
}
@end

@implementation GarnetFSR3State
- (instancetype)init {
    if ((self = [super init])) assetRoot = -1;
    return self;
}
- (void)dealloc {
    if (providedEffect) destroyProvided(providedEffect);
    garnet_fsr3_upscaler_destroy(scaler);
    garnet_fsr3_framegen_destroy(interpolator);
    if (assetRoot >= 0) close(assetRoot);
}
@end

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

@implementation GarnetFSR3Context {
    id<MTLDevice> _device;
    garnet_fsr3_effect_config _config;
    garnet_fx_effect_desc_t _descriptor;
    BOOL _interpolation;
    GarnetFSR3State *_state;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device config:(garnet_fsr3_effect_config)config
                     descriptor:(garnet_fx_effect_desc_t)descriptor interpolation:(BOOL)interpolation {
    if (!(self = [super init])) return nil;
    _device = device;
    _config = config;
    _descriptor = descriptor;
    _interpolation = interpolation;
    _state = [self rdna4CreateState:config.reversed_depth];
    return _state ? self : nil;
}

- (GarnetFSR3State *)rdna4CreateState:(BOOL)reversedDepth {
    GarnetFSR3State *state = [GarnetFSR3State new];
    if (!state) return nil;
    state->history = [[RDNA4Fence alloc] initWithDevice:_device];
    if (!state->history) return nil;
    state->reversedDepth = reversedDepth;
    const garnet_fx_provider_t *provider = garnet_fsr4_provider();
    if (provider) {
        garnet_fx_create_fn create = _interpolation ? provider->create_frame_interpolator : provider->create_temporal_upscaler;
        _descriptor.reversed_depth = reversedDepth;
        if (create && (state->providedEffect = create(&garnet_fsr4_host, &_descriptor))) {
            state->encodeProvided = _interpolation ? provider->encode_frame_interpolator : provider->encode_temporal_upscaler;
            state->destroyProvided = provider->destroy;
            return state;
        }
    }
    if (!garnet_fsr3_available(_interpolation)) return nil;
    state->assetRoot = open(garnet_fsr3_resource_path().fileSystemRepresentation, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY);
    if (state->assetRoot < 0) return nil;
    const garnet_fx_vk_host_t host = {.instance = RDNA4R.inst, .physical_device = RDNA4R.pd, .device = RDNA4R.dev,
        .get_instance_proc_addr = rdna4_gipa, .get_device_proc_addr = vkGetDeviceProcAddr};
    const garnet_fsr3_shader_source shaders = {&state->assetRoot, garnet_fsr3_load, rdna4_verbose_log() ? garnet_fsr3_recorded : NULL};
    _config.reversed_depth = reversedDepth;
    if (_interpolation) {
        state->interpolator = garnet_fsr3_framegen_create(&host, &shaders, &_config, RDNA4R.fsrSearchWave, VK_FORMAT_R16G16B16A16_SFLOAT);
        if (!state->interpolator) return nil;
    } else {
        state->scaler = garnet_fsr3_upscaler_create(&host, &shaders, &_config);
        if (!state->scaler) return nil;
    }
    RDNA4LOG("FSR 3.1 SDK %s DXC %s", GARNET_FSR3_SDK, GARNET_FSR3_DXC);
    return state;
}

- (VkResult)encode:(RDNA4CommandBuffer *)commandBuffer bindings:(const GarnetFXImageBinding *)bindings
             fence:(id<MTLFence>)fence frame:(garnet_fsr3_frame)frame reversedDepth:(BOOL)reversedDepth preExposure:(float)preExposure {
    @synchronized (self) {
        RDNA4FenceCheckpoint *checkpoint = _state ? [_state->history rdna4WaitCheckpoint] : nil;
        if (checkpoint && atomic_load_explicit(&checkpoint->state, memory_order_acquire) == RDNA4FenceCheckpointFailed)
            _state = nil;
        if (!_state || _state->reversedDepth != reversedDepth) {
            _state = [self rdna4CreateState:reversedDepth];
            if (!_state) return VK_ERROR_INITIALIZATION_FAILED;
        }
        GarnetFSR3State *state = _state;
        VkResult result = [commandBuffer rdna4EncodeFX:bindings count:6 fence:fence history:state->history owner:state
            record:^VkResult(VkCommandBuffer command, const garnet_fx_image_t *images, garnet_fx_submission_t *submission) {
                if (state->providedEffect) {
                    garnet_fx_frame_t provided = {.color = images[0], .depth = images[1], .motion = images[2], .output = images[3],
                        .input_content_extent = frame.render_size, .jitter_x = frame.jitter.x, .jitter_y = frame.jitter.y,
                        .motion_scale_x = frame.motion_scale.x, .motion_scale_y = frame.motion_scale.y,
                        .pre_exposure = preExposure, .delta_time_seconds = frame.time_delta_ms / 1000.0f,
                        .ui_already_composited = frame.ui_already_composited, .reset = frame.reset};
                    if (_interpolation) { provided.previous_color = images[4]; provided.ui = images[5]; }
                    else { provided.reactive_mask = images[4]; provided.exposure = images[5]; }
                    return state->encodeProvided(state->providedEffect, command, &provided, submission);
                }
                garnet_fsr3_frame parameters = frame;
                parameters.color = images[0];
                parameters.depth = images[1];
                parameters.motion = images[2];
                parameters.output = images[3];
                const garnet_fsr3_encode_info info = {command, (__bridge void *)commandBuffer, garnet_fsr3_alloc_set, garnet_fsr3_upload};
                if (state->interpolator) {
                    parameters.ui = images[5];
                    return garnet_fsr3_framegen_encode(state->interpolator, &info, &parameters, &images[4]);
                }
                return garnet_fsr3_upscaler_encode(state->scaler, &info, &parameters, &images[4], &images[5], preExposure);
            }];
        if (result != VK_SUCCESS) _state = nil;
        return result;
    }
}
@end
