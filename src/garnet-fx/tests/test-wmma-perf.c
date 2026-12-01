#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES

#include <ctype.h>
#include <dirent.h>
#include <dlfcn.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <vulkan/vulkan.h>

#define INST_FNS(X) \
    X(DestroyInstance) X(EnumeratePhysicalDevices) X(GetPhysicalDeviceProperties2) \
    X(GetPhysicalDeviceFeatures2) X(GetPhysicalDeviceQueueFamilyProperties) \
    X(GetPhysicalDeviceMemoryProperties) X(EnumerateDeviceExtensionProperties) \
    X(CreateDevice) X(GetDeviceProcAddr)

#define DEV_FNS(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(DestroyBuffer) X(GetBufferMemoryRequirements) \
    X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateComputePipelines) X(DestroyPipeline) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(ResetCommandBuffer) X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) \
    X(CmdCopyBuffer) X(CmdPipelineBarrier) X(CreateQueryPool) X(DestroyQueryPool) X(CmdResetQueryPool) \
    X(CmdWriteTimestamp) X(GetQueryPoolResults) X(CreateFence) X(DestroyFence) X(ResetFences) \
    X(QueueSubmit) X(WaitForFences)

#define DECL_FN(f) static PFN_vk##f vk##f;
INST_FNS(DECL_FN)
DEV_FNS(DECL_FN)
static PFN_vkGetBufferDeviceAddress vkGetBufferDeviceAddress_fn;
static PFN_vkGetPipelineExecutablePropertiesKHR vkGetPipelineExecutablePropertiesKHR_fn;

static void die(const char *msg, int code) {
    fprintf(stderr, "FAIL: %s (%d)\n", msg, code);
    exit(EXIT_FAILURE);
}

#define VK_CHECK(call) do { \
    VkResult _r = (call); \
    if (_r != VK_SUCCESS) die(#call, (int)_r); \
} while (0)

/* Validated SPIR-V 1.3 empty compute shader with LocalSizeId SpecId 0 (default 256). */
static const uint32_t k_noop_spv[] = {
    0x07230203u, 0x00010600u, 0x00070000u, 0x00000008u, 0x00000000u, 0x00020011u,
    0x00000001u, 0x0003000eu, 0x00000000u, 0x00000001u, 0x0005000fu, 0x00000005u,
    0x00000001u, 0x6e69616du, 0x00000000u, 0x0006014bu, 0x00000001u, 0x00000026u,
    0x00000002u, 0x00000003u, 0x00000003u, 0x00040047u, 0x00000002u, 0x00000001u,
    0x00000000u, 0x00020013u, 0x00000004u, 0x00040015u, 0x00000005u, 0x00000020u,
    0x00000000u, 0x0004002bu, 0x00000005u, 0x00000003u, 0x00000001u, 0x00040032u,
    0x00000005u, 0x00000002u, 0x00000100u, 0x00030021u, 0x00000006u, 0x00000004u,
    0x00050036u, 0x00000004u, 0x00000001u, 0x00000000u, 0x00000006u, 0x000200f8u,
    0x00000007u, 0x000100fdu, 0x00010038u,
};

typedef enum {
    QMODE_UNIVERSAL = 0,
    QMODE_COMPUTE,
    QMODE_AUTO_COMPUTE,
} queue_mode_t;

typedef struct {
    void *dl;
    VkInstance inst;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkQueue queue;
    uint32_t qf;
    VkQueueFlags qflags;
    uint32_t ts_bits;
    uint64_t ts_mask;
    double ts_period;
    char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
    VkPhysicalDeviceMemoryProperties mem_props;
    VkPhysicalDeviceVulkan11Properties props11;
    VkPhysicalDeviceVulkan13Properties props13;
    bool has_coopmat;
    bool has_bf16;
    bool has_fp8;
    bool has_exec_props;
    bool has_bda;
    bool has_vmm;
    bool has_sg_ctrl;
    bool has_full_sg;
    bool has_maint4;
    bool has_int64;
    bool has_f16;
    bool has_i8;
    bool has_8bit_ssbo;
    bool has_16bit_ssbo;
    VkCommandPool cpool;
    VkCommandBuffer cb;
    VkQueryPool qpool;
    VkFence fence;
} vk_ctx_t;

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    VkDeviceSize size;
    VkDeviceAddress bda;
} vk_buf_t;

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b;
    return (da > db) - (da < db);
}

static double percentile_sorted(const double *vals, size_t n, double p) {
    if (n == 0) return 0.0;
    double idx = p * (double)(n - 1);
    size_t lo = (size_t)idx;
    if (lo + 1 >= n) return vals[n - 1];
    double frac = idx - (double)lo;
    return vals[lo] + frac * (vals[lo + 1] - vals[lo]);
}

static uint32_t parse_u32(const char *s, const char *name, uint32_t min_v, uint32_t max_v) {
    if (!s || !*s) die(name, -1);
    char *end = NULL;
    unsigned long v = strtoul(s, &end, 10);
    if (!end || *end != '\0' || v < min_v || v > max_v) die(name, -1);
    return (uint32_t)v;
}

static queue_mode_t parse_queue_mode(const char *s) {
    if (!strcmp(s, "universal")) return QMODE_UNIVERSAL;
    if (!strcmp(s, "compute")) return QMODE_COMPUTE;
    die("invalid --queue (expected universal|compute)", -1);
    return QMODE_UNIVERSAL;
}

static bool has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; ++i)
        if (!strcmp(exts[i].extensionName, name)) return true;
    return false;
}

static void vk_ctx_init(vk_ctx_t *ctx, const char *icd_path, queue_mode_t qmode) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->dl = dlopen(icd_path, RTLD_NOW | RTLD_LOCAL);
    if (!ctx->dl) die(dlerror(), -1);
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(ctx->dl, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(ctx->dl, "vkGetInstanceProcAddr");
    if (!gipa) die("missing vkGetInstanceProcAddr", -1);
    PFN_vkCreateInstance create_inst = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    if (!create_inst) die("missing vkCreateInstance", -1);

    VK_CHECK(create_inst(&(VkInstanceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &(VkApplicationInfo){
            .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
            .pApplicationName = "test-wmma-perf",
            .apiVersion = VK_API_VERSION_1_3,
        },
    }, NULL, &ctx->inst));

#define LOAD_I(f) vk##f = (PFN_vk##f)gipa(ctx->inst, "vk" #f); if (!vk##f) die("inst:" #f, -1);
    INST_FNS(LOAD_I)
#undef LOAD_I

    uint32_t pd_count = 0;
    VK_CHECK(vkEnumeratePhysicalDevices(ctx->inst, &pd_count, NULL));
    if (pd_count == 0) die("no Vulkan physical devices", -1);
    VkPhysicalDevice *pds = calloc(pd_count, sizeof(*pds));
    if (!pds) die("oom", -1);
    VK_CHECK(vkEnumeratePhysicalDevices(ctx->inst, &pd_count, pds));
    ctx->pd = pds[0];
    free(pds);

    ctx->props13 = (VkPhysicalDeviceVulkan13Properties){.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    ctx->props11 = (VkPhysicalDeviceVulkan11Properties){
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES,
        .pNext = &ctx->props13,
    };
    VkPhysicalDeviceProperties2 p2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &ctx->props11,
    };
    vkGetPhysicalDeviceProperties2(ctx->pd, &p2);
    snprintf(ctx->device_name, sizeof(ctx->device_name), "%s", p2.properties.deviceName);
    ctx->ts_period = (double)p2.properties.limits.timestampPeriod;

    uint32_t qcount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx->pd, &qcount, NULL);
    if (qcount == 0) die("no queue families", -1);
    VkQueueFamilyProperties *qprops = calloc(qcount, sizeof(*qprops));
    if (!qprops) die("oom", -1);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx->pd, &qcount, qprops);

    uint32_t chosen = UINT32_MAX;
    if (qmode == QMODE_COMPUTE || qmode == QMODE_AUTO_COMPUTE) {
        for (uint32_t i = 0; i < qcount; ++i) {
            if ((qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                !(qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                chosen = i;
                break;
            }
        }
        if (chosen == UINT32_MAX && qmode == QMODE_COMPUTE) {
            free(qprops);
            die("no compute-only queue family (COMPUTE without GRAPHICS)", -1);
        }
    }
    if (chosen == UINT32_MAX) {
        for (uint32_t i = 0; i < qcount; ++i) {
            if ((qprops[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen == UINT32_MAX) {
        for (uint32_t i = 0; i < qcount; ++i) {
            if (qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                chosen = i;
                break;
            }
        }
    }
    if (chosen == UINT32_MAX) {
        free(qprops);
        die("no compute-capable queue family", -1);
    }
    ctx->qf = chosen;
    ctx->qflags = qprops[chosen].queueFlags;
    ctx->ts_bits = qprops[chosen].timestampValidBits;
    ctx->ts_mask = (ctx->ts_bits > 0 && ctx->ts_bits < 64) ? ((UINT64_C(1) << ctx->ts_bits) - 1u) : UINT64_MAX;
    free(qprops);

    uint32_t ext_count = 0;
    VK_CHECK(vkEnumerateDeviceExtensionProperties(ctx->pd, NULL, &ext_count, NULL));
    VkExtensionProperties *avail = calloc(ext_count ? ext_count : 1, sizeof(*avail));
    if (!avail) die("oom", -1);
    if (ext_count) VK_CHECK(vkEnumerateDeviceExtensionProperties(ctx->pd, NULL, &ext_count, avail));

    const bool ext_cm = has_ext(avail, ext_count, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
    const bool ext_bf16 = has_ext(avail, ext_count, VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME);
    const bool ext_fp8 = has_ext(avail, ext_count, VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
    const bool ext_exec = has_ext(avail, ext_count, VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME);
    free(avail);

    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR f_exec = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
    };
    VkPhysicalDeviceShaderFloat8FeaturesEXT f_fp8 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
    };
    VkPhysicalDeviceShaderBfloat16FeaturesKHR f_bf16 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR,
    };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR f_cm = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
    };
    VkPhysicalDeviceVulkan13Features f_13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
    };
    VkPhysicalDeviceVulkan12Features f_12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
    };
    VkPhysicalDevice16BitStorageFeatures f_16 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES,
    };

    void *chain = NULL;
    if (ext_exec) { f_exec.pNext = chain; chain = &f_exec; }
    if (ext_fp8)  { f_fp8.pNext = chain;  chain = &f_fp8; }
    if (ext_bf16) { f_bf16.pNext = chain; chain = &f_bf16; }
    if (ext_cm)   { f_cm.pNext = chain;   chain = &f_cm; }
    f_13.pNext = chain; chain = &f_13;
    f_12.pNext = chain; chain = &f_12;
    f_16.pNext = chain; chain = &f_16;

    VkPhysicalDeviceFeatures2 f2 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = chain,
    };
    vkGetPhysicalDeviceFeatures2(ctx->pd, &f2);

    ctx->has_coopmat = ext_cm && f_cm.cooperativeMatrix;
    ctx->has_bf16 = ext_bf16 && f_bf16.shaderBFloat16Type && f_bf16.shaderBFloat16CooperativeMatrix;
    ctx->has_fp8 = ext_fp8 && f_fp8.shaderFloat8 && f_fp8.shaderFloat8CooperativeMatrix;
    ctx->has_exec_props = ext_exec && f_exec.pipelineExecutableInfo;
    ctx->has_bda = f_12.bufferDeviceAddress;
    ctx->has_vmm = f_12.vulkanMemoryModel;
    ctx->has_sg_ctrl = f_13.subgroupSizeControl;
    ctx->has_full_sg = f_13.computeFullSubgroups;
    ctx->has_maint4 = f_13.maintenance4;
    ctx->has_int64 = f2.features.shaderInt64;
    ctx->has_f16 = f_12.shaderFloat16;
    ctx->has_i8 = f_12.shaderInt8;
    ctx->has_8bit_ssbo = f_12.storageBuffer8BitAccess;
    ctx->has_16bit_ssbo = f_16.storageBuffer16BitAccess;

    const char *en_exts[4];
    uint32_t en_ext_count = 0;
    if (ctx->has_coopmat) en_exts[en_ext_count++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
    if (ctx->has_bf16)    en_exts[en_ext_count++] = VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME;
    if (ctx->has_fp8)     en_exts[en_ext_count++] = VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
    if (ctx->has_exec_props) en_exts[en_ext_count++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;

    VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR en_exec = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR,
        .pipelineExecutableInfo = VK_TRUE,
    };
    VkPhysicalDeviceShaderFloat8FeaturesEXT en_fp8 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT,
        .shaderFloat8 = VK_TRUE,
        .shaderFloat8CooperativeMatrix = VK_TRUE,
    };
    VkPhysicalDeviceShaderBfloat16FeaturesKHR en_bf16 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_BFLOAT16_FEATURES_KHR,
        .shaderBFloat16Type = VK_TRUE,
        .shaderBFloat16CooperativeMatrix = VK_TRUE,
    };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR en_cm = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR,
        .cooperativeMatrix = VK_TRUE,
    };
    VkPhysicalDeviceVulkan13Features en_13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .subgroupSizeControl = ctx->has_sg_ctrl ? VK_TRUE : VK_FALSE,
        .computeFullSubgroups = ctx->has_full_sg ? VK_TRUE : VK_FALSE,
        .maintenance4 = ctx->has_maint4 ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceVulkan12Features en_12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .storageBuffer8BitAccess = ctx->has_8bit_ssbo ? VK_TRUE : VK_FALSE,
        .shaderFloat16 = ctx->has_f16 ? VK_TRUE : VK_FALSE,
        .shaderInt8 = ctx->has_i8 ? VK_TRUE : VK_FALSE,
        .vulkanMemoryModel = ctx->has_vmm ? VK_TRUE : VK_FALSE,
        .bufferDeviceAddress = ctx->has_bda ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDevice16BitStorageFeatures en_16 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES,
        .storageBuffer16BitAccess = ctx->has_16bit_ssbo ? VK_TRUE : VK_FALSE,
    };

    void *en_chain = NULL;
    if (ctx->has_exec_props) { en_exec.pNext = en_chain; en_chain = &en_exec; }
    if (ctx->has_fp8)        { en_fp8.pNext = en_chain;  en_chain = &en_fp8; }
    if (ctx->has_bf16)       { en_bf16.pNext = en_chain; en_chain = &en_bf16; }
    if (ctx->has_coopmat)    { en_cm.pNext = en_chain;   en_chain = &en_cm; }
    en_13.pNext = en_chain; en_chain = &en_13;
    en_12.pNext = en_chain; en_chain = &en_12;
    en_16.pNext = en_chain; en_chain = &en_16;

    VkPhysicalDeviceFeatures en_core = {
        .shaderInt64 = ctx->has_int64 ? VK_TRUE : VK_FALSE,
    };
    float prio = 1.0f;
    VK_CHECK(vkCreateDevice(ctx->pd, &(VkDeviceCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = en_chain,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = ctx->qf,
            .queueCount = 1,
            .pQueuePriorities = &prio,
        },
        .enabledExtensionCount = en_ext_count,
        .ppEnabledExtensionNames = en_exts,
        .pEnabledFeatures = &en_core,
    }, NULL, &ctx->dev));

