#include "../garnet_rt_triangle_pipeline.h"
#include "../garnet_rt_triangle_spv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "%d: %s\n", __LINE__, #expr); exit(1); } } while (0)
#define VK_CHECK(expr) do { VkResult result = (expr); if (result != VK_SUCCESS) { fprintf(stderr, "%d: %s = %d\n", __LINE__, #expr, result); exit(1); } } while (0)
#define DEVICE_PROC(name) PFN_##name name = (PFN_##name)vkGetDeviceProcAddr(device, #name); CHECK(name)

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDeviceAddress address;
} TestBuffer;

static TestBuffer make_buffer(VkDevice device, VkPhysicalDevice physical, VkDeviceSize size,
                              VkBufferUsageFlags usage, const void *data) {
    TestBuffer backing;
    VK_CHECK(vkCreateBuffer(device, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size, .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT}, NULL, &backing.buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, backing.buffer, &requirements);
    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    const VkMemoryPropertyFlags flags = data ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT : 0;
    uint32_t index = 0;
    while (index < properties.memoryTypeCount && (!(requirements.memoryTypeBits & (1u << index)) ||
           (properties.memoryTypes[index].propertyFlags & flags) != flags)) ++index;
    CHECK(index < properties.memoryTypeCount);
    VK_CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &(VkMemoryAllocateFlagsInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT},
        .allocationSize = requirements.size, .memoryTypeIndex = index}, NULL, &backing.memory));
    VK_CHECK(vkBindBufferMemory(device, backing.buffer, backing.memory, 0));
    backing.address = vkGetBufferDeviceAddress(device, &(VkBufferDeviceAddressInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = backing.buffer});
    CHECK(backing.address);
    if (data) {
        void *mapped;
        VK_CHECK(vkMapMemory(device, backing.memory, 0, size, 0, &mapped));
        memcpy(mapped, data, (size_t)size);
        vkUnmapMemory(device, backing.memory);
    }
    return backing;
}

static void free_buffer(VkDevice device, TestBuffer backing) {
    vkDestroyBuffer(device, backing.buffer, NULL);
    vkFreeMemory(device, backing.memory, NULL);
}

static VkAccelerationStructureKHR build_as(VkDevice device, VkPhysicalDevice physical, VkCommandBuffer command,
    VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR *geometry, uint32_t scratch_alignment,
    TestBuffer *storage, TestBuffer *scratch) {
    DEVICE_PROC(vkGetAccelerationStructureBuildSizesKHR);
    DEVICE_PROC(vkCreateAccelerationStructureKHR);
    DEVICE_PROC(vkCmdBuildAccelerationStructuresKHR);
    VkAccelerationStructureBuildGeometryInfoKHR build = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR,
        .type = type, .geometryCount = 1, .pGeometries = geometry};
    VkAccelerationStructureBuildSizesInfoKHR sizes = {.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    const uint32_t primitives = 1;
    vkGetAccelerationStructureBuildSizesKHR(device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &build, &primitives, &sizes);
    *storage = make_buffer(device, physical, sizes.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, NULL);
    *scratch = make_buffer(device, physical, sizes.buildScratchSize + scratch_alignment - 1, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, NULL);
    VK_CHECK(vkCreateAccelerationStructureKHR(device, &(VkAccelerationStructureCreateInfoKHR){
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, .buffer = storage->buffer,
        .size = sizes.accelerationStructureSize, .type = type}, NULL, &build.dstAccelerationStructure));
    build.scratchData.deviceAddress = (scratch->address + scratch_alignment - 1) & ~((VkDeviceAddress)scratch_alignment - 1);
    const VkAccelerationStructureBuildRangeInfoKHR range = {.primitiveCount = primitives};
    const VkAccelerationStructureBuildRangeInfoKHR *ranges[] = {&range};
    vkCmdBuildAccelerationStructuresKHR(command, 1, &build, ranges);
    const VkPipelineStageFlags consumer = type == VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR ?
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR : VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, consumer, 0, 1,
        &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            .dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR}, 0, NULL, 0, NULL);
    return build.dstAccelerationStructure;
}

