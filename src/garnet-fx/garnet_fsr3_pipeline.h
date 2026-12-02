#ifndef GARNET_FSR3_PIPELINE_H
#define GARNET_FSR3_PIPELINE_H

#include <api/internal/ffx_internal_types.h>
#include <framegeneration/fsr3/include/ffx_opticalflow.h>

#include "garnet_fsr3_dispatch.h"
#include "garnet_fsr3_shaders.h"

struct garnet_fsr3_pipeline_variant {
    garnet_fsr3_shader_selection shader;
    uint32_t subgroup_size;
    bool require_full_subgroups;
};

static inline bool garnet_fsr3_pipeline_select(FfxEffect effect, FfxPass pass, uint32_t permutation, uint32_t optical_search_wave,
                                              garnet_fsr3_pipeline_variant &variant) {
    garnet_fsr3_effect selected;
    switch (effect) {
    case FFX_EFFECT_FSR3UPSCALER: selected = GARNET_FSR3_UPSCALER; break;
    case FFX_EFFECT_OPTICALFLOW: selected = GARNET_FSR3_OPTICAL_FLOW; break;
    case FFX_EFFECT_FRAMEINTERPOLATION: selected = GARNET_FSR3_INTERPOLATION; break;
    default: return false;
    }
    const bool search = selected == GARNET_FSR3_OPTICAL_FLOW && pass == FFX_OPTICALFLOW_PASS_COMPUTE_OPTICAL_FLOW_ADVANCED_V5;
    if (search && optical_search_wave != 32 && optical_search_wave != 64) return false;
    if (!garnet_fsr3_select_shader(selected, pass, permutation, &variant.shader)) return false;
    variant.subgroup_size = search ? optical_search_wave : variant.shader.required_subgroup_size;
    variant.require_full_subgroups = search;
    return true;
}

template <size_t capacity>
static bool garnet_fsr3_add_pipeline_binding(FfxResourceBinding (&entries)[capacity], uint32_t &count,
                                             const garnet_fsr3_binding &source) {
    size_t length = 0;
    while (length < sizeof source.name && source.name[length]) {
        if (static_cast<unsigned char>(source.name[length]) > 0x7f) return false;
        ++length;
    }
    if (count == capacity || !length || length == sizeof source.name || length >= FFX_RESOURCE_NAME_SIZE)
        return false;
    auto &entry = entries[count++];
    entry = {};
    entry.slotIndex = source.slot;
    for (size_t index = 0; index < length; ++index) entry.name[index] = source.name[index];
    return true;
}

static inline bool garnet_fsr3_pipeline_bindings(const garnet_fsr3_shader_layout &layout, FfxPipelineState &pipeline) {
    pipeline.srvTextureCount = pipeline.uavTextureCount = pipeline.srvBufferCount = pipeline.uavBufferCount = pipeline.constCount = 0;
    for (uint32_t index = 0; index < layout.binding_count; ++index) {
        const auto &binding = layout.bindings[index];
        bool bound;
        switch (binding.type) {
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
            bound = garnet_fsr3_add_pipeline_binding(pipeline.srvTextureBindings, pipeline.srvTextureCount, binding);
            break;
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:
            bound = garnet_fsr3_add_pipeline_binding(pipeline.uavTextureBindings, pipeline.uavTextureCount, binding);
            break;
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            bound = binding.slot < 64
                ? garnet_fsr3_add_pipeline_binding(pipeline.srvBufferBindings, pipeline.srvBufferCount, binding)
                : garnet_fsr3_add_pipeline_binding(pipeline.uavBufferBindings, pipeline.uavBufferCount, binding);
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
            bound = garnet_fsr3_add_pipeline_binding(pipeline.constantBufferBindings, pipeline.constCount, binding);
            break;
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            continue;
        default:
            return false;
        }
        if (!bound) return false;
    }
    return true;
}

struct garnet_fsr3_job_resources {
    void *context;
    VkResult (*image)(void *, const garnet_fsr3_binding &, FfxResourceInternal, uint32_t mip, garnet_fx_image_t *);
    VkResult (*buffer)(void *, const garnet_fsr3_binding &, FfxResourceInternal, uint32_t offset, uint32_t range, VkDescriptorBufferInfo *);
    VkResult (*constants)(void *, const garnet_fsr3_binding &, const void *, size_t, VkDescriptorBufferInfo *);
    VkSampler samplers[2];
};

