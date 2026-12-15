// test-xlate-v4-vulkan.c - End-to-end live Vulkan execution test (e.g. Mesa Lavapipe)
// exercising libgarnetxlate ABI v4 translation + garnet_xlate_v4_bind.h Set-0/Set-1
// Bindless heap + PushConstant/SpecKey (DeepThreadgroup) binder on real compute
// and linked vertex+fragment graphics pipelines.
//
// Env vars (skips cleanly with exit 0 if GARNET_XLATE_V4_LIB or Vulkan is absent):
//   GARNET_XLATE_V4_LIB          path to libgarnetxlate.so / .dylib
//   GARNET_XLATE_V4_COMPUTE_AIR  path to compute .air bitcode (entry: v4_compute_test)
//   GARNET_XLATE_V4_RENDER_AIR   optional path to render .air bitcode (entries: a2c_full / a2c_color)
#include <assert.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VK_NO_PROTOTYPES
#include "../garnet_xlate_v4_bind.h"

#define VK_CHECK(expr) do { \
    VkResult _r = (expr); \
    if (_r != VK_SUCCESS) { \
        fprintf(stderr, "VK_CHECK failed (%d) at %s:%d: %s\n", (int)_r, __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

typedef struct {
    void *lib;
    PFN_vkGetInstanceProcAddr gipa;
    PFN_vkGetDeviceProcAddr gdpa;
    PFN_vkCreateInstance createInstance;
    PFN_vkDestroyInstance destroyInstance;
    PFN_vkEnumeratePhysicalDevices enumPds;
    PFN_vkGetPhysicalDeviceProperties2 getPdProps2;
    PFN_vkGetPhysicalDeviceFeatures2 getPdFeats2;
    PFN_vkGetPhysicalDeviceMemoryProperties getPdMem;
    PFN_vkGetPhysicalDeviceQueueFamilyProperties getPdQfp;
    PFN_vkCreateDevice createDevice;
    PFN_vkDestroyDevice destroyDevice;
    PFN_vkGetDeviceQueue getQueue;
    PFN_vkCreateBuffer createBuf;
    PFN_vkDestroyBuffer destroyBuf;
    PFN_vkGetBufferMemoryRequirements getBufMemReq;
    PFN_vkGetBufferDeviceAddress getBufAddr;
    PFN_vkCreateImage createImg;
    PFN_vkDestroyImage destroyImg;
    PFN_vkGetImageMemoryRequirements getImgMemReq;
    PFN_vkCreateImageView createImgView;
    PFN_vkDestroyImageView destroyImgView;
    PFN_vkAllocateMemory allocMem;
    PFN_vkFreeMemory freeMem;
    PFN_vkBindBufferMemory bindBufMem;
    PFN_vkBindImageMemory bindImgMem;
    PFN_vkMapMemory mapMem;
    PFN_vkUnmapMemory unmapMem;
    PFN_vkCreateCommandPool createCmdPool;
    PFN_vkDestroyCommandPool destroyCmdPool;
    PFN_vkAllocateCommandBuffers allocCmd;
    PFN_vkBeginCommandBuffer beginCmd;
    PFN_vkEndCommandBuffer endCmd;
    PFN_vkResetCommandBuffer resetCmd;
    PFN_vkQueueSubmit queueSubmit;
    PFN_vkQueueWaitIdle queueWaitIdle;
    PFN_vkCreateDescriptorSetLayout createDsl;
    PFN_vkDestroyDescriptorSetLayout destroyDsl;
    PFN_vkCreateDescriptorPool createDpool;
    PFN_vkDestroyDescriptorPool destroyDpool;
    PFN_vkAllocateDescriptorSets allocDsets;
    PFN_vkUpdateDescriptorSets updateDsets;
    PFN_vkCreatePipelineLayout createPl;
    PFN_vkDestroyPipelineLayout destroyPl;
    PFN_vkCreateShaderModule createSm;
    PFN_vkDestroyShaderModule destroySm;
    PFN_vkCreateComputePipelines createCompPipe;
    PFN_vkCreateGraphicsPipelines createGfxPipe;
    PFN_vkDestroyPipeline destroyPipe;
    PFN_vkCreateRenderPass createRp;
    PFN_vkDestroyRenderPass destroyRp;
    PFN_vkCreateFramebuffer createFb;
    PFN_vkDestroyFramebuffer destroyFb;
    PFN_vkCreateSampler createSamp;
    PFN_vkDestroySampler destroySamp;
    PFN_vkCmdBindPipeline cmdBindPipe;
    PFN_vkCmdBindDescriptorSets cmdBindDsets;
    PFN_vkCmdPushConstants cmdPush;
    PFN_vkCmdDispatch cmdDispatch;
    PFN_vkCmdBeginRenderPass cmdBeginRp;
    PFN_vkCmdEndRenderPass cmdEndRp;
    PFN_vkCmdSetViewport cmdSetVp;
    PFN_vkCmdSetScissor cmdSetSc;
    PFN_vkCmdBindVertexBuffers cmdBindVbuf;
    PFN_vkCmdDraw cmdDraw;
    PFN_vkCmdPipelineBarrier cmdBarrier;
    PFN_vkCmdCopyImageToBuffer cmdCopyImgToBuf;
    PFN_vkCmdCopyBufferToImage cmdCopyBufToImg;

    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue q;
    uint32_t qfi;
    VkCommandPool cmdPool;
    VkCommandBuffer cmd;
    VkPhysicalDeviceMemoryProperties mp;
    rdna4x_v4_device_profile_t prof;
    VkDescriptorSetLayout heapDsl;
    VkDescriptorPool heapPool;
    VkDescriptorSet heapSet;
    VkSampler defSamp[3];
} vk_ctx_t;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    uint64_t addr;
    size_t size;
} vk_buf_t;

static uint8_t *read_file_all(const char *path, size_t *outLen) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0) { fclose(f); return NULL; }
    rewind(f);
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return NULL; }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *outLen = (size_t)sz;
    return buf;
}

static uint32_t find_mem_type(const vk_ctx_t *v, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < v->mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (v->mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    }
    fprintf(stderr, "No matching Vulkan memory type (bits=0x%x want=0x%x)\n", bits, want);
    exit(1);
}

static vk_buf_t make_host_buf(const vk_ctx_t *v, size_t size, VkBufferUsageFlags usage) {
    vk_buf_t b;
    memset(&b, 0, sizeof b);
    b.size = size;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VK_CHECK(v->createBuf(v->dev, &bci, NULL, &b.buf));
    VkMemoryRequirements mr;
    v->getBufMemReq(v->dev, b.buf, &mr);
    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = mr.size,
        .memoryTypeIndex = find_mem_type(v, mr.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT),
    };
    VK_CHECK(v->allocMem(v->dev, &mai, NULL, &b.mem));
    VK_CHECK(v->bindBufMem(v->dev, b.buf, b.mem, 0));
    VK_CHECK(v->mapMem(v->dev, b.mem, 0, size, 0, &b.map));
    memset(b.map, 0, size);
    VkBufferDeviceAddressInfo ai = { .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = b.buf };
    b.addr = v->getBufAddr(v->dev, &ai);
    assert(b.addr != 0ull);
    return b;
}