#define LOAD_D(f) vk##f = (PFN_vk##f)vkGetDeviceProcAddr(ctx->dev, "vk" #f); if (!vk##f) die("dev:" #f, -1);
    DEV_FNS(LOAD_D)
#undef LOAD_D

    vkGetBufferDeviceAddress_fn = (PFN_vkGetBufferDeviceAddress)vkGetDeviceProcAddr(ctx->dev, "vkGetBufferDeviceAddress");
    vkGetPipelineExecutablePropertiesKHR_fn = ctx->has_exec_props
        ? (PFN_vkGetPipelineExecutablePropertiesKHR)vkGetDeviceProcAddr(ctx->dev, "vkGetPipelineExecutablePropertiesKHR")
        : NULL;

    vkGetDeviceQueue(ctx->dev, ctx->qf, 0, &ctx->queue);
    vkGetPhysicalDeviceMemoryProperties(ctx->pd, &ctx->mem_props);

    VK_CHECK(vkCreateCommandPool(ctx->dev, &(VkCommandPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = ctx->qf,
    }, NULL, &ctx->cpool));
    VK_CHECK(vkAllocateCommandBuffers(ctx->dev, &(VkCommandBufferAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = ctx->cpool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    }, &ctx->cb));
    VK_CHECK(vkCreateQueryPool(ctx->dev, &(VkQueryPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 2,
    }, NULL, &ctx->qpool));
    VK_CHECK(vkCreateFence(ctx->dev, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &ctx->fence));
}

static void vk_ctx_destroy(vk_ctx_t *ctx) {
    if (ctx->fence) vkDestroyFence(ctx->dev, ctx->fence, NULL);
    if (ctx->qpool) vkDestroyQueryPool(ctx->dev, ctx->qpool, NULL);
    if (ctx->cpool) vkDestroyCommandPool(ctx->dev, ctx->cpool, NULL);
    if (ctx->dev) vkDestroyDevice(ctx->dev, NULL);
    if (ctx->inst) vkDestroyInstance(ctx->inst, NULL);
    if (ctx->dl) dlclose(ctx->dl);
}

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits,
                              VkMemoryPropertyFlags req, VkMemoryPropertyFlags forbid) {
    for (uint32_t i = 0; i < mp->memoryTypeCount; ++i) {
        if (!(bits & (1u << i))) continue;
        VkMemoryPropertyFlags f = mp->memoryTypes[i].propertyFlags;
        if ((f & req) == req && (f & forbid) == 0) return i;
    }
    return UINT32_MAX;
}

static vk_buf_t vk_buf_create(const vk_ctx_t *ctx, VkDeviceSize size, VkBufferUsageFlags usage,
                              VkMemoryPropertyFlags req_flags, VkMemoryPropertyFlags prefer_forbid, bool map) {
    vk_buf_t out = {.size = size};
    VK_CHECK(vkCreateBuffer(ctx->dev, &(VkBufferCreateInfo){
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
    }, NULL, &out.buf));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(ctx->dev, out.buf, &req);
    uint32_t idx = find_mem_type(&ctx->mem_props, req.memoryTypeBits, req_flags, prefer_forbid);
    if (idx == UINT32_MAX && prefer_forbid)
        idx = find_mem_type(&ctx->mem_props, req.memoryTypeBits, req_flags, 0);
    if (idx == UINT32_MAX) die("no matching memory type", -1);
    VkMemoryAllocateFlagsInfo af = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VK_CHECK(vkAllocateMemory(ctx->dev, &(VkMemoryAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = (usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) ? &af : NULL,
        .allocationSize = req.size,
        .memoryTypeIndex = idx,
    }, NULL, &out.mem));
    VK_CHECK(vkBindBufferMemory(ctx->dev, out.buf, out.mem, 0));
    if (map) VK_CHECK(vkMapMemory(ctx->dev, out.mem, 0, size, 0, &out.mapped));
    if ((usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) && vkGetBufferDeviceAddress_fn) {
        out.bda = vkGetBufferDeviceAddress_fn(ctx->dev, &(VkBufferDeviceAddressInfo){
            .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
            .buffer = out.buf,
        });
    }
    return out;
}

static void vk_buf_destroy(const vk_ctx_t *ctx, vk_buf_t *b) {
    if (b->mapped) vkUnmapMemory(ctx->dev, b->mem);
    if (b->buf) vkDestroyBuffer(ctx->dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(ctx->dev, b->mem, NULL);
    memset(b, 0, sizeof(*b));
}

static void vk_copy_sync(const vk_ctx_t *ctx, VkBuffer src, VkBuffer dst, VkDeviceSize size, double *gpu_ns_out) {
    VK_CHECK(vkResetCommandBuffer(ctx->cb, 0));
    VK_CHECK(vkBeginCommandBuffer(ctx->cb, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    }));
    if (gpu_ns_out && ctx->ts_bits > 0) {
        vkCmdResetQueryPool(ctx->cb, ctx->qpool, 0, 2);
        vkCmdWriteTimestamp(ctx->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx->qpool, 0);
    }
    vkCmdCopyBuffer(ctx->cb, src, dst, 1, &(VkBufferCopy){.size = size});
    if (gpu_ns_out && ctx->ts_bits > 0)
        vkCmdWriteTimestamp(ctx->cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx->qpool, 1);
    VK_CHECK(vkEndCommandBuffer(ctx->cb));
    VK_CHECK(vkResetFences(ctx->dev, 1, &ctx->fence));
    VK_CHECK(vkQueueSubmit(ctx->queue, 1, &(VkSubmitInfo){
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &ctx->cb,
    }, ctx->fence));
    VK_CHECK(vkWaitForFences(ctx->dev, 1, &ctx->fence, VK_TRUE, 30000000000ULL));
    if (gpu_ns_out) {
        if (ctx->ts_bits > 0) {
            uint64_t ts[2] = {0, 0};
            VK_CHECK(vkGetQueryPoolResults(ctx->dev, ctx->qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            *gpu_ns_out = (double)((ts[1] - ts[0]) & ctx->ts_mask) * ctx->ts_period;
        } else {
            *gpu_ns_out = 0.0;
        }
    }
}

static uint32_t *read_spv_file(const char *path, size_t *out_bytes) {
    FILE *f = fopen(path, "rb");
    if (!f) die(path, -1);
    if (fseek(f, 0, SEEK_END) != 0) die("fseek", -1);
    long n = ftell(f);
    if (n < 20 || (n % 4) != 0) die("invalid spv size", -1);
    rewind(f);
    uint32_t *buf = malloc((size_t)n);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) die("fread spv", -1);
    fclose(f);
    *out_bytes = (size_t)n;
    return buf;
}

static uint32_t query_pipeline_subgroup_size(const vk_ctx_t *ctx, VkPipeline pipe) {
    if (!vkGetPipelineExecutablePropertiesKHR_fn) return 0;
    VkPipelineInfoKHR pinfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipe};
    uint32_t count = 0;
    if (vkGetPipelineExecutablePropertiesKHR_fn(ctx->dev, &pinfo, &count, NULL) != VK_SUCCESS || count == 0)
        return 0;
    VkPipelineExecutablePropertiesKHR *props = calloc(count, sizeof(*props));
    if (!props) return 0;
    for (uint32_t i = 0; i < count; ++i)
        props[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR;
    uint32_t sg = 0;
    if (vkGetPipelineExecutablePropertiesKHR_fn(ctx->dev, &pinfo, &count, props) == VK_SUCCESS)
        sg = props[0].subgroupSize;
    free(props);
    return sg;
}

static VkResult create_compute_pipe(const vk_ctx_t *ctx, VkPipelineLayout layout, VkShaderModule sm,
                                    uint32_t req_sg, const VkSpecializationInfo *spec, VkPipeline *out_pipe) {
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo rss = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO,
        .requiredSubgroupSize = req_sg,
    };
    VkPipelineShaderStageCreateFlags stage_flags = 0;
    const void *stage_next = NULL;
    if (req_sg != 0) {
        if (!ctx->has_sg_ctrl || !ctx->has_full_sg ||
            !(ctx->props13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) ||
            req_sg < ctx->props13.minSubgroupSize || req_sg > ctx->props13.maxSubgroupSize) {
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        stage_flags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        stage_next = &rss;
    }
    VkComputePipelineCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .flags = ctx->has_exec_props ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .pNext = stage_next,
            .flags = stage_flags,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT,
            .module = sm,
            .pName = "main",
            .pSpecializationInfo = spec,
        },
        .layout = layout,
    };
    return vkCreateComputePipelines(ctx->dev, VK_NULL_HANDLE, 1, &ci, NULL, out_pipe);
}

/* ==================== Peak subcommand ==================== */

typedef struct {
    const char *name;
    uint16_t fill_word;
    uint32_t elem_bytes;
    bool need_i8, need_f16, need_bf16, need_fp8;
} peak_kind_t;

static const peak_kind_t k_peak_kinds[] = {
    {"i8",      0x0101u, 1, true,  false, false, false},
    {"e4m3",    0x3838u, 1, false, false, false, true},
    {"e5m2",    0x3c3cu, 1, false, false, false, true},
    {"f16_f16", 0x3c00u, 2, false, true,  false, false},
    {"f16",     0x3c00u, 2, false, true,  false, false},
    {"bf16",    0x3f80u, 2, false, false, true,  false},
};

