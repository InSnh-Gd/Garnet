#include "garnet_fsr3_dispatch.h"

#include <stdlib.h>

#define KERNEL_PROCS(X) \
    X(vkDestroyDescriptorSetLayout) X(vkDestroyPipelineLayout) X(vkDestroyPipeline) \
    X(vkUpdateDescriptorSets) X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdDispatch)

struct garnet_fsr3_kernel {
    VkDevice device;
    VkDescriptorSetLayout sets;
    VkPipelineLayout pipeline_layout;
    VkPipeline pipeline;
    VkPhysicalDeviceLimits limits;
    garnet_fsr3_shader_layout shader;
#define DECLARE_PROC(name) PFN_##name name;
    KERNEL_PROCS(DECLARE_PROC)
#undef DECLARE_PROC
};

VkResult garnet_fsr3_kernel_create(const garnet_fx_vk_host_t *host, const uint32_t *code, size_t bytes,
                                  uint32_t subgroup_size, bool full_subgroups, garnet_fsr3_kernel **out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = NULL;
    if (!host || !host->instance || !host->physical_device || !host->device ||
        !host->get_instance_proc_addr || !host->get_device_proc_addr ||
        (subgroup_size && subgroup_size != 32 && subgroup_size != 64) || (full_subgroups && !subgroup_size))
        return VK_ERROR_INITIALIZATION_FAILED;
    PFN_vkGetPhysicalDeviceProperties2 get_properties = (PFN_vkGetPhysicalDeviceProperties2)
        host->get_instance_proc_addr(host->instance, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceFormatProperties get_format = (PFN_vkGetPhysicalDeviceFormatProperties)
        host->get_instance_proc_addr(host->instance, "vkGetPhysicalDeviceFormatProperties");
    if (!get_properties || !get_format) return VK_ERROR_INITIALIZATION_FAILED;
    VkPhysicalDeviceSubgroupSizeControlProperties subgroup = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = subgroup_size ? &subgroup : NULL};
    get_properties(host->physical_device, &properties);
    if (VK_API_VERSION_VARIANT(properties.properties.apiVersion) || properties.properties.apiVersion < VK_API_VERSION_1_4)
        return VK_ERROR_INCOMPATIBLE_DRIVER;
    if (subgroup_size && (!(subgroup.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) ||
        subgroup_size < subgroup.minSubgroupSize || subgroup_size > subgroup.maxSubgroupSize))
        return VK_ERROR_FEATURE_NOT_PRESENT;

    garnet_fsr3_kernel *kernel = calloc(1, sizeof(*kernel));
    if (!kernel) return VK_ERROR_OUT_OF_HOST_MEMORY;
    kernel->device = host->device;
    kernel->limits = properties.properties.limits;
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    if (!garnet_fsr3_reflect(code, bytes, &kernel->shader)) goto fail;

    const uint32_t *local = kernel->shader.local_size;
    for (uint32_t axis = 0; axis < 3; ++axis)
        if (local[axis] > kernel->limits.maxComputeWorkGroupSize[axis]) goto fail;
    uint64_t invocations = (uint64_t)local[0] * local[1] * local[2];
    if (invocations > kernel->limits.maxComputeWorkGroupInvocations ||
        (subgroup_size && invocations > (uint64_t)subgroup.maxComputeWorkgroupSubgroups * subgroup_size) ||
        (full_subgroups && local[0] % subgroup_size)) goto fail;

#define LOAD_PROC(name) kernel->name = (PFN_##name)host->get_device_proc_addr(host->device, #name); if (!kernel->name) goto fail;
    KERNEL_PROCS(LOAD_PROC)
#undef LOAD_PROC
#define LOAD_CREATE(name) PFN_##name name = (PFN_##name)host->get_device_proc_addr(host->device, #name); if (!name) goto fail
    LOAD_CREATE(vkCreateDescriptorSetLayout);
    LOAD_CREATE(vkCreatePipelineLayout);
    LOAD_CREATE(vkCreateShaderModule);
    LOAD_CREATE(vkDestroyShaderModule);
    LOAD_CREATE(vkCreateComputePipelines);
#undef LOAD_CREATE

    VkDescriptorSetLayoutBinding bindings[GARNET_FSR3_MAX_BINDINGS];
    for (uint32_t index = 0; index < kernel->shader.binding_count; ++index) {
        const garnet_fsr3_binding *binding = &kernel->shader.bindings[index];
        if (binding->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE) {
            VkFormatProperties format = {0};
            get_format(host->physical_device, binding->storage_format, &format);
            VkFormatFeatureFlags required = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
            if (binding->storage_format == VK_FORMAT_R32_UINT) required |= VK_FORMAT_FEATURE_STORAGE_IMAGE_ATOMIC_BIT;
            if ((format.optimalTilingFeatures & required) != required) {
                result = VK_ERROR_FORMAT_NOT_SUPPORTED;
                goto fail;
            }
        }
        bindings[index] = (VkDescriptorSetLayoutBinding){binding->slot, binding->type, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL};
    }
    result = vkCreateDescriptorSetLayout(host->device, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = kernel->shader.binding_count, .pBindings = bindings,
    }, NULL, &kernel->sets);
    if (result != VK_SUCCESS) goto fail;
    result = vkCreatePipelineLayout(host->device, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &kernel->sets,
    }, NULL, &kernel->pipeline_layout);
    if (result != VK_SUCCESS) goto fail;
    VkShaderModule module;
    result = vkCreateShaderModule(host->device, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code,
    }, NULL, &module);
    if (result != VK_SUCCESS) goto fail;
    const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo required = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = subgroup_size,
    };
    result = vkCreateComputePipelines(host->device, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = kernel->pipeline_layout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = subgroup_size ? &required : NULL, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "CS",
            .flags = full_subgroups ? VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT : 0},
    }, NULL, &kernel->pipeline);
    vkDestroyShaderModule(host->device, module, NULL);
    if (result != VK_SUCCESS) goto fail;
    *out = kernel;
    return VK_SUCCESS;