static void destroy_buf(const vk_ctx_t *v, vk_buf_t *b) {
    if (b->map) v->unmapMem(v->dev, b->mem);
    if (b->buf) v->destroyBuf(v->dev, b->buf, NULL);
    if (b->mem) v->freeMem(v->dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int vk_init(vk_ctx_t *v) {
    memset(v, 0, sizeof *v);
    v->lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!v->lib) v->lib = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    if (!v->lib) return -1;
    *(void **)&v->gipa = dlsym(v->lib, "vkGetInstanceProcAddr");
    if (!v->gipa) return -1;
    v->createInstance = (PFN_vkCreateInstance)v->gipa(VK_NULL_HANDLE, "vkCreateInstance");
    if (!v->createInstance) return -1;

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "test-xlate-v4-vulkan",
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    if (v->createInstance(&ici, NULL, &v->inst) != VK_SUCCESS) return -1;

#define LOAD_I(f, n) v->f = (PFN_##n)v->gipa(v->inst, #n); assert(v->f != NULL)
    LOAD_I(destroyInstance, vkDestroyInstance);
    LOAD_I(enumPds, vkEnumeratePhysicalDevices);
    LOAD_I(getPdProps2, vkGetPhysicalDeviceProperties2);
    LOAD_I(getPdFeats2, vkGetPhysicalDeviceFeatures2);
    LOAD_I(getPdMem, vkGetPhysicalDeviceMemoryProperties);
    LOAD_I(getPdQfp, vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_I(createDevice, vkCreateDevice);
    LOAD_I(gdpa, vkGetDeviceProcAddr);
#undef LOAD_I

    uint32_t npd = 0;
    if (v->enumPds(v->inst, &npd, NULL) != VK_SUCCESS || npd == 0) return -1;
    VkPhysicalDevice pds[8];
    if (npd > 8u) npd = 8u;
    VK_CHECK(v->enumPds(v->inst, &npd, pds));
    v->pd = pds[0];

    VkPhysicalDeviceSubgroupProperties sgProps = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES };
    VkPhysicalDeviceVulkan12Properties p12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, .pNext = &sgProps };
    VkPhysicalDeviceVulkan13Properties p13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES, .pNext = &p12 };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p13 };
    v->getPdProps2(v->pd, &p2);

    VkPhysicalDeviceVulkan11Features f11 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &f11 };
    VkPhysicalDeviceVulkan13Features f13 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &f12 };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f13 };
    v->getPdFeats2(v->pd, &f2);

    if (!f12.bufferDeviceAddress || !f2.features.shaderInt64) {
        fprintf(stderr, "Vulkan device '%s' lacks BDA/Int64; skipping\n", p2.properties.deviceName);
        return -1;
    }

    uint32_t nqf = 0;
    v->getPdQfp(v->pd, &nqf, NULL);
    VkQueueFamilyProperties qfp[16];
    if (nqf > 16u) nqf = 16u;
    v->getPdQfp(v->pd, &nqf, qfp);
    v->qfi = UINT32_MAX;
    for (uint32_t i = 0; i < nqf; i++) {
        if ((qfp[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
            (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
            v->qfi = i;
            break;
        }
    }
    assert(v->qfi != UINT32_MAX);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = v->qfi,
        .queueCount = 1u,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &f2,
        .queueCreateInfoCount = 1u,
        .pQueueCreateInfos = &qci,
    };
    VK_CHECK(v->createDevice(v->pd, &dci, NULL, &v->dev));

#define LOAD_D(f, n) v->f = (PFN_##n)v->gdpa(v->dev, #n); assert(v->f != NULL)
    LOAD_D(destroyDevice, vkDestroyDevice);
    LOAD_D(getQueue, vkGetDeviceQueue);
    LOAD_D(createBuf, vkCreateBuffer);
    LOAD_D(destroyBuf, vkDestroyBuffer);
    LOAD_D(getBufMemReq, vkGetBufferMemoryRequirements);
    LOAD_D(getBufAddr, vkGetBufferDeviceAddress);
    LOAD_D(createImg, vkCreateImage);
    LOAD_D(destroyImg, vkDestroyImage);
    LOAD_D(getImgMemReq, vkGetImageMemoryRequirements);
    LOAD_D(createImgView, vkCreateImageView);
    LOAD_D(destroyImgView, vkDestroyImageView);
    LOAD_D(allocMem, vkAllocateMemory);
    LOAD_D(freeMem, vkFreeMemory);
    LOAD_D(bindBufMem, vkBindBufferMemory);
    LOAD_D(bindImgMem, vkBindImageMemory);
    LOAD_D(mapMem, vkMapMemory);
    LOAD_D(unmapMem, vkUnmapMemory);
    LOAD_D(createCmdPool, vkCreateCommandPool);
    LOAD_D(destroyCmdPool, vkDestroyCommandPool);
    LOAD_D(allocCmd, vkAllocateCommandBuffers);
    LOAD_D(beginCmd, vkBeginCommandBuffer);
    LOAD_D(endCmd, vkEndCommandBuffer);
    LOAD_D(resetCmd, vkResetCommandBuffer);
    LOAD_D(queueSubmit, vkQueueSubmit);
    LOAD_D(queueWaitIdle, vkQueueWaitIdle);
    LOAD_D(createDsl, vkCreateDescriptorSetLayout);
    LOAD_D(destroyDsl, vkDestroyDescriptorSetLayout);
    LOAD_D(createDpool, vkCreateDescriptorPool);
    LOAD_D(destroyDpool, vkDestroyDescriptorPool);
    LOAD_D(allocDsets, vkAllocateDescriptorSets);
    LOAD_D(updateDsets, vkUpdateDescriptorSets);
    LOAD_D(createPl, vkCreatePipelineLayout);
    LOAD_D(destroyPl, vkDestroyPipelineLayout);
    LOAD_D(createSm, vkCreateShaderModule);
    LOAD_D(destroySm, vkDestroyShaderModule);
    LOAD_D(createCompPipe, vkCreateComputePipelines);
    LOAD_D(createGfxPipe, vkCreateGraphicsPipelines);
    LOAD_D(destroyPipe, vkDestroyPipeline);
    LOAD_D(createRp, vkCreateRenderPass);
    LOAD_D(destroyRp, vkDestroyRenderPass);
    LOAD_D(createFb, vkCreateFramebuffer);
    LOAD_D(destroyFb, vkDestroyFramebuffer);
    LOAD_D(createSamp, vkCreateSampler);
    LOAD_D(destroySamp, vkDestroySampler);
    LOAD_D(cmdBindPipe, vkCmdBindPipeline);
    LOAD_D(cmdBindDsets, vkCmdBindDescriptorSets);
    LOAD_D(cmdPush, vkCmdPushConstants);
    LOAD_D(cmdDispatch, vkCmdDispatch);
    LOAD_D(cmdBeginRp, vkCmdBeginRenderPass);
    LOAD_D(cmdEndRp, vkCmdEndRenderPass);
    LOAD_D(cmdSetVp, vkCmdSetViewport);
    LOAD_D(cmdSetSc, vkCmdSetScissor);
    LOAD_D(cmdBindVbuf, vkCmdBindVertexBuffers);
    LOAD_D(cmdDraw, vkCmdDraw);
    LOAD_D(cmdBarrier, vkCmdPipelineBarrier);
    LOAD_D(cmdCopyImgToBuf, vkCmdCopyImageToBuffer);
    LOAD_D(cmdCopyBufToImg, vkCmdCopyBufferToImage);
#undef LOAD_D

    v->getQueue(v->dev, v->qfi, 0, &v->q);
    v->getPdMem(v->pd, &v->mp);
    VkCommandPoolCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = v->qfi,
    };
    VK_CHECK(v->createCmdPool(v->dev, &cpci, NULL, &v->cmdPool));
    VkCommandBufferAllocateInfo cbai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = v->cmdPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    VK_CHECK(v->allocCmd(v->dev, &cbai, &v->cmd));

    /* Populate GarnetxV4DeviceProfile from live Vulkan physical device properties/features. */
    rdna4x_v4_device_profile_t *pr = &v->prof;
    pr->struct_size = (uint32_t)sizeof *pr;
    pr->version = RDNA4X_V4_ABI_VERSION;
    pr->api_version = p2.properties.apiVersion;
    pr->max_push_constants_size = p2.properties.limits.maxPushConstantsSize;
    pr->subgroup_size = sgProps.subgroupSize ? sgProps.subgroupSize : 32u;
    pr->min_subgroup_size = p13.minSubgroupSize ? p13.minSubgroupSize : pr->subgroup_size;
    pr->max_subgroup_size = p13.maxSubgroupSize ? p13.maxSubgroupSize : pr->subgroup_size;
    pr->max_compute_shared_memory_size = p2.properties.limits.maxComputeSharedMemorySize;
    pr->max_compute_workgroup_invocations = p2.properties.limits.maxComputeWorkGroupInvocations;
    pr->max_compute_workgroup_size_x = p2.properties.limits.maxComputeWorkGroupSize[0];
    pr->max_compute_workgroup_size_y = p2.properties.limits.maxComputeWorkGroupSize[1];
    pr->max_compute_workgroup_size_z = p2.properties.limits.maxComputeWorkGroupSize[2];
    pr->min_storage_buffer_offset_alignment = (uint32_t)p2.properties.limits.minStorageBufferOffsetAlignment;
    pr->max_storage_buffer_range = p2.properties.limits.maxStorageBufferRange;
    uint64_t ff = RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS | RDNA4X_V4_FEAT_SHADER_INT64;
    if (f12.shaderFloat16) ff |= RDNA4X_V4_FEAT_SHADER_FLOAT16;
    if (f2.features.shaderInt16) ff |= RDNA4X_V4_FEAT_SHADER_INT16;
    if (f12.shaderInt8) ff |= RDNA4X_V4_FEAT_SHADER_INT8;
    if (f12.scalarBlockLayout) ff |= RDNA4X_V4_FEAT_SCALAR_BLOCK_LAYOUT;
    if (f13.subgroupSizeControl) ff |= RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL;
    if (f13.computeFullSubgroups) ff |= RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS;
    if (f13.shaderZeroInitializeWorkgroupMemory) ff |= RDNA4X_V4_FEAT_ZERO_INIT_WORKGROUP_MEM;
    if (f13.maintenance4) ff |= RDNA4X_V4_FEAT_MAINTENANCE4;
    if (f13.synchronization2) ff |= RDNA4X_V4_FEAT_SYNCHRONIZATION2;
    if (f12.vulkanMemoryModel) ff |= RDNA4X_V4_FEAT_VULKAN_MEMORY_MODEL;
    if (f12.descriptorIndexing && f12.descriptorBindingSampledImageUpdateAfterBind) ff |= RDNA4X_V4_FEAT_DESCRIPTOR_INDEXING;
    if (f11.storageBuffer16BitAccess) ff |= RDNA4X_V4_FEAT_STORAGE_16BIT;
    if (f12.storageBuffer8BitAccess) ff |= RDNA4X_V4_FEAT_STORAGE_8BIT;
    if (f2.features.shaderStorageImageReadWithoutFormat) ff |= RDNA4X_V4_FEAT_STORAGE_IMAGE_READ_WO;
    if (f2.features.shaderStorageImageWriteWithoutFormat) ff |= RDNA4X_V4_FEAT_STORAGE_IMAGE_WRITE_WO;
    if (f2.features.fragmentStoresAndAtomics) ff |= RDNA4X_V4_FEAT_FRAGMENT_STORES_ATOMICS;
    if (f2.features.vertexPipelineStoresAndAtomics) ff |= RDNA4X_V4_FEAT_VERTEX_STORES_ATOMICS;
    if (f12.shaderBufferInt64Atomics) ff |= RDNA4X_V4_FEAT_INT64_ATOMICS;
    pr->feature_flags = ff;

    /* Create Set-1 Bindless heap using exact garnet_xlate_v4_bind.h helpers. */
    uint32_t maxS = p12.maxDescriptorSetUpdateAfterBindSampledImages;
    if (p12.maxPerStageDescriptorUpdateAfterBindSampledImages && p12.maxPerStageDescriptorUpdateAfterBindSampledImages < maxS)
        maxS = p12.maxPerStageDescriptorUpdateAfterBindSampledImages;
    uint32_t maxSt = p12.maxDescriptorSetUpdateAfterBindStorageImages;
    if (p12.maxPerStageDescriptorUpdateAfterBindStorageImages && p12.maxPerStageDescriptorUpdateAfterBindStorageImages < maxSt)
        maxSt = p12.maxPerStageDescriptorUpdateAfterBindStorageImages;
    uint32_t maxSmp = p12.maxDescriptorSetUpdateAfterBindSamplers;
    if (p12.maxPerStageDescriptorUpdateAfterBindSamplers && p12.maxPerStageDescriptorUpdateAfterBindSamplers < maxSmp)
        maxSmp = p12.maxPerStageDescriptorUpdateAfterBindSamplers;
    rdna4x_v4_heap_caps_t caps = rdna4x_v4_clamp_heap_caps(maxS / 2u, maxSt / 2u, maxSmp, maxS / 2u, maxSt / 2u);
    /* Keep Lavapipe software pool fast while exercising all 7 Set-1 bindings. */
    if (caps.sampled_images > 1024u) caps.sampled_images = 1024u;
    if (caps.storage_images > 1024u) caps.storage_images = 1024u;
    if (caps.samplers_per_array > 128u) caps.samplers_per_array = 128u;
    if (caps.uniform_texel_bufs > 1024u) caps.uniform_texel_bufs = 1024u;
    if (caps.storage_texel_bufs > 1024u) caps.storage_texel_bufs = 1024u;

    VkDescriptorSetLayoutBinding bindings[RDNA4X_V4_HEAP_BINDING_COUNT];
    VkDescriptorBindingFlags bflags[RDNA4X_V4_HEAP_BINDING_COUNT];
    rdna4x_v4_heap_layout_bindings(&caps, bindings, bflags);
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = RDNA4X_V4_HEAP_BINDING_COUNT,
        .pBindingFlags = bflags,
    };
    VkDescriptorSetLayoutCreateInfo hdci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bfci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = RDNA4X_V4_HEAP_BINDING_COUNT,
        .pBindings = bindings,
    };
    VK_CHECK(v->createDsl(v->dev, &hdci, NULL, &v->heapDsl));
    VkDescriptorPoolSize ps[5] = {
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, caps.sampled_images },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, caps.storage_images },
        { VK_DESCRIPTOR_TYPE_SAMPLER, caps.samplers_per_array * 3u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, caps.uniform_texel_bufs },
        { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, caps.storage_texel_bufs },
    };
    VkDescriptorPoolCreateInfo dpci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1u,
        .poolSizeCount = 5u,
        .pPoolSizes = ps,
    };
    VK_CHECK(v->createDpool(v->dev, &dpci, NULL, &v->heapPool));
    VkDescriptorSetAllocateInfo dsai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = v->heapPool,
        .descriptorSetCount = 1u,
        .pSetLayouts = &v->heapDsl,
    };
    VK_CHECK(v->allocDsets(v->dev, &dsai, &v->heapSet));

    printf("test-xlate-v4-vulkan: Vulkan device='%s' api=%u.%u subgroup=%u push=%uB\n",
           p2.properties.deviceName, VK_VERSION_MAJOR(pr->api_version), VK_VERSION_MINOR(pr->api_version),
           pr->subgroup_size, pr->max_push_constants_size);
    return 0;
}

