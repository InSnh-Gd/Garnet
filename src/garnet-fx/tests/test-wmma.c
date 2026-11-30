#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES

#include "garnet_fx_loader.h"
#include "wmma-provider.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INSTANCE_COMMANDS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceMemoryProperties) X(EnumerateDeviceExtensionProperties) \
    X(GetPhysicalDeviceCooperativeMatrixPropertiesKHR) X(CreateDevice) X(GetDeviceProcAddr)
#define DEVICE_COMMANDS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
    X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateComputePipelines) X(DestroyPipeline) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) X(CmdWriteTimestamp) X(GetQueryPoolResults) \
    X(CmdPipelineBarrier) X(CreateFence) X(DestroyFence) X(QueueSubmit) X(WaitForFences)
#define DECLARE(command) static PFN_vk##command vk##command;
INSTANCE_COMMANDS(DECLARE)
DEVICE_COMMANDS(DECLARE)

static void fail(const char *reason) {
    fprintf(stderr, "%s\n", reason);
    exit(EXIT_FAILURE);
}

#define REQUIRE(condition) do { if (!(condition)) fail(#condition); } while (0)
#define VK_TRY(call) do { VkResult result = (call); if (result != VK_SUCCESS) { \
    fprintf(stderr, "%s returned %d\n", #call, result); exit(EXIT_FAILURE); } } while (0)

typedef struct {
    const char *name;
    VkComponentTypeKHR type;
    uint32_t tile, bytes;
    uint16_t bits[4];
} matrix_case_t;

static const matrix_case_t cases[] = {
    {"e4m3", VK_COMPONENT_TYPE_FLOAT8_E4M3_EXT, 16, 1, {0xb8, 0x00, 0x38, 0x40}},
    {"e5m2", VK_COMPONENT_TYPE_FLOAT8_E5M2_EXT, 16, 1, {0xbc, 0x00, 0x3c, 0x40}},
    {"bf16", VK_COMPONENT_TYPE_BFLOAT16_KHR, 16, 2, {0xbf80, 0x0000, 0x3f80, 0x4000}},
    {"f16", VK_COMPONENT_TYPE_FLOAT16_KHR, 16, 2, {0xbc00, 0x0000, 0x3c00, 0x4000}},
    {"host-f16", VK_COMPONENT_TYPE_FLOAT16_KHR, 8, 2, {0xbc00, 0x0000, 0x3c00, 0x4000}},
};

typedef struct {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *mapped;
} host_buffer_t;

static host_buffer_t storage_buffer(VkDevice device, const VkPhysicalDeviceMemoryProperties *props,
                                    VkDeviceSize size) {
    host_buffer_t out;
    VK_TRY(vkCreateBuffer(device, &(VkBufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    }, NULL, &out.buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, out.buffer, &req);
    uint32_t memory_index = 0;
    const VkMemoryPropertyFlags flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (; memory_index < props->memoryTypeCount; ++memory_index)
        if ((req.memoryTypeBits & (1u << memory_index)) &&
            (props->memoryTypes[memory_index].propertyFlags & flags) == flags) break;
    REQUIRE(memory_index != props->memoryTypeCount);
    VK_TRY(vkAllocateMemory(device, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = memory_index,
    }, NULL, &out.memory));
    VK_TRY(vkBindBufferMemory(device, out.buffer, out.memory, 0));
    VK_TRY(vkMapMemory(device, out.memory, 0, size, 0, &out.mapped));
    return out;
}

static void write_input(const matrix_case_t *matrix, void *mapped, uint32_t index, uint32_t value) {
    if (matrix->bytes == 1) ((uint8_t *)mapped)[index] = matrix->bits[value];
    else ((uint16_t *)mapped)[index] = matrix->bits[value];
}

int main(int argc, char **argv) {
    if (argc != 4 && argc != 5)
        fail("usage: test-wmma <Vulkan loader or RADV ICD library> <build directory> <e4m3|e5m2|bf16|f16|host-f16> [groups]");
    const matrix_case_t *matrix = NULL;
    for (size_t index = 0; index < sizeof(cases) / sizeof(*cases); ++index)
        if (!strcmp(argv[3], cases[index].name)) matrix = &cases[index];
    REQUIRE(matrix != NULL);
    uint32_t groups = 4096;
    if (argc == 5) {
        char *end = NULL;
        unsigned long parsed = strtoul(argv[4], &end, 10);
        REQUIRE(end && *end == '\0' && parsed >= 1 && parsed <= 1048576ul);
        groups = (uint32_t)parsed;
    }
    const uint32_t tile = matrix->tile, elements = tile * tile;
    const bool fp8 = matrix->bytes == 1, bf16 = matrix->type == VK_COMPONENT_TYPE_BFLOAT16_KHR;
    void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!library) fail(dlerror());
    PFN_vkGetInstanceProcAddr get_instance = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
    if (!get_instance) get_instance = (PFN_vkGetInstanceProcAddr)dlsym(library, "vkGetInstanceProcAddr");
    REQUIRE(get_instance);
    PFN_vkCreateInstance create_instance = (PFN_vkCreateInstance)get_instance(NULL, "vkCreateInstance");
    REQUIRE(create_instance);
    VkInstance instance;
    VK_TRY(create_instance(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "Garnet WMMA test", .apiVersion = VK_API_VERSION_1_3},
    }, NULL, &instance));