fail:
    garnet_fsr3_kernel_destroy(kernel);
    return result;
}

const garnet_fsr3_shader_layout *garnet_fsr3_kernel_layout(const garnet_fsr3_kernel *kernel) {
    return &kernel->shader;
}

void garnet_fsr3_kernel_destroy(garnet_fsr3_kernel *kernel) {
    if (!kernel) return;
    if (kernel->pipeline) kernel->vkDestroyPipeline(kernel->device, kernel->pipeline, NULL);
    if (kernel->pipeline_layout) kernel->vkDestroyPipelineLayout(kernel->device, kernel->pipeline_layout, NULL);
    if (kernel->sets) kernel->vkDestroyDescriptorSetLayout(kernel->device, kernel->sets, NULL);
    free(kernel);
}

VkResult garnet_fsr3_record(const garnet_fsr3_kernel *kernel, VkCommandBuffer command,
                           const garnet_fsr3_argument *arguments, uint32_t count, const uint32_t groups[3],
                           garnet_fsr3_allocate_set_fn allocate_set, void *context) {
    if (!kernel || !command || !arguments || count != kernel->shader.binding_count || !groups || !allocate_set)
        return VK_ERROR_INITIALIZATION_FAILED;
    for (uint32_t axis = 0; axis < 3; ++axis)
        if (!groups[axis] || groups[axis] > kernel->limits.maxComputeWorkGroupCount[axis]) return VK_ERROR_INITIALIZATION_FAILED;

    VkWriteDescriptorSet writes[GARNET_FSR3_MAX_BINDINGS];
    VkDescriptorImageInfo images[GARNET_FSR3_MAX_BINDINGS];
    for (uint32_t index = 0; index < count; ++index) {
        const garnet_fsr3_binding *binding = &kernel->shader.bindings[index];
        const garnet_fsr3_argument *argument = &arguments[index];
        if (argument->type != binding->type) return VK_ERROR_INITIALIZATION_FAILED;
        VkWriteDescriptorSet *write = &writes[index];
        *write = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstBinding = binding->slot, .descriptorCount = 1, .descriptorType = binding->type};
        switch (binding->type) {
        case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
        case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: {
            const garnet_fx_image_t *image = &argument->image;
            if (image->format == VK_FORMAT_UNDEFINED || (binding->storage_format && image->format != binding->storage_format))
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            if (!image->image || !image->view || (image->layout != VK_IMAGE_LAYOUT_GENERAL &&
                (binding->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE || image->layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)))
                return VK_ERROR_INITIALIZATION_FAILED;
            images[index] = (VkDescriptorImageInfo){.imageView = image->view, .imageLayout = image->layout};
            write->pImageInfo = &images[index];
            break;
        }
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: {
            bool uniform = binding->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            VkDeviceSize alignment = uniform ? kernel->limits.minUniformBufferOffsetAlignment : kernel->limits.minStorageBufferOffsetAlignment;
            VkDeviceSize limit = uniform ? kernel->limits.maxUniformBufferRange : kernel->limits.maxStorageBufferRange;
            const VkDescriptorBufferInfo *buffer = &argument->buffer;
            if (!buffer->buffer || !buffer->range || buffer->range < binding->constant_bytes || buffer->range > limit ||
                buffer->offset % alignment || buffer->range > UINT64_MAX - buffer->offset) return VK_ERROR_INITIALIZATION_FAILED;
            write->pBufferInfo = buffer;
            break;
        }
        case VK_DESCRIPTOR_TYPE_SAMPLER:
            if (!argument->sampler) return VK_ERROR_INITIALIZATION_FAILED;
            images[index] = (VkDescriptorImageInfo){.sampler = argument->sampler};
            write->pImageInfo = &images[index];
            break;
        default:
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    VkDescriptorSet set = allocate_set(context, kernel->sets);
    if (!set) return VK_ERROR_OUT_OF_POOL_MEMORY;
    for (uint32_t index = 0; index < count; ++index) writes[index].dstSet = set;
    kernel->vkUpdateDescriptorSets(kernel->device, count, writes, 0, NULL);
    kernel->vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, kernel->pipeline);
    kernel->vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, kernel->pipeline_layout, 0, 1, &set, 0, NULL);
    kernel->vkCmdDispatch(command, groups[0], groups[1], groups[2]);
    return VK_SUCCESS;
}