static void run_compute_case(
    const vk_ctx_t *v, const rdna4x_v4_xlib *xl,
    const uint8_t *air, size_t airLen, const char *entry,
    uint32_t optFlags, uint32_t localX, const char *label)
{
    rdna4x_v4_compile_options_t opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.version = RDNA4X_V4_ABI_VERSION;
    opts.flags = optFlags;

    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0, metaLen = 0;
    char err[512] = "";
    int rc = xl->translate_stage(
        air, airLen, (const uint8_t *)entry, strlen(entry),
        NULL, 0, &v->prof, &opts,
        &spv, &spvLen, &meta, &metaLen, err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, "%s: translate_stage failed (%d): %s\n", label, rc, err);
        exit(1);
    }

    rdna4x_v4_bind_plan_t plan;
    char perr[256] = "";
    if (rdna4x_v4_bind_plan_parse((const char *)meta, metaLen, &plan, perr, sizeof perr) != 0) {
        fprintf(stderr, "%s: bind_plan parse failed: %s\n", label, perr);
        exit(1);
    }
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_KERNEL);
    assert(sp != NULL);
    if (optFlags & RDNA4X_V4_OPT_WIDE_BUFFERS) {
        assert(plan.nset0 == 0u); /* Wide >2 GiB BDA path bypasses Set-0 buffer descriptors! */
    }

    VkDescriptorSetLayoutBinding bnd[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0; i < plan.nset0; i++) {
        bnd[i] = (VkDescriptorSetLayoutBinding){
            .binding = plan.set0[i].binding,
            .descriptorType = (VkDescriptorType)plan.set0[i].vk_type,
            .descriptorCount = plan.set0[i].count ? plan.set0[i].count : 1u,
            .stageFlags = plan.set0[i].stage_mask ? plan.set0[i].stage_mask : VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = plan.nset0,
        .pBindings = plan.nset0 ? bnd : NULL,
    };
    VkDescriptorSetLayout set0Dsl = VK_NULL_HANDLE;
    VK_CHECK(v->createDsl(v->dev, &dci, NULL, &set0Dsl));
    VkDescriptorSetLayout sets[2] = { set0Dsl, v->heapDsl };
    uint32_t nsets = plan.uses_bindless_heap ? 2u : (plan.nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = plan.push_stage_mask ? plan.push_stage_mask : VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = plan.push_range_offset,
        .size = plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets,
        .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = plan.push_range_size ? &pcr : NULL,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VK_CHECK(v->createPl(v->dev, &pci, NULL, &pl));

    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = spvLen,
        .pCode = (const uint32_t *)spv,
    };
    VkShaderModule sm = VK_NULL_HANDLE;
    VK_CHECK(v->createSm(v->dev, &smci, NULL, &sm));

    rdna4x_v4_spec_ctx_t sctx;
    memset(&sctx, 0, sizeof sctx);
    sctx.local_xyz[0] = localX; sctx.local_xyz[1] = 1u; sctx.local_xyz[2] = 1u;
    VkSpecializationMapEntry me[RDNA4X_V4_MAX_SPEC];
    uint32_t vals[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo si;
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &si) == 0);

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .layout = pl,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = sp->entry,
            .pSpecializationInfo = si.mapEntryCount ? &si : NULL,
        },
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VK_CHECK(v->createCompPipe(v->dev, VK_NULL_HANDLE, 1u, &cpci, NULL, &pipe));

    const uint32_t N = 256u;
    vk_buf_t inBuf = make_host_buf(v, N * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t outBuf = make_host_buf(v, N * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t zeroBuf = make_host_buf(v, 4096u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    uint32_t *inPtr = (uint32_t *)inBuf.map;
    uint32_t *outPtr = (uint32_t *)outBuf.map;
    for (uint32_t i = 0; i < N; i++) {
        inPtr[i] = 100u + i * 7u;
        outPtr[i] = 0xDEADBEEFu;
    }

    VkDescriptorPool s0Pool = VK_NULL_HANDLE;
    VkDescriptorSet s0Set = VK_NULL_HANDLE;
    if (plan.nset0 > 0u) {
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, plan.nset0 };
        VkDescriptorPoolCreateInfo dpci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 1u,
            .poolSizeCount = 1u,
            .pPoolSizes = &ps,
        };
        VK_CHECK(v->createDpool(v->dev, &dpci, NULL, &s0Pool));
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = s0Pool,
            .descriptorSetCount = 1u,
            .pSetLayouts = &set0Dsl,
        };
        VK_CHECK(v->allocDsets(v->dev, &dsai, &s0Set));
        VkDescriptorBufferInfo bi[RDNA4X_V4_MAX_SET0];
        VkWriteDescriptorSet w[RDNA4X_V4_MAX_SET0];
        for (uint32_t i = 0; i < plan.nset0; i++) {
            const vk_buf_t *src = (plan.set0[i].slot_index == 0u) ? &inBuf
                                : (plan.set0[i].slot_index == 1u) ? &outBuf : &zeroBuf;
            bi[i] = (VkDescriptorBufferInfo){ .buffer = src->buf, .offset = 0, .range = src->size };
            w[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = s0Set,
                .dstBinding = plan.set0[i].binding,
                .descriptorCount = 1u,
                .descriptorType = (VkDescriptorType)plan.set0[i].vk_type,
                .pBufferInfo = &bi[i],
            };
        }
        v->updateDsets(v->dev, plan.nset0, w, 0u, NULL);
    }

    vk_buf_t argBuf = {0};
    rdna4x_v4_stage_inputs_t sin;
    memset(&sin, 0, sizeof sin);
    sin.zero_addr = zeroBuf.addr;
    sin.buf_gpu_addr[0] = inBuf.addr;  sin.buf_length[0] = inBuf.size;
    sin.buf_gpu_addr[1] = outBuf.addr; sin.buf_length[1] = outBuf.size;
    if (sp->argument_table_size > 0u) {
        argBuf = make_host_buf(v, sp->argument_table_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        sin.arg_table_addr = argBuf.addr;
    }
    const uint32_t fg[3] = { 0u, 0u, 0u };
    const uint32_t loc[3] = { localX, 1u, 1u };
    const uint32_t grid[3] = { N, 1u, 1u };
    assert(rdna4x_v4_pack_dispatch_region(sin.dispatch_region, fg, loc, grid, 0u) == 0);
    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(sp, &sin, pushBuf, sizeof pushBuf,
                                     (uint8_t *)argBuf.map, sp->argument_table_size) == 0);

    VK_CHECK(v->resetCmd(v->cmd, 0));
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(v->beginCmd(v->cmd, &bi));
    v->cmdBindPipe(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    if (s0Set) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 1u, &s0Set, 0u, NULL);
    if (plan.uses_bindless_heap) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 1u, 1u, &v->heapSet, 0u, NULL);
    if (plan.push_range_size > 0u) {
        v->cmdPush(v->cmd, pl, pcr.stageFlags, plan.push_range_offset, plan.push_range_size,
                   pushBuf + plan.push_range_offset);
    }
    v->cmdDispatch(v->cmd, N / localX, 1u, 1u);
    VK_CHECK(v->endCmd(v->cmd));
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1u, .pCommandBuffers = &v->cmd };
    VK_CHECK(v->queueSubmit(v->q, 1u, &sub, VK_NULL_HANDLE));
    VK_CHECK(v->queueWaitIdle(v->q));

    for (uint32_t i = 0; i < N; i++) {
        const uint32_t expected = inPtr[i] * 3u + i;
        if (outPtr[i] != expected) {
            fprintf(stderr, "%s: mismatch at [%u]: got %u expected %u\n", label, i, outPtr[i], expected);
            exit(1);
        }
    }
    printf("test-xlate-v4-vulkan: %s PASS (N=%u local=%u set0=%u push=%uB spv=%zuB)\n",
           label, N, localX, plan.nset0, plan.push_range_size, spvLen);

    if (argBuf.buf) destroy_buf(v, &argBuf);
    destroy_buf(v, &zeroBuf);
    destroy_buf(v, &outBuf);
    destroy_buf(v, &inBuf);
    if (s0Pool) v->destroyDpool(v->dev, s0Pool, NULL);
    v->destroyPipe(v->dev, pipe, NULL);
    v->destroySm(v->dev, sm, NULL);
    v->destroyPl(v->dev, pl, NULL);
    v->destroyDsl(v->dev, set0Dsl, NULL);
    xl->freep(spv, spvLen);
    xl->freep(meta, metaLen);
}

