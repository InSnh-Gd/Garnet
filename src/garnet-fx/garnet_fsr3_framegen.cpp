#include "garnet_fsr3_backend.h"

#include <framegeneration/fsr3/include/ffx_frameinterpolation.h>

#include <cstddef>
#include <memory>

static constexpr char overlay_path[] = "garnet/frame-ui.spv";

struct garnet_fsr3_framegen {
    garnet_fsr3_effect_config config;
    garnet_fsr3_backend *backend;
    VkFormat color_format;
    garnet_fsr3_shader_source shaders;
    garnet_fsr3_kernel *overlay = nullptr;
    alignas(std::max_align_t) FfxFrameInterpolationContext interpolation;
    alignas(std::max_align_t) FfxOpticalflowContext flow;
    FfxApiResource depth{}, motion{}, reconstructed{}, vectors{}, scene_change{};
    uint64_t frame_id = 0;
    bool interpolation_created = false, flow_created = false;

    ~garnet_fsr3_framegen() {
        garnet_fsr3_kernel_destroy(overlay);
        if (interpolation_created) ffxFrameInterpolationContextDestroy(&interpolation);
        if (flow_created) ffxOpticalflowContextDestroy(&flow);
        garnet_fsr3_backend_destroy(backend);
    }
};

garnet_fsr3_framegen *garnet_fsr3_framegen_create(const garnet_fx_vk_host_t *host, const garnet_fsr3_shader_source *source,
                                                 const garnet_fsr3_effect_config *descriptor, uint32_t search_wave,
                                                 VkFormat color_format) {
    const auto &config = *descriptor;
    if (!garnet_fsr3_contains(config.display, config.max_render) || config.display.width < 64 || config.display.height < 64 ||
        (search_wave != 32 && search_wave != 64) || color_format != VK_FORMAT_R16G16B16A16_SFLOAT)
        return nullptr;
    auto effect = std::unique_ptr<garnet_fsr3_framegen>(new (std::nothrow) garnet_fsr3_framegen);
    if (!effect) return nullptr;
    effect->config = config;
    effect->color_format = color_format;
    effect->shaders = *source;
    effect->backend = garnet_fsr3_backend_create(*host, *source, search_wave);
    if (!effect->backend) return nullptr;

    size_t bytes = GARNET_FSR3_MAX_MODULE_BYTES;
    const std::unique_ptr<uint32_t[]> code(new (std::nothrow) uint32_t[bytes / sizeof(uint32_t)]);
    if (!code || source->load_verified(source->context, overlay_path, code.get(), &bytes) != VK_SUCCESS ||
        garnet_fsr3_kernel_create(host, code.get(), bytes, 0, false, &effect->overlay) != VK_SUCCESS)
        return nullptr;

    FfxOpticalflowContextDescription flow{};
    flow.backendInterface = garnet_fsr3_backend_interface(effect->backend);
    flow.resolution = {config.display.width, config.display.height};
    if (ffxOpticalflowContextCreate(&effect->flow, &flow) != FFX_OK) return nullptr;
    effect->flow_created = true;

    FfxFrameInterpolationContextDescription interpolation{};
    interpolation.backendInterface = flow.backendInterface;
    interpolation.maxRenderSize = {config.max_render.width, config.max_render.height};
    interpolation.displaySize = flow.resolution;
    interpolation.backBufferFormat = interpolation.previousInterpolationSourceFormat = FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    if (config.reversed_depth) interpolation.flags |= FFX_FRAMEINTERPOLATION_ENABLE_DEPTH_INVERTED;
    if (config.hdr) interpolation.flags |= FFX_FRAMEINTERPOLATION_ENABLE_HDR_COLOR_INPUT;
    if (ffxFrameInterpolationContextCreate(&effect->interpolation, &interpolation) != FFX_OK) return nullptr;
    effect->interpolation_created = true;

    FfxFrameInterpolationSharedResourceDescriptions images{};
    FfxOpticalflowSharedResourceDescriptions optical{};
    if (ffxFrameInterpolationGetSharedResourceDescriptions(&effect->interpolation, &images) != FFX_OK ||
        ffxOpticalflowGetSharedResourceDescriptions(&effect->flow, &optical) != FFX_OK ||
        garnet_fsr3_create_shared(effect->backend, images.dilatedDepth, effect->depth) != VK_SUCCESS ||
        garnet_fsr3_create_shared(effect->backend, images.dilatedMotionVectors, effect->motion) != VK_SUCCESS ||
        garnet_fsr3_create_shared(effect->backend, images.reconstructedPrevNearestDepth, effect->reconstructed) != VK_SUCCESS ||
        garnet_fsr3_create_shared(effect->backend, optical.opticalFlowVector, effect->vectors) != VK_SUCCESS ||
        garnet_fsr3_create_shared(effect->backend, optical.opticalFlowSCD, effect->scene_change) != VK_SUCCESS)
        return nullptr;
    return effect.release();
}

void garnet_fsr3_framegen_destroy(garnet_fsr3_framegen *effect) { delete effect; }

