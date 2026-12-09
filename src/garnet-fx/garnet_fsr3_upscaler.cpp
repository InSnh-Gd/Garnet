#include "garnet_fsr3_backend.h"
#include "garnet_fx_denoised.h"
#include "garnet_spatial_denoise_spv.h"
#include "garnet_temporal_denoise_spv.h"

#include <cstdlib>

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

#define DENOISE_DEVICE_PROCS(X) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkBindImageMemory) \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkAllocateMemory) X(vkFreeMemory) \
    X(vkCreateSampler) X(vkDestroySampler) X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) \
    X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateComputePipelines) X(vkDestroyPipeline) X(vkUpdateDescriptorSets) \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdDispatch) X(vkCmdPipelineBarrier)

namespace {

struct denoise_image {
    garnet_fx_image_t image{};
    VkDeviceMemory memory{};
};

}  // namespace

struct garnet_fsr3_denoised_upscaler {
    garnet_fsr3_effect_config config{};
    VkDevice device{};
    VkPhysicalDeviceMemoryProperties memory_props{};
#define DECLARE_PROC(name) PFN_##name name{};
    DENOISE_DEVICE_PROCS(DECLARE_PROC)
#undef DECLARE_PROC
    denoise_image history[2]{};
    denoise_image geom[2]{};
    denoise_image spatial_out{};
    VkSampler linear_sampler{};
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout pipeline_layout{};
    VkPipeline pipeline{};
    VkDescriptorSetLayout spatial_set_layout{};
    VkPipelineLayout spatial_pipeline_layout{};
    VkPipeline spatial_pipeline{};
    garnet_fsr3_upscaler *upscaler{};
    uint32_t parity = 0u;
    garnet_fx_denoise_quality_t quality = GARNET_FX_DENOISE_QUALITY_TEMPORAL;
    bool images_initialized = false;
    bool has_history = false;
    VkExtent2D prev_render_size{};

    ~garnet_fsr3_denoised_upscaler() {
        garnet_fsr3_upscaler_destroy(upscaler);
        if (spatial_pipeline && vkDestroyPipeline) vkDestroyPipeline(device, spatial_pipeline, nullptr);
        if (spatial_pipeline_layout && vkDestroyPipelineLayout) vkDestroyPipelineLayout(device, spatial_pipeline_layout, nullptr);
        if (spatial_set_layout && vkDestroyDescriptorSetLayout) vkDestroyDescriptorSetLayout(device, spatial_set_layout, nullptr);
        if (pipeline && vkDestroyPipeline) vkDestroyPipeline(device, pipeline, nullptr);
        if (pipeline_layout && vkDestroyPipelineLayout) vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
        if (set_layout && vkDestroyDescriptorSetLayout) vkDestroyDescriptorSetLayout(device, set_layout, nullptr);
        if (linear_sampler && vkDestroySampler) vkDestroySampler(device, linear_sampler, nullptr);
        release_image(spatial_out);
        for (int i = 0; i < 2; ++i) {
            release_image(history[i]);
            release_image(geom[i]);
        }
    }

    void release_image(denoise_image &slot) {
        if (slot.image.view && vkDestroyImageView) vkDestroyImageView(device, slot.image.view, nullptr);
        if (slot.image.image && vkDestroyImage) vkDestroyImage(device, slot.image.image, nullptr);
        if (slot.memory && vkFreeMemory) vkFreeMemory(device, slot.memory, nullptr);
        slot = {};
    }

    VkResult alloc_device_memory(const VkMemoryRequirements &req, VkDeviceMemory *out) const {
        for (uint32_t i = 0; i < memory_props.memoryTypeCount; ++i) {
            if (!(req.memoryTypeBits & (1u << i)) ||
                !(memory_props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT))
                continue;
            VkMemoryAllocateInfo info{};
            info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            info.allocationSize = req.size;
            info.memoryTypeIndex = i;
            return vkAllocateMemory(device, &info, nullptr, out);
        }
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }

    VkResult create_image(VkFormat format, VkExtent2D extent, denoise_image &out) {
        VkImageCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {extent.width, extent.height, 1u};
        info.mipLevels = 1u;
        info.arrayLayers = 1u;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkResult res = vkCreateImage(device, &info, nullptr, &out.image.image);
        if (res != VK_SUCCESS) return res;
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, out.image.image, &req);
        res = alloc_device_memory(req, &out.memory);
        if (res != VK_SUCCESS) return res;
        res = vkBindImageMemory(device, out.image.image, out.memory, 0);
        if (res != VK_SUCCESS) return res;
        VkImageViewCreateInfo view{};
        view.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        view.image = out.image.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        res = vkCreateImageView(device, &view, nullptr, &out.image.view);
        if (res != VK_SUCCESS) return res;
        out.image.format = format;
        out.image.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        out.image.extent = extent;
        return VK_SUCCESS;
    }
};

garnet_fsr3_denoised_upscaler *garnet_fsr3_denoised_create(const garnet_fx_vk_host_t *host,
                                                           const garnet_fsr3_shader_source *source,
                                                           const garnet_fsr3_effect_config *descriptor) {
    if (!host || !source || !descriptor || !host->instance || !host->physical_device || !host->device ||
        !host->get_instance_proc_addr || !host->get_device_proc_addr ||
        !garnet_fsr3_contains(descriptor->display, descriptor->max_render))
        return nullptr;

    auto effect = std::unique_ptr<garnet_fsr3_denoised_upscaler>(new (std::nothrow) garnet_fsr3_denoised_upscaler);
    if (!effect) return nullptr;
    effect->config = *descriptor;
    effect->device = host->device;

    auto get_memory = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        host->get_instance_proc_addr(host->instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto get_image_props = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(
        host->get_instance_proc_addr(host->instance, "vkGetPhysicalDeviceImageFormatProperties"));
    if (!get_memory || !get_image_props) return nullptr;
    get_memory(host->physical_device, &effect->memory_props);

#define LOAD_PROC(name) \
    effect->name = reinterpret_cast<PFN_##name>(host->get_device_proc_addr(host->device, #name)); \
    if (!effect->name) return nullptr;
    DENOISE_DEVICE_PROCS(LOAD_PROC)
#undef LOAD_PROC

    const VkImageUsageFlags usage =
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const VkFormat internal_formats[2] = {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
    for (VkFormat fmt : internal_formats) {
        VkImageFormatProperties props{};
        if (get_image_props(host->physical_device, fmt, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, usage, 0, &props) !=
                VK_SUCCESS ||
            descriptor->max_render.width > props.maxExtent.width ||
            descriptor->max_render.height > props.maxExtent.height)
            return nullptr;
    }

    for (int i = 0; i < 2; ++i) {
        if (effect->create_image(VK_FORMAT_R16G16B16A16_SFLOAT, descriptor->max_render, effect->history[i]) != VK_SUCCESS ||
            effect->create_image(VK_FORMAT_R32G32B32A32_SFLOAT, descriptor->max_render, effect->geom[i]) != VK_SUCCESS)
            return nullptr;
    }

    VkSamplerCreateInfo sampler{};
    sampler.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    sampler.minFilter = VK_FILTER_LINEAR;
    sampler.magFilter = VK_FILTER_LINEAR;
    sampler.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (effect->vkCreateSampler(effect->device, &sampler, nullptr, &effect->linear_sampler) != VK_SUCCESS)
        return nullptr;

    static constexpr VkDescriptorSetLayoutBinding bindings[11] = {
        {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1u, VK_DESCRIPTOR_TYPE_SAMPLER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dsl{};
    dsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dsl.bindingCount = 11u;
    dsl.pBindings = bindings;
    if (effect->vkCreateDescriptorSetLayout(effect->device, &dsl, nullptr, &effect->set_layout) != VK_SUCCESS)
        return nullptr;

    VkPipelineLayoutCreateInfo pl{};
    pl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pl.setLayoutCount = 1u;
    pl.pSetLayouts = &effect->set_layout;
    if (effect->vkCreatePipelineLayout(effect->device, &pl, nullptr, &effect->pipeline_layout) != VK_SUCCESS)
        return nullptr;

    VkShaderModuleCreateInfo sm{};
    sm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    sm.codeSize = garnet_temporal_denoise_spv_bytes;
    sm.pCode = garnet_temporal_denoise_spv;
    VkShaderModule module = VK_NULL_HANDLE;
    if (effect->vkCreateShaderModule(effect->device, &sm, nullptr, &module) != VK_SUCCESS)
        return nullptr;

    VkComputePipelineCreateInfo pipe{};
    pipe.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pipe.layout = effect->pipeline_layout;
    pipe.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    pipe.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    pipe.stage.module = module;
    pipe.stage.pName = "main";
    const VkResult pipe_res =
        effect->vkCreateComputePipelines(effect->device, VK_NULL_HANDLE, 1u, &pipe, nullptr, &effect->pipeline);
    effect->vkDestroyShaderModule(effect->device, module, nullptr);
    if (pipe_res != VK_SUCCESS) return nullptr;

    effect->quality = garnet_fx_denoised_parse_quality(std::getenv("GARNET_DENOISE_QUALITY"));
    if (effect->quality == GARNET_FX_DENOISE_QUALITY_SPATIAL) {
        if (effect->create_image(VK_FORMAT_R16G16B16A16_SFLOAT, descriptor->max_render, effect->spatial_out) != VK_SUCCESS)
            return nullptr;
        static constexpr VkDescriptorSetLayoutBinding sbindings[11] = {
            {0u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {1u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {2u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {3u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {4u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {5u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {6u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {7u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {8u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {9u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
            {10u, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1u, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        };
        VkDescriptorSetLayoutCreateInfo sdsl{};
        sdsl.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        sdsl.bindingCount = 11u;
        sdsl.pBindings = sbindings;
        if (effect->vkCreateDescriptorSetLayout(effect->device, &sdsl, nullptr, &effect->spatial_set_layout) != VK_SUCCESS)
            return nullptr;
        VkPipelineLayoutCreateInfo spl{};
        spl.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        spl.setLayoutCount = 1u;
        spl.pSetLayouts = &effect->spatial_set_layout;
        if (effect->vkCreatePipelineLayout(effect->device, &spl, nullptr, &effect->spatial_pipeline_layout) != VK_SUCCESS)
            return nullptr;
        VkShaderModuleCreateInfo ssm{};
        ssm.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ssm.codeSize = garnet_spatial_denoise_spv_bytes;
        ssm.pCode = garnet_spatial_denoise_spv;
        VkShaderModule smod = VK_NULL_HANDLE;
        if (effect->vkCreateShaderModule(effect->device, &ssm, nullptr, &smod) != VK_SUCCESS)
            return nullptr;
        VkComputePipelineCreateInfo spipe{};
        spipe.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        spipe.layout = effect->spatial_pipeline_layout;
        spipe.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        spipe.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        spipe.stage.module = smod;
        spipe.stage.pName = "main";
        const VkResult sp_res = effect->vkCreateComputePipelines(
            effect->device, VK_NULL_HANDLE, 1u, &spipe, nullptr, &effect->spatial_pipeline);
        effect->vkDestroyShaderModule(effect->device, smod, nullptr);
        if (sp_res != VK_SUCCESS) return nullptr;
    }

    effect->upscaler = garnet_fsr3_upscaler_create(host, source, descriptor);
    if (!effect->upscaler) return nullptr;
    return effect.release();
}

void garnet_fsr3_denoised_destroy(garnet_fsr3_denoised_upscaler *effect) { delete effect; }

VkResult garnet_fsr3_denoised_encode(garnet_fsr3_denoised_upscaler *effect,
                                     const garnet_fsr3_encode_info *recording,
                                     const garnet_fsr3_frame *params,
                                     const garnet_fx_image_t *reactive,
                                     const garnet_fx_image_t *exposure,
                                     const garnet_fsr3_denoise_inputs *denoise,
                                     float pre_exposure) {
    if (!effect || !recording || !params || !reactive || !exposure || !denoise ||
        !recording->command || !recording->allocate_set || !recording->upload)
        return VK_ERROR_INITIALIZATION_FAILED;
    const auto &frame = *params;
    if (!garnet_fsr3_valid_frame(effect->config, frame) ||
        !garnet_fsr3_image_covers(frame.color, frame.render_size) ||
        (reactive->image && !garnet_fsr3_image_covers(*reactive, frame.render_size)) ||
        (exposure->image && (effect->config.auto_exposure || exposure->extent.width != 1 || exposure->extent.height != 1)) ||
        (denoise->normal.image && !garnet_fsr3_image_covers(denoise->normal, frame.render_size)) ||
        (denoise->denoise_strength_mask.image &&
         !garnet_fsr3_image_covers(denoise->denoise_strength_mask, frame.render_size)) ||
        !std::isfinite(pre_exposure) || pre_exposure <= 0.0f)
        return VK_ERROR_INITIALIZATION_FAILED;

    const bool effective_reset = frame.reset || !effect->has_history;
    const uint32_t read_idx = effect->parity;
    const uint32_t write_idx = effect->parity ^ 1u;
    const bool has_normal = denoise->normal.image && denoise->normal.view;
    const bool has_mask = denoise->denoise_strength_mask.image && denoise->denoise_strength_mask.view;

    garnet_fx_temporal_denoise_ubo_t ubo{};
    garnet_fx_denoised_fill_ubo(&ubo, frame.render_size, effect->prev_render_size, effect->config.max_render,
                                frame.motion_scale.x, frame.motion_scale.y, frame.jitter.x, frame.jitter.y,
                                pre_exposure, denoise->view_to_clip, denoise->world_to_view, effective_reset,
                                denoise->reversed_depth, has_normal,
                                has_normal ? denoise->normal.format : VK_FORMAT_UNDEFINED, has_mask);

    VkDescriptorBufferInfo ubo_info{};
    VkResult res = recording->upload(recording->context, &ubo, sizeof(ubo), &ubo_info);
    if (res != VK_SUCCESS) return res;

    VkDescriptorSet set = recording->allocate_set(recording->context, effect->set_layout);
    if (!set) return VK_ERROR_OUT_OF_POOL_MEMORY;

    if (!effect->images_initialized) {
        VkImageMemoryBarrier barriers[5]{};
        VkImage targets[5] = {
            effect->history[0].image.image,
            effect->history[1].image.image,
            effect->geom[0].image.image,
            effect->geom[1].image.image,
            effect->spatial_out.image.image,
        };
        const uint32_t target_count = effect->spatial_out.image.image ? 5u : 4u;
        for (uint32_t i = 0; i < target_count; ++i) {
            barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
            barriers[i].image = targets[i];
            barriers[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        }
        effect->vkCmdPipelineBarrier(recording->command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, target_count, barriers);
        for (int i = 0; i < 2; ++i) {
            effect->history[i].image.layout = VK_IMAGE_LAYOUT_GENERAL;
            effect->geom[i].image.layout = VK_IMAGE_LAYOUT_GENERAL;
        }
        if (effect->spatial_out.image.image) effect->spatial_out.image.layout = VK_IMAGE_LAYOUT_GENERAL;
        effect->images_initialized = true;
    }

    const uint32_t gx = (frame.render_size.width + 7u) / 8u;
    const uint32_t gy = (frame.render_size.height + 7u) / 8u;

    const garnet_fx_image_t *temporal_color_src = &frame.color;
    if (effect->quality == GARNET_FX_DENOISE_QUALITY_SPATIAL && effect->spatial_pipeline) {
        const bool has_diff = denoise->diffuse_albedo.image && denoise->diffuse_albedo.view &&
                              garnet_fsr3_image_covers(denoise->diffuse_albedo, frame.render_size);
        const bool has_spec = denoise->specular_albedo.image && denoise->specular_albedo.view &&
                              garnet_fsr3_image_covers(denoise->specular_albedo, frame.render_size);
        const bool has_rough = denoise->roughness.image && denoise->roughness.view &&
                               garnet_fsr3_image_covers(denoise->roughness, frame.render_size);
        const bool has_hit = denoise->specular_hit_distance.image && denoise->specular_hit_distance.view &&
                             garnet_fsr3_image_covers(denoise->specular_hit_distance, frame.render_size);
        const bool has_ovl = denoise->transparency_overlay.image && denoise->transparency_overlay.view &&
                             garnet_fsr3_image_covers(denoise->transparency_overlay, frame.render_size);

        garnet_fx_spatial_denoise_ubo_t subo{};
        garnet_fx_spatial_denoise_fill_ubo(&subo, frame.render_size, pre_exposure, denoise->view_to_clip,
                                           denoise->reversed_depth, has_diff, has_spec,
                                           has_normal, has_normal ? denoise->normal.format : VK_FORMAT_UNDEFINED,
                                           has_rough, has_hit, has_mask, has_ovl);
        VkDescriptorBufferInfo subo_info{};
        res = recording->upload(recording->context, &subo, sizeof(subo), &subo_info);
        if (res != VK_SUCCESS) return res;
        VkDescriptorSet sset = recording->allocate_set(recording->context, effect->spatial_set_layout);
        if (!sset) return VK_ERROR_OUT_OF_POOL_MEMORY;

        const garnet_fx_image_t &diff_img  = has_diff  ? denoise->diffuse_albedo : frame.color;
        const garnet_fx_image_t &spec_img  = has_spec  ? denoise->specular_albedo : frame.color;
        const garnet_fx_image_t &snorm_img = has_normal ? denoise->normal : effect->geom[read_idx].image;
        const garnet_fx_image_t &rough_img = has_rough ? denoise->roughness : frame.depth;
        const garnet_fx_image_t &hit_img   = has_hit   ? denoise->specular_hit_distance : frame.depth;
        const garnet_fx_image_t &smask_img = has_mask  ? denoise->denoise_strength_mask : frame.depth;
        const garnet_fx_image_t &ovl_img   = has_ovl   ? denoise->transparency_overlay : frame.color;

        VkDescriptorImageInfo simg[10]{
            {VK_NULL_HANDLE, frame.color.view, frame.color.layout},
            {VK_NULL_HANDLE, frame.depth.view, frame.depth.layout},
            {VK_NULL_HANDLE, diff_img.view, diff_img.layout},
            {VK_NULL_HANDLE, spec_img.view, spec_img.layout},
            {VK_NULL_HANDLE, snorm_img.view, snorm_img.layout},
            {VK_NULL_HANDLE, rough_img.view, rough_img.layout},
            {VK_NULL_HANDLE, hit_img.view, hit_img.layout},
            {VK_NULL_HANDLE, smask_img.view, smask_img.layout},
            {VK_NULL_HANDLE, ovl_img.view, ovl_img.layout},
            {VK_NULL_HANDLE, effect->spatial_out.image.view, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet swrites[11]{};
        swrites[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sset, 0u, 0u, 1u,
                      VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &subo_info, nullptr};
        for (uint32_t i = 1u; i <= 9u; ++i) {
            swrites[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sset, i, 0u, 1u,
                          VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &simg[i - 1u], nullptr, nullptr};
        }
        swrites[10] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sset, 10u, 0u, 1u,
                       VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &simg[9], nullptr, nullptr};
        effect->vkUpdateDescriptorSets(effect->device, 11u, swrites, 0u, nullptr);

        effect->vkCmdBindPipeline(recording->command, VK_PIPELINE_BIND_POINT_COMPUTE, effect->spatial_pipeline);
        effect->vkCmdBindDescriptorSets(recording->command, VK_PIPELINE_BIND_POINT_COMPUTE,
                                        effect->spatial_pipeline_layout, 0u, 1u, &sset, 0u, nullptr);
        effect->vkCmdDispatch(recording->command, gx, gy, 1u);

        VkMemoryBarrier sbar{};
        sbar.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        sbar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        sbar.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        effect->vkCmdPipelineBarrier(recording->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                     VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1u, &sbar, 0, nullptr, 0, nullptr);
        temporal_color_src = &effect->spatial_out.image;
    }

    const garnet_fx_image_t &normal_img = has_normal ? denoise->normal : effect->geom[read_idx].image;
    const garnet_fx_image_t &mask_img = has_mask ? denoise->denoise_strength_mask : frame.depth;

    VkDescriptorImageInfo img_info[10]{};
    img_info[0] = {effect->linear_sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    img_info[1] = {VK_NULL_HANDLE, temporal_color_src->view, temporal_color_src->layout};
    img_info[2] = {VK_NULL_HANDLE, effect->history[read_idx].image.view, VK_IMAGE_LAYOUT_GENERAL};
    img_info[3] = {VK_NULL_HANDLE, frame.depth.view, frame.depth.layout};
    img_info[4] = {VK_NULL_HANDLE, frame.motion.view, frame.motion.layout};
    img_info[5] = {VK_NULL_HANDLE, effect->geom[read_idx].image.view, VK_IMAGE_LAYOUT_GENERAL};
    img_info[6] = {VK_NULL_HANDLE, normal_img.view, normal_img.layout};
    img_info[7] = {VK_NULL_HANDLE, mask_img.view, mask_img.layout};
    img_info[8] = {VK_NULL_HANDLE, effect->history[write_idx].image.view, VK_IMAGE_LAYOUT_GENERAL};
    img_info[9] = {VK_NULL_HANDLE, effect->geom[write_idx].image.view, VK_IMAGE_LAYOUT_GENERAL};

    VkWriteDescriptorSet writes[11]{};
    writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0u, 0u, 1u,
                 VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &ubo_info, nullptr};
    writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 1u, 0u, 1u,
                 VK_DESCRIPTOR_TYPE_SAMPLER, &img_info[0], nullptr, nullptr};
    for (uint32_t i = 2u; i <= 8u; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &img_info[i - 1u], nullptr, nullptr};
    }
    for (uint32_t i = 9u; i <= 10u; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0u, 1u,
                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &img_info[i - 1u], nullptr, nullptr};
    }
    effect->vkUpdateDescriptorSets(effect->device, 11u, writes, 0u, nullptr);

    effect->vkCmdBindPipeline(recording->command, VK_PIPELINE_BIND_POINT_COMPUTE, effect->pipeline);
    effect->vkCmdBindDescriptorSets(recording->command, VK_PIPELINE_BIND_POINT_COMPUTE, effect->pipeline_layout,
                                    0u, 1u, &set, 0u, nullptr);
    effect->vkCmdDispatch(recording->command, gx, gy, 1u);

    VkMemoryBarrier barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    effect->vkCmdPipelineBarrier(recording->command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1u, &barrier, 0, nullptr, 0, nullptr);

    garnet_fsr3_frame cascaded = frame;
    cascaded.color = effect->history[write_idx].image;
    res = garnet_fsr3_upscaler_encode(effect->upscaler, recording, &cascaded, reactive, exposure, pre_exposure);
    if (res == VK_SUCCESS) {
        effect->parity = write_idx;
        effect->has_history = true;
        effect->prev_render_size = frame.render_size;
    }
    return res;
}