static void run_render_case(
    const vk_ctx_t *v, const rdna4x_v4_xlib *xl,
    const uint8_t *air, size_t airLen)
{
    const char *vname = "a2c_full";
    const char *fname = "a2c_color";
    rdna4x_v4_compile_options_t opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.version = RDNA4X_V4_ABI_VERSION;
    opts.color_format_count = 1u;
    opts.color_formats[0] = 70u; /* MTLPixelFormatRGBA8Unorm */
    opts.raster_samples = 1u;

    uint8_t *vspv = NULL, *fspv = NULL, *meta = NULL;
    size_t vspvLen = 0, fspvLen = 0, metaLen = 0;
    char err[512] = "";
    int rc = xl->translate_render(
        air, airLen, (const uint8_t *)vname, strlen(vname),
        air, airLen, (const uint8_t *)fname, strlen(fname),
        &v->prof, &opts,
        &vspv, &vspvLen, &fspv, &fspvLen, &meta, &metaLen, err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, "render: translate_render failed (%d): %s\n", rc, err);
        exit(1);
    }

    rdna4x_v4_bind_plan_t plan;
    char perr[256] = "";
    if (rdna4x_v4_bind_plan_parse((const char *)meta, metaLen, &plan, perr, sizeof perr) != 0) {
        fprintf(stderr, "render: bind_plan parse failed: %s\n", perr);
        exit(1);
    }
    const rdna4x_v4_stage_plan_t *vsp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_VERTEX);
    const rdna4x_v4_stage_plan_t *fsp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_FRAGMENT);
    assert(vsp != NULL && fsp != NULL);

    const uint32_t W = 16u, H = 16u;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { W, H, 1u },
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    VK_CHECK(v->createImg(v->dev, &ici, NULL, &img));
    VkMemoryRequirements imr;
    v->getImgMemReq(v->dev, img, &imr);
    VkMemoryAllocateInfo imai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imr.size,
        .memoryTypeIndex = find_mem_type(v, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VkDeviceMemory imem = VK_NULL_HANDLE;
    VK_CHECK(v->allocMem(v->dev, &imai, NULL, &imem));
    VK_CHECK(v->bindImgMem(v->dev, img, imem, 0));
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img,
        .viewType = VK_IMAGE_VIEW_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    VkImageView iv = VK_NULL_HANDLE;
    VK_CHECK(v->createImgView(v->dev, &ivci, NULL, &iv));

    VkAttachmentDescription att = {
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference ref = { 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1u, .pColorAttachments = &ref };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1u, .pAttachments = &att,
        .subpassCount = 1u, .pSubpasses = &subp,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    VK_CHECK(v->createRp(v->dev, &rpci, NULL, &rp));
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1u, .pAttachments = &iv,
        .width = W, .height = H, .layers = 1u,
    };
    VkFramebuffer fb = VK_NULL_HANDLE;
    VK_CHECK(v->createFb(v->dev, &fbci, NULL, &fb));

    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkDescriptorSetLayout set0Dsl = VK_NULL_HANDLE;
    VK_CHECK(v->createDsl(v->dev, &dci, NULL, &set0Dsl));
    VkDescriptorSetLayout sets[2] = { set0Dsl, v->heapDsl };
    uint32_t nsets = plan.uses_bindless_heap ? 2u : (plan.nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = plan.push_stage_mask ? plan.push_stage_mask : VK_SHADER_STAGE_ALL_GRAPHICS,
        .offset = plan.push_range_offset,
        .size = plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets, .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = plan.push_range_size ? &pcr : NULL,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VK_CHECK(v->createPl(v->dev, &pci, NULL, &pl));

    VkShaderModuleCreateInfo vsmci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = vspvLen, .pCode = (const uint32_t *)vspv };
    VkShaderModuleCreateInfo fsmci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = fspvLen, .pCode = (const uint32_t *)fspv };
    VkShaderModule vsm = VK_NULL_HANDLE, fsm = VK_NULL_HANDLE;
    VK_CHECK(v->createSm(v->dev, &vsmci, NULL, &vsm));
    VK_CHECK(v->createSm(v->dev, &fsmci, NULL, &fsm));

    rdna4x_v4_spec_ctx_t sctx = { .local_xyz = { 1u, 1u, 1u }, .sample_count = 1u, .amp_count = 1u };
    VkSpecializationMapEntry vMe[RDNA4X_V4_MAX_SPEC], fMe[RDNA4X_V4_MAX_SPEC];
    uint32_t vVal[RDNA4X_V4_MAX_SPEC], fVal[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo vSi = {0}, fSi = {0};
    assert(rdna4x_v4_build_vk_spec(vsp, &sctx, vMe, vVal, &vSi) == 0);
    assert(rdna4x_v4_build_vk_spec(fsp, &sctx, fMe, fVal, &fSi) == 0);

    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vsm, .pName = vsp->entry, .pSpecializationInfo = vSi.mapEntryCount ? &vSi : NULL },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsm, .pName = fsp->entry, .pSpecializationInfo = fSi.mapEntryCount ? &fSi : NULL },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1u, .scissorCount = 1u };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1u, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2u, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2u, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &ds, .layout = pl, .renderPass = rp,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VK_CHECK(v->createGfxPipe(v->dev, VK_NULL_HANDLE, 1u, &gpci, NULL, &pipe));

    vk_buf_t colorUbo = make_host_buf(v, 64u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t zeroBuf = make_host_buf(v, 4096u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t readback = make_host_buf(v, W * H * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    float rgba[4] = { 0.2f, 0.4f, 0.6f, 1.0f }; /* -> (0x33, 0x66, 0x99, 0xFF) in RGBA8Unorm */
    memcpy(colorUbo.map, rgba, sizeof rgba);

    rdna4x_v4_stage_inputs_t vin, fin;
    memset(&vin, 0, sizeof vin);
    memset(&fin, 0, sizeof fin);
    vin.zero_addr = zeroBuf.addr; vin.viewport_count = 1u; vin.rt_array_len = 1u;
    fin.zero_addr = zeroBuf.addr; fin.viewport_count = 1u; fin.rt_array_len = 1u;
    fin.buf_gpu_addr[0] = colorUbo.addr; fin.buf_length[0] = colorUbo.size;

    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(vsp, &vin, pushBuf, sizeof pushBuf, NULL, 0u) == 0);
    assert(rdna4x_v4_pack_stage_push(fsp, &fin, pushBuf, sizeof pushBuf, NULL, 0u) == 0);

    VK_CHECK(v->resetCmd(v->cmd, 0));
    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(v->beginCmd(v->cmd, &cbbi));
    VkClearValue cv = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } } };
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb,
        .renderArea = { { 0, 0 }, { W, H } },
        .clearValueCount = 1u, .pClearValues = &cv,
    };
    v->cmdBeginRp(v->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    v->cmdBindPipe(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, (float)H, (float)W, -(float)H, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { W, H } };
    v->cmdSetVp(v->cmd, 0u, 1u, &vp);
    v->cmdSetSc(v->cmd, 0u, 1u, &sc);
    if (plan.uses_bindless_heap) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 1u, 1u, &v->heapSet, 0u, NULL);
    if (plan.push_range_size > 0u) {
        v->cmdPush(v->cmd, pl, pcr.stageFlags, plan.push_range_offset, plan.push_range_size,
                   pushBuf + plan.push_range_offset);
    }
    v->cmdDraw(v->cmd, 3u, 1u, 0u, 0u);
    v->cmdEndRp(v->cmd);
    VkBufferImageCopy bic = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
        .imageExtent = { W, H, 1u },
    };
    v->cmdCopyImgToBuf(v->cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buf, 1u, &bic);
    VK_CHECK(v->endCmd(v->cmd));
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1u, .pCommandBuffers = &v->cmd };
    VK_CHECK(v->queueSubmit(v->q, 1u, &sub, VK_NULL_HANDLE));
    VK_CHECK(v->queueWaitIdle(v->q));

    const uint8_t *px = (const uint8_t *)readback.map;
    for (uint32_t i = 0; i < W * H; i++) {
        uint8_t r = px[4u * i + 0u], g = px[4u * i + 1u], b = px[4u * i + 2u], a = px[4u * i + 3u];
        if (abs((int)r - 0x33) > 1 || abs((int)g - 0x66) > 1 || abs((int)b - 0x99) > 1 || a != 0xFF) {
            fprintf(stderr, "render: pixel[%u] mismatch: got (%02x,%02x,%02x,%02x) expected (33,66,99,ff)\n",
                    i, r, g, b, a);
            exit(1);
        }
    }
    printf("test-xlate-v4-vulkan: render-linked-vf PASS (%ux%u RGBA=(0x%02x,0x%02x,0x%02x,0x%02x) push=%uB vspv=%zuB fspv=%zuB)\n",
           W, H, px[0], px[1], px[2], px[3], plan.push_range_size, vspvLen, fspvLen);

    destroy_buf(v, &readback);
    destroy_buf(v, &zeroBuf);
    destroy_buf(v, &colorUbo);
    v->destroyPipe(v->dev, pipe, NULL);
    v->destroySm(v->dev, fsm, NULL);
    v->destroySm(v->dev, vsm, NULL);
    v->destroyPl(v->dev, pl, NULL);
    v->destroyDsl(v->dev, set0Dsl, NULL);
    v->destroyFb(v->dev, fb, NULL);
    v->destroyRp(v->dev, rp, NULL);
    v->destroyImgView(v->dev, iv, NULL);
    v->destroyImg(v->dev, img, NULL);
    v->freeMem(v->dev, imem, NULL);
    xl->freep(vspv, vspvLen);
    xl->freep(fspv, fspvLen);
    xl->freep(meta, metaLen);
}