static bool peak_supported(const vk_ctx_t *ctx, const peak_kind_t *k) {
    if (!ctx->has_coopmat || !ctx->has_vmm) return false;
    if (k->need_i8 && (!ctx->has_i8 || !ctx->has_8bit_ssbo)) return false;
    if (k->need_fp8 && (!ctx->has_fp8 || !ctx->has_8bit_ssbo)) return false;
    if (k->need_f16 && (!ctx->has_f16 || !ctx->has_16bit_ssbo)) return false;
    if (k->need_bf16 && (!ctx->has_bf16 || !ctx->has_16bit_ssbo)) return false;
    return true;
}

static int cmd_peak(const char *icd, const char *spv_dir, int argc, char **argv) {
    if (argc < 1) die("peak requires <i8|e4m3|e5m2|f16|f16_f16|bf16|all>", -1);
    const char *kind_arg = argv[0];
    queue_mode_t qmode = QMODE_UNIVERSAL;
    uint32_t req_sg = 0;
    bool cold_first = false;
    bool warmup_set = false, iters_set = false;
    uint32_t warmup_ms = 500;
    uint32_t iters = 10;
    uint32_t groups = 2048;

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--queue") && i + 1 < argc) {
            qmode = parse_queue_mode(argv[++i]);
        } else if (!strcmp(argv[i], "--subgroup") && i + 1 < argc) {
            req_sg = parse_u32(argv[++i], "--subgroup", 32, 64);
            if (req_sg != 32 && req_sg != 64) die("--subgroup must be 32 or 64", -1);
        } else if (!strcmp(argv[i], "--order") && i + 1 < argc) {
            const char *o = argv[++i];
            if (!strcmp(o, "cold-first")) cold_first = true;
            else if (!strcmp(o, "warm")) cold_first = false;
            else die("--order must be cold-first|warm", -1);
        } else if (!strcmp(argv[i], "--warmup-ms") && i + 1 < argc) {
            warmup_ms = parse_u32(argv[++i], "--warmup-ms", 0, 60000);
            warmup_set = true;
        } else if (!strcmp(argv[i], "--iters") && i + 1 < argc) {
            iters = parse_u32(argv[++i], "--iters", 1, 10000);
            iters_set = true;
        } else if (!strcmp(argv[i], "--groups") && i + 1 < argc) {
            groups = parse_u32(argv[++i], "--groups", 1, 65536);
        } else {
            die("unknown peak argument", -1);
        }
    }
    if (cold_first) {
        if (!warmup_set) warmup_ms = 0;
        if (!iters_set) iters = 4;
    }

    const bool want_all = !strcmp(kind_arg, "all");
    if (!want_all) {
        bool valid = false;
        for (size_t i = 0; i < sizeof(k_peak_kinds) / sizeof(k_peak_kinds[0]); ++i)
            if (!strcmp(kind_arg, k_peak_kinds[i].name)) valid = true;
        if (!valid) die("unknown peak dtype", -1);
    }

    vk_ctx_t ctx;
    vk_ctx_init(&ctx, icd, qmode);
    printf("Device: %s | qf=%u (flags=0x%x) | tsPeriod=%.3f ns | order=%s | req_sg=%u | groups=%u | iters=%u\n",
           ctx.device_name, ctx.qf, ctx.qflags, ctx.ts_period,
           cold_first ? "cold-first" : "warm", req_sg, groups, iters);

    uint32_t max_waves = 4u;
    if (ctx.props13.minSubgroupSize > 0 && ctx.props13.minSubgroupSize < 32u) {
        uint32_t w = 128u / ctx.props13.minSubgroupSize;
        if (w > max_waves) max_waves = w;
    }
    vk_buf_t ba = vk_buf_create(&ctx, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    vk_buf_t bb = vk_buf_create(&ctx, 4096, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    vk_buf_t bc = vk_buf_create(&ctx, (VkDeviceSize)groups * (VkDeviceSize)max_waves * 256u * 4u,
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    vk_buf_t stg = vk_buf_create(&ctx, 4096, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true);

    VkDescriptorSetLayoutBinding binds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayout dsl;
    VK_CHECK(vkCreateDescriptorSetLayout(ctx.dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds,
    }, NULL, &dsl));
    VkDescriptorPool dp;
    VK_CHECK(vkCreateDescriptorPool(ctx.dev, &(VkDescriptorPoolCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
        .pPoolSizes = &(VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3},
    }, NULL, &dp));
    VkDescriptorSet ds;
    VK_CHECK(vkAllocateDescriptorSets(ctx.dev, &(VkDescriptorSetAllocateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp,
        .descriptorSetCount = 1, .pSetLayouts = &dsl,
    }, &ds));
    VkDescriptorBufferInfo bi[3] = {{ba.buf, 0, VK_WHOLE_SIZE}, {bb.buf, 0, VK_WHOLE_SIZE}, {bc.buf, 0, VK_WHOLE_SIZE}};
    VkWriteDescriptorSet ws[3];
    for (uint32_t i = 0; i < 3; ++i) {
        ws[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = i,
            .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &bi[i],
        };
    }
    vkUpdateDescriptorSets(ctx.dev, 3, ws, 0, NULL);
    VkPipelineLayout pl;
    VK_CHECK(vkCreatePipelineLayout(ctx.dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
    }, NULL, &pl));

    uint32_t ran = 0;
    int rc = EXIT_SUCCESS;
    double *gpu_ms = calloc(iters, sizeof(double));
    double *host_ms = calloc(iters, sizeof(double));
    if (!gpu_ms || !host_ms) die("oom", -1);

    for (size_t k = 0; k < sizeof(k_peak_kinds) / sizeof(k_peak_kinds[0]); ++k) {
        const peak_kind_t *pk = &k_peak_kinds[k];
        if (!want_all && strcmp(kind_arg, pk->name) != 0) continue;
        if (!peak_supported(&ctx, pk)) {
            printf("%-8s: SKIP (unsupported device feature)\n", pk->name);
            if (!want_all) rc = EXIT_FAILURE;
            continue;
        }
        uint16_t *p = (uint16_t *)stg.mapped;
        for (size_t i = 0; i < 2048; ++i) p[i] = pk->fill_word;
        vk_copy_sync(&ctx, stg.buf, ba.buf, 4096, NULL);
        vk_copy_sync(&ctx, stg.buf, bb.buf, 4096, NULL);

        char path[4096];
        int plen = snprintf(path, sizeof(path), "%s/wmma-peak-%s.spv", spv_dir, pk->name);
        if (plen <= 0 || (size_t)plen >= sizeof(path)) die("path too long", -1);
        size_t sz = 0;
        uint32_t *code = read_spv_file(path, &sz);
        VkShaderModule sm;
        VK_CHECK(vkCreateShaderModule(ctx.dev, &(VkShaderModuleCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sz, .pCode = code,
        }, NULL, &sm));
        free(code);

        VkPipeline pipe = VK_NULL_HANDLE;
        VkResult pr = create_compute_pipe(&ctx, pl, sm, req_sg, NULL, &pipe);
        if (pr != VK_SUCCESS) {
            printf("%-8s: pipeline creation failed (%d)\n", pk->name, (int)pr);
            vkDestroyShaderModule(ctx.dev, sm, NULL);
            if (!want_all) rc = EXIT_FAILURE;
            continue;
        }
        uint32_t actual_sg = query_pipeline_subgroup_size(&ctx, pipe);
        uint32_t eff_sg = actual_sg ? actual_sg : (req_sg ? req_sg : (ctx.props11.subgroupSize ? ctx.props11.subgroupSize : 32));
        uint32_t waves_per_wg = eff_sg > 0 && eff_sg <= 128 ? (128u / eff_sg) : 1u;
        const double total_ops = (double)groups * (double)waves_per_wg * 512.0 * 16.0 * 8192.0;

        if (warmup_ms > 0) {
            double w_end = now_ns() + (double)warmup_ms * 1e6;
            do {
                VK_CHECK(vkResetCommandBuffer(ctx.cb, 0));
                VK_CHECK(vkBeginCommandBuffer(ctx.cb, &(VkCommandBufferBeginInfo){
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                }));
                vkCmdBindPipeline(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdBindDescriptorSets(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
                vkCmdDispatch(ctx.cb, groups, 1, 1);
                VK_CHECK(vkEndCommandBuffer(ctx.cb));
                VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
                VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
                }, ctx.fence));
                VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 15000000000ULL));
            } while (now_ns() < w_end);
        }

        double run0_ms = 0.0;
        for (uint32_t r = 0; r < iters; ++r) {
            VK_CHECK(vkResetCommandBuffer(ctx.cb, 0));
            VK_CHECK(vkBeginCommandBuffer(ctx.cb, &(VkCommandBufferBeginInfo){
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            }));
            vkCmdResetQueryPool(ctx.cb, ctx.qpool, 0, 2);
            vkCmdBindPipeline(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            vkCmdWriteTimestamp(ctx.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.qpool, 0);
            vkCmdDispatch(ctx.cb, groups, 1, 1);
            vkCmdWriteTimestamp(ctx.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx.qpool, 1);
            VK_CHECK(vkEndCommandBuffer(ctx.cb));
            VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
            double t0 = now_ns();
            VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
            }, ctx.fence));
            VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 15000000000ULL));
            double t1 = now_ns();
            uint64_t ts[2] = {0, 0};
            VK_CHECK(vkGetQueryPoolResults(ctx.dev, ctx.qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
            double ms = (double)((ts[1] - ts[0]) & ctx.ts_mask) * ctx.ts_period / 1e6;
            if (r == 0) run0_ms = ms;
            gpu_ms[r] = ms;
            host_ms[r] = (t1 - t0) / 1e6;
        }

        size_t off = (cold_first && iters > 1) ? 1u : 0u;
        size_t cnt = iters - off;
        qsort(gpu_ms + off, cnt, sizeof(double), cmp_double);
        qsort(host_ms + off, cnt, sizeof(double), cmp_double);
        double med_ms = percentile_sorted(gpu_ms + off, cnt, 0.5);
        double best_ms = gpu_ms[off];
        double hmed_ms = percentile_sorted(host_ms + off, cnt, 0.5);
        double med_t = med_ms > 0.0 ? (total_ops / (med_ms * 1e-3)) / 1e12 : 0.0;
        double best_t = best_ms > 0.0 ? (total_ops / (best_ms * 1e-3)) / 1e12 : 0.0;
        double host_t = hmed_ms > 0.0 ? (total_ops / (hmed_ms * 1e-3)) / 1e12 : 0.0;

        printf("%-8s: sg=%u waves/wg=%u run0=%.3fms med=%.3fms (%.2f T) best=%.3fms (%.2f T) host=%.3fms (%.2f T) gops=%.1f\n",
               pk->name, eff_sg, waves_per_wg, run0_ms, med_ms, med_t, best_ms, best_t, hmed_ms, host_t, total_ops / 1e9);
        ran++;
        vkDestroyPipeline(ctx.dev, pipe, NULL);
        vkDestroyShaderModule(ctx.dev, sm, NULL);
    }

    free(gpu_ms);
    free(host_ms);
    vkDestroyPipelineLayout(ctx.dev, pl, NULL);
    vkDestroyDescriptorPool(ctx.dev, dp, NULL);
    vkDestroyDescriptorSetLayout(ctx.dev, dsl, NULL);
    vk_buf_destroy(&ctx, &stg);
    vk_buf_destroy(&ctx, &bc);
    vk_buf_destroy(&ctx, &bb);
    vk_buf_destroy(&ctx, &ba);
    vk_ctx_destroy(&ctx);
    return (ran == 0) ? EXIT_FAILURE : rc;
}

/* ==================== GEMM manifest JSON parser ==================== */

typedef struct {
    char name[128];
    char file[256];
    char dtype[32];
    char in_type[32];
    char acc_type[32];
    char out_type[32];
    char tier[32];
    char mode[32];
    uint32_t tile_m, tile_n, tile_k, simdgroups, local_size[3], req_sg, lds_bytes, swizzle_group_m;
    bool transpose_a, transpose_b;
} manifest_variant_t;

typedef struct {
    uint32_t version;
    uint32_t push_constant_bytes;
    manifest_variant_t *variants;
    size_t count;
    size_t cap;
} manifest_t;

typedef struct {
    const char *p;
} jcur_t;

static void jskip(jcur_t *c) {
    while (*c->p && isspace((unsigned char)*c->p)) c->p++;
}