static inline VkResult garnet_fsr3_job_arguments(const garnet_fsr3_shader_layout &layout,
                                                const FfxComputeJobDescription &job,
                                                const garnet_fsr3_job_resources &resources,
                                                garnet_fsr3_argument (&arguments)[GARNET_FSR3_MAX_BINDINGS]) {
    if (!job.pipeline) return VK_ERROR_INITIALIZATION_FAILED;
    const auto &pipeline = *job.pipeline;
    if (pipeline.cmdSignature) return VK_ERROR_FEATURE_NOT_PRESENT;
    uint32_t sampled = 0, storage = 0, read_buffers = 0, write_buffers = 0, constants = 0;
    for (uint32_t index = 0; index < layout.binding_count; ++index) {
        const auto &binding = layout.bindings[index];
        auto &argument = arguments[index];
        argument.type = binding.type;
        VkResult result;
        switch (binding.type) {
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: {
            if (sampled >= FFX_MAX_NUM_SRVS || sampled >= pipeline.srvTextureCount ||
                pipeline.srvTextureBindings[sampled].slotIndex != binding.slot) return VK_ERROR_INITIALIZATION_FAILED;
            const auto &input = job.srvTextures[sampled++];
            result = resources.image(resources.context, binding, input.resource, 0, &argument.image);
            break;
        }
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            if (storage >= FFX_MAX_NUM_UAVS || storage >= pipeline.uavTextureCount ||
                pipeline.uavTextureBindings[storage].slotIndex != binding.slot) return VK_ERROR_INITIALIZATION_FAILED;
            const auto &output = job.uavTextures[storage++];
            result = resources.image(resources.context, binding, output.resource, output.mip, &argument.image);
            break;
        }
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
            if (binding.slot < 64) {
                if (read_buffers >= FFX_MAX_NUM_SRVS || read_buffers >= pipeline.srvBufferCount ||
                    pipeline.srvBufferBindings[read_buffers].slotIndex != binding.slot) return VK_ERROR_INITIALIZATION_FAILED;
                const auto &input = job.srvBuffers[read_buffers++];
                result = resources.buffer(resources.context, binding, input.resource, input.offset, input.size, &argument.buffer);
            } else {
                if (write_buffers >= FFX_MAX_NUM_UAVS || write_buffers >= pipeline.uavBufferCount ||
                    pipeline.uavBufferBindings[write_buffers].slotIndex != binding.slot) return VK_ERROR_INITIALIZATION_FAILED;
                const auto &output = job.uavBuffers[write_buffers++];
                result = resources.buffer(resources.context, binding, output.resource, output.offset, output.size, &argument.buffer);
            }
            break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: {
            if (constants >= FFX_MAX_NUM_CONST_BUFFERS || constants >= pipeline.constCount ||
                pipeline.constantBufferBindings[constants].slotIndex != binding.slot) return VK_ERROR_INITIALIZATION_FAILED;
            const auto &constant = job.cbs[constants++];
            const size_t bytes = static_cast<size_t>(constant.num32BitEntries) * sizeof(uint32_t);
            if (!constant.data || bytes < binding.constant_bytes) return VK_ERROR_INITIALIZATION_FAILED;
            result = resources.constants(resources.context, binding, constant.data, bytes, &argument.buffer);
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            argument.sampler = resources.samplers[binding.slot - 192];
            continue;
        default:
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        if (result != VK_SUCCESS) return result;
    }
    return VK_SUCCESS;
}

static inline VkResult garnet_fsr3_pipeline_create(const garnet_fx_vk_host_t &host,
                                                  const garnet_fsr3_pipeline_variant &variant,
                                                  const uint32_t *code, size_t bytes,
                                                  const FfxPipelineDescription &description, FfxPipelineState &output) {
    if (description.stage != FFX_BIND_COMPUTE_SHADER_STAGE || description.indirectWorkload)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    garnet_fsr3_kernel *kernel;
    VkResult status = garnet_fsr3_kernel_create(&host, code, bytes, variant.subgroup_size, variant.require_full_subgroups, &kernel);
    if (status != VK_SUCCESS) return status;
    output = {};
    if (!garnet_fsr3_pipeline_bindings(*garnet_fsr3_kernel_layout(kernel), output)) {
        garnet_fsr3_kernel_destroy(kernel);
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    for (size_t index = 0; index < sizeof(output.name) / sizeof(output.name[0]) - 1 && description.name[index]; ++index)
        output.name[index] = description.name[index];
    output.pipeline = kernel;
    return VK_SUCCESS;
}

static inline VkResult garnet_fsr3_record_job(VkCommandBuffer command, const FfxComputeJobDescription &job,
                                            const garnet_fsr3_job_resources &resources,
                                            garnet_fsr3_allocate_set_fn allocate, void *allocate_context) {
    auto *kernel = job.pipeline ? static_cast<garnet_fsr3_kernel *>(job.pipeline->pipeline) : nullptr;
    if (!kernel) return VK_ERROR_INITIALIZATION_FAILED;
    const auto &layout = *garnet_fsr3_kernel_layout(kernel);
    garnet_fsr3_argument arguments[GARNET_FSR3_MAX_BINDINGS] = {};
    VkResult status = garnet_fsr3_job_arguments(layout, job, resources, arguments);
    return status != VK_SUCCESS ? status : garnet_fsr3_record(kernel, command, arguments, layout.binding_count,
                                                             job.dimensions, allocate, allocate_context);
}

#endif