static void run_bindless_sample_case(
    const vk_ctx_t *v, const rdna4x_v4_xlib *xl,
    const uint8_t *air, size_t airLen)
{
    const char *entry = "sample_base";
    rdna4x_v4_compile_options_t opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.version = RDNA4X_V4_ABI_VERSION;

    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0, metaLen = 0;
    char err[512] = "";
    int rc = xl->translate_stage(
        air, airLen, (const uint8_t *)entry, strlen(entry),
        NULL, 0, &v->prof, &opts,
        &spv, &spvLen, &meta, &metaLen, err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, "bindless-sample: translate_stage failed (%d): %s\n", rc, err);
        exit(1);
    }

    rdna4x_v4_bind_plan_t plan;
    char perr[256] = "";
    if (rdna4x_v4_bind_plan_parse((const char *)meta, metaLen, &plan, perr, sizeof perr) != 0) {
        fprintf(stderr, "bindless-sample: bind_plan parse failed: %s\n", perr);
        exit(1);
    }
    assert(plan.uses_bindless_heap == 1u);
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_KERNEL);
    assert(sp != NULL);

    /* Create 4x4 RGBA8_UNORM texture filled with (0x80, 0x40, 0xC0, 0xFF) and bind at Set-1 slot 1. */
    const uint32_t TW = 4u, TH = 4u;
    vk_buf_t stageBuf = make_host_buf(v, TW * TH * 4u, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    uint8_t *stPx = (uint8_t *)stageBuf.map;
    for (uint32_t i = 0; i < TW * TH; i++) {
        stPx[4u * i + 0u] = 0x80u;
        stPx[4u * i + 1u] = 0x40u;
        stPx[4u * i + 2u] = 0xC0u;
        stPx[4u * i + 3u] = 0xFFu;
    }
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { TW, TH, 1u },
        .mipLevels = 1u, .arrayLayers = 1u, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    VK_CHECK(v->createImg(v->dev, &ici, NULL, &img));
    VkMemoryRequirements imr;
    v->getImgMemReq(v->dev, img, &imr);
    VkMemoryAllocateInfo imai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imr.size,
        .memoryTypeIndex = find_mem_type(v, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VkDeviceMemory imem = VK_NULL_HANDLE;
    VK_CHECK(v->allocMem(v->dev, &imai, NULL, &imem));
    VK_CHECK(v->bindImgMem(v->dev, img, imem, 0));
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    VkImageView iv = VK_NULL_HANDLE;
    VK_CHECK(v->createImgView(v->dev, &ivci, NULL, &iv));

    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .maxAnisotropy = 1.0f, .maxLod = 1000.0f,
    };
    VkSampler smp = VK_NULL_HANDLE;
    VK_CHECK(v->createSamp(v->dev, &sci, NULL, &smp));

    /* Register texture (slot 1) and sampler (slot 1) into Set-1 Bindless heap. */
    VkDescriptorImageInfo ti = { .imageView = iv, .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
    VkDescriptorImageInfo si = { .sampler = smp };
    VkWriteDescriptorSet hw[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v->heapSet,
          .dstBinding = RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES, .dstArrayElement = 1u,
          .descriptorCount = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = &ti },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v->heapSet,
          .dstBinding = RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN, .dstArrayElement = 1u,
          .descriptorCount = 1u, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = &si },
    };
    v->updateDsets(v->dev, 2u, hw, 0u, NULL);

    uint32_t texWord = 0u, smpWord = 0u;
    assert(xl->texture_word(70u, 2u, 3u, 4u, 5u, &texWord) == 0);
    assert(xl->sampler_word(0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u, 0.0f, 1000.0f, 1u, 0u, 0u, &smpWord) == 0);

    VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkDescriptorSetLayout set0Dsl = VK_NULL_HANDLE;
    VK_CHECK(v->createDsl(v->dev, &dci, NULL, &set0Dsl));
    VkDescriptorSetLayout sets[2] = { set0Dsl, v->heapDsl };
    VkPushConstantRange pcr = {
        .stageFlags = plan.push_stage_mask ? plan.push_stage_mask : VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = plan.push_range_offset, .size = plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 2u, .pSetLayouts = sets,
        .pushConstantRangeCount = plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = plan.push_range_size ? &pcr : NULL,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VK_CHECK(v->createPl(v->dev, &pci, NULL, &pl));

    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvLen, .pCode = (const uint32_t *)spv };
    VkShaderModule sm = VK_NULL_HANDLE;
    VK_CHECK(v->createSm(v->dev, &smci, NULL, &sm));

    rdna4x_v4_spec_ctx_t sctx = { .local_xyz = { 4u, 1u, 1u }, .sample_count = 1u, .amp_count = 1u };
    VkSpecializationMapEntry me[RDNA4X_V4_MAX_SPEC];
    uint32_t vals[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo specInfo;
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &specInfo) == 0);

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl,
        .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = sp->entry,
                   .pSpecializationInfo = specInfo.mapEntryCount ? &specInfo : NULL },
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VK_CHECK(v->createCompPipe(v->dev, VK_NULL_HANDLE, 1u, &cpci, NULL, &pipe));

    vk_buf_t outBuf = make_host_buf(v, 4u * 16u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t zeroBuf = make_host_buf(v, 4096u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t argBuf = {0};

    rdna4x_v4_stage_inputs_t sin;
    memset(&sin, 0, sizeof sin);
    sin.zero_addr = zeroBuf.addr;
    sin.buf_gpu_addr[0] = outBuf.addr; sin.buf_length[0] = outBuf.size;
    sin.tex_res_id[0] = rdna4x_v4_encode_resource_id(1u, texWord);
    sin.tex_levels[0] = 1u;
    sin.samp_res_id[0] = rdna4x_v4_encode_resource_id(1u, smpWord);
    if (sp->argument_table_size > 0u) {
        argBuf = make_host_buf(v, sp->argument_table_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        sin.arg_table_addr = argBuf.addr;
    }
    const uint32_t fg[3] = { 0u, 0u, 0u }, loc[3] = { 4u, 1u, 1u }, grid[3] = { 4u, 1u, 1u };
    assert(rdna4x_v4_pack_dispatch_region(sin.dispatch_region, fg, loc, grid, 0u) == 0);
    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(sp, &sin, pushBuf, sizeof pushBuf,
                                     (uint8_t *)argBuf.map, sp->argument_table_size) == 0);

    VK_CHECK(v->resetCmd(v->cmd, 0));
    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(v->beginCmd(v->cmd, &cbbi));
    VkImageMemoryBarrier b1 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    v->cmdBarrier(v->cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1u, &b1);
    VkBufferImageCopy bic = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u },
        .imageExtent = { TW, TH, 1u },
    };
    v->cmdCopyBufToImg(v->cmd, stageBuf.buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &bic);
    VkImageMemoryBarrier b2 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img, .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    v->cmdBarrier(v->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1u, &b2);
    v->cmdBindPipe(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 1u, 1u, &v->heapSet, 0u, NULL);
    if (plan.push_range_size > 0u) {
        v->cmdPush(v->cmd, pl, pcr.stageFlags, plan.push_range_offset, plan.push_range_size,
                   pushBuf + plan.push_range_offset);
    }
    v->cmdDispatch(v->cmd, 1u, 1u, 1u);
    VK_CHECK(v->endCmd(v->cmd));
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1u, .pCommandBuffers = &v->cmd };
    VK_CHECK(v->queueSubmit(v->q, 1u, &sub, VK_NULL_HANDLE));
    VK_CHECK(v->queueWaitIdle(v->q));

    const float *outF = (const float *)outBuf.map;
    const float expF[4] = { 128.0f / 255.0f, 64.0f / 255.0f, 192.0f / 255.0f, 1.0f };
    for (uint32_t i = 0; i < 4u; i++) {
        for (uint32_t c = 0; c < 4u; c++) {
            float diff = outF[4u * i + c] - expF[c];
            if (diff < -0.01f || diff > 0.01f) {
                fprintf(stderr, "bindless-sample: [%u][%u] got %.4f expected %.4f\n",
                        i, c, outF[4u * i + c], expF[c]);
                exit(1);
            }
        }
    }
    printf("test-xlate-v4-vulkan: set1-bindless-texture-sample PASS (rgba=(%.3f,%.3f,%.3f,%.3f) texW=0x%08x smpW=0x%08x)\n",
           outF[0], outF[1], outF[2], outF[3], texWord, smpWord);

    if (argBuf.buf) destroy_buf(v, &argBuf);
    destroy_buf(v, &zeroBuf);
    destroy_buf(v, &outBuf);
    destroy_buf(v, &stageBuf);
    v->destroyPipe(v->dev, pipe, NULL);
    v->destroySm(v->dev, sm, NULL);
    v->destroyPl(v->dev, pl, NULL);
    v->destroyDsl(v->dev, set0Dsl, NULL);
    v->destroySamp(v->dev, smp, NULL);
    v->destroyImgView(v->dev, iv, NULL);
    v->destroyImg(v->dev, img, NULL);
    v->freeMem(v->dev, imem, NULL);
    xl->freep(spv, spvLen);
    xl->freep(meta, metaLen);
}

