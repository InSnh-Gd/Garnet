/* Clean-room Layer 2 Vulkan RX 9060 XT target test for ABI v2 + FSR 4.1.2 FP8 capability envelope.
 * Usage: test-fsr41-provider <ICD_PATH> <BUILD_DIR>
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include "fsr41-mock-provider.h"
#include "garnet_fx_loader.h"

#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        return 1; \
    } \
} while (0)

#define CHECK_VK(expr) do { \
    VkResult r_ = (expr); \
    if (r_ != VK_SUCCESS) { \
        fprintf(stderr, "FAIL %s:%d: %s = %d\n", __FILE__, __LINE__, #expr, (int)r_); \
        return 1; \
    } \
} while (0)

static uint8_t encode_e4m3_1_0(void) { return 0x38u; } /* 1.0 in FP8 E4M3 */

static uint32_t *read_spv(const char *path, size_t *bytes_out) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0 || (n & 3) != 0) { fclose(f); return NULL; }
    uint32_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *bytes_out = (size_t)n;
    return buf;
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <RADV_ICD_LIBRARY> <BUILD_DIR>\n", argv[0]);
        return 2;
    }
    void *icd = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    REQUIRE(icd);
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(icd, "vkGetInstanceProcAddr");
    REQUIRE(gipa);

    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    REQUIRE(vkCreateInstance);
    VkInstance instance = VK_NULL_HANDLE;
    CHECK_VK(vkCreateInstance(&(VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "test-fsr41-provider",
            .apiVersion = VK_API_VERSION_1_4,
        },
    }, NULL, &instance));

    PFN_vkEnumeratePhysicalDevices vkEnumPD = (PFN_vkEnumeratePhysicalDevices)gipa(instance, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties vkGetQFP = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties vkGetMP = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(instance, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR vkGetCoop = (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)gipa(instance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
    PFN_vkCreateDevice vkCreateDevice = (PFN_vkCreateDevice)gipa(instance, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)gipa(instance, "vkGetDeviceProcAddr");
    PFN_vkDestroyInstance vkDestroyInstance = (PFN_vkDestroyInstance)gipa(instance, "vkDestroyInstance");
    REQUIRE(vkEnumPD && vkGetQFP && vkGetMP && vkGetCoop && vkCreateDevice && gdpa && vkDestroyInstance);

    uint32_t pd_count = 1;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    CHECK_VK(vkEnumPD(instance, &pd_count, &physical));
    REQUIRE(pd_count >= 1);

    uint32_t qf_count = 16;
    VkQueueFamilyProperties qfs[16];
    vkGetQFP(physical, &qf_count, qfs);
    uint32_t family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i)
        if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) == (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) { family = i; break; }
    REQUIRE(family != UINT32_MAX);

    uint32_t mat_count = 0;
    CHECK_VK(vkGetCoop(physical, &mat_count, NULL));
    REQUIRE(mat_count > 0);
    VkCooperativeMatrixPropertiesKHR *mat_rows = calloc(mat_count, sizeof(*mat_rows));
    REQUIRE(mat_rows);
    for (uint32_t i = 0; i < mat_count; ++i) mat_rows[i].sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
    CHECK_VK(vkGetCoop(physical, &mat_count, mat_rows));

    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
        .computeDerivativeGroupLinear = VK_TRUE,
        .computeDerivativeGroupQuads = VK_TRUE,
    };
    VkPhysicalDeviceShaderFloat8FeaturesEXT float8 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
        .pNext = &deriv,
        .shaderFloat8 = VK_TRUE,
        .shaderFloat8CooperativeMatrix = VK_TRUE,
    };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
        .pNext = &float8,
        .cooperativeMatrix = VK_TRUE,
    };
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &coop,
        .subgroupSizeControl = VK_TRUE,
        .computeFullSubgroups = VK_TRUE,
        .synchronization2 = VK_TRUE,
        .shaderIntegerDotProduct = VK_TRUE,
        .maintenance4 = VK_TRUE,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
        .storageBuffer8BitAccess = VK_TRUE,
        .shaderFloat16 = VK_TRUE,
        .shaderInt8 = VK_TRUE,
        .scalarBlockLayout = VK_TRUE,
        .vulkanMemoryModel = VK_TRUE,
        .vulkanMemoryModelDeviceScope = VK_TRUE,
    };
    VkPhysicalDeviceVulkan11Features f11 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &f12,
        .storageBuffer16BitAccess = VK_TRUE,
        .variablePointersStorageBuffer = VK_TRUE,
        .variablePointers = VK_TRUE,
    };
    VkPhysicalDeviceFeatures f10 = {
        .shaderStorageImageExtendedFormats = VK_TRUE,
        .shaderStorageImageReadWithoutFormat = VK_TRUE,
        .shaderStorageImageWriteWithoutFormat = VK_TRUE,
    };
    const char *exts[] = {
        VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,
        VK_EXT_SHADER_FLOAT8_EXTENSION_NAME,
        VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME,
    };
    float prio = 1.0f;
    VkDevice device = VK_NULL_HANDLE;
    CHECK_VK(vkCreateDevice(physical, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f11,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        },
        .enabledExtensionCount = (uint32_t)(sizeof(exts) / sizeof(*exts)),
        .ppEnabledExtensionNames = exts,
        .pEnabledFeatures = &f10,
    }, NULL, &device));