static bool jconsume(jcur_t *c, char ch) {
    jskip(c);
    if (*c->p != ch) return false;
    c->p++;
    return true;
}

static bool jstr(jcur_t *c, char *dst, size_t cap) {
    jskip(c);
    if (*c->p != '"') return false;
    c->p++;
    size_t n = 0;
    while (*c->p && *c->p != '"') {
        char ch = *c->p++;
        if (ch == '\\') {
            if (!*c->p) return false;
            ch = *c->p++;
        }
        if (dst && n + 1 < cap) dst[n++] = ch;
    }
    if (*c->p != '"') return false;
    c->p++;
    if (dst && cap > 0) dst[n] = '\0';
    return true;
}

static bool ju32(jcur_t *c, uint32_t *out) {
    jskip(c);
    if (!isdigit((unsigned char)*c->p)) return false;
    char *end = NULL;
    unsigned long v = strtoul(c->p, &end, 10);
    if (end == c->p) return false;
    c->p = end;
    *out = (uint32_t)v;
    return true;
}

static bool jbool(jcur_t *c, bool *out) {
    jskip(c);
    if (!strncmp(c->p, "true", 4))  { c->p += 4; *out = true; return true; }
    if (!strncmp(c->p, "false", 5)) { c->p += 5; *out = false; return true; }
    return false;
}

static bool jskip_val(jcur_t *c);

static bool jskip_val(jcur_t *c) {
    jskip(c);
    if (*c->p == '"') return jstr(c, NULL, 0);
    if (*c->p == '{') {
        c->p++;
        jskip(c);
        if (*c->p == '}') { c->p++; return true; }
        for (;;) {
            if (!jstr(c, NULL, 0) || !jconsume(c, ':') || !jskip_val(c)) return false;
            jskip(c);
            if (*c->p == ',') { c->p++; continue; }
            if (*c->p == '}') { c->p++; return true; }
            return false;
        }
    }
    if (*c->p == '[') {
        c->p++;
        jskip(c);
        if (*c->p == ']') { c->p++; return true; }
        for (;;) {
            if (!jskip_val(c)) return false;
            jskip(c);
            if (*c->p == ',') { c->p++; continue; }
            if (*c->p == ']') { c->p++; return true; }
            return false;
        }
    }
    while (*c->p && !isspace((unsigned char)*c->p) && *c->p != ',' && *c->p != '}' && *c->p != ']') c->p++;
    return true;
}

static bool parse_variant_obj(jcur_t *c, manifest_variant_t *v) {
    memset(v, 0, sizeof(*v));
    v->req_sg = 32;
    snprintf(v->mode, sizeof(v->mode), "multiply");
    if (!jconsume(c, '{')) return false;
    jskip(c);
    if (*c->p == '}') { c->p++; return true; }
    for (;;) {
        char key[64];
        if (!jstr(c, key, sizeof(key)) || !jconsume(c, ':')) return false;
        bool ok = true;
        if (!strcmp(key, "name")) ok = jstr(c, v->name, sizeof(v->name));
        else if (!strcmp(key, "file")) ok = jstr(c, v->file, sizeof(v->file));
        else if (!strcmp(key, "dtype")) ok = jstr(c, v->dtype, sizeof(v->dtype));
        else if (!strcmp(key, "in_type")) ok = jstr(c, v->in_type, sizeof(v->in_type));
        else if (!strcmp(key, "acc_type")) ok = jstr(c, v->acc_type, sizeof(v->acc_type));
        else if (!strcmp(key, "out_type")) ok = jstr(c, v->out_type, sizeof(v->out_type));
        else if (!strcmp(key, "tier")) ok = jstr(c, v->tier, sizeof(v->tier));
        else if (!strcmp(key, "mode")) ok = jstr(c, v->mode, sizeof(v->mode));
        else if (!strcmp(key, "tile_m")) ok = ju32(c, &v->tile_m);
        else if (!strcmp(key, "tile_n")) ok = ju32(c, &v->tile_n);
        else if (!strcmp(key, "tile_k")) ok = ju32(c, &v->tile_k);
        else if (!strcmp(key, "simdgroups")) ok = ju32(c, &v->simdgroups);
        else if (!strcmp(key, "required_subgroup_size")) ok = ju32(c, &v->req_sg);
        else if (!strcmp(key, "lds_bytes")) ok = ju32(c, &v->lds_bytes);
        else if (!strcmp(key, "swizzle_group_m")) ok = ju32(c, &v->swizzle_group_m);
        else if (!strcmp(key, "transpose_a")) ok = jbool(c, &v->transpose_a);
        else if (!strcmp(key, "transpose_b")) ok = jbool(c, &v->transpose_b);
        else if (!strcmp(key, "local_size")) {
            ok = jconsume(c, '[');
            for (int k = 0; ok && k < 3; ++k) {
                if (k > 0) ok = jconsume(c, ',');
                if (ok) ok = ju32(c, &v->local_size[k]);
            }
            if (ok) ok = jconsume(c, ']');
        } else {
            ok = jskip_val(c);
        }
        if (!ok) return false;
        jskip(c);
        if (*c->p == ',') { c->p++; continue; }
        if (*c->p == '}') { c->p++; return true; }
        return false;
    }
}

static bool load_manifest(const char *path, manifest_t *m) {
    memset(m, 0, sizeof(*m));
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long n = ftell(f);
    if (n <= 0 || n > 16 * 1024 * 1024) { fclose(f); return false; }
    rewind(f);
    char *text = malloc((size_t)n + 1);
    if (!text || fread(text, 1, (size_t)n, f) != (size_t)n) { free(text); fclose(f); return false; }
    text[n] = '\0';
    fclose(f);

    jcur_t cur = {.p = text};
    bool ok = jconsume(&cur, '{');
    jskip(&cur);
    if (ok && *cur.p != '}') {
        for (;;) {
            char key[64];
            if (!jstr(&cur, key, sizeof(key)) || !jconsume(&cur, ':')) { ok = false; break; }
            if (!strcmp(key, "version")) {
                ok = ju32(&cur, &m->version);
            } else if (!strcmp(key, "push_constant_bytes")) {
                ok = ju32(&cur, &m->push_constant_bytes);
            } else if (!strcmp(key, "variants")) {
                ok = jconsume(&cur, '[');
                jskip(&cur);
                if (ok && *cur.p != ']') {
                    for (;;) {
                        if (m->count == m->cap) {
                            size_t ncap = m->cap ? m->cap * 2 : 16;
                            manifest_variant_t *nv = realloc(m->variants, ncap * sizeof(*nv));
                            if (!nv) { ok = false; break; }
                            m->variants = nv;
                            m->cap = ncap;
                        }
                        if (!parse_variant_obj(&cur, &m->variants[m->count])) { ok = false; break; }
                        m->count++;
                        jskip(&cur);
                        if (*cur.p == ',') { cur.p++; continue; }
                        if (*cur.p == ']') { cur.p++; break; }
                        ok = false; break;
                    }
                } else if (ok) {
                    cur.p++;
                }
            } else {
                ok = jskip_val(&cur);
            }
            if (!ok) break;
            jskip(&cur);
            if (*cur.p == ',') { cur.p++; continue; }
            if (*cur.p == '}') { cur.p++; break; }
            ok = false; break;
        }
    } else if (ok) {
        cur.p++;
    }
    free(text);
    if (!ok || m->version != 1) {
        free(m->variants);
        memset(m, 0, sizeof(*m));
        return false;
    }
    if (m->push_constant_bytes == 0) m->push_constant_bytes = 48;
    return true;
}

static void free_manifest(manifest_t *m) {
    free(m->variants);
    memset(m, 0, sizeof(*m));
}

/* ==================== GEMM dtype codecs & exact oracle ==================== */

typedef enum {
    ELEM_F16 = 0,
    ELEM_BF16,
    ELEM_I8,
    ELEM_U8,
    ELEM_E4M3,
    ELEM_E5M2,
    ELEM_F32,
    ELEM_I32,
    ELEM_U32,
} elem_t;

static elem_t parse_elem_name(const char *s, bool is_out, const char *dtype_fallback) {
    if (s && *s) {
        if (!strcmp(s, "f16") || !strcmp(s, "float16")) return ELEM_F16;
        if (!strcmp(s, "bf16") || !strcmp(s, "bfloat16")) return ELEM_BF16;
        if (!strcmp(s, "i8") || !strcmp(s, "int8")) return ELEM_I8;
        if (!strcmp(s, "u8") || !strcmp(s, "uint8")) return ELEM_U8;
        if (!strcmp(s, "e4m3") || !strcmp(s, "fp8_e4m3") || !strcmp(s, "f8e4m3")) return ELEM_E4M3;
        if (!strcmp(s, "e5m2") || !strcmp(s, "fp8_e5m2") || !strcmp(s, "f8e5m2")) return ELEM_E5M2;
        if (!strcmp(s, "f32") || !strcmp(s, "float32")) return ELEM_F32;
        if (!strcmp(s, "i32") || !strcmp(s, "int32")) return ELEM_I32;
        if (!strcmp(s, "u32") || !strcmp(s, "uint32")) return ELEM_U32;
    }
    if (!is_out) {
        if (!strcmp(dtype_fallback, "f16") || !strcmp(dtype_fallback, "f16_f16")) return ELEM_F16;
        if (!strcmp(dtype_fallback, "bf16") || !strcmp(dtype_fallback, "bf16_bf16")) return ELEM_BF16;
        if (!strcmp(dtype_fallback, "i8")) return ELEM_I8;
        if (!strcmp(dtype_fallback, "u8")) return ELEM_U8;
        if (!strcmp(dtype_fallback, "e4m3")) return ELEM_E4M3;
        if (!strcmp(dtype_fallback, "e5m2")) return ELEM_E5M2;
    } else {
        if (!strcmp(dtype_fallback, "f16_f16")) return ELEM_F16;
        if (!strcmp(dtype_fallback, "bf16_bf16")) return ELEM_BF16;
        if (!strcmp(dtype_fallback, "i8") || !strcmp(dtype_fallback, "u8")) return ELEM_I32;
        return ELEM_F32;
    }
    die("unknown element type in manifest", -1);
    return ELEM_F32;
}

static size_t elem_size(elem_t t) {
    switch (t) {
        case ELEM_I8: case ELEM_U8: case ELEM_E4M3: case ELEM_E5M2: return 1;
        case ELEM_F16: case ELEM_BF16: return 2;
        case ELEM_F32: case ELEM_I32: case ELEM_U32: return 4;
    }
    return 4;
}

static uint16_t f32_to_f16_bits(float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof(u));
    uint32_t sign = (u >> 16) & 0x8000u;
    int32_t exp = (int32_t)((u >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = u & 0x7fffffu;
    if (exp <= 0) return (uint16_t)sign;
    if (exp >= 31) return (uint16_t)(sign | 0x7c00u);
    uint32_t round_bit = (mant >> 12) & 1u;
    uint32_t out = sign | ((uint32_t)exp << 10) | (mant >> 13);
    if (round_bit && ((mant & 0xfffu) || (out & 1u))) out++;
    return (uint16_t)out;
}

static float f16_bits_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)h & 0x8000u) << 16;
    uint32_t exp = (h >> 10) & 0x1fu;
    uint32_t mant = h & 0x3ffu;
    uint32_t u;
    if (exp == 0) {
        if (mant == 0) u = sign;
        else {
            float f = ldexpf((float)mant, -24);
            return sign ? -f : f;
        }
    } else if (exp == 31) {
        u = sign | 0x7f800000u | (mant << 13);
    } else {
        u = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out;
    memcpy(&out, &u, sizeof(out));
    return out;
}

static uint16_t f32_to_bf16_bits(float v) {
    uint32_t u;
    memcpy(&u, &v, sizeof(u));
    uint32_t lsb = (u >> 16) & 1u;
    u += 0x7fffu + lsb;
    return (uint16_t)(u >> 16);
}

static float bf16_bits_to_f32(uint16_t b) {
    uint32_t u = (uint32_t)b << 16;
    float out;
    memcpy(&out, &u, sizeof(out));
    return out;
}

static uint8_t small_int_to_e4m3(int v) {
    switch (v) {
        case -2: return 0xc0u;
        case -1: return 0xb8u;
        case  0: return 0x00u;
        case  1: return 0x38u;
        case  2: return 0x40u;
        default: return 0x00u;
    }
}