static void run_vertex_descriptor_render_case(
    const vk_ctx_t *v, const rdna4x_v4_xlib *xl,
    const uint8_t *air, size_t airLen)
{
    const char *vname = "stage_in_vs";
    const char *fname = "stage_in_fs";
    const rdna4x_v4_vertex_buffer_layout_t lay = {
        .buffer_index = 0u, .stride = 20u, .step_function = 1u /* PerVertex */, .step_rate = 1u,
    };
    const rdna4x_v4_vertex_attribute_t attrs[2] = {
        { .attribute_index = 0u, .format = 31u /* Float4 */, .offset = 0u, .buffer_index = 0u },
        { .attribute_index = 1u, .format = 8u  /* UChar3Normalized */, .offset = 16u, .buffer_index = 0u },
    };
    const rdna4x_v4_vertex_descriptor_t vd = {
        .struct_size = (uint32_t)sizeof vd,
        .layout_count = 1u, .attribute_count = 2u, .reserved = 0u,
        .layouts = &lay, .attributes = attrs,
    };
    rdna4x_v4_compile_options_t opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.version = RDNA4X_V4_ABI_VERSION;
    opts.color_format_count = 1u;
    opts.color_formats[0] = 70u; /* MTLPixelFormatRGBA8Unorm */
    opts.raster_samples = 1u;
    opts.vertex_descriptor = &vd;

    uint8_t *vspv = NULL, *fspv = NULL, *meta = NULL;
    size_t vspvLen = 0, fspvLen = 0, metaLen = 0;
    char err[512] = "";
    int rc = xl->translate_render(
        air, airLen, (const uint8_t *)vname, strlen(vname),
        air, airLen, (const uint8_t *)fname, strlen(fname),
        &v->prof, &opts,
        &vspv, &vspvLen, &fspv, &fspvLen, &meta, &metaLen, err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, "vertex-descriptor: translate_render failed (%d): %s\n", rc, err);
        exit(1);
    }

    rdna4x_v4_bind_plan_t plan;
    char perr[256] = "";
    if (rdna4x_v4_bind_plan_parse((const char *)meta, metaLen, &plan, perr, sizeof perr) != 0) {
        fprintf(stderr, "vertex-descriptor: bind_plan parse failed: %s\n", perr);
        exit(1);
    }
    const rdna4x_v4_stage_plan_t *vsp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_VERTEX);
    const rdna4x_v4_stage_plan_t *fsp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_FRAGMENT);
    assert(vsp != NULL && fsp != NULL);

    const uint32_t W = 16u, H = 16u;
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { W, H, 1u }, .mipLevels = 1u, .arrayLayers = 1u,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    VK_CHECK(v->createImg(v->dev, &ici, NULL, &img));
    VkMemoryRequirements imr;
    v->getImgMemReq(v->dev, img, &imr);
    VkMemoryAllocateInfo imai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = imr.size,
        .memoryTypeIndex = find_mem_type(v, imr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };
    VkDeviceMemory imem = VK_NULL_HANDLE;
    VK_CHECK(v->allocMem(v->dev, &imai, NULL, &imem));
    VK_CHECK(v->bindImgMem(v->dev, img, imem, 0));
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
        .image = img, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u },
    };
    VkImageView iv = VK_NULL_HANDLE;
    VK_CHECK(v->createImgView(v->dev, &ivci, NULL, &iv));

    VkAttachmentDescription att = {
        .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
    };
    VkAttachmentReference ref = { 0u, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription subp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1u, .pColorAttachments = &ref };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1u, .pAttachments = &att, .subpassCount = 1u, .pSubpasses = &subp,
    };
    VkRenderPass rp = VK_NULL_HANDLE;
    VK_CHECK(v->createRp(v->dev, &rpci, NULL, &rp));
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = rp, .attachmentCount = 1u, .pAttachments = &iv,
        .width = W, .height = H, .layers = 1u,
    };
    VkFramebuffer fb = VK_NULL_HANDLE;
    VK_CHECK(v->createFb(v->dev, &fbci, NULL, &fb));

    VkDescriptorSetLayoutBinding bnd[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0; i < plan.nset0; i++) {
        bnd[i] = (VkDescriptorSetLayoutBinding){
            .binding = plan.set0[i].binding,
            .descriptorType = (VkDescriptorType)plan.set0[i].vk_type,
            .descriptorCount = plan.set0[i].count ? plan.set0[i].count : 1u,
            .stageFlags = plan.set0[i].stage_mask ? plan.set0[i].stage_mask : VK_SHADER_STAGE_ALL_GRAPHICS,
        };
    }
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = plan.nset0, .pBindings = plan.nset0 ? bnd : NULL,
    };
    VkDescriptorSetLayout set0Dsl = VK_NULL_HANDLE;
    VK_CHECK(v->createDsl(v->dev, &dci, NULL, &set0Dsl));
    VkDescriptorSetLayout sets[2] = { set0Dsl, v->heapDsl };
    uint32_t nsets = plan.uses_bindless_heap ? 2u : (plan.nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = plan.push_stage_mask ? plan.push_stage_mask : VK_SHADER_STAGE_ALL_GRAPHICS,
        .offset = plan.push_range_offset, .size = plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets, .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = plan.push_range_size ? &pcr : NULL,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VK_CHECK(v->createPl(v->dev, &pci, NULL, &pl));

    VkShaderModuleCreateInfo vsmci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = vspvLen, .pCode = (const uint32_t *)vspv };
    VkShaderModuleCreateInfo fsmci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = fspvLen, .pCode = (const uint32_t *)fspv };
    VkShaderModule vsm = VK_NULL_HANDLE, fsm = VK_NULL_HANDLE;
    VK_CHECK(v->createSm(v->dev, &vsmci, NULL, &vsm));
    VK_CHECK(v->createSm(v->dev, &fsmci, NULL, &fsm));

    rdna4x_v4_spec_ctx_t sctx = { .local_xyz = { 1u, 1u, 1u }, .sample_count = 1u, .amp_count = 1u };
    VkSpecializationMapEntry vMe[RDNA4X_V4_MAX_SPEC], fMe[RDNA4X_V4_MAX_SPEC];
    uint32_t vVal[RDNA4X_V4_MAX_SPEC], fVal[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo vSi = {0}, fSi = {0};
    assert(rdna4x_v4_build_vk_spec(vsp, &sctx, vMe, vVal, &vSi) == 0);
    assert(rdna4x_v4_build_vk_spec(fsp, &sctx, fMe, fVal, &fSi) == 0);

    VkVertexInputBindingDescription vib[RDNA4X_V4_MAX_VTX_BINDINGS];
    VkVertexInputAttributeDescription via[RDNA4X_V4_MAX_VTX_ATTRS];
    for (uint32_t i = 0; i < plan.nvtx_bindings; i++) {
        vib[i] = (VkVertexInputBindingDescription){
            plan.vtx_bindings[i].binding, plan.vtx_bindings[i].stride,
            plan.vtx_bindings[i].per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
        };
    }
    for (uint32_t i = 0; i < plan.nvtx_attrs; i++) {
        via[i] = (VkVertexInputAttributeDescription){
            plan.vtx_attrs[i].location, plan.vtx_attrs[i].binding,
            (VkFormat)plan.vtx_attrs[i].vk_format, plan.vtx_attrs[i].offset,
        };
    }
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vsm, .pName = vsp->entry, .pSpecializationInfo = vSi.mapEntryCount ? &vSi : NULL },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsm, .pName = fsp->entry, .pSpecializationInfo = fSi.mapEntryCount ? &fSi : NULL },
    };
    VkPipelineVertexInputStateCreateInfo vi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .vertexBindingDescriptionCount = plan.nvtx_bindings, .pVertexBindingDescriptions = plan.nvtx_bindings ? vib : NULL,
        .vertexAttributeDescriptionCount = plan.nvtx_attrs, .pVertexAttributeDescriptions = plan.nvtx_attrs ? via : NULL,
    };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1u, .scissorCount = 1u };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1u, .pAttachments = &cba };
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2u, .pDynamicStates = dyn };
    VkGraphicsPipelineCreateInfo gpci = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2u, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms,
        .pColorBlendState = &cb, .pDynamicState = &ds, .layout = pl, .renderPass = rp,
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VK_CHECK(v->createGfxPipe(v->dev, VK_NULL_HANDLE, 1u, &gpci, NULL, &pipe));

    /* Full-screen triangle with 20-byte stride: float4 pos + uchar3 RGB (0x40, 0x80, 0xC0) + 1B pad. */
    struct { float x, y, z, w; uint8_t r, g, b, pad; } verts[3] = {
        { -1.0f, -1.0f, 0.0f, 1.0f, 0x40u, 0x80u, 0xC0u, 0u },
        {  3.0f, -1.0f, 0.0f, 1.0f, 0x40u, 0x80u, 0xC0u, 0u },
        { -1.0f,  3.0f, 0.0f, 1.0f, 0x40u, 0x80u, 0xC0u, 0u },
    };
    vk_buf_t vbuf = make_host_buf(v, 256u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    memcpy(vbuf.map, verts, sizeof verts);
    vk_buf_t zeroBuf = make_host_buf(v, 4096u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t readback = make_host_buf(v, W * H * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);

    VkDescriptorPool s0Pool = VK_NULL_HANDLE;
    VkDescriptorSet s0Set = VK_NULL_HANDLE;
    if (plan.nset0 > 0u) {
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, plan.nset0 };
        VkDescriptorPoolCreateInfo dpci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1u, .poolSizeCount = 1u, .pPoolSizes = &ps,
        };
        VK_CHECK(v->createDpool(v->dev, &dpci, NULL, &s0Pool));
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s0Pool,
            .descriptorSetCount = 1u, .pSetLayouts = &set0Dsl,
        };
        VK_CHECK(v->allocDsets(v->dev, &dsai, &s0Set));
        VkDescriptorBufferInfo bi[RDNA4X_V4_MAX_SET0];
        VkWriteDescriptorSet w[RDNA4X_V4_MAX_SET0];
        for (uint32_t i = 0; i < plan.nset0; i++) {
            const vk_buf_t *src = (plan.set0[i].slot_index == 0u) ? &vbuf : &zeroBuf;
            bi[i] = (VkDescriptorBufferInfo){ .buffer = src->buf, .offset = 0, .range = src->size };
            w[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s0Set,
                .dstBinding = plan.set0[i].binding, .descriptorCount = 1u,
                .descriptorType = (VkDescriptorType)plan.set0[i].vk_type, .pBufferInfo = &bi[i],
            };
        }
        v->updateDsets(v->dev, plan.nset0, w, 0u, NULL);
    }

    rdna4x_v4_stage_inputs_t vin, fin;
    memset(&vin, 0, sizeof vin);
    memset(&fin, 0, sizeof fin);
    vin.zero_addr = zeroBuf.addr; vin.viewport_count = 1u; vin.rt_array_len = 1u;
    vin.buf_gpu_addr[0] = vbuf.addr; vin.buf_length[0] = vbuf.size; vin.vbuf_stride[0] = 20u;
    fin.zero_addr = zeroBuf.addr; fin.viewport_count = 1u; fin.rt_array_len = 1u;

    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(vsp, &vin, pushBuf, sizeof pushBuf, NULL, 0u) == 0);
    assert(rdna4x_v4_pack_stage_push(fsp, &fin, pushBuf, sizeof pushBuf, NULL, 0u) == 0);

    VK_CHECK(v->resetCmd(v->cmd, 0));
    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(v->beginCmd(v->cmd, &cbbi));
    VkClearValue cv = { .color = { .float32 = { 0.0f, 0.0f, 0.0f, 0.0f } } };
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = rp, .framebuffer = fb, .renderArea = { { 0, 0 }, { W, H } },
        .clearValueCount = 1u, .pClearValues = &cv,
    };
    v->cmdBeginRp(v->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    v->cmdBindPipe(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = { 0.0f, (float)H, (float)W, -(float)H, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { W, H } };
    v->cmdSetVp(v->cmd, 0u, 1u, &vp);
    v->cmdSetSc(v->cmd, 0u, 1u, &sc);
    if (plan.nvtx_bindings > 0u) {
        VkDeviceSize voff = 0;
        v->cmdBindVbuf(v->cmd, plan.vtx_bindings[0].binding, 1u, &vbuf.buf, &voff);
    }
    if (s0Set) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0u, 1u, &s0Set, 0u, NULL);
    if (plan.uses_bindless_heap) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 1u, 1u, &v->heapSet, 0u, NULL);
    if (plan.push_range_size > 0u) {
        v->cmdPush(v->cmd, pl, pcr.stageFlags, plan.push_range_offset, plan.push_range_size,
                   pushBuf + plan.push_range_offset);
    }
    v->cmdDraw(v->cmd, 3u, 1u, 0u, 0u);
    v->cmdEndRp(v->cmd);
    VkBufferImageCopy bic = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u }, .imageExtent = { W, H, 1u },
    };
    v->cmdCopyImgToBuf(v->cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buf, 1u, &bic);
    VK_CHECK(v->endCmd(v->cmd));
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1u, .pCommandBuffers = &v->cmd };
    VK_CHECK(v->queueSubmit(v->q, 1u, &sub, VK_NULL_HANDLE));
    VK_CHECK(v->queueWaitIdle(v->q));

    const uint8_t *px = (const uint8_t *)readback.map;
    for (uint32_t i = 0; i < W * H; i++) {
        uint8_t r = px[4u * i + 0u], g = px[4u * i + 1u], b = px[4u * i + 2u], a = px[4u * i + 3u];
        if (abs((int)r - 0x40) > 1 || abs((int)g - 0x80) > 1 || abs((int)b - 0xC0) > 1 || a != 0xFF) {
            fprintf(stderr, "vertex-descriptor: pixel[%u] mismatch: got (%02x,%02x,%02x,%02x) expected (40,80,c0,ff)\n",
                    i, r, g, b, a);
            exit(1);
        }
    }
    printf("test-xlate-v4-vulkan: vertex-descriptor-stage-in PASS (%ux%u RGBA=(0x%02x,0x%02x,0x%02x,0x%02x) nvtx=%u push=%uB)\n",
           W, H, px[0], px[1], px[2], px[3], plan.nvtx_attrs, plan.push_range_size);

    if (s0Pool) v->destroyDpool(v->dev, s0Pool, NULL);
    destroy_buf(v, &readback);
    destroy_buf(v, &zeroBuf);
    destroy_buf(v, &vbuf);
    v->destroyPipe(v->dev, pipe, NULL);
    v->destroySm(v->dev, fsm, NULL);
    v->destroySm(v->dev, vsm, NULL);
    v->destroyPl(v->dev, pl, NULL);
    v->destroyDsl(v->dev, set0Dsl, NULL);
    v->destroyFb(v->dev, fb, NULL);
    v->destroyRp(v->dev, rp, NULL);
    v->destroyImgView(v->dev, iv, NULL);
    v->destroyImg(v->dev, img, NULL);
    v->freeMem(v->dev, imem, NULL);
    xl->freep(vspv, vspvLen);
    xl->freep(fspv, fspvLen);
    xl->freep(meta, metaLen);
}