VkResult garnet_fsr3_framegen_encode(garnet_fsr3_framegen *effect, const garnet_fsr3_encode_info *recording,
                                    const garnet_fsr3_frame *params, const garnet_fx_image_t *previous_frame) {
    const auto &encode = *recording;
    const auto &frame = *params;
    const auto &previous = *previous_frame;
    const auto display = effect->config.display;
    if (!garnet_fsr3_valid_frame(effect->config, frame) || !garnet_fsr3_image_covers(frame.color, display) ||
        !garnet_fsr3_image_covers(previous, display) || frame.color.format != effect->color_format ||
        previous.format != effect->color_format || frame.color.extent.width != display.width ||
        frame.color.extent.height != display.height || previous.extent.width != display.width || previous.extent.height != display.height)
        return VK_ERROR_INITIALIZATION_FAILED;
    if ((frame.ui_already_composited && !frame.ui.image) ||
        (frame.ui.image && (!garnet_fsr3_image_covers(frame.ui, display) || frame.ui.image == frame.output.image ||
        frame.ui.extent.width != display.width || frame.ui.extent.height != display.height ||
        frame.output.extent.width != display.width || frame.output.extent.height != display.height)))
        return VK_ERROR_INITIALIZATION_FAILED;

    FfxFrameInterpolationPrepareDescription prepare{};
    prepare.commandList = encode.command;
    prepare.renderSize = {frame.render_size.width, frame.render_size.height};
    prepare.jitterOffset = {frame.jitter.x, frame.jitter.y};
    prepare.motionVectorScale = {frame.motion_scale.x, frame.motion_scale.y};
    prepare.frameTimeDelta = frame.time_delta_ms;
    prepare.cameraNear = frame.near_plane;
    prepare.cameraFar = frame.far_plane;
    prepare.cameraFovAngleVertical = frame.vertical_fov;
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.frameID = effect->frame_id;
    prepare.depth = garnet_fsr3_import(frame.depth, false);
    prepare.motionVectors = garnet_fsr3_import(frame.motion, false);
    prepare.dilatedDepth = effect->depth;
    prepare.dilatedMotionVectors = effect->motion;
    prepare.reconstructedPrevDepth = effect->reconstructed;

    const auto transfer = effect->config.hdr ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB : FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    FfxOpticalflowDispatchDescription flow{};
    flow.commandList = encode.command;
    flow.color = garnet_fsr3_import(frame.color, false);
    flow.previousColor = garnet_fsr3_import(previous, false);
    flow.opticalFlowVector = effect->vectors;
    flow.opticalFlowSCD = effect->scene_change;
    flow.reset = frame.reset || !effect->frame_id;
    flow.backbufferTransferFunction = transfer;

    FfxFrameInterpolationDispatchDescription interpolation{};
    interpolation.commandList = encode.command;
    interpolation.renderSize = prepare.renderSize;
    interpolation.displaySize = {display.width, display.height};
    interpolation.currentBackBuffer = flow.color;
    if (frame.ui_already_composited) {
        interpolation.currentBackBuffer = garnet_fsr3_import(frame.ui, false);
        interpolation.currentBackBuffer_HUDLess = flow.color;
    }
    interpolation.previousInterpolationSource = flow.previousColor;
    interpolation.output = garnet_fsr3_import(frame.output, true);
    interpolation.interpolationRect.width = display.width;
    interpolation.interpolationRect.height = display.height;
    interpolation.opticalFlowVector = effect->vectors;
    interpolation.opticalFlowSceneChangeDetection = effect->scene_change;
    interpolation.opticalFlowBufferSize = {effect->vectors.description.width, effect->vectors.description.height};
    interpolation.opticalFlowScale = {1.0f / display.width, 1.0f / display.height};
    interpolation.opticalFlowBlockSize = 8;
    interpolation.cameraNear = prepare.cameraNear;
    interpolation.cameraFar = prepare.cameraFar;
    interpolation.cameraFovAngleVertical = prepare.cameraFovAngleVertical;
    interpolation.viewSpaceToMetersFactor = prepare.viewSpaceToMetersFactor;
    interpolation.frameTimeDelta = frame.time_delta_ms;
    interpolation.reset = flow.reset;
    interpolation.backBufferTransferFunction = transfer;
    interpolation.frameID = prepare.frameID;
    interpolation.dilatedDepth = effect->depth;
    interpolation.dilatedMotionVectors = effect->motion;
    interpolation.reconstructedPrevDepth = effect->reconstructed;

    garnet_fsr3_begin_encode(effect->backend, encode);
    FfxErrorCode result = ffxFrameInterpolationPrepare(&effect->interpolation, &prepare);
    if (result == FFX_OK) result = ffxOpticalflowContextDispatch(&effect->flow, &flow);
    if (result == FFX_OK) result = ffxFrameInterpolationDispatch(&effect->interpolation, &interpolation);
    VkResult recorded = garnet_fsr3_finish_encode(effect->backend, result);
    if (recorded == VK_SUCCESS && frame.ui.image && !frame.ui_already_composited) {
        garnet_fsr3_argument arguments[2]{};
        arguments[0].type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        arguments[0].image = frame.ui;
        arguments[1].type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        arguments[1].image = frame.output;
        const auto *size = garnet_fsr3_kernel_layout(effect->overlay)->local_size;
        const uint32_t groups[] = {1 + (display.width - 1) / size[0], 1 + (display.height - 1) / size[1], 1};
        recorded = garnet_fsr3_record(effect->overlay, encode.command, arguments, 2, groups, encode.allocate_set, encode.context);
        if (recorded == VK_SUCCESS && effect->shaders.recorded) effect->shaders.recorded(effect->shaders.context, overlay_path);
    }
    if (recorded == VK_SUCCESS) ++effect->frame_id;
    return recorded;
}