#define DEV_FN(n) PFN_##n n = (PFN_##n)gdpa(device, #n); REQUIRE(n)
    DEV_FN(vkGetDeviceQueue); DEV_FN(vkDestroyDevice);
    DEV_FN(vkCreateShaderModule); DEV_FN(vkDestroyShaderModule);
    DEV_FN(vkCreateDescriptorSetLayout); DEV_FN(vkDestroyDescriptorSetLayout);
    DEV_FN(vkCreatePipelineLayout); DEV_FN(vkDestroyPipelineLayout);
    DEV_FN(vkCreateComputePipelines); DEV_FN(vkDestroyPipeline);
    DEV_FN(vkCreateBuffer); DEV_FN(vkDestroyBuffer); DEV_FN(vkGetBufferMemoryRequirements);
    DEV_FN(vkAllocateMemory); DEV_FN(vkFreeMemory); DEV_FN(vkBindBufferMemory); DEV_FN(vkMapMemory);
    DEV_FN(vkCreateImage); DEV_FN(vkDestroyImage); DEV_FN(vkGetImageMemoryRequirements); DEV_FN(vkBindImageMemory);
    DEV_FN(vkCreateImageView); DEV_FN(vkDestroyImageView);
    DEV_FN(vkCreateDescriptorPool); DEV_FN(vkDestroyDescriptorPool);
    DEV_FN(vkAllocateDescriptorSets); DEV_FN(vkUpdateDescriptorSets);
    DEV_FN(vkCreateCommandPool); DEV_FN(vkDestroyCommandPool);
    DEV_FN(vkAllocateCommandBuffers); DEV_FN(vkBeginCommandBuffer); DEV_FN(vkEndCommandBuffer);
    DEV_FN(vkResetCommandBuffer); DEV_FN(vkCmdPipelineBarrier2);
    DEV_FN(vkCreateFence); DEV_FN(vkDestroyFence); DEV_FN(vkWaitForFences); DEV_FN(vkResetFences);
    DEV_FN(vkQueueSubmit);