static void run_simd_wave32_case(
    const vk_ctx_t *v, const rdna4x_v4_xlib *xl,
    const uint8_t *air, size_t airLen)
{
    const char *entry = "simd_reduce";
    rdna4x_v4_device_profile_t prof = v->prof;
    rdna4x_v4_compile_options_t opts;
    memset(&opts, 0, sizeof opts);
    opts.struct_size = (uint32_t)sizeof opts;
    opts.version = RDNA4X_V4_ABI_VERSION;

    uint8_t *spv = NULL, *meta = NULL;
    size_t spvLen = 0, metaLen = 0;
    char err[512] = "";
    int rc = xl->translate_stage(
        air, airLen, (const uint8_t *)entry, strlen(entry),
        NULL, 0, &prof, &opts,
        &spv, &spvLen, &meta, &metaLen, err, sizeof err);
    if (rc != 0) {
        fprintf(stderr, "simd-wave32: translate_stage failed (%d): %s\n", rc, err);
        exit(1);
    }

    rdna4x_v4_bind_plan_t plan;
    char perr[256] = "";
    if (rdna4x_v4_bind_plan_parse((const char *)meta, metaLen, &plan, perr, sizeof perr) != 0) {
        fprintf(stderr, "simd-wave32: bind_plan parse failed: %s\n", perr);
        exit(1);
    }
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_KERNEL);
    assert(sp != NULL);
    if ((prof.feature_flags & RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL) &&
        prof.min_subgroup_size <= 32u && prof.max_subgroup_size >= 32u) {
        assert(sp->required_subgroup_size == 32u);
        assert(sp->allow_varying_subgroup_size == 0u);
    }

    const uint32_t sg = sp->required_subgroup_size ? sp->required_subgroup_size : prof.subgroup_size;
    const uint32_t localX = sg >= 32u ? sg : 32u;
    VkDescriptorSetLayoutBinding bnd[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0; i < plan.nset0; i++) {
        bnd[i] = (VkDescriptorSetLayoutBinding){
            .binding = plan.set0[i].binding,
            .descriptorType = (VkDescriptorType)plan.set0[i].vk_type,
            .descriptorCount = plan.set0[i].count ? plan.set0[i].count : 1u,
            .stageFlags = plan.set0[i].stage_mask ? plan.set0[i].stage_mask : VK_SHADER_STAGE_COMPUTE_BIT,
        };
    }
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = plan.nset0, .pBindings = plan.nset0 ? bnd : NULL,
    };
    VkDescriptorSetLayout set0Dsl = VK_NULL_HANDLE;
    VK_CHECK(v->createDsl(v->dev, &dci, NULL, &set0Dsl));
    VkDescriptorSetLayout sets[2] = { set0Dsl, v->heapDsl };
    uint32_t nsets = plan.uses_bindless_heap ? 2u : (plan.nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = plan.push_stage_mask ? plan.push_stage_mask : VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = plan.push_range_offset, .size = plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets, .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = plan.push_range_size ? &pcr : NULL,
    };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VK_CHECK(v->createPl(v->dev, &pci, NULL, &pl));
    VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spvLen, .pCode = (const uint32_t *)spv };
    VkShaderModule sm = VK_NULL_HANDLE;
    VK_CHECK(v->createSm(v->dev, &smci, NULL, &sm));

    rdna4x_v4_spec_ctx_t sctx = { .local_xyz = { localX, 1u, 1u }, .sample_count = 1u, .amp_count = 1u };
    VkSpecializationMapEntry me[RDNA4X_V4_MAX_SPEC];
    uint32_t vals[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo si;
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &si) == 0);

    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi;
    VkPipelineShaderStageCreateFlags stageFlags = 0u;
    int chainSg = 0;
    const uint32_t loc3[3] = { localX, 1u, 1u };
    rdna4x_v4_compute_subgroup_config(
        sp->required_subgroup_size, sp->require_full_subgroups != 0u, sp->allow_varying_subgroup_size != 0u,
        (prof.feature_flags & RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL) != 0ull,
        (prof.feature_flags & RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS) != 0ull,
        prof.min_subgroup_size, prof.max_subgroup_size, loc3,
        &sgCi, &stageFlags, &chainSg);

    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = chainSg ? &sgCi : NULL, .flags = stageFlags,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = sp->entry,
            .pSpecializationInfo = si.mapEntryCount ? &si : NULL,
        },
    };
    VkPipeline pipe = VK_NULL_HANDLE;
    VK_CHECK(v->createCompPipe(v->dev, VK_NULL_HANDLE, 1u, &cpci, NULL, &pipe));

    vk_buf_t inBuf = make_host_buf(v, localX * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t outBuf = make_host_buf(v, localX * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    vk_buf_t zeroBuf = make_host_buf(v, 4096u, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
    float *inF = (float *)inBuf.map;
    float *outF = (float *)outBuf.map;
    for (uint32_t i = 0; i < localX; i++) { inF[i] = 1.0f; outF[i] = -1.0f; }

    VkDescriptorPool s0Pool = VK_NULL_HANDLE;
    VkDescriptorSet s0Set = VK_NULL_HANDLE;
    if (plan.nset0 > 0u) {
        VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, plan.nset0 };
        VkDescriptorPoolCreateInfo dpci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1u, .poolSizeCount = 1u, .pPoolSizes = &ps,
        };
        VK_CHECK(v->createDpool(v->dev, &dpci, NULL, &s0Pool));
        VkDescriptorSetAllocateInfo dsai = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = s0Pool,
            .descriptorSetCount = 1u, .pSetLayouts = &set0Dsl,
        };
        VK_CHECK(v->allocDsets(v->dev, &dsai, &s0Set));
        VkDescriptorBufferInfo bi[RDNA4X_V4_MAX_SET0];
        VkWriteDescriptorSet w[RDNA4X_V4_MAX_SET0];
        for (uint32_t i = 0; i < plan.nset0; i++) {
            const vk_buf_t *src = (plan.set0[i].slot_index == 0u) ? &inBuf
                                : (plan.set0[i].slot_index == 1u) ? &outBuf : &zeroBuf;
            bi[i] = (VkDescriptorBufferInfo){ .buffer = src->buf, .offset = 0, .range = src->size };
            w[i] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = s0Set,
                .dstBinding = plan.set0[i].binding, .descriptorCount = 1u,
                .descriptorType = (VkDescriptorType)plan.set0[i].vk_type, .pBufferInfo = &bi[i],
            };
        }
        v->updateDsets(v->dev, plan.nset0, w, 0u, NULL);
    }

    vk_buf_t argBuf = {0};
    rdna4x_v4_stage_inputs_t sin;
    memset(&sin, 0, sizeof sin);
    sin.zero_addr = zeroBuf.addr;
    sin.buf_gpu_addr[0] = inBuf.addr; sin.buf_length[0] = inBuf.size;
    sin.buf_gpu_addr[1] = outBuf.addr; sin.buf_length[1] = outBuf.size;
    if (sp->argument_table_size > 0u) {
        argBuf = make_host_buf(v, sp->argument_table_size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
        sin.arg_table_addr = argBuf.addr;
    }
    const uint32_t fg[3] = { 0u, 0u, 0u };
    assert(rdna4x_v4_pack_dispatch_region(sin.dispatch_region, fg, loc3, loc3, 0u) == 0);
    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(sp, &sin, pushBuf, sizeof pushBuf,
                                     (uint8_t *)argBuf.map, sp->argument_table_size) == 0);

    VK_CHECK(v->resetCmd(v->cmd, 0));
    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    VK_CHECK(v->beginCmd(v->cmd, &cbbi));
    v->cmdBindPipe(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    if (s0Set) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0u, 1u, &s0Set, 0u, NULL);
    if (plan.uses_bindless_heap) v->cmdBindDsets(v->cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 1u, 1u, &v->heapSet, 0u, NULL);
    if (plan.push_range_size > 0u) {
        v->cmdPush(v->cmd, pl, pcr.stageFlags, plan.push_range_offset, plan.push_range_size,
                   pushBuf + plan.push_range_offset);
    }
    v->cmdDispatch(v->cmd, 1u, 1u, 1u);
    VK_CHECK(v->endCmd(v->cmd));
    VkSubmitInfo sub = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1u, .pCommandBuffers = &v->cmd };
    VK_CHECK(v->queueSubmit(v->q, 1u, &sub, VK_NULL_HANDLE));
    VK_CHECK(v->queueWaitIdle(v->q));

    /* Each lane sums all 1.0f values in its subgroup -> equals active subgroup width. */
    assert(outF[0] >= 4.0f && outF[0] <= (float)localX);
    printf("test-xlate-v4-vulkan: simd-subgroup-reduce PASS (reqSg=%u chain=%d out0=%.1f)\n",
           sp->required_subgroup_size, chainSg, outF[0]);

    if (argBuf.buf) destroy_buf(v, &argBuf);
    destroy_buf(v, &zeroBuf);
    destroy_buf(v, &outBuf);
    destroy_buf(v, &inBuf);
    if (s0Pool) v->destroyDpool(v->dev, s0Pool, NULL);
    v->destroyPipe(v->dev, pipe, NULL);
    v->destroySm(v->dev, sm, NULL);
    v->destroyPl(v->dev, pl, NULL);
    v->destroyDsl(v->dev, set0Dsl, NULL);
    xl->freep(spv, spvLen);
    xl->freep(meta, metaLen);
}