static uint8_t small_int_to_e5m2(int v) {
    switch (v) {
        case -2: return 0xc0u;
        case -1: return 0xbcu;
        case  0: return 0x00u;
        case  1: return 0x3cu;
        case  2: return 0x40u;
        default: return 0x00u;
    }
}

static void write_elem_int(void *buf, size_t idx, elem_t t, int v) {
    switch (t) {
        case ELEM_I8:   ((int8_t *)buf)[idx] = (int8_t)v; break;
        case ELEM_U8:   ((uint8_t *)buf)[idx] = (uint8_t)(v < 0 ? 0 : v); break;
        case ELEM_E4M3: ((uint8_t *)buf)[idx] = small_int_to_e4m3(v); break;
        case ELEM_E5M2: ((uint8_t *)buf)[idx] = small_int_to_e5m2(v); break;
        case ELEM_F16:  ((uint16_t *)buf)[idx] = f32_to_f16_bits((float)v); break;
        case ELEM_BF16: ((uint16_t *)buf)[idx] = f32_to_bf16_bits((float)v); break;
        case ELEM_F32:  ((float *)buf)[idx] = (float)v; break;
        case ELEM_I32:  ((int32_t *)buf)[idx] = (int32_t)v; break;
        case ELEM_U32:  ((uint32_t *)buf)[idx] = (uint32_t)(v < 0 ? 0 : v); break;
    }
}

static bool read_elem_check_exact(const void *buf, size_t idx, elem_t t, int64_t expected, double *got_out) {
    switch (t) {
        case ELEM_F32: {
            float v = ((const float *)buf)[idx];
            *got_out = (double)v;
            return isfinite(v) && (double)v == (double)expected;
        }
        case ELEM_F16: {
            float v = f16_bits_to_f32(((const uint16_t *)buf)[idx]);
            *got_out = (double)v;
            return isfinite(v) && (double)v == (double)expected;
        }
        case ELEM_BF16: {
            float v = bf16_bits_to_f32(((const uint16_t *)buf)[idx]);
            *got_out = (double)v;
            return isfinite(v) && (double)v == (double)expected;
        }
        case ELEM_I32: {
            int32_t v = ((const int32_t *)buf)[idx];
            *got_out = (double)v;
            return (int64_t)v == expected;
        }
        case ELEM_U32: {
            uint32_t v = ((const uint32_t *)buf)[idx];
            *got_out = (double)v;
            return (int64_t)v == expected;
        }
        default:
            *got_out = 0.0;
            return false;
    }
}

static bool elem_is_sentinel_or_nan(const void *buf, size_t idx, elem_t t) {
    switch (t) {
        case ELEM_F32:  return !isfinite(((const float *)buf)[idx]);
        case ELEM_F16:  return (((const uint16_t *)buf)[idx] & 0x7c00u) == 0x7c00u;
        case ELEM_BF16: return (((const uint16_t *)buf)[idx] & 0x7f80u) == 0x7f80u;
        case ELEM_I32:  return ((const uint32_t *)buf)[idx] == 0x7fffffffu;
        case ELEM_U32:  return ((const uint32_t *)buf)[idx] == 0xffffffffu;
        default: return false;
    }
}

static void fill_poison_c(void *buf, size_t count, elem_t t) {
    for (size_t i = 0; i < count; ++i) {
        switch (t) {
            case ELEM_F32:  ((float *)buf)[i] = NAN; break;
            case ELEM_F16:  ((uint16_t *)buf)[i] = 0x7e00u; break;
            case ELEM_BF16: ((uint16_t *)buf)[i] = 0x7fc0u; break;
            case ELEM_I32:  ((uint32_t *)buf)[i] = 0x7fffffffu; break;
            case ELEM_U32:  ((uint32_t *)buf)[i] = 0xffffffffu; break;
            default: break;
        }
    }
}