#undef DEV_FN

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, family, 0, &queue);

    garnet_fx_vk_host_t host = {
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2,
        .struct_size = (uint32_t)sizeof(host),
        .instance = instance,
        .physical_device = physical,
        .device = device,
        .queue = queue,
        .queue_family = family,
        .get_instance_proc_addr = gipa,
        .get_device_proc_addr = gdpa,
        .matrix_count = mat_count,
        .matrix_rows = mat_rows,
        .vk_api_version = VK_API_VERSION_1_4,
        .subgroup_size = 32u,
        .min_subgroup_size = 32u,
        .max_subgroup_size = 64u,
        .host_features = GARNET_FX_HOST_PROFILE_RDNA4_FSR41_FP8 |
                         GARNET_FX_HOST_FEAT_SHADER_INT_DOT_PRODUCT |
                         GARNET_FX_HOST_FEAT_COMPUTE_DERIVATIVES_QUADS,
    };

    char prov_path[4096], spv_path[4096];
    REQUIRE(snprintf(prov_path, sizeof(prov_path), "%s/fsr41-mock.provider", argv[2]) < (int)sizeof(prov_path));
    REQUIRE(snprintf(spv_path, sizeof(spv_path), "%s/fsr41-mock-fp8.spv", argv[2]) < (int)sizeof(spv_path));
    REQUIRE(setenv("GARNET_FSR4_PROVIDER_PATH", prov_path, 1) == 0);

    garnet_fx_loaded_provider_t loaded = {0};
    REQUIRE(garnet_fx_provider_load(&host, &loaded));
    REQUIRE(loaded.ops.abi_version == GARNET_FX_PROVIDER_ABI_VERSION_2);
    fsr41_mock_configure_fn mock_cfg = (fsr41_mock_configure_fn)dlsym(loaded.handle, "fsr41_mock_configure");
    REQUIRE(mock_cfg);

    size_t spv_bytes = 0;
    uint32_t *spv_code = read_spv(spv_path, &spv_bytes);
    REQUIRE(spv_code && spv_bytes > 0);
    VkShaderModule mod = VK_NULL_HANDLE;
    CHECK_VK(vkCreateShaderModule(device, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spv_bytes, .pCode = spv_code,
    }, NULL, &mod));
    free(spv_code);

    VkDescriptorSetLayoutBinding bindings[4] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    CHECK_VK(vkCreateDescriptorSetLayout(device, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 4, .pBindings = bindings,
    }, NULL, &dsl));
    VkPipelineLayout pl = VK_NULL_HANDLE;
    CHECK_VK(vkCreatePipelineLayout(device, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
    }, NULL, &pl));
    VkPipeline pipe = VK_NULL_HANDLE;
    CHECK_VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &(VkComputePipelineCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = mod, .pName = "main"},
        .layout = pl,
    }, NULL, &pipe));

    VkPhysicalDeviceMemoryProperties mp;
    vkGetMP(physical, &mp);
    VkBuffer bufs[3] = {0};
    VkDeviceMemory mems[3] = {0};
    void *maps[3] = {0};
    const VkDeviceSize sizes[3] = {256, 256, 256 * sizeof(float)};
    for (int i = 0; i < 3; ++i) {
        CHECK_VK(vkCreateBuffer(device, &(VkBufferCreateInfo){
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizes[i], .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        }, NULL, &bufs[i]));
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(device, bufs[i], &mr);
        uint32_t mt = find_mem_type(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        REQUIRE(mt != UINT32_MAX);
        CHECK_VK(vkAllocateMemory(device, &(VkMemoryAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = mt,
        }, NULL, &mems[i]));
        CHECK_VK(vkBindBufferMemory(device, bufs[i], mems[i], 0));
        CHECK_VK(vkMapMemory(device, mems[i], 0, sizes[i], 0, &maps[i]));
    }
    memset(maps[0], encode_e4m3_1_0(), 256);
    memset(maps[1], encode_e4m3_1_0(), 256);
    memset(maps[2], 0, 256 * sizeof(float));

    VkImage out_img = VK_NULL_HANDLE;
    CHECK_VK(vkCreateImage(device, &(VkImageCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R16G16B16A16_SFLOAT, .extent = {256, 256, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_STORAGE_BIT,
    }, NULL, &out_img));
    VkMemoryRequirements imr;
    vkGetImageMemoryRequirements(device, out_img, &imr);
    uint32_t imt = find_mem_type(&mp, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    REQUIRE(imt != UINT32_MAX);
    VkDeviceMemory img_mem = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateMemory(device, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = imr.size, .memoryTypeIndex = imt,
    }, NULL, &img_mem));
    CHECK_VK(vkBindImageMemory(device, out_img, img_mem, 0));
    VkImageView out_view = VK_NULL_HANDLE;
    CHECK_VK(vkCreateImageView(device, &(VkImageViewCreateInfo){
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = out_img, .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R16G16B16A16_SFLOAT, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    }, NULL, &out_view));

    VkDescriptorPoolSize psizes[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    VkDescriptorPool dpool = VK_NULL_HANDLE;
    CHECK_VK(vkCreateDescriptorPool(device, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = psizes,
    }, NULL, &dpool));
    VkDescriptorSet dset = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateDescriptorSets(device, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dpool, .descriptorSetCount = 1, .pSetLayouts = &dsl,
    }, &dset));
    VkDescriptorBufferInfo binfo[3] = {{bufs[0], 0, sizes[0]}, {bufs[1], 0, sizes[1]}, {bufs[2], 0, sizes[2]}};
    VkDescriptorImageInfo iinfo = {VK_NULL_HANDLE, out_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[4] = {
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &binfo[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &binfo[1]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 2, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &binfo[2]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = dset, .dstBinding = 3, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &iinfo},
    };
    vkUpdateDescriptorSets(device, 4, writes, 0, NULL);

    CHECK_VK(mock_cfg(&(fsr41_mock_dispatch_t){pipe, pl, dset, 1u, 1u}));

    const garnet_fx_effect_desc_t up_desc = {
        .input_extent = {128, 128}, .output_extent = {256, 256},
        .color_format = VK_FORMAT_R16G16B16A16_SFLOAT, .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .struct_size = (uint32_t)sizeof(garnet_fx_effect_desc_t),
        .effect_flags = GARNET_FX_EFFECT_METAL4_TIMELINE,
    };
    void *upscaler = loaded.ops.create_temporal_upscaler(&host, &up_desc);
    REQUIRE(upscaler);
    if (loaded.ops.configure) CHECK_VK(loaded.ops.configure(upscaler, 1u, 1u, NULL));

    const garnet_fx_effect_desc_t fg_desc = {
        .input_extent = {128, 128}, .output_extent = {256, 256},
        .color_format = VK_FORMAT_R16G16B16A16_SFLOAT, .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .struct_size = (uint32_t)sizeof(garnet_fx_effect_desc_t),
        .effect_flags = GARNET_FX_EFFECT_PAIRED_SCALER | GARNET_FX_EFFECT_METAL4_TIMELINE,
        .paired_upscaler_effect = upscaler,
    };
    void *interp = loaded.ops.create_frame_interpolator(&host, &fg_desc);
    REQUIRE(interp);

    VkCommandPool cpool = VK_NULL_HANDLE;
    CHECK_VK(vkCreateCommandPool(device, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family,
    }, NULL, &cpool));
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateCommandBuffers(device, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1,
    }, &cmd));
    VkFence fence = VK_NULL_HANDLE;
    CHECK_VK(vkCreateFence(device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &fence));

    for (uint64_t fid = 0; fid < 3u; ++fid) {
        CHECK_VK(vkResetFences(device, 1, &fence));
        CHECK_VK(vkResetCommandBuffer(cmd, 0));
        CHECK_VK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
        if (fid == 0u) {
            const VkImageMemoryBarrier2 ib = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                .image = out_img,
                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
            };
            vkCmdPipelineBarrier2(cmd, &(VkDependencyInfo){
                .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &ib,
            });
        }
        garnet_fx_frame_t frame = {
            .output = {out_img, out_view, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_LAYOUT_GENERAL, {256, 256}},
            .input_content_extent = {128, 128},
            .delta_time_seconds = 1.0f / 60.0f,
            .reset = (fid == 0u) ? VK_TRUE : VK_FALSE,
            .struct_size = (uint32_t)sizeof(garnet_fx_frame_t),
            .frame_id = fid,
            .near_plane = 0.1f, .far_plane = 1000.0f, .vertical_fov_radians = 1.0472f, .aspect_ratio = 1.0f,
            .view_space_to_meters = 1.0f,
            .interpolation_rect = {{0, 0}, {256, 256}},
        };
        garnet_fx_submission_t sub_up = {0}, sub_fg = {0};
        CHECK_VK(loaded.ops.encode_temporal_upscaler(upscaler, cmd, &frame, &sub_up));
        CHECK_VK(loaded.ops.encode_frame_interpolator(interp, cmd, &frame, &sub_fg));
        CHECK_VK(vkEndCommandBuffer(cmd));
        CHECK_VK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd,
        }, fence));
        CHECK_VK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
        if (sub_up.release) sub_up.release(sub_up.context);
        if (sub_fg.release) sub_fg.release(sub_fg.context);
    }

    const float *out_vals = (const float *)maps[2];
    float max_err = 0.0f;
    for (int i = 0; i < 256; ++i) {
        float err = fabsf(out_vals[i] - 16.0f);
        if (err > max_err) max_err = err;
    }
    REQUIRE(max_err <= 1e-3f);
    printf("test-fsr41-provider: 3 frames FP8 WMMA + paired scaler + sync2 passed (max_abs_error=%.6f)\n", max_err);

    loaded.ops.destroy(interp);
    loaded.ops.destroy(upscaler);
    garnet_fx_provider_unload(&loaded);
    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, cpool, NULL);
    vkDestroyDescriptorPool(device, dpool, NULL);
    vkDestroyImageView(device, out_view, NULL);
    vkDestroyImage(device, out_img, NULL);
    vkFreeMemory(device, img_mem, NULL);
    for (int i = 0; i < 3; ++i) { vkDestroyBuffer(device, bufs[i], NULL); vkFreeMemory(device, mems[i], NULL); }
    vkDestroyPipeline(device, pipe, NULL);
    vkDestroyPipelineLayout(device, pl, NULL);
    vkDestroyDescriptorSetLayout(device, dsl, NULL);
    vkDestroyShaderModule(device, mod, NULL);
    vkDestroyDevice(device, NULL);
    free(mat_rows);
    vkDestroyInstance(instance, NULL);
    dlclose(icd);
    return 0;
}