#define LOAD_INSTANCE(command) vk##command = (PFN_vk##command)get_instance(instance, "vk" #command); REQUIRE(vk##command);
    INSTANCE_COMMANDS(LOAD_INSTANCE)
    uint32_t count = 0;
    VK_TRY(vkEnumeratePhysicalDevices(instance, &count, NULL));
    if (count != 1) fail("select a single Vulkan device with the ICD configuration");
    VkPhysicalDevice physical;
    VK_TRY(vkEnumeratePhysicalDevices(instance, &count, &physical));
    VkPhysicalDeviceVulkan13Properties props13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &props13};
    vkGetPhysicalDeviceProperties2(physical, &props);
    const char *device_name = props.properties.deviceName;
    printf("device=%s matrix=%s tile=%u\n", device_name, matrix->name, tile);
    REQUIRE(props.properties.apiVersion >= VK_API_VERSION_1_3);
    REQUIRE((props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) == (tile == 8));
    const char *extensions[] = {VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        fp8 ? VK_EXT_SHADER_FLOAT8_EXTENSION_NAME : VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME};
    const uint32_t extension_count = fp8 || bf16 ? 2 : 1;
    VK_TRY(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, NULL));
    VkExtensionProperties *available = calloc(count, sizeof(*available));
    REQUIRE(available);
    VK_TRY(vkEnumerateDeviceExtensionProperties(physical, NULL, &count, available));
    for (uint32_t want = 0; want < extension_count; ++want) {
        bool found = false;
        for (uint32_t index = 0; index < count; ++index)
            if (!strcmp(available[index].extensionName, extensions[want])) found = true;
        if (!found) fail(extensions[want]);
    }
    free(available);
    VkPhysicalDeviceShaderFloat8FeaturesEXT fp8_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceShaderBfloat16FeaturesKHR bf16_features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cooperative = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
        .pNext = fp8 ? (void *)&fp8_features : bf16 ? (void *)&bf16_features : NULL,
    };
    VkPhysicalDeviceVulkan13Features features13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &cooperative,
    };
    VkPhysicalDeviceVulkan12Features features12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &features13,
    };
    VkPhysicalDevice16BitStorageFeatures storage16 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES, .pNext = &features12,
    };
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &storage16};
    vkGetPhysicalDeviceFeatures2(physical, &features);
    REQUIRE(features13.maintenance4 && features13.subgroupSizeControl && features13.computeFullSubgroups &&
            (props13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT));
    REQUIRE(cooperative.cooperativeMatrix && features12.vulkanMemoryModel);
    if (fp8) REQUIRE(fp8_features.shaderFloat8 && fp8_features.shaderFloat8CooperativeMatrix &&
                     features12.storageBuffer8BitAccess);
    if (bf16) REQUIRE(bf16_features.shaderBFloat16Type && bf16_features.shaderBFloat16CooperativeMatrix);
    if (!fp8) REQUIRE(storage16.storageBuffer16BitAccess && (bf16 || features12.shaderFloat16));
    features12 = (VkPhysicalDeviceVulkan12Features){.sType = features12.sType, .pNext = &features13,
        .vulkanMemoryModel = VK_TRUE, .storageBuffer8BitAccess = fp8, .shaderFloat16 = !fp8 && !bf16,
    };
    features13 = (VkPhysicalDeviceVulkan13Features){.sType = features13.sType, .pNext = &cooperative,
        .maintenance4 = VK_TRUE, .subgroupSizeControl = VK_TRUE, .computeFullSubgroups = VK_TRUE,
    };
    storage16 = (VkPhysicalDevice16BitStorageFeatures){.sType = storage16.sType, .pNext = &features12,
        .storageBuffer16BitAccess = !fp8,
    };
    cooperative.cooperativeMatrixRobustBufferAccess = VK_FALSE;
    bf16_features.shaderBFloat16DotProduct = VK_FALSE;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    VkQueueFamilyProperties *families = calloc(count, sizeof(*families));
    REQUIRE(families);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    for (; family < count; ++family)
        if ((families[family].queueFlags & VK_QUEUE_COMPUTE_BIT) && families[family].timestampValidBits) break;
    REQUIRE(family < count);
    const uint32_t timestamp_bits = families[family].timestampValidBits;
    free(families);
    REQUIRE(groups <= props.properties.limits.maxComputeWorkGroupCount[0]);
    VK_TRY(vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(physical, &count, NULL));
    REQUIRE(count > 0);
    VkCooperativeMatrixPropertiesKHR *rows = calloc(count, sizeof(*rows));
    REQUIRE(rows);
    for (uint32_t index = 0; index < count; ++index) rows[index].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
    VK_TRY(vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR(physical, &count, rows));

    VkDevice device;
    VK_TRY(vkCreateDevice(physical, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &storage16,
        .enabledExtensionCount = extension_count, .ppEnabledExtensionNames = extensions,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
            .queueCount = 1, .pQueuePriorities = &(float){1.0f},
        },
    }, NULL, &device));
