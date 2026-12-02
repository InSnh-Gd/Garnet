#include "garnet_fsr3_backend.h"

#include <upscalers/fsr3/include/ffx_fsr3upscaler.h>

#include <cstddef>
#include <memory>

struct garnet_fsr3_upscaler {
    garnet_fsr3_effect_config config;
    garnet_fsr3_backend *backend;
    alignas(std::max_align_t) FfxFsr3UpscalerContext sdk;
    FfxApiResource depth{}, motion{}, reconstructed{};
    bool created = false;

    ~garnet_fsr3_upscaler() {
        if (created) ffxFsr3UpscalerContextDestroy(&sdk);
        garnet_fsr3_backend_destroy(backend);
    }
};

garnet_fsr3_upscaler *garnet_fsr3_upscaler_create(const garnet_fx_vk_host_t *host, const garnet_fsr3_shader_source *source,
                                                 const garnet_fsr3_effect_config *descriptor) {
    const auto &config = *descriptor;
    if (!garnet_fsr3_contains(config.display, config.max_render)) return nullptr;
    auto effect = std::unique_ptr<garnet_fsr3_upscaler>(new (std::nothrow) garnet_fsr3_upscaler);
    if (!effect) return nullptr;
    effect->config = config;
    effect->backend = garnet_fsr3_backend_create(*host, *source, 0);
    if (!effect->backend) return nullptr;

    FfxFsr3UpscalerContextDescription desc{};
    desc.backendInterface = garnet_fsr3_backend_interface(effect->backend);
    desc.maxRenderSize = {config.max_render.width, config.max_render.height};
    desc.maxUpscaleSize = {config.display.width, config.display.height};
    desc.flags = FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION;
    if (config.reversed_depth) desc.flags |= FFX_FSR3UPSCALER_ENABLE_DEPTH_INVERTED;
    if (config.hdr) desc.flags |= FFX_FSR3UPSCALER_ENABLE_HIGH_DYNAMIC_RANGE;
    if (config.auto_exposure) desc.flags |= FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE;
    if (ffxFsr3UpscalerContextCreate(&effect->sdk, &desc) != FFX_OK) return nullptr;
    effect->created = true;

    FfxFsr3UpscalerSharedResourceDescriptions shared{};
    if (ffxFsr3UpscalerGetSharedResourceDescriptions(&effect->sdk, &shared) != FFX_OK ||
        garnet_fsr3_create_shared(effect->backend, shared.dilatedDepth, effect->depth) != VK_SUCCESS ||
        garnet_fsr3_create_shared(effect->backend, shared.dilatedMotionVectors, effect->motion) != VK_SUCCESS ||
        garnet_fsr3_create_shared(effect->backend, shared.reconstructedPrevNearestDepth, effect->reconstructed) != VK_SUCCESS)
        return nullptr;
    return effect.release();
}

void garnet_fsr3_upscaler_destroy(garnet_fsr3_upscaler *effect) { delete effect; }

VkResult garnet_fsr3_upscaler_encode(garnet_fsr3_upscaler *effect, const garnet_fsr3_encode_info *recording,
                                    const garnet_fsr3_frame *params, const garnet_fx_image_t *mask,
                                    const garnet_fx_image_t *exposure_texture, float pre_exposure) {
    const auto &encode = *recording;
    const auto &frame = *params;
    const auto &reactive = *mask;
    const auto &exposure = *exposure_texture;
    if (!garnet_fsr3_valid_frame(effect->config, frame) || !garnet_fsr3_image_covers(frame.color, frame.render_size) ||
        (reactive.image && !garnet_fsr3_image_covers(reactive, frame.render_size)) ||
        (exposure.image && (effect->config.auto_exposure || exposure.extent.width != 1 || exposure.extent.height != 1)) ||
        !std::isfinite(pre_exposure) || pre_exposure <= 0)
        return VK_ERROR_INITIALIZATION_FAILED;
    FfxFsr3UpscalerDispatchDescription dispatch{};
    dispatch.commandList = encode.command;
    dispatch.color = garnet_fsr3_import(frame.color, false);
    dispatch.depth = garnet_fsr3_import(frame.depth, false);
    dispatch.motionVectors = garnet_fsr3_import(frame.motion, false);
    dispatch.output = garnet_fsr3_import(frame.output, true);
    dispatch.reactive = garnet_fsr3_import(reactive, false);
    dispatch.exposure = garnet_fsr3_import(exposure, false);
    dispatch.dilatedDepth = effect->depth;
    dispatch.dilatedMotionVectors = effect->motion;
    dispatch.reconstructedPrevNearestDepth = effect->reconstructed;
    dispatch.renderSize = {frame.render_size.width, frame.render_size.height};
    dispatch.upscaleSize = {effect->config.display.width, effect->config.display.height};
    dispatch.jitterOffset = {frame.jitter.x, frame.jitter.y};
    dispatch.motionVectorScale = {frame.motion_scale.x, frame.motion_scale.y};
    dispatch.frameTimeDelta = frame.time_delta_ms;
    dispatch.cameraNear = frame.near_plane;
    dispatch.cameraFar = frame.far_plane;
    dispatch.cameraFovAngleVertical = frame.vertical_fov;
    dispatch.viewSpaceToMetersFactor = 1.0f;
    dispatch.preExposure = pre_exposure;
    dispatch.enableSharpening = true;
    dispatch.sharpness = 0.25f;
    dispatch.reset = frame.reset;
    garnet_fsr3_begin_encode(effect->backend, encode);
    return garnet_fsr3_finish_encode(effect->backend, ffxFsr3UpscalerContextDispatch(&effect->sdk, &dispatch));
}