static uint64_t fnv1a_bytes(const void *p, size_t n) {
    const uint8_t *b = (const uint8_t *)p;
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i) {
        h ^= b[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static int det_small_val(uint32_t x, uint32_t y, bool unsigned_only) {
    uint32_t h = (x * 2654435761u) ^ (y * 2246822519u) ^ ((x + y) * 3266489917u);
    h ^= h >> 16;
    if (unsigned_only) return (int)(h % 3u); /* {0, 1, 2} */
    return (int)(h % 5u) - 2;                /* {-2, -1, 0, 1, 2} */
}

/* For f16/bf16 accumulators, keep at most 32 non-zero k per row spanning [0..K-1]
 * so every partial sum in any reduction order stays within [-128, 128] (<= 256). */
static uint32_t sparse_k_indices(uint32_t row, uint32_t K, uint32_t out_k[32]) {
    if (K <= 32) {
        for (uint32_t k = 0; k < K; ++k) out_k[k] = k;
        return K;
    }
    uint32_t n = 0;
    uint32_t step = K / 30u;
    if (step == 0) step = 1;
    out_k[n++] = 0;
    for (uint32_t s = 1; s < 30 && n < 31; ++s) {
        uint32_t cand = s * step + ((row * 7u + s * 13u) % step);
        if (cand >= K - 1) cand = K - 2;
        bool dup = false;
        for (uint32_t j = 0; j < n; ++j) if (out_k[j] == cand) { dup = true; break; }
        if (!dup) out_k[n++] = cand;
    }
    bool has_last = false;
    for (uint32_t j = 0; j < n; ++j) if (out_k[j] == K - 1) has_last = true;
    if (!has_last && n < 32) out_k[n++] = K - 1;
    return n;
}

typedef struct {
    uint64_t a, b, c;
    uint32_t M, N, K, lda, ldb, ldc;
} gemm_push_t;
_Static_assert(sizeof(gemm_push_t) == 48, "GEMM push constants must be 48 bytes");

typedef struct {
    uint32_t M, N, K, batch;
    char label[48];
} gemm_size_t;

static size_t parse_sizes(const char *arg, gemm_size_t *out, size_t max_out) {
    size_t n = 0;
    const char *p = arg;
    while (*p && n < max_out) {
        while (*p == ',') p++;
        if (!*p) break;
        const char *q = p;
        while (*q && *q != ',') q++;
        char tok[48];
        size_t len = (size_t)(q - p);
        if (len == 0 || len >= sizeof(tok)) die("invalid --sizes token", -1);
        memcpy(tok, p, len);
        tok[len] = '\0';
        uint32_t nums[4] = {0};
        size_t k = 0;
        char *s = tok;
        while (*s && k < 4) {
            char *x = strchr(s, 'x');
            if (x) *x = '\0';
            nums[k++] = parse_u32(s, "--sizes", 1, 65536);
            if (!x) break;
            s = x + 1;
        }
        gemm_size_t gs = {0};
        if (k == 1) {
            gs.M = gs.N = gs.K = nums[0];
            gs.batch = 1;
        } else if (k == 2) {
            gs.M = gs.N = gs.K = nums[0];
            gs.batch = nums[1];
        } else if (k == 3) {
            gs.M = nums[0]; gs.N = nums[1]; gs.K = nums[2]; gs.batch = 1;
        } else if (k == 4) {
            gs.M = nums[0]; gs.N = nums[1]; gs.K = nums[2]; gs.batch = nums[3];
        } else {
            die("invalid --sizes format", -1);
        }
        snprintf(gs.label, sizeof(gs.label), "%.*s", (int)len, p);
        out[n++] = gs;
        p = q;
    }
    return n;
}

static bool variant_supported(const vk_ctx_t *ctx, elem_t in_t, elem_t out_t) {
    if (!ctx->has_coopmat || !ctx->has_vmm || !ctx->has_bda || !ctx->has_int64) return false;
    if (in_t == ELEM_I8 || in_t == ELEM_U8) {
        if (!ctx->has_i8 || !ctx->has_8bit_ssbo) return false;
    } else if (in_t == ELEM_E4M3 || in_t == ELEM_E5M2) {
        if (!ctx->has_fp8 || !ctx->has_8bit_ssbo) return false;
    } else if (in_t == ELEM_F16) {
        if (!ctx->has_f16 || !ctx->has_16bit_ssbo) return false;
    } else if (in_t == ELEM_BF16) {
        if (!ctx->has_bf16 || !ctx->has_16bit_ssbo) return false;
    }
    if (out_t == ELEM_F16 && (!ctx->has_f16 || !ctx->has_16bit_ssbo)) return false;
    if (out_t == ELEM_BF16 && (!ctx->has_bf16 || !ctx->has_16bit_ssbo)) return false;
    return true;
}

static void resolve_variant_path(const char *manifest_path, const char *fallback_dir,
                                 const char *file, char *out, size_t cap) {
    if (file[0] == '/') {
        snprintf(out, cap, "%s", file);
        return;
    }
    const char *slash = strrchr(manifest_path, '/');
    if (slash) {
        size_t dlen = (size_t)(slash - manifest_path);
        int n = snprintf(out, cap, "%.*s/%s", (int)dlen, manifest_path, file);
        if (n > 0 && (size_t)n < cap) {
            FILE *f = fopen(out, "rb");
            if (f) { fclose(f); return; }
        }
    }
    snprintf(out, cap, "%s/%s", fallback_dir, file);
}

static int64_t ref_dot_dense(uint32_t r, uint32_t c, uint32_t K, bool unsigned_only, bool mac) {
    int64_t acc = mac ? (int64_t)det_small_val(r + 17u, c + 31u, unsigned_only) : 0;
    for (uint32_t k = 0; k < K; ++k)
        acc += (int64_t)det_small_val(r, k, unsigned_only) * (int64_t)det_small_val(k + 97u, c, unsigned_only);
    return acc;
}

static int64_t ref_dot_sparse(uint32_t r, uint32_t c, uint32_t K, bool unsigned_only, bool mac) {
    int64_t acc = mac ? (int64_t)det_small_val(r + 17u, c + 31u, unsigned_only) : 0;
    uint32_t ks[32];
    uint32_t nk = sparse_k_indices(r, K, ks);
    for (uint32_t i = 0; i < nk; ++i) {
        uint32_t k = ks[i];
        int av = det_small_val(r, k, unsigned_only);
        int bv = det_small_val(k + 97u, c, unsigned_only);
        acc += (int64_t)av * (int64_t)bv;
    }
    return acc;
}

typedef struct {
    size_t variant_idx;
    size_t size_idx;
    double tflops;
    double gpu_ms;
    bool ran;
    bool exact_ok;
    uint64_t out_hash;
} gemm_result_t;

static int cmd_gemm(const char *icd, const char *spv_dir, int argc, char **argv) {
    if (argc < 1) die("gemm requires <manifest.json>", -1);
    const char *manifest_path = argv[0];
    const char *sizes_arg = "512x8,2048,4096";
    const char *dtype_filter = "all";
    bool exact = false;
    bool autotune = false;
    queue_mode_t qmode = QMODE_UNIVERSAL;
    uint32_t warmups = 5;
    uint32_t iters = 20;

    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--sizes") && i + 1 < argc) sizes_arg = argv[++i];
        else if (!strcmp(argv[i], "--dtype") && i + 1 < argc) dtype_filter = argv[++i];
        else if (!strcmp(argv[i], "--exact")) exact = true;
        else if (!strcmp(argv[i], "--autotune")) autotune = true;
        else if (!strcmp(argv[i], "--queue") && i + 1 < argc) qmode = parse_queue_mode(argv[++i]);
        else if (!strcmp(argv[i], "--warmups") && i + 1 < argc) warmups = parse_u32(argv[++i], "--warmups", 0, 1000);
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = parse_u32(argv[++i], "--iters", 1, 10000);
        else die("unknown gemm argument", -1);
    }

    manifest_t man;
    if (!load_manifest(manifest_path, &man)) die("failed to load manifest.json", -1);
    if (man.push_constant_bytes != sizeof(gemm_push_t)) die("manifest push_constant_bytes != 48", -1);

    gemm_size_t sizes[32];
    size_t nsizes = parse_sizes(sizes_arg, sizes, 32);
    if (nsizes == 0) die("empty --sizes", -1);

    vk_ctx_t ctx;
    vk_ctx_init(&ctx, icd, qmode);
    printf("Device: %s | qf=%u (flags=0x%x) | tsPeriod=%.3f ns | variants=%zu | sizes=%zu | exact=%d | autotune=%d\n",
           ctx.device_name, ctx.qf, ctx.qflags, ctx.ts_period, man.count, nsizes, exact ? 1 : 0, autotune ? 1 : 0);

    VkPipelineLayout pl;
    VK_CHECK(vkCreatePipelineLayout(ctx.dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
            .offset = 0,
            .size = sizeof(gemm_push_t),
        },
    }, NULL, &pl));

    gemm_result_t *results = calloc(man.count * nsizes + 1, sizeof(*results));
    double *iter_ns = calloc(iters, sizeof(double));
    if (!results || !iter_ns) die("oom", -1);

    int rc = EXIT_SUCCESS;
    for (size_t si = 0; si < nsizes; ++si) {
        const gemm_size_t gs = sizes[si];
        for (size_t vi = 0; vi < man.count; ++vi) {
            const manifest_variant_t *v = &man.variants[vi];
            if (strcmp(dtype_filter, "all") != 0 && strcmp(dtype_filter, v->dtype) != 0) continue;
            gemm_result_t *res = &results[si * man.count + vi];
            res->variant_idx = vi;
            res->size_idx = si;

            elem_t in_t = parse_elem_name(v->in_type, false, v->dtype);
            elem_t out_t = parse_elem_name(v->out_type, true, v->dtype);
            if (!variant_supported(&ctx, in_t, out_t)) {
                printf("GEMM %-28s shape=%-10s dtype=%-9s tier=%-8s SKIP (unsupported feature)\n",
                       v->name, gs.label, v->dtype, v->tier);
                continue;
            }
            if (v->tile_m == 0 || v->tile_n == 0) die("manifest tile_m/tile_n must be > 0", -1);

            char spv_path[4096];
            resolve_variant_path(manifest_path, spv_dir, v->file, spv_path, sizeof(spv_path));
            size_t spv_sz = 0;
            uint32_t *spv = read_spv_file(spv_path, &spv_sz);
            VkShaderModule sm;
            VK_CHECK(vkCreateShaderModule(ctx.dev, &(VkShaderModuleCreateInfo){
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spv_sz, .pCode = spv,
            }, NULL, &sm));
            free(spv);

            VkPipeline pipe = VK_NULL_HANDLE;
            uint32_t req_sg = v->req_sg ? v->req_sg : 32u;
            VkResult pr = create_compute_pipe(&ctx, pl, sm, req_sg, NULL, &pipe);
            if (pr != VK_SUCCESS) {
                printf("GEMM %-28s shape=%-10s dtype=%-9s tier=%-8s FAIL (pipeline %d)\n",
                       v->name, gs.label, v->dtype, v->tier, (int)pr);
                vkDestroyShaderModule(ctx.dev, sm, NULL);
                rc = EXIT_FAILURE;
                continue;
            }
            uint32_t actual_sg = query_pipeline_subgroup_size(&ctx, pipe);
            if (actual_sg != 0 && actual_sg != req_sg) {
                fprintf(stderr, "WARN: %s compiled subgroupSize=%u != required %u\n", v->name, actual_sg, req_sg);
            }

            const size_t a_elems = (size_t)gs.M * (size_t)gs.K;
            const size_t b_elems = (size_t)gs.K * (size_t)gs.N;
            const size_t c_elems = (size_t)gs.M * (size_t)gs.N;
            const VkDeviceSize a_bytes = (VkDeviceSize)a_elems * elem_size(in_t);
            const VkDeviceSize b_bytes = (VkDeviceSize)b_elems * elem_size(in_t);
            const VkDeviceSize c_bytes = (VkDeviceSize)c_elems * elem_size(out_t);
            const VkBufferUsageFlags dev_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                VK_BUFFER_USAGE_TRANSFER_DST_BIT;

            vk_buf_t ba = vk_buf_create(&ctx, a_bytes, dev_usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
            vk_buf_t bb = vk_buf_create(&ctx, b_bytes, dev_usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
            vk_buf_t bc = vk_buf_create(&ctx, c_bytes, dev_usage, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
            VkDeviceSize stg_sz = a_bytes > b_bytes ? a_bytes : b_bytes;
            if (c_bytes > stg_sz) stg_sz = c_bytes;
            vk_buf_t stg = vk_buf_create(&ctx, stg_sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0, true);

            const bool low_acc = (out_t == ELEM_F16 || out_t == ELEM_BF16);
            const bool unsigned_only = (in_t == ELEM_U8);
            const bool is_mac = !strcmp(v->mode, "multiply_accumulate");

            /* Populate A and upload. */
            if (low_acc) {
                memset(stg.mapped, 0, a_bytes);
                for (uint32_t r = 0; r < gs.M; ++r) {
                    uint32_t ks[32];
                    uint32_t nk = sparse_k_indices(r, gs.K, ks);
                    for (uint32_t i = 0; i < nk; ++i) {
                        uint32_t k = ks[i];
                        size_t idx = v->transpose_a ? ((size_t)k * gs.M + r) : ((size_t)r * gs.K + k);
                        write_elem_int(stg.mapped, idx, in_t, det_small_val(r, k, unsigned_only));
                    }
                }
            } else {
                for (uint32_t r = 0; r < gs.M; ++r) {
                    for (uint32_t k = 0; k < gs.K; ++k) {
                        size_t idx = v->transpose_a ? ((size_t)k * gs.M + r) : ((size_t)r * gs.K + k);
                        write_elem_int(stg.mapped, idx, in_t, det_small_val(r, k, unsigned_only));
                    }
                }
            }
            vk_copy_sync(&ctx, stg.buf, ba.buf, a_bytes, NULL);

            /* Populate B and upload. */
            for (uint32_t k = 0; k < gs.K; ++k) {
                for (uint32_t c = 0; c < gs.N; ++c) {
                    size_t idx = v->transpose_b ? ((size_t)c * gs.K + k) : ((size_t)k * gs.N + c);
                    write_elem_int(stg.mapped, idx, in_t, det_small_val(k + 97u, c, unsigned_only));
                }
            }
            vk_copy_sync(&ctx, stg.buf, bb.buf, b_bytes, NULL);

            /* Populate C (poison for multiply, deterministic ints for multiply_accumulate). */
            if (is_mac) {
                for (uint32_t r = 0; r < gs.M; ++r)
                    for (uint32_t c = 0; c < gs.N; ++c)
                        write_elem_int(stg.mapped, (size_t)r * gs.N + c, out_t,
                                       det_small_val(r + 17u, c + 31u, unsigned_only));
            } else {
                fill_poison_c(stg.mapped, c_elems, out_t);
            }
            vk_copy_sync(&ctx, stg.buf, bc.buf, c_bytes, NULL);

            gemm_push_t pc = {
                .a = ba.bda, .b = bb.bda, .c = bc.bda,
                .M = gs.M, .N = gs.N, .K = gs.K,
                .lda = v->transpose_a ? gs.M : gs.K,
                .ldb = v->transpose_b ? gs.K : gs.N,
                .ldc = gs.N,
            };
            const uint32_t gx = (gs.N + v->tile_n - 1u) / v->tile_n;
            const uint32_t gy = (gs.M + v->tile_m - 1u) / v->tile_m;

            bool exact_ok = true;
            if (exact || autotune) {
                /* Single clean dispatch for exact verification and output hash. */
                VK_CHECK(vkResetCommandBuffer(ctx.cb, 0));
                VK_CHECK(vkBeginCommandBuffer(ctx.cb, &(VkCommandBufferBeginInfo){
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                }));
                vkCmdBindPipeline(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdPushConstants(ctx.cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                vkCmdDispatch(ctx.cb, gx, gy, 1);
                vkCmdPipelineBarrier(ctx.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                     1, &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                         .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT}, 0, NULL, 0, NULL);
                vkCmdCopyBuffer(ctx.cb, bc.buf, stg.buf, 1, &(VkBufferCopy){.size = c_bytes});
                VK_CHECK(vkEndCommandBuffer(ctx.cb));
                VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
                VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
                }, ctx.fence));
                VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 30000000000ULL));

                res->out_hash = fnv1a_bytes(stg.mapped, c_bytes);
                if (exact) {
                    const uint64_t work = (uint64_t)gs.M * (uint64_t)gs.N * (uint64_t)gs.K;
                    const bool check_all = low_acc || work <= UINT64_C(268435456);
                    if (check_all) {
                        for (uint32_t r = 0; r < gs.M && exact_ok; ++r) {
                            for (uint32_t c = 0; c < gs.N; ++c) {
                                int64_t exp = low_acc
                                    ? ref_dot_sparse(r, c, gs.K, unsigned_only, is_mac)
                                    : ref_dot_dense(r, c, gs.K, unsigned_only, is_mac);
                                double got = 0.0;
                                if (!read_elem_check_exact(stg.mapped, (size_t)r * gs.N + c, out_t, exp, &got)) {
                                    fprintf(stderr, "EXACT MISMATCH %s [%u,%u]: got=%g exp=%lld\n",
                                            v->name, r, c, got, (long long)exp);
                                    exact_ok = false;
                                    break;
                                }
                            }
                        }
                    } else {
                        for (size_t i = 0; i < c_elems; ++i) {
                            if (elem_is_sentinel_or_nan(stg.mapped, i, out_t)) {
                                fprintf(stderr, "EXACT SENTINEL/NAN %s at idx=%zu\n", v->name, i);
                                exact_ok = false;
                                break;
                            }
                        }
                        /* Check every tile's corners + boundary edges. */
                        for (uint32_t tm = 0; tm < gy && exact_ok; ++tm) {
                            uint32_t rs[2] = {tm * v->tile_m, (tm + 1u) * v->tile_m - 1u};
                            if (rs[1] >= gs.M) rs[1] = gs.M - 1u;
                            for (uint32_t tn = 0; tn < gx && exact_ok; ++tn) {
                                uint32_t cs[2] = {tn * v->tile_n, (tn + 1u) * v->tile_n - 1u};
                                if (cs[1] >= gs.N) cs[1] = gs.N - 1u;
                                for (int ir = 0; ir < 2 && exact_ok; ++ir) {
                                    for (int ic = 0; ic < 2 && exact_ok; ++ic) {
                                        uint32_t r = rs[ir], c = cs[ic];
                                        int64_t exp = ref_dot_dense(r, c, gs.K, unsigned_only, is_mac);
                                        double got = 0.0;
                                        if (!read_elem_check_exact(stg.mapped, (size_t)r * gs.N + c, out_t, exp, &got)) {
                                            fprintf(stderr, "EXACT MISMATCH %s [%u,%u]: got=%g exp=%lld\n",
                                                    v->name, r, c, got, (long long)exp);
                                            exact_ok = false;
                                        }
                                    }
                                }
                            }
                        }
                        /* Check 4096 pseudo-random interior coordinates across full matrix. */
                        uint32_t rng = 0x9e3779b9u ^ gs.M ^ (gs.N << 1);
                        for (uint32_t s = 0; s < 4096 && exact_ok; ++s) {
                            rng = rng * 1664525u + 1013904223u;
                            uint32_t r = rng % gs.M;
                            rng = rng * 1664525u + 1013904223u;
                            uint32_t c = rng % gs.N;
                            int64_t exp = ref_dot_dense(r, c, gs.K, unsigned_only, is_mac);
                            double got = 0.0;
                            if (!read_elem_check_exact(stg.mapped, (size_t)r * gs.N + c, out_t, exp, &got)) {
                                fprintf(stderr, "EXACT MISMATCH %s [%u,%u]: got=%g exp=%lld\n",
                                        v->name, r, c, got, (long long)exp);
                                exact_ok = false;
                            }
                        }
                    }
                    if (!exact_ok) rc = EXIT_FAILURE;
                }
            }

            /* Timed warmups + iterations. */
            for (uint32_t it = 0; it < warmups + iters; ++it) {
                VK_CHECK(vkResetCommandBuffer(ctx.cb, 0));
                VK_CHECK(vkBeginCommandBuffer(ctx.cb, &(VkCommandBufferBeginInfo){
                    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
                }));
                vkCmdResetQueryPool(ctx.cb, ctx.qpool, 0, 2);
                vkCmdBindPipeline(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdPushConstants(ctx.cb, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                vkCmdWriteTimestamp(ctx.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.qpool, 0);
                for (uint32_t b = 0; b < gs.batch; ++b) {
                    vkCmdDispatch(ctx.cb, gx, gy, 1);
                    if (b + 1u < gs.batch) {
                        vkCmdPipelineBarrier(ctx.cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                             &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                                 .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                                 .dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT}, 0, NULL, 0, NULL);
                    }
                }
                vkCmdWriteTimestamp(ctx.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx.qpool, 1);
                VK_CHECK(vkEndCommandBuffer(ctx.cb));
                VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
                VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
                    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
                }, ctx.fence));
                VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 30000000000ULL));
                if (it >= warmups) {
                    uint64_t ts[2] = {0, 0};
                    VK_CHECK(vkGetQueryPoolResults(ctx.dev, ctx.qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
                    iter_ns[it - warmups] = (double)((ts[1] - ts[0]) & ctx.ts_mask) * ctx.ts_period;
                }
            }

            qsort(iter_ns, iters, sizeof(double), cmp_double);
            double med_ns = percentile_sorted(iter_ns, iters, 0.5);
            double total_ops = 2.0 * (double)gs.M * (double)gs.N * (double)gs.K * (double)gs.batch;
            double tflops = med_ns > 0.0 ? (total_ops / (med_ns * 1e3)) : 0.0;

            res->ran = true;
            res->exact_ok = exact_ok;
            res->gpu_ms = med_ns / 1e6;
            res->tflops = tflops;

            printf("GEMM %-28s shape=%-10s dtype=%-9s tier=%-8s sg=%u gpu_ms=%.3f tflops=%.2f exact=%s\n",
                   v->name, gs.label, v->dtype, v->tier, actual_sg ? actual_sg : req_sg,
                   res->gpu_ms, res->tflops, exact ? (exact_ok ? "PASS" : "FAIL") : "SKIP");

            vk_buf_destroy(&ctx, &stg);
            vk_buf_destroy(&ctx, &bc);
            vk_buf_destroy(&ctx, &bb);
            vk_buf_destroy(&ctx, &ba);
            vkDestroyPipeline(ctx.dev, pipe, NULL);
            vkDestroyShaderModule(ctx.dev, sm, NULL);
        }
    }

    if (autotune) {
        for (size_t si = 0; si < nsizes; ++si) {
            bool *visited = calloc(man.count + 1, sizeof(bool));
            if (!visited) die("oom", -1);
            for (size_t vi = 0; vi < man.count; ++vi) {
                if (visited[vi]) continue;
                const gemm_result_t *r0 = &results[si * man.count + vi];
                if (!r0->ran) continue;
                const manifest_variant_t *v0 = &man.variants[vi];
                size_t base_idx = SIZE_MAX;
                size_t best_idx = SIZE_MAX;

                for (size_t vj = vi; vj < man.count; ++vj) {
                    const gemm_result_t *rj = &results[si * man.count + vj];
                    if (!rj->ran) continue;
                    const manifest_variant_t *vj_meta = &man.variants[vj];
                    if (strcmp(v0->dtype, vj_meta->dtype) != 0 ||
                        v0->transpose_a != vj_meta->transpose_a ||
                        v0->transpose_b != vj_meta->transpose_b ||
                        strcmp(v0->mode, vj_meta->mode) != 0) continue;
                    visited[vj] = true;
                    if (!strcmp(vj_meta->tier, "B") && base_idx == SIZE_MAX) base_idx = vj;
                }
                if (base_idx == SIZE_MAX) base_idx = vi;
                const gemm_result_t *rbase = &results[si * man.count + base_idx];
                best_idx = base_idx;

                for (size_t vj = vi; vj < man.count; ++vj) {
                    const gemm_result_t *rj = &results[si * man.count + vj];
                    if (!rj->ran || !rj->exact_ok) continue;
                    const manifest_variant_t *vj_meta = &man.variants[vj];
                    if (strcmp(v0->dtype, vj_meta->dtype) != 0 ||
                        v0->transpose_a != vj_meta->transpose_a ||
                        v0->transpose_b != vj_meta->transpose_b ||
                        strcmp(v0->mode, vj_meta->mode) != 0) continue;
                    if (rj->out_hash != rbase->out_hash) {
                        fprintf(stderr, "AUTOTUNE REJECT %s (hash mismatch vs %s)\n",
                                vj_meta->name, man.variants[base_idx].name);
                        continue;
                    }
                    if (vj != base_idx &&
                        rj->tflops > rbase->tflops * 1.02 &&
                        rj->tflops > results[si * man.count + best_idx].tflops) {
                        best_idx = vj;
                    }
                }
                const gemm_result_t *rwin = &results[si * man.count + best_idx];
                double pct = rbase->tflops > 0.0 ? ((rwin->tflops - rbase->tflops) / rbase->tflops) * 100.0 : 0.0;
                printf("AUTOTUNE shape=%-10s dtype=%-9s winner=%s (%s) %.2f TF vs base=%s (%.2f TF, %+.2f%%) exact=%s\n",
                       sizes[si].label, v0->dtype, man.variants[best_idx].name, man.variants[best_idx].tier,
                       rwin->tflops, man.variants[base_idx].name, rbase->tflops, pct,
                       rwin->exact_ok ? "PASS" : "FAIL");
            }
            free(visited);
        }
    }

    free(iter_ns);
    free(results);
    vkDestroyPipelineLayout(ctx.dev, pl, NULL);
    vk_ctx_destroy(&ctx);
    free_manifest(&man);
    return rc;
}