#define LOAD_DEVICE(command) vk##command = (PFN_vk##command)vkGetDeviceProcAddr(device, "vk" #command); REQUIRE(vk##command);
    DEVICE_COMMANDS(LOAD_DEVICE)
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    garnet_fx_vk_host_t host = {.abi_version = GARNET_FX_PROVIDER_ABI_VERSION, .struct_size = sizeof(host),
        .instance = instance, .physical_device = physical, .device = device, .queue = queue, .queue_family = family,
        .get_instance_proc_addr = get_instance, .get_device_proc_addr = vkGetDeviceProcAddr, .matrix_count = count, .matrix_rows = rows,
    };
    char path[4096];
    int length = snprintf(path, sizeof(path), "%s/wmma.provider", argv[2]);
    REQUIRE(length > 0 && (size_t)length < sizeof(path));
    REQUIRE(setenv("GARNET_FSR4_PROVIDER_PATH", path, 1) == 0);
    garnet_fx_loaded_provider_t provider = {0};
    REQUIRE(garnet_fx_provider_load(&host, &provider));
    wmma_configure_fn configure = (wmma_configure_fn)dlsym(provider.handle, "wmma_configure");
    REQUIRE(configure);

    VkPhysicalDeviceMemoryProperties memory_properties;
    vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
    const size_t total_elements = (size_t)groups * (size_t)elements;
    const size_t sizes[] = {(size_t)elements * matrix->bytes, (size_t)elements * matrix->bytes, total_elements * sizeof(float)};
    host_buffer_t buffers[3];
    VkDescriptorSetLayoutBinding bindings[3];
    VkDescriptorBufferInfo buffer_infos[3];
    for (uint32_t index = 0; index < 3; ++index) {
        buffers[index] = storage_buffer(device, &memory_properties, sizes[index]);
        bindings[index] = (VkDescriptorSetLayoutBinding){.binding = index, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
        buffer_infos[index] = (VkDescriptorBufferInfo){.buffer = buffers[index].buffer, .range = sizes[index]};
    }
    int left[256], right[256], expected[256];
    for (uint32_t row = 0; row < tile; ++row) {
        for (uint32_t column = 0; column < tile; ++column) {
            uint32_t index = row * tile + column;
            uint32_t lhs = (index ^ (row * 7 + column / 3)) % 4;
            uint32_t rhs = (row * 5 + column * 3 + row * column + row / 3) % 4;
            write_input(matrix, buffers[0].mapped, index, lhs);
            write_input(matrix, buffers[1].mapped, index, rhs);
            left[index] = (int)lhs - 1;
            right[index] = (int)rhs - 1;
        }
    }
    for (uint32_t row = 0; row < tile; ++row)
        for (uint32_t column = 0; column < tile; ++column) {
            int total = 0;
            for (uint32_t inner = 0; inner < tile; ++inner) total += left[row * tile + inner] * right[inner * tile + column];
            expected[row * tile + column] = total;
        }
    float *output = buffers[2].mapped;
    for (size_t index = 0; index < total_elements; ++index) output[index] = NAN;

    VkDescriptorSetLayout set_layout;
    VK_TRY(vkCreateDescriptorSetLayout(device, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = bindings,
    }, NULL, &set_layout));
    VkDescriptorPool pool;
    VK_TRY(vkCreateDescriptorPool(device, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 3},
    }, NULL, &pool));
    VkDescriptorSet descriptors;
    VK_TRY(vkAllocateDescriptorSets(device, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
        .descriptorSetCount = 1, .pSetLayouts = &set_layout,
    }, &descriptors));
    VkWriteDescriptorSet writes[3];
    for (uint32_t index = 0; index < 3; ++index) writes[index] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptors, .dstBinding = index, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer_infos[index],
    };
    vkUpdateDescriptorSets(device, 3, writes, 0, NULL);
    VkPipelineLayout layout;
    VK_TRY(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout,
    }, NULL, &layout));
    length = snprintf(path, sizeof(path), "%s/wmma-%s.spv", argv[2], matrix->name);
    REQUIRE(length > 0 && (size_t)length < sizeof(path));
    FILE *shader_file = fopen(path, "rb");
    REQUIRE(shader_file);
    uint32_t code[4096];
    size_t code_size = fread(code, 1, sizeof(code), shader_file);
    REQUIRE(feof(shader_file) && !ferror(shader_file) && code_size >= 20 && code_size % 4 == 0);
    fclose(shader_file);
    VkShaderModule shader;
    VK_TRY(vkCreateShaderModule(device, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code_size, .pCode = code,
    }, NULL, &shader));
    const uint32_t subgroup = props13.minSubgroupSize;
    VkPipeline pipeline;
    wmma_dispatch_t invalid = {.type = matrix->type, .tile = tile + 1, .groups = groups, .layout = layout, .descriptors = descriptors};
    REQUIRE(configure(&invalid) == VK_ERROR_FEATURE_NOT_PRESENT);
    VK_TRY(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT, .module = shader, .pName = "main",
            .pNext = &(VkPipelineShaderStageRequiredSubgroupSizeCreateInfo){
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = subgroup,
            },
            .pSpecializationInfo = &(VkSpecializationInfo){.mapEntryCount = 1,
                .pMapEntries = &(VkSpecializationMapEntry){.constantID = 0, .size = sizeof(subgroup)},
                .dataSize = sizeof(subgroup), .pData = &subgroup,
            },
        },
    }, NULL, &pipeline));
    VK_TRY(configure(&(wmma_dispatch_t){.type = matrix->type, .tile = tile, .groups = groups,
        .pipeline = pipeline, .layout = layout, .descriptors = descriptors,
    }));
    void *effect = provider.ops.create_temporal_upscaler(&host, &(garnet_fx_effect_desc_t){0});
    REQUIRE(effect);
    VkCommandPool commands;
    VK_TRY(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
    }, NULL, &commands));
    VkCommandBuffer command;
    VK_TRY(vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = commands,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    }, &command));
    VkQueryPool timestamps;
    VK_TRY(vkCreateQueryPool(device, &(VkQueryPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2,
    }, NULL, &timestamps));
    VkFence fence;
    VK_TRY(vkCreateFence(device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &fence));
    VK_TRY(vkBeginCommandBuffer(command, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    }));
    vkCmdResetQueryPool(command, timestamps, 0, 2);
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, timestamps, 0);
    garnet_fx_submission_t submission = {0};
    VK_TRY(provider.ops.encode_temporal_upscaler(effect, command, &(garnet_fx_frame_t){0}, &submission));
    vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 1);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
        1, &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_HOST_READ_BIT}, 0, NULL, 0, NULL);
    VK_TRY(vkEndCommandBuffer(command));
    VK_TRY(vkQueueSubmit(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &command}, fence));
    VK_TRY(vkWaitForFences(device, 1, &fence, VK_TRUE, 15000000000ULL));
    uint64_t ticks[2];
    VK_TRY(vkGetQueryPoolResults(device, timestamps, 0, 2, sizeof(ticks), ticks, sizeof(ticks[0]), VK_QUERY_RESULT_64_BIT));
    const uint64_t mask = timestamp_bits < 64 ? ((UINT64_C(1) << timestamp_bits) - 1) : UINT64_MAX;
    const double nanoseconds = ((ticks[1] - ticks[0]) & mask) * (double)props.properties.limits.timestampPeriod;
    REQUIRE(nanoseconds > 0);
    int status = EXIT_SUCCESS;
    for (size_t index = 0; index < total_elements; ++index) {
        if (output[index] != (float)expected[index % elements]) {
            fprintf(stderr, "tile %zu element %zu: got %g expected %d\n", index / elements, index % elements,
                    (double)output[index], expected[index % elements]);
            status = EXIT_FAILURE;
            break;
        }
    }
    if (status == EXIT_SUCCESS)
        printf("PASS tiles=%u subgroup=%u elements=%zu max_abs_error=0 dispatch_ms=%.6f dispatch_tflops=%.6f\n",
               groups, subgroup, total_elements, nanoseconds / 1e6,
               (2.0 * (double)groups * (double)tile * (double)elements) / (nanoseconds * 1000.0));

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, commands, NULL);
    if (submission.release) submission.release(submission.context);
    provider.ops.destroy(effect);
    garnet_fx_provider_unload(&provider);
    vkDestroyQueryPool(device, timestamps, NULL);
    vkDestroyPipeline(device, pipeline, NULL);
    vkDestroyShaderModule(device, shader, NULL);
    vkDestroyPipelineLayout(device, layout, NULL);
    vkDestroyDescriptorPool(device, pool, NULL);
    vkDestroyDescriptorSetLayout(device, set_layout, NULL);
    for (uint32_t index = 0; index < 3; ++index) {
        vkUnmapMemory(device, buffers[index].memory);
        vkDestroyBuffer(device, buffers[index].buffer, NULL);
        vkFreeMemory(device, buffers[index].memory, NULL);
    }
    free(rows);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    dlclose(library);
    return status;
}