static VkShaderModule read_module(VkDevice device, const char *path) {
    FILE *input = fopen(path, "rb");
    CHECK(input && !fseek(input, 0, SEEK_END));
    long length = ftell(input);
    CHECK(length > 0 && length % 4 == 0 && !fseek(input, 0, SEEK_SET));
    uint32_t *code = malloc((size_t)length);
    CHECK(code && fread(code, 1, (size_t)length, input) == (size_t)length && !fclose(input));
    VkShaderModule module;
    VK_CHECK(vkCreateShaderModule(device, &(VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .pCode = code, .codeSize = (size_t)length}, NULL, &module));
    free(code);
    return module;
}

int main(int argc, char **argv) {
    const int triangle = argc == 5 && strcmp(argv[4], "--triangle") == 0;
    const int air = triangle || (argc == 8 && strcmp(argv[7], "--air") == 0);
    CHECK(argc == 7 || air);

    VkInstance instance;
    VK_CHECK(vkCreateInstance(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2}}, NULL, &instance));
    VkPhysicalDevice physical;
    uint32_t count = 1;
    VkResult enumerated = vkEnumeratePhysicalDevices(instance, &count, &physical);
    CHECK((enumerated == VK_SUCCESS || enumerated == VK_INCOMPLETE) && count == 1);
    VkPhysicalDeviceAccelerationStructurePropertiesKHR acceleration = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR};
    VkPhysicalDeviceRayTracingPipelinePropertiesKHR rt = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_PROPERTIES_KHR, .pNext = &acceleration};
    VkPhysicalDeviceProperties2 properties = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &rt};
    vkGetPhysicalDeviceProperties2(physical, &properties);
    CHECK(properties.properties.apiVersion >= VK_API_VERSION_1_2);
    CHECK(!rdna4rtr_triangle_requested(true, "1") && !rdna4rtr_triangle_requested(false, "auto") &&
        !rdna4rtr_triangle_requested(false, "0") && rdna4rtr_triangle_requested(false, "1"));
    uint32_t extent[3];
    CHECK(rdna4rtr_trace_extent(&rt, &properties.properties.limits, (uint32_t[]){2, 3, 1},
        (uint32_t[]){8, 4, 1}, false, extent));
    CHECK(extent[0] == 16 && extent[1] == 12 && extent[2] == 1);
    CHECK(!rdna4rtr_trace_extent(&rt, &properties.properties.limits, (uint32_t[]){UINT32_MAX, 3, 1},
        (uint32_t[]){8, 4, 1}, false, extent));
    printf("Vulkan RT SBT: %s\n", properties.properties.deviceName);

    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    CHECK(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
    CHECK(family < count);
    free(families);
    VkPhysicalDeviceRayTracingPipelineFeaturesKHR pipeline_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR, .rayTracingPipeline = VK_TRUE,
        .rayTraversalPrimitiveCulling = triangle};
    VkPhysicalDeviceShaderFloatControls2FeaturesKHR float_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR,
        .shaderFloatControls2 = VK_TRUE};
    VkPhysicalDeviceRayQueryFeaturesKHR query_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR,
        .pNext = &float_feature, .rayQuery = VK_TRUE};
    if (air) pipeline_feature.pNext = &query_feature;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration_feature = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR,
        .pNext = &pipeline_feature, .accelerationStructure = VK_TRUE};
    VkPhysicalDeviceBufferDeviceAddressFeatures address_feature = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
        .pNext = &acceleration_feature, .bufferDeviceAddress = VK_TRUE};
    const char *extensions[] = {VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME};
    VkDevice device;
    VK_CHECK(vkCreateDevice(physical, &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &address_feature, .pEnabledFeatures = &(VkPhysicalDeviceFeatures){.shaderInt64 = air},
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1,
            .pQueuePriorities = &(const float){1.f}}, .enabledExtensionCount = air ? 5 : 3,
        .ppEnabledExtensionNames = extensions}, NULL, &device));
    DEVICE_PROC(vkCreateRayTracingPipelinesKHR);
    DEVICE_PROC(vkGetRayTracingShaderGroupHandlesKHR);
    DEVICE_PROC(vkCmdTraceRaysKHR);
    DEVICE_PROC(vkGetAccelerationStructureDeviceAddressKHR);
    DEVICE_PROC(vkDestroyAccelerationStructureKHR);

    VkDescriptorSetLayout descriptors;
    const VkDescriptorType storage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    const VkDescriptorType scene = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    const uint32_t buffer_binding = air ? 640 : 0;
    const uint32_t scene_binding = air ? 0 : 1;
    const VkDescriptorSetLayoutBinding bindings[] = {{buffer_binding, storage, 1, VK_SHADER_STAGE_RAYGEN_BIT_KHR, NULL},
        {scene_binding, scene, 1, VK_SHADER_STAGE_RAYGEN_BIT_KHR, NULL}};
    VK_CHECK(vkCreateDescriptorSetLayout(device, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bindings}, NULL, &descriptors));
    VkPipelineLayout layout;
    const uint32_t dispatch_region[12] = {0};
    const VkPushConstantRange dispatch_range = {VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, sizeof(dispatch_region)};
    VK_CHECK(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &descriptors, .pushConstantRangeCount = air, .pPushConstantRanges = &dispatch_range},
        NULL, &layout));
    const VkShaderStageFlagBits stage_flags[] = {VK_SHADER_STAGE_RAYGEN_BIT_KHR, VK_SHADER_STAGE_CALLABLE_BIT_KHR,
        VK_SHADER_STAGE_MISS_BIT_KHR, VK_SHADER_STAGE_INTERSECTION_BIT_KHR, VK_SHADER_STAGE_ANY_HIT_BIT_KHR,
        VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR};
    VkPipelineShaderStageCreateInfo stages[6];
    const uint32_t stage_count = triangle ? 3 : 6;
    for (uint32_t index = 0; index < stage_count; ++index) {
        const uint32_t role = triangle && index ? (index == 1 ? 2 : 5) : index;
        VkShaderModule module;
        if (triangle && index) {
            const VkShaderModuleCreateInfo code = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                .codeSize = index == 1 ? sizeof(rdna4_triangle_miss_spv) : sizeof(rdna4_triangle_hit_spv),
                .pCode = index == 1 ? rdna4_triangle_miss_spv : rdna4_triangle_hit_spv};
            VK_CHECK(vkCreateShaderModule(device, &code, NULL, &module));
        } else module = read_module(device, argv[index + 1]);
        stages[index] = (VkPipelineShaderStageCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = stage_flags[role], .module = module, .pName = "main"};
    }
    VkRayTracingShaderGroupCreateInfoKHR groups[4];
    for (uint32_t index = 0; index < 3; ++index) {
        groups[index] = (VkRayTracingShaderGroupCreateInfoKHR){.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
            .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_GENERAL_KHR, .generalShader = index, .closestHitShader = VK_SHADER_UNUSED_KHR,
            .anyHitShader = VK_SHADER_UNUSED_KHR, .intersectionShader = VK_SHADER_UNUSED_KHR};
    }
    groups[3] = (VkRayTracingShaderGroupCreateInfoKHR){.sType = VK_STRUCTURE_TYPE_RAY_TRACING_SHADER_GROUP_CREATE_INFO_KHR,
        .type = VK_RAY_TRACING_SHADER_GROUP_TYPE_PROCEDURAL_HIT_GROUP_KHR, .generalShader = VK_SHADER_UNUSED_KHR,
        .intersectionShader = 3, .anyHitShader = 4, .closestHitShader = 5};
    VkPipeline pipeline;
    if (triangle) {
        VK_CHECK(rdna4rtr_triangle_pipeline(vkCreateRayTracingPipelinesKHR, device, VK_NULL_HANDLE,
            layout, stages[0].module, stages[1].module, stages[2].module, stages[0].pName, &pipeline));
    } else VK_CHECK(vkCreateRayTracingPipelinesKHR(device, VK_NULL_HANDLE, VK_NULL_HANDLE, 1,
        &(VkRayTracingPipelineCreateInfoKHR){.sType = VK_STRUCTURE_TYPE_RAY_TRACING_PIPELINE_CREATE_INFO_KHR,
            .stageCount = stage_count, .pStages = stages, .groupCount = 4, .pGroups = groups,
            .maxPipelineRayRecursionDepth = 1, .layout = layout}, NULL, &pipeline));
    for (uint32_t index = 0; index < stage_count; ++index) vkDestroyShaderModule(device, stages[index].module, NULL);

    enum { invocations = 64, output_bytes = invocations * sizeof(uint32_t) };
    const uint32_t seed = 4099;
    const uint32_t miss_data = 23, hit_data = 1667;
    const uint32_t callable_data[2][2] = {{3, 577}, {7, 19}};
    const rdna4rtr_sbt_limits limits = {rt.shaderGroupHandleSize, rt.shaderGroupHandleAlignment,
        rt.shaderGroupBaseAlignment, rt.maxShaderGroupStride};
    const rdna4rtr_sbt_section sections[RDNA4RTR_SBT_SECTION_COUNT] = {
        [RDNA4RTR_SBT_RAYGEN] = {1, sizeof(seed)}, [RDNA4RTR_SBT_CALLABLE] = {triangle ? 0 : 2, sizeof callable_data[0]},
        [RDNA4RTR_SBT_MISS] = {1, sizeof(miss_data)}, [RDNA4RTR_SBT_HIT] = {1, sizeof(hit_data)}};
    const VkDeviceSize alignment = properties.properties.limits.minStorageBufferOffsetAlignment;
    const VkDeviceSize sbt_capacity = 4 * (VkDeviceSize)limits.base_alignment + 5 * (VkDeviceSize)limits.max_stride;
    const VkDeviceSize output_offset = (sbt_capacity + alignment - 1) & ~(alignment - 1);
    VkBuffer buffer;
    VK_CHECK(vkCreateBuffer(device, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = output_offset + output_bytes, .usage = VK_BUFFER_USAGE_SHADER_BINDING_TABLE_BIT_KHR |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT}, NULL, &buffer));
    VkMemoryRequirements requirements;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    uint32_t memory_type = 0;
    const VkMemoryPropertyFlags host_flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (; memory_type < memory_properties.memoryTypeCount; ++memory_type)
        if ((requirements.memoryTypeBits & (1u << memory_type)) &&
            (memory_properties.memoryTypes[memory_type].propertyFlags & host_flags) == host_flags) break;
    CHECK(memory_type < memory_properties.memoryTypeCount);
    VkDeviceMemory memory;
    VK_CHECK(vkAllocateMemory(device, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &(VkMemoryAllocateFlagsInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
            .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT}, .allocationSize = requirements.size, .memoryTypeIndex = memory_type}, NULL, &memory));
    VK_CHECK(vkBindBufferMemory(device, buffer, memory, 0));
    const VkDeviceAddress address = vkGetBufferDeviceAddress(device, &(VkBufferDeviceAddressInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buffer});
    rdna4rtr_sbt_layout sbt;
    CHECK(rdna4rtr_sbt_plan(&limits, sections, address + 1, sbt_capacity - 1, &sbt));
    const rdna4rtr_sbt_region *record = &sbt.regions[RDNA4RTR_SBT_RAYGEN];
    const rdna4rtr_sbt_region *calls = &sbt.regions[RDNA4RTR_SBT_CALLABLE];
    VkStridedDeviceAddressRegionKHR raygen = {address + 1 + record->offset, record->stride, record->size};
    const VkStridedDeviceAddressRegionKHR callable = {triangle ? 0 : address + 1 + calls->offset, calls->stride, calls->size};
    const rdna4rtr_sbt_region *misses = &sbt.regions[RDNA4RTR_SBT_MISS], *hits = &sbt.regions[RDNA4RTR_SBT_HIT];
    VkStridedDeviceAddressRegionKHR miss = {address + 1 + misses->offset, misses->stride, misses->size};
    VkStridedDeviceAddressRegionKHR hit = {address + 1 + hits->offset, hits->stride, hits->size};
    void *mapped;
    VK_CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    if (triangle) {
        VkStridedDeviceAddressRegionKHR regions[3];
        CHECK(rdna4rtr_triangle_sbt(vkGetRayTracingShaderGroupHandlesKHR, device, pipeline, &limits,
            address + 1, sbt_capacity - 1, (uint8_t *)mapped + 1, regions) == VK_SUCCESS);
        raygen = regions[0];
        miss = regions[1];
        hit = regions[2];
    } else {
        uint8_t *shader_record = (uint8_t *)mapped + 1 + record->offset;
        VK_CHECK(vkGetRayTracingShaderGroupHandlesKHR(device, pipeline, 0, 1, limits.handle_bytes, shader_record));
        memcpy(shader_record + limits.handle_bytes, &seed, sizeof(seed));
        uint8_t *miss_record = (uint8_t *)mapped + 1 + misses->offset;
        uint8_t *hit_record = (uint8_t *)mapped + 1 + hits->offset;
        VK_CHECK(vkGetRayTracingShaderGroupHandlesKHR(device, pipeline, 2, 1, limits.handle_bytes, miss_record));
        VK_CHECK(vkGetRayTracingShaderGroupHandlesKHR(device, pipeline, 3, 1, limits.handle_bytes, hit_record));
        memcpy(miss_record + limits.handle_bytes, &miss_data, sizeof(miss_data));
        memcpy(hit_record + limits.handle_bytes, &hit_data, sizeof(hit_data));
        for (uint32_t index = 0; index < sections[RDNA4RTR_SBT_CALLABLE].count; ++index) {
            uint8_t *call_record = (uint8_t *)mapped + 1 + calls->offset + index * calls->stride;
            VK_CHECK(vkGetRayTracingShaderGroupHandlesKHR(device, pipeline, 1, 1, limits.handle_bytes, call_record));
            memcpy(call_record + limits.handle_bytes, callable_data[index], sizeof callable_data[index]);
        }
    }

    VkDescriptorPool pool;
    const VkDescriptorPoolSize descriptor_sizes[] = {{storage, 1}, {scene, 1}};
    VK_CHECK(vkCreateDescriptorPool(device, &(VkDescriptorPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = descriptor_sizes}, NULL, &pool));
    VkDescriptorSet set;
    VK_CHECK(vkAllocateDescriptorSets(device, &(VkDescriptorSetAllocateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &descriptors}, &set));
    TestBuffer addresses;
    VkDescriptorBufferInfo storage_binding = {buffer, output_offset, output_bytes};
    if (air) {
        enum { slots = 32, output_slot = 1, write_access = 2 };
        const uint64_t table[3 * slots] = {[output_slot] = address + output_offset,
            [slots + output_slot] = output_bytes, [2 * slots + output_slot] = write_access};
        addresses = make_buffer(device, physical, sizeof(table), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, table);
        storage_binding = (VkDescriptorBufferInfo){addresses.buffer, 0, sizeof(table)};
    }
    vkUpdateDescriptorSets(device, 1, &(VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set, .dstBinding = buffer_binding, .descriptorCount = 1, .descriptorType = storage,
        .pBufferInfo = &storage_binding}, 0, NULL);
    VkCommandPool commands;
    VK_CHECK(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family}, NULL, &commands));
    VkCommandBuffer command;
    VK_CHECK(vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = commands, .commandBufferCount = 1}, &command));
    VK_CHECK(vkBeginCommandBuffer(command, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
    const VkBufferUsageFlags as_input = VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
    const VkAabbPositionsKHR bounds = {-1, -1, 0, 1, 1, 1};
    const float vertices[] = {-1, -1, 0, 1, -1, 0, 0, 1, 0};
    const TestBuffer geometry = air ? make_buffer(device, physical, sizeof(vertices), as_input, vertices) :
        make_buffer(device, physical, sizeof(bounds), as_input, &bounds);
    const VkAccelerationStructureGeometryKHR bottom_geometry = {
        .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
        .geometryType = air ? VK_GEOMETRY_TYPE_TRIANGLES_KHR : VK_GEOMETRY_TYPE_AABBS_KHR,
        .geometry = air ? (VkAccelerationStructureGeometryDataKHR){.triangles = {
            .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR,
            .vertexFormat = VK_FORMAT_R32G32B32_SFLOAT, .vertexData.deviceAddress = geometry.address,
            .vertexStride = 3 * sizeof(float), .maxVertex = 2, .indexType = VK_INDEX_TYPE_NONE_KHR}} :
            (VkAccelerationStructureGeometryDataKHR){.aabbs = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR,
                .data.deviceAddress = geometry.address, .stride = sizeof(bounds)}},
    };
    TestBuffer bottom_storage, bottom_scratch, top_storage, top_scratch;
    const uint32_t scratch_alignment = acceleration.minAccelerationStructureScratchOffsetAlignment;
    VkAccelerationStructureKHR bottom = build_as(device, physical, command, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR,
        &bottom_geometry, scratch_alignment, &bottom_storage, &bottom_scratch);
    const VkAccelerationStructureInstanceKHR instance_data = {.transform.matrix = {{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}},
        .mask = 0xff, .accelerationStructureReference = vkGetAccelerationStructureDeviceAddressKHR(device,
            &(VkAccelerationStructureDeviceAddressInfoKHR){.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
                .accelerationStructure = bottom})};
    const TestBuffer instances = make_buffer(device, physical, sizeof(instance_data), as_input, &instance_data);
    VkAccelerationStructureKHR top = build_as(device, physical, command, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR,
        &(VkAccelerationStructureGeometryKHR){.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR,
            .geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR, .geometry.instances = {
                .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, .data.deviceAddress = instances.address}},
        scratch_alignment, &top_storage, &top_scratch);
    vkUpdateDescriptorSets(device, 1, &(VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = &(VkWriteDescriptorSetAccelerationStructureKHR){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
            .accelerationStructureCount = 1, .pAccelerationStructures = &top},
        .dstSet = set, .dstBinding = scene_binding, .descriptorCount = 1, .descriptorType = scene}, 0, NULL);
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, pipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, layout, 0, 1, &set, 0, NULL);
    if (air) vkCmdPushConstants(command, layout, VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, sizeof(dispatch_region), dispatch_region);
    vkCmdTraceRaysKHR(command, &raygen, &miss, &hit, &callable, invocations, 1, 1);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR, VK_PIPELINE_STAGE_HOST_BIT, 0,
        1, &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_HOST_READ_BIT}, 0, NULL, 0, NULL);
    VK_CHECK(vkEndCommandBuffer(command));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VK_CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &command}, VK_NULL_HANDLE));
    VK_CHECK(vkQueueWaitIdle(queue));
    const uint32_t *output = (const uint32_t *)((uint8_t *)mapped + output_offset);
    for (uint32_t index = 0; index < invocations; ++index) {
        if (air) {
            float distance;
            memcpy(&distance, &output[index], sizeof(distance));
            CHECK(distance == (triangle && (index & 1) ? 100.0f : 2.0f));
        } else {
            const uint32_t *data = callable_data[index & 1];
            const uint32_t outcome = ((index & 3) == 1 || (index & 3) == 2) ? miss_data : hit_data + 21;
            CHECK(output[index] == seed + data[0] * index * index + data[1] + outcome);
        }
    }
    printf("%s matched %u/%u output words\n", triangle ? "AIR triangle trace hits and misses" : air ? "AIR ray generation with triangle ray queries" :
        "Two callable records, procedural hit group and miss", invocations, invocations);
    vkDestroyCommandPool(device, commands, NULL);
    vkDestroyDescriptorPool(device, pool, NULL);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyDescriptorSetLayout(device, descriptors, NULL);
    vkDestroyAccelerationStructureKHR(device, top, NULL);
    vkDestroyAccelerationStructureKHR(device, bottom, NULL);
    free_buffer(device, top_scratch);
    free_buffer(device, top_storage);
    free_buffer(device, bottom_scratch);
    free_buffer(device, bottom_storage);
    free_buffer(device, instances);
    free_buffer(device, geometry);
    if (air) free_buffer(device, addresses);
    vkUnmapMemory(device, memory);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}