/* ==================== Submit subcommand ==================== */

static int cmd_submit(const char *icd, int argc, char **argv) {
    queue_mode_t qmode = QMODE_UNIVERSAL;
    uint32_t n = 10000;
    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--queue") && i + 1 < argc) qmode = parse_queue_mode(argv[++i]);
        else if (!strcmp(argv[i], "--n") && i + 1 < argc) n = parse_u32(argv[++i], "--n", 1, 1000000);
        else die("unknown submit argument", -1);
    }
    vk_ctx_t ctx;
    vk_ctx_init(&ctx, icd, qmode);
    VK_CHECK(vkBeginCommandBuffer(ctx.cb, &(VkCommandBufferBeginInfo){
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
    }));
    VK_CHECK(vkEndCommandBuffer(ctx.cb));

    uint32_t warm = n < 100 ? (n / 5u + 1u) : 100u;
    for (uint32_t i = 0; i < warm; ++i) {
        VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
        VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
        }, ctx.fence));
        VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 15000000000ULL));
    }

    double *us = calloc(n, sizeof(double));
    if (!us) die("oom", -1);
    double sum = 0.0;
    for (uint32_t i = 0; i < n; ++i) {
        VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
        double t0 = now_ns();
        VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
        }, ctx.fence));
        VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 15000000000ULL));
        double t1 = now_ns();
        us[i] = (t1 - t0) / 1e3;
        sum += us[i];
    }
    qsort(us, n, sizeof(double), cmp_double);
    printf("SUBMIT device=\"%s\" qf=%u flags=0x%x n=%u min_us=%.2f p50_us=%.2f p95_us=%.2f p99_us=%.2f max_us=%.2f mean_us=%.2f\n",
           ctx.device_name, ctx.qf, ctx.qflags, n,
           us[0], percentile_sorted(us, n, 0.50), percentile_sorted(us, n, 0.95),
           percentile_sorted(us, n, 0.99), us[n - 1], sum / (double)n);
    free(us);
    vk_ctx_destroy(&ctx);
    return EXIT_SUCCESS;
}

/* ==================== Fill subcommand ==================== */