int main(void) {
    const char *libPath = getenv("GARNET_XLATE_LIB");
    if (!libPath || !libPath[0]) libPath = getenv("GARNET_XLATE_V4_LIB");
    const char *compPath = getenv("GARNET_XLATE_V4_COMPUTE_AIR");
    if (!libPath || !libPath[0] || !compPath || !compPath[0]) {
        puts("test-xlate-v4-vulkan: SKIP (set GARNET_XLATE_LIB and GARNET_XLATE_V4_COMPUTE_AIR)");
        return 0;
    }
    rdna4x_v4_xlib xl;
    char err[256] = "";
    if (rdna4x_v4_xlib_load(&xl, libPath, err, sizeof err) != 0) {
        fprintf(stderr, "xlib load failed: %s\n", err);
        return 1;
    }
    vk_ctx_t v;
    if (vk_init(&v) != 0) {
        puts("test-xlate-v4-vulkan: SKIP (Vulkan 1.3 BDA device unavailable)");
        return 0;
    }
    size_t compLen = 0;
    uint8_t *compAir = read_file_all(compPath, &compLen);
    assert(compAir != NULL && compLen > 0);

    run_compute_case(&v, &xl, compAir, compLen, "v4_compute_test", 0u, 8u, "compute-shallow-8");
    run_compute_case(&v, &xl, compAir, compLen, "v4_compute_test", 0u, 128u, "compute-deep-128");
    run_compute_case(&v, &xl, compAir, compLen, "v4_compute_test", RDNA4X_V4_OPT_WIDE_BUFFERS, 64u, "compute-wide-64bit-bda");
    free(compAir);

    const char *sampPath = getenv("GARNET_XLATE_V4_SAMPLE_AIR");
    if (sampPath && sampPath[0]) {
        size_t sampLen = 0;
        uint8_t *sampAir = read_file_all(sampPath, &sampLen);
        assert(sampAir != NULL && sampLen > 0);
        run_bindless_sample_case(&v, &xl, sampAir, sampLen);
        free(sampAir);
    }

    const char *rendPath = getenv("GARNET_XLATE_V4_RENDER_AIR");
    if (rendPath && rendPath[0]) {
        size_t rendLen = 0;
        uint8_t *rendAir = read_file_all(rendPath, &rendLen);
        assert(rendAir != NULL && rendLen > 0);
        run_render_case(&v, &xl, rendAir, rendLen);
        free(rendAir);
    }

    const char *vtxPath = getenv("GARNET_XLATE_V4_VERTEX_AIR");
    if (vtxPath && vtxPath[0]) {
        size_t vtxLen = 0;
        uint8_t *vtxAir = read_file_all(vtxPath, &vtxLen);
        assert(vtxAir != NULL && vtxLen > 0);
        run_vertex_descriptor_render_case(&v, &xl, vtxAir, vtxLen);
        free(vtxAir);
    }

    const char *simdPath = getenv("GARNET_XLATE_V4_SIMD_AIR");
    if (simdPath && simdPath[0]) {
        size_t simdLen = 0;
        uint8_t *simdAir = read_file_all(simdPath, &simdLen);
        assert(simdAir != NULL && simdLen > 0);
        run_simd_wave32_case(&v, &xl, simdAir, simdLen);
        free(simdAir);
    }

    v.destroyDpool(v.dev, v.heapPool, NULL);
    v.destroyDsl(v.dev, v.heapDsl, NULL);
    v.destroyCmdPool(v.dev, v.cmdPool, NULL);
    v.destroyDevice(v.dev, NULL);
    v.destroyInstance(v.inst, NULL);
    /* Intentionally keep xl.h and v.lib mapped until exit for ASan/LSan symbolization. */
    puts("test-xlate-v4-vulkan: ALL LIVE VULKAN TESTS PASSED");
    return 0;
}