static int cmd_fill(const char *icd, int argc, char **argv) {
    const char *wgs_arg = "32,64,128";
    uint32_t threads = 256;
    uint32_t n = 1000;
    queue_mode_t qmode = QMODE_AUTO_COMPUTE;

    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--wgs") && i + 1 < argc) wgs_arg = argv[++i];
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc) threads = parse_u32(argv[++i], "--threads", 1, 1024);
        else if (!strcmp(argv[i], "--n") && i + 1 < argc) n = parse_u32(argv[++i], "--n", 1, 100000);
        else if (!strcmp(argv[i], "--queue") && i + 1 < argc) qmode = parse_queue_mode(argv[++i]);
        else die("unknown fill argument", -1);
    }

    uint32_t wgs[32];
    size_t nwgs = 0;
    const char *p = wgs_arg;
    while (*p && nwgs < 32) {
        while (*p == ',') p++;
        if (!*p) break;
        char *end = NULL;
        unsigned long v = strtoul(p, &end, 10);
        if (end == p || v < 1 || v > 65536) die("invalid --wgs", -1);
        wgs[nwgs++] = (uint32_t)v;
        p = end;
        if (*p == ',') p++;
        else if (*p != '\0') die("invalid --wgs separator", -1);
    }
    if (nwgs == 0) die("empty --wgs", -1);

    vk_ctx_t ctx;
    vk_ctx_init(&ctx, icd, qmode);
    if (!ctx.has_maint4) die("fill requires Vulkan 1.3 maintenance4 (LocalSizeId)", -1);

    VkPipelineLayout pl;
    VK_CHECK(vkCreatePipelineLayout(ctx.dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    }, NULL, &pl));
    VkShaderModule sm;
    VK_CHECK(vkCreateShaderModule(ctx.dev, &(VkShaderModuleCreateInfo){
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = sizeof(k_noop_spv),
        .pCode = k_noop_spv,
    }, NULL, &sm));
    VkSpecializationMapEntry map = {.constantID = 0, .offset = 0, .size = sizeof(threads)};
    VkSpecializationInfo spec = {.mapEntryCount = 1, .pMapEntries = &map, .dataSize = sizeof(threads), .pData = &threads};
    VkPipeline pipe;
    VK_CHECK(create_compute_pipe(&ctx, pl, sm, 0, &spec, &pipe));

    double *gpu_us = calloc(n, sizeof(double));
    double *host_us = calloc(n, sizeof(double));
    if (!gpu_us || !host_us) die("oom", -1);

    printf("Device: %s | qf=%u (flags=0x%x) | threads=%u | n=%u\n",
           ctx.device_name, ctx.qf, ctx.qflags, threads, n);

    for (size_t wi = 0; wi < nwgs; ++wi) {
        uint32_t wg = wgs[wi];
        uint32_t warm = n < 50 ? 5u : 20u;
        for (uint32_t i = 0; i < warm + n; ++i) {
            VK_CHECK(vkResetCommandBuffer(ctx.cb, 0));
            VK_CHECK(vkBeginCommandBuffer(ctx.cb, &(VkCommandBufferBeginInfo){
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
            }));
            vkCmdResetQueryPool(ctx.cb, ctx.qpool, 0, 2);
            vkCmdBindPipeline(ctx.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdWriteTimestamp(ctx.cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.qpool, 0);
            vkCmdDispatch(ctx.cb, wg, 1, 1);
            vkCmdWriteTimestamp(ctx.cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ctx.qpool, 1);
            VK_CHECK(vkEndCommandBuffer(ctx.cb));
            VK_CHECK(vkResetFences(ctx.dev, 1, &ctx.fence));
            double t0 = now_ns();
            VK_CHECK(vkQueueSubmit(ctx.queue, 1, &(VkSubmitInfo){
                .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &ctx.cb,
            }, ctx.fence));
            VK_CHECK(vkWaitForFences(ctx.dev, 1, &ctx.fence, VK_TRUE, 15000000000ULL));
            double t1 = now_ns();
            if (i >= warm) {
                uint64_t ts[2] = {0, 0};
                VK_CHECK(vkGetQueryPoolResults(ctx.dev, ctx.qpool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
                gpu_us[i - warm] = (double)((ts[1] - ts[0]) & ctx.ts_mask) * ctx.ts_period / 1e3;
                host_us[i - warm] = (t1 - t0) / 1e3;
            }
        }
        qsort(gpu_us, n, sizeof(double), cmp_double);
        qsort(host_us, n, sizeof(double), cmp_double);
        printf("FILL wgs=%-4u threads=%u n=%u gpu_p50_us=%.3f gpu_p99_us=%.3f host_p50_us=%.3f host_p99_us=%.3f\n",
               wg, threads, n,
               percentile_sorted(gpu_us, n, 0.50), percentile_sorted(gpu_us, n, 0.99),
               percentile_sorted(host_us, n, 0.50), percentile_sorted(host_us, n, 0.99));
    }

    free(host_us);
    free(gpu_us);
    vkDestroyPipeline(ctx.dev, pipe, NULL);
    vkDestroyShaderModule(ctx.dev, sm, NULL);
    vkDestroyPipelineLayout(ctx.dev, pl, NULL);
    vk_ctx_destroy(&ctx);
    return EXIT_SUCCESS;
}

/* ==================== Copy subcommand ==================== */

static int cmd_copy(const char *icd, int argc, char **argv) {
    queue_mode_t qmode = QMODE_AUTO_COMPUTE;
    uint32_t mib = 256;
    uint32_t iters = 10;

    for (int i = 0; i < argc; ++i) {
        if (!strcmp(argv[i], "--queue") && i + 1 < argc) qmode = parse_queue_mode(argv[++i]);
        else if (!strcmp(argv[i], "--mib") && i + 1 < argc) mib = parse_u32(argv[++i], "--mib", 1, 4096);
        else if (!strcmp(argv[i], "--iters") && i + 1 < argc) iters = parse_u32(argv[++i], "--iters", 1, 1000);
        else die("unknown copy argument", -1);
    }

    vk_ctx_t ctx;
    vk_ctx_init(&ctx, icd, qmode);
    const VkDeviceSize bytes = (VkDeviceSize)mib * 1024u * 1024u;

    vk_buf_t vram_a = vk_buf_create(&ctx, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    vk_buf_t vram_b = vk_buf_create(&ctx, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
    vk_buf_t host_a = vk_buf_create(&ctx, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, true);
    memset(host_a.mapped, 0x5a, bytes);
    /* Seed vram_a from host_a so pages are backed before timing. */
    vk_copy_sync(&ctx, host_a.buf, vram_a.buf, bytes, NULL);

    double *gpu_ns = calloc(iters, sizeof(double));
    double *host_ns = calloc(iters, sizeof(double));
    if (!gpu_ns || !host_ns) die("oom", -1);

    printf("Device: %s | qf=%u (flags=0x%x) | mib=%u | iters=%u\n",
           ctx.device_name, ctx.qf, ctx.qflags, mib, iters);

    const char *labels[2] = {"VRAM->VRAM", "HOST->VRAM"};
    VkBuffer srcs[2] = {vram_a.buf, host_a.buf};
    VkBuffer dsts[2] = {vram_b.buf, vram_b.buf};
    for (int d = 0; d < 2; ++d) {
        vk_copy_sync(&ctx, srcs[d], dsts[d], bytes, NULL);
        for (uint32_t i = 0; i < iters; ++i) {
            double t0 = now_ns();
            double gns = 0.0;
            vk_copy_sync(&ctx, srcs[d], dsts[d], bytes, &gns);
            double t1 = now_ns();
            gpu_ns[i] = gns;
            host_ns[i] = t1 - t0;
        }
        qsort(gpu_ns, iters, sizeof(double), cmp_double);
        qsort(host_ns, iters, sizeof(double), cmp_double);
        double gmed = percentile_sorted(gpu_ns, iters, 0.5);
        double hmed = percentile_sorted(host_ns, iters, 0.5);
        double g_gbps = gmed > 0.0 ? ((double)bytes / gmed) : 0.0;
        double h_gbps = hmed > 0.0 ? ((double)bytes / hmed) : 0.0;
        printf("COPY %-10s mib=%u gpu_ms=%.3f gpu_gbps=%.2f host_ms=%.3f host_gbps=%.2f\n",
               labels[d], mib, gmed / 1e6, g_gbps, hmed / 1e6, h_gbps);
    }

    free(host_ns);
    free(gpu_ns);
    vk_buf_destroy(&ctx, &host_a);
    vk_buf_destroy(&ctx, &vram_b);
    vk_buf_destroy(&ctx, &vram_a);
    vk_ctx_destroy(&ctx);
    return EXIT_SUCCESS;
}

/* ==================== Compile-only subcommand ==================== */

static bool spv_has_push_constants(const uint32_t *words, size_t nwords) {
    /* Scan SPIR-V instructions for OpVariable (59) with StorageClass PushConstant (9). */
    for (size_t i = 5; i < nwords; ) {
        uint32_t wc = words[i] >> 16;
        uint32_t op = words[i] & 0xffffu;
        if (wc == 0 || i + wc > nwords) break;
        if (op == 59 && wc >= 4 && words[i + 3] == 9) return true;
        i += wc;
    }
    return false;
}

static bool spv_has_bindings(const uint32_t *words, size_t nwords) {
    /* Scan SPIR-V instructions for OpDecorate (71) Binding (33). */
    for (size_t i = 5; i < nwords; ) {
        uint32_t wc = words[i] >> 16;
        uint32_t op = words[i] & 0xffffu;
        if (wc == 0 || i + wc > nwords) break;
        if (op == 71 && wc >= 4 && words[i + 2] == 33) return true;
        i += wc;
    }
    return false;
}

static int cmd_compile_only(const char *icd, const char *fallback_dir, int argc, char **argv) {
    const char *spv_dir = argc >= 1 ? argv[0] : fallback_dir;
    vk_ctx_t ctx;
    vk_ctx_init(&ctx, icd, QMODE_AUTO_COMPUTE);
    printf("Device: %s | coopmat=%d bf16=%d fp8=%d bda=%d sg_ctrl=%d exec_props=%d\n",
           ctx.device_name, ctx.has_coopmat, ctx.has_bf16, ctx.has_fp8,
           ctx.has_bda, ctx.has_sg_ctrl, ctx.has_exec_props);

    VkPipelineLayout pl_push;
    VK_CHECK(vkCreatePipelineLayout(ctx.dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &(VkPushConstantRange){
            .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0, .size = sizeof(gemm_push_t),
        },
    }, NULL, &pl_push));

    VkDescriptorSetLayoutBinding binds[3] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
    };
    VkDescriptorSetLayout dsl;
    VK_CHECK(vkCreateDescriptorSetLayout(ctx.dev, &(VkDescriptorSetLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 3, .pBindings = binds,
    }, NULL, &dsl));
    VkPipelineLayout pl_ssbo;
    VK_CHECK(vkCreatePipelineLayout(ctx.dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl,
    }, NULL, &pl_ssbo));
    VkPipelineLayout pl_empty;
    VK_CHECK(vkCreatePipelineLayout(ctx.dev, &(VkPipelineLayoutCreateInfo){
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
    }, NULL, &pl_empty));

    uint32_t passed = 0, failed = 0;
    char man_path[4096];
    snprintf(man_path, sizeof(man_path), "%s/manifest.json", spv_dir);
    manifest_t man = {0};
    bool has_man = load_manifest(man_path, &man);

    if (has_man) {
        for (size_t i = 0; i < man.count; ++i) {
            const manifest_variant_t *v = &man.variants[i];
            char spv_path[4096];
            resolve_variant_path(man_path, spv_dir, v->file, spv_path, sizeof(spv_path));
            size_t sz = 0;
            uint32_t *code = read_spv_file(spv_path, &sz);
            VkShaderModule sm;
            VK_CHECK(vkCreateShaderModule(ctx.dev, &(VkShaderModuleCreateInfo){
                .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sz, .pCode = code,
            }, NULL, &sm));
            free(code);
            VkPipeline pipe = VK_NULL_HANDLE;
            uint32_t req_sg = v->req_sg ? v->req_sg : 32u;
            VkResult pr = create_compute_pipe(&ctx, pl_push, sm, req_sg, NULL, &pipe);
            if (pr == VK_SUCCESS) {
                uint32_t sg = query_pipeline_subgroup_size(&ctx, pipe);
                printf("COMPILE PASS %-32s sg=%u (req=%u)\n", v->name, sg, req_sg);
                vkDestroyPipeline(ctx.dev, pipe, NULL);
                passed++;
            } else {
                printf("COMPILE FAIL %-32s err=%d\n", v->name, (int)pr);
                failed++;
            }
            vkDestroyShaderModule(ctx.dev, sm, NULL);
        }
    }

    DIR *dir = opendir(spv_dir);
    if (!dir) die(spv_dir, -1);
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 5 || strcmp(ent->d_name + len - 4, ".spv") != 0) continue;
        bool in_man = false;
        for (size_t i = 0; i < man.count; ++i) {
            if (!strcmp(man.variants[i].file, ent->d_name)) { in_man = true; break; }
        }
        if (in_man) continue;
        char spv_path[4096];
        snprintf(spv_path, sizeof(spv_path), "%s/%s", spv_dir, ent->d_name);
        size_t sz = 0;
        uint32_t *code = read_spv_file(spv_path, &sz);
        bool push = spv_has_push_constants(code, sz / 4);
        bool bind = spv_has_bindings(code, sz / 4);
        VkPipelineLayout pl = push ? pl_push : (bind ? pl_ssbo : pl_empty);
        VkShaderModule sm;
        VK_CHECK(vkCreateShaderModule(ctx.dev, &(VkShaderModuleCreateInfo){
            .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sz, .pCode = code,
        }, NULL, &sm));
        free(code);
        VkPipeline pipe = VK_NULL_HANDLE;
        uint32_t req_sg = (ctx.has_sg_ctrl && ctx.has_full_sg &&
                           ctx.props13.minSubgroupSize <= 32 && ctx.props13.maxSubgroupSize >= 32) ? 32u : 0u;
        VkResult pr = create_compute_pipe(&ctx, pl, sm, req_sg, NULL, &pipe);
        if (pr == VK_SUCCESS) {
            uint32_t sg = query_pipeline_subgroup_size(&ctx, pipe);
            printf("COMPILE PASS %-32s sg=%u (req=%u)\n", ent->d_name, sg, req_sg);
            vkDestroyPipeline(ctx.dev, pipe, NULL);
            passed++;
        } else {
            printf("COMPILE FAIL %-32s err=%d\n", ent->d_name, (int)pr);
            failed++;
        }
        vkDestroyShaderModule(ctx.dev, sm, NULL);
    }
    closedir(dir);

    printf("COMPILE_ONLY pass=%u fail=%u\n", passed, failed);
    free_manifest(&man);
    vkDestroyPipelineLayout(ctx.dev, pl_empty, NULL);
    vkDestroyPipelineLayout(ctx.dev, pl_ssbo, NULL);
    vkDestroyDescriptorSetLayout(ctx.dev, dsl, NULL);
    vkDestroyPipelineLayout(ctx.dev, pl_push, NULL);
    vk_ctx_destroy(&ctx);
    return (failed > 0 || passed == 0) ? EXIT_FAILURE : EXIT_SUCCESS;
}

static void usage(void) {
    fprintf(stderr,
        "Usage:\n"
        "  test-wmma-perf <icd> <dir> peak <i8|e4m3|e5m2|f16|f16_f16|bf16|all> [--queue universal|compute]\n"
        "                                  [--subgroup 32|64] [--order cold-first|warm] [--warmup-ms N] [--iters N] [--groups N]\n"
        "  test-wmma-perf <icd> <dir> gemm <manifest.json> [--sizes 512x8,2048,4096] [--dtype <name|all>]\n"
        "                                  [--exact] [--autotune] [--queue universal|compute] [--warmups N] [--iters N]\n"
        "  test-wmma-perf <icd> <dir> submit [--queue universal|compute] [--n 10000]\n"
        "  test-wmma-perf <icd> <dir> fill [--wgs 32,64,128] [--threads 256] [--n 1000] [--queue universal|compute]\n"
        "  test-wmma-perf <icd> <dir> copy [--queue compute|universal] [--mib 256] [--iters 10]\n"
        "  test-wmma-perf <icd> <dir> compile-only [spv-dir]\n");
}

int main(int argc, char **argv) {
    if (argc < 4) {
        usage();
        return 2;
    }
    const char *icd = argv[1];
    const char *dir = argv[2];
    const char *sub = argv[3];
    if (!strcmp(sub, "peak")) return cmd_peak(icd, dir, argc - 4, argv + 4);
    if (!strcmp(sub, "gemm")) return cmd_gemm(icd, dir, argc - 4, argv + 4);
    if (!strcmp(sub, "submit")) return cmd_submit(icd, argc - 4, argv + 4);
    if (!strcmp(sub, "fill")) return cmd_fill(icd, argc - 4, argv + 4);
    if (!strcmp(sub, "copy")) return cmd_copy(icd, argc - 4, argv + 4);
    if (!strcmp(sub, "compile-only")) return cmd_compile_only(icd, dir, argc - 4, argv + 4);
    usage();
    return 2;
}
