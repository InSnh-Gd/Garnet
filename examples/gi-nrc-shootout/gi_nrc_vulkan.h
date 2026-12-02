#ifndef GI_NRC_VULKAN_H
#define GI_NRC_VULKAN_H

#include <stdbool.h>
#include <stdint.h>
#include "gi_nrc_common_pure.h"

typedef struct {
    bool   ran_gpu;
    double gi_gpu_ms;
    double nrc_train_gpu_ms;
    double nrc_infer_gpu_ms;
    char   device_name[256];
} GiNrcGpuMetrics;

#ifdef GARNET_DEMO_ENABLE_VULKAN

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>

typedef struct {
    float pos_rough[4];
    float normal_pad[4];
    float radiance_pad[4];
} GiVkSample;

typedef struct {
    float pos_rough[4];
    float normal_hit[4];
    float direct_pad[4];
    float albedo_pad[4];
} GiVkQuery;

typedef struct {
    float pos_rough[4];
    float normal_hit[4];
    float view_pad[4];
    float albedo_pad[4];
    float direct_pad[4];
    float pri_albedo_pad[4];
} NrcVkQuery;

typedef struct {
    float pos_rough[4];
    float normal_pad[4];
    float view_pad[4];
    float albedo_pad[4];
    float target_pad[4];
} NrcVkTrainRecord;

static inline uint32_t *ginrc_vk_read_spv(const char *path, size_t *out_bytes) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) { fclose(f); return NULL; }
    rewind(f);
    uint32_t *buf = (uint32_t *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) { free(buf); fclose(f); return NULL; }
    fclose(f);
    *out_bytes = (size_t)sz;
    return buf;
}

static inline uint32_t ginrc_vk_find_mem(const VkPhysicalDeviceMemoryProperties *mp,
                                         uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0u; i < mp->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req) return i;
    return UINT32_MAX;
}

static inline void *ginrc_vk_open_loader(void) {
#ifdef __APPLE__
    const bool is_apple = true;
#else
    const bool is_apple = false;
#endif
    char candidates[GDEMO_VK_MAX_CANDIDATES][GDEMO_VK_PATH_MAX];
    size_t n = gdemo_vk_collect_loader_candidates(
        is_apple, getenv("GARNET_VK_LOADER"), getenv("VK_ICD_FILENAMES"),
        candidates, GDEMO_VK_MAX_CANDIDATES);
    for (size_t i = 0u; i < n; ++i) {
        void *h = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    return NULL;
}

// Benchmarks BOTH Mode A (GI-1.2 hash update + query) and Mode B (Batched WMMA Online NRC train + infer)
// on a live Vulkan 1.4 compute device with cooperative_matrix + int64/float32 atomics.
static inline bool ginrc_vulkan_benchmark(const GiNrcScene *sc, const char *spv_dir,
                                          uint32_t w, uint32_t h, uint32_t train_n,
                                          uint32_t iters, GiNrcGpuMetrics *out) {
    memset(out, 0, sizeof(*out));
    void *lib = ginrc_vk_open_loader();
    if (!lib) return false;
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) { dlclose(lib); return false; }
    PFN_vkCreateInstance vkCreateInstance =
        (PFN_vkCreateInstance)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!vkCreateInstance) { dlclose(lib); return false; }

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "gi-nrc-shootout", 1, "garnet-examples", 1, VK_API_VERSION_1_4 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { dlclose(lib); return false; }

#define LOAD_I(fn) PFN_##fn fn = (PFN_##fn)vkGetInstanceProcAddr(inst, #fn)
    LOAD_I(vkDestroyInstance); LOAD_I(vkEnumeratePhysicalDevices);
    LOAD_I(vkGetPhysicalDeviceProperties); LOAD_I(vkGetPhysicalDeviceMemoryProperties);
    LOAD_I(vkGetPhysicalDeviceQueueFamilyProperties); LOAD_I(vkEnumerateDeviceExtensionProperties);
    LOAD_I(vkCreateDevice); LOAD_I(vkGetDeviceProcAddr);
#undef LOAD_I

    uint32_t pd_cnt = 0u;
    vkEnumeratePhysicalDevices(inst, &pd_cnt, NULL);
    if (pd_cnt == 0u) { vkDestroyInstance(inst, NULL); dlclose(lib); return false; }
    VkPhysicalDevice pds[8];
    if (pd_cnt > 8u) pd_cnt = 8u;
    vkEnumeratePhysicalDevices(inst, &pd_cnt, pds);

    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t comp_q = UINT32_MAX;
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0u; i < pd_cnt; ++i) {
        uint32_t ec = 0u;
        vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ec, NULL);
        VkExtensionProperties *exts = (VkExtensionProperties *)malloc(ec * sizeof(*exts));
        if (!exts) continue;
        vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ec, exts);
        bool has_cm = false, has_fa = false;
        for (uint32_t e = 0u; e < ec; ++e) {
            if (strcmp(exts[e].extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) == 0) has_cm = true;
            if (strcmp(exts[e].extensionName, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME) == 0) has_fa = true;
        }
        free(exts);
        if (!has_cm || !has_fa) continue;

        uint32_t qc = 0u;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &qc, NULL);
        VkQueueFamilyProperties qp[16];
        if (qc > 16u) qc = 16u;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &qc, qp);
        for (uint32_t q = 0u; q < qc; ++q) {
            if (qp[q].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                pd = pds[i]; comp_q = q;
                vkGetPhysicalDeviceProperties(pd, &props);
                break;
            }
        }
        if (pd != VK_NULL_HANDLE) break;
    }
    if (pd == VK_NULL_HANDLE) { vkDestroyInstance(inst, NULL); dlclose(lib); return false; }
    snprintf(out->device_name, sizeof(out->device_name), "%s", props.deviceName);

    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, comp_q, 1, &qprio };
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT fa_feat = {0};
    fa_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT;
    fa_feat.shaderBufferFloat32AtomicAdd = VK_TRUE;
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_feat = {0};
    cm_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
    cm_feat.pNext = &fa_feat;
    cm_feat.cooperativeMatrix = VK_TRUE;
    VkPhysicalDeviceVulkan12Features vk12 = {0};
    vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    vk12.pNext = &cm_feat;
    vk12.shaderFloat16 = VK_TRUE;
    vk12.shaderBufferInt64Atomics = VK_TRUE;
    vk12.vulkanMemoryModel = VK_TRUE;
    vk12.vulkanMemoryModelDeviceScope = VK_TRUE;
    VkPhysicalDeviceFeatures core_f = {0};
    core_f.shaderInt64 = VK_TRUE;

    const char *dev_exts[] = { VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &vk12, 0, 1, &qci, 0, NULL, 2, dev_exts, &core_f };
    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) {
        vkDestroyInstance(inst, NULL); dlclose(lib); return false;
    }

#define LOAD_D(fn) PFN_##fn fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn)
    LOAD_D(vkDestroyDevice); LOAD_D(vkGetDeviceQueue);
    LOAD_D(vkCreateBuffer); LOAD_D(vkDestroyBuffer); LOAD_D(vkGetBufferMemoryRequirements); LOAD_D(vkBindBufferMemory);
    LOAD_D(vkAllocateMemory); LOAD_D(vkFreeMemory); LOAD_D(vkMapMemory); LOAD_D(vkUnmapMemory);
    LOAD_D(vkCreateShaderModule); LOAD_D(vkDestroyShaderModule);
    LOAD_D(vkCreateDescriptorSetLayout); LOAD_D(vkDestroyDescriptorSetLayout);
    LOAD_D(vkCreateDescriptorPool); LOAD_D(vkDestroyDescriptorPool);
    LOAD_D(vkAllocateDescriptorSets); LOAD_D(vkUpdateDescriptorSets);
    LOAD_D(vkCreatePipelineLayout); LOAD_D(vkDestroyPipelineLayout);
    LOAD_D(vkCreateComputePipelines); LOAD_D(vkDestroyPipeline);
    LOAD_D(vkCreateCommandPool); LOAD_D(vkDestroyCommandPool);
    LOAD_D(vkAllocateCommandBuffers); LOAD_D(vkBeginCommandBuffer); LOAD_D(vkEndCommandBuffer);
    LOAD_D(vkQueueSubmit); LOAD_D(vkQueueWaitIdle);
    LOAD_D(vkCmdBindPipeline); LOAD_D(vkCmdBindDescriptorSets); LOAD_D(vkCmdPushConstants);
    LOAD_D(vkCmdDispatch); LOAD_D(vkCmdPipelineBarrier);
    LOAD_D(vkCreateQueryPool); LOAD_D(vkDestroyQueryPool); LOAD_D(vkGetQueryPoolResults);
    LOAD_D(vkCmdResetQueryPool); LOAD_D(vkCmdWriteTimestamp);
#undef LOAD_D

    const char *names[4] = { "gi_hash_update.spv", "gi_hash_query.spv", "nrc_infer_wmma.spv", "nrc_train_online.spv" };
    VkShaderModule mods[4] = {0};
    for (int i = 0; i < 4; ++i) {
        char p[512]; snprintf(p, sizeof(p), "%s/%s", spv_dir, names[i]);
        size_t sz = 0; uint32_t *code = ginrc_vk_read_spv(p, &sz);
        if (!code) {
            for (int j = 0; j < i; ++j) vkDestroyShaderModule(dev, mods[j], NULL);
            vkDestroyDevice(dev, NULL); vkDestroyInstance(inst, NULL); dlclose(lib); return false;
        }
        VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sz, code };
        vkCreateShaderModule(dev, &ci, NULL, &mods[i]);
        free(code);
    }

    // Prepare ray-hit query buffers on CPU from procedural scene so GPU passes exercise real hit distributions.
    const uint32_t npix = w * h;
    const uint32_t gi_cap = 16384u;
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkMemoryPropertyFlags host_fl = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    // 11 compact buffers shared cleanly across the 4 passes:
    // 0:gi_samples 1:gi_keys 2:gi_accum 3:gi_resolved 4:gi_queries 5:out_hdr
    // 6:nrc_queries 7:nrc_train 8:nrc_hash 9:nrc_w_f32_grad_mv_ema (split below)
    VkDeviceSize bsz[14] = {
        (VkDeviceSize)train_n * sizeof(GiVkSample),
        (VkDeviceSize)gi_cap * sizeof(uint64_t),
        (VkDeviceSize)gi_cap * 4u * sizeof(float),
        (VkDeviceSize)gi_cap * 4u * sizeof(float),
        (VkDeviceSize)npix * sizeof(GiVkQuery),
        (VkDeviceSize)npix * 4u * sizeof(float),
        (VkDeviceSize)npix * sizeof(NrcVkQuery),
        (VkDeviceSize)train_n * sizeof(NrcVkTrainRecord),
        (VkDeviceSize)NRC_HASH_LEVELS * NRC_HASH_SIZE * NRC_HASH_CH * sizeof(float),
        7168u * sizeof(float),     // w_f32
        7168u * sizeof(float),     // grads
        7168u * 2u * sizeof(float),// mv
        7168u * sizeof(float),     // ema_f32
        7168u * sizeof(uint16_t)   // ema_fp16
    };
    VkBuffer bufs[14] = {0};
    VkDeviceMemory mems[14] = {0};
    for (int i = 0; i < 14; ++i) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, bsz[i], VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        vkCreateBuffer(dev, &bci, NULL, &bufs[i]);
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, bufs[i], &mr);
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, ginrc_vk_find_mem(&mp, mr.memoryTypeBits, host_fl) };
        vkAllocateMemory(dev, &mai, NULL, &mems[i]);
        vkBindBufferMemory(dev, bufs[i], mems[i], 0);
        void *p = NULL;
        vkMapMemory(dev, mems[i], 0, bsz[i], 0, &p);
        memset(p, 0, bsz[i]);
        vkUnmapMemory(dev, mems[i]);
    }

    // Populate real bounce-1 queries & suffix training records from scene
    GiVkQuery *gq = NULL; NrcVkQuery *nq = NULL;
    vkMapMemory(dev, mems[4], 0, bsz[4], 0, (void **)&gq);
    vkMapMemory(dev, mems[6], 0, bsz[6], 0, (void **)&nq);
    uint64_t rng = UINT64_C(0x13579bdf2468ace0);
    for (uint32_t y = 0u; y < h; ++y) {
        for (uint32_t x = 0u; x < w; ++x) {
            uint32_t idx = y * w + x;
            GDemoVec3 ro;
            GDemoVec3 rd = ginrc_camera_ray(x, y, w, h, 0.5f, 0.5f, &ro);
            GiNrcHit h0 = ginrc_intersect_scene(sc, ro, rd);
            if (!h0.hit) continue;
            GDemoVec3 dl = (h0.emission.x + h0.emission.y + h0.emission.z > 0.0f) ? h0.emission : ginrc_direct_light(sc, &h0, &rng);
            gq[idx].direct_pad[0] = dl.x; gq[idx].direct_pad[1] = dl.y; gq[idx].direct_pad[2] = dl.z;
            gq[idx].albedo_pad[0] = h0.albedo.x; gq[idx].albedo_pad[1] = h0.albedo.y; gq[idx].albedo_pad[2] = h0.albedo.z;
            nq[idx].direct_pad[0] = dl.x; nq[idx].direct_pad[1] = dl.y; nq[idx].direct_pad[2] = dl.z;
            nq[idx].pri_albedo_pad[0] = h0.albedo.x; nq[idx].pri_albedo_pad[1] = h0.albedo.y; nq[idx].pri_albedo_pad[2] = h0.albedo.z;
            if (h0.emission.x + h0.emission.y + h0.emission.z <= 0.0f) {
                GDemoVec3 rd1 = ginrc_sample_brdf_dir(h0.normal, gdemo_v3_scale(rd, -1.0f), h0.roughness, &rng);
                GiNrcHit h1 = ginrc_intersect_scene(sc, gdemo_v3_add(h0.pos, gdemo_v3_scale(h0.normal, 1e-3f)), rd1);
                if (h1.hit && h1.emission.x + h1.emission.y + h1.emission.z <= 0.0f) {
                    gq[idx].pos_rough[0] = h1.pos.x; gq[idx].pos_rough[1] = h1.pos.y; gq[idx].pos_rough[2] = h1.pos.z; gq[idx].pos_rough[3] = h1.roughness;
                    gq[idx].normal_hit[0] = h1.normal.x; gq[idx].normal_hit[1] = h1.normal.y; gq[idx].normal_hit[2] = h1.normal.z; gq[idx].normal_hit[3] = 1.0f;
                    nq[idx].pos_rough[0] = h1.pos.x; nq[idx].pos_rough[1] = h1.pos.y; nq[idx].pos_rough[2] = h1.pos.z; nq[idx].pos_rough[3] = h1.roughness;
                    nq[idx].normal_hit[0] = h1.normal.x; nq[idx].normal_hit[1] = h1.normal.y; nq[idx].normal_hit[2] = h1.normal.z; nq[idx].normal_hit[3] = 1.0f;
                    nq[idx].view_pad[0] = -rd1.x; nq[idx].view_pad[1] = -rd1.y; nq[idx].view_pad[2] = -rd1.z;
                    nq[idx].albedo_pad[0] = h1.albedo.x; nq[idx].albedo_pad[1] = h1.albedo.y; nq[idx].albedo_pad[2] = h1.albedo.z;
                }
            }
        }
    }
    vkUnmapMemory(dev, mems[4]); vkUnmapMemory(dev, mems[6]);

    GiVkSample *gs = NULL; NrcVkTrainRecord *nt = NULL;
    vkMapMemory(dev, mems[0], 0, bsz[0], 0, (void **)&gs);
    vkMapMemory(dev, mems[7], 0, bsz[7], 0, (void **)&nt);
    for (uint32_t i = 0u; i < train_n; ++i) {
        uint32_t px = (uint32_t)(gdemo_xorshift64(&rng) % w);
        uint32_t py = (uint32_t)(gdemo_xorshift64(&rng) % h);
        GDemoVec3 ro;
        GDemoVec3 rd = ginrc_camera_ray(px, py, w, h, 0.5f, 0.5f, &ro);
        GiNrcHit h0 = ginrc_intersect_scene(sc, ro, rd);
        if (!h0.hit) continue;
        GDemoVec3 dl = ginrc_direct_light(sc, &h0, &rng);
        gs[i].pos_rough[0] = h0.pos.x; gs[i].pos_rough[1] = h0.pos.y; gs[i].pos_rough[2] = h0.pos.z; gs[i].pos_rough[3] = h0.roughness;
        gs[i].normal_pad[0] = h0.normal.x; gs[i].normal_pad[1] = h0.normal.y; gs[i].normal_pad[2] = h0.normal.z;
        gs[i].radiance_pad[0] = dl.x; gs[i].radiance_pad[1] = dl.y; gs[i].radiance_pad[2] = dl.z;
        nt[i].pos_rough[0] = h0.pos.x; nt[i].pos_rough[1] = h0.pos.y; nt[i].pos_rough[2] = h0.pos.z; nt[i].pos_rough[3] = h0.roughness;
        nt[i].normal_pad[0] = h0.normal.x; nt[i].normal_pad[1] = h0.normal.y; nt[i].normal_pad[2] = h0.normal.z;
        nt[i].view_pad[0] = -rd.x; nt[i].view_pad[1] = -rd.y; nt[i].view_pad[2] = -rd.z;
        nt[i].albedo_pad[0] = h0.albedo.x; nt[i].albedo_pad[1] = h0.albedo.y; nt[i].albedo_pad[2] = h0.albedo.z;
        nt[i].target_pad[0] = dl.x; nt[i].target_pad[1] = dl.y; nt[i].target_pad[2] = dl.z;
    }
    vkUnmapMemory(dev, mems[0]); vkUnmapMemory(dev, mems[7]);

    // Build 4 compute pipelines (binding counts: 4, 4, 4, 7)
    const uint32_t nb[4] = { 4u, 4u, 4u, 7u };
    const int bind_map[4][7] = {
        { 0, 1, 2, 3, -1, -1, -1 },
        { 4, 1, 3, 5, -1, -1, -1 },
        { 6, 8, 13, 5, -1, -1, -1 },
        { 7, 8, 9, 10, 11, 12, 13 }
    };
    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 32 };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 4, 1, &dps };
    VkDescriptorPool dp = VK_NULL_HANDLE;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);

    VkDescriptorSetLayout dsls[4] = {0};
    VkDescriptorSet dsets[4] = {0};
    VkPipelineLayout pls[4] = {0};
    VkPipeline pipes[4] = {0};
    bool ok = true;
    for (int p = 0; p < 4; ++p) {
        VkDescriptorSetLayoutBinding b[7];
        for (uint32_t j = 0u; j < nb[p]; ++j) {
            VkDescriptorSetLayoutBinding e = { j, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
            b[j] = e;
        }
        VkDescriptorSetLayoutCreateInfo dci_l = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, nb[p], b };
        vkCreateDescriptorSetLayout(dev, &dci_l, NULL, &dsls[p]);
        VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsls[p] };
        vkAllocateDescriptorSets(dev, &dsai, &dsets[p]);
        VkDescriptorBufferInfo dbis[7];
        VkWriteDescriptorSet wds[7];
        for (uint32_t j = 0u; j < nb[p]; ++j) {
            int bi = bind_map[p][j];
            dbis[j].buffer = bufs[bi]; dbis[j].offset = 0; dbis[j].range = bsz[bi];
            VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, dsets[p], j, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbis[j], NULL };
            wds[j] = w;
        }
        vkUpdateDescriptorSets(dev, nb[p], wds, 0, NULL);
        VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, 32 };
        VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsls[p], 1, &pcr };
        vkCreatePipelineLayout(dev, &plci, NULL, &pls[p]);
        VkPipelineShaderStageCreateInfo st = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, mods[p], "main", NULL };
        VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, st, pls[p], VK_NULL_HANDLE, -1 };
        if (vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipes[p]) != VK_SUCCESS) ok = false;
    }

    VkQueue queue = VK_NULL_HANDLE; vkGetDeviceQueue(dev, comp_q, 0, &queue);
    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cmdpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, comp_q };
    vkCreateCommandPool(dev, &cmdpci, NULL, &cp);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(dev, &cbai, &cmd);
    VkQueryPool qp = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 4, 0 };
    vkCreateQueryPool(dev, &qpci, NULL, &qp);

    if (ok) {
        uint32_t run_iters = iters > 0u ? iters : 1u;
        double sum_gi = 0.0, sum_tr = 0.0, sum_inf = 0.0;
        VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT };
        for (uint32_t it = 0u; it < run_iters; ++it) {
            VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
            vkBeginCommandBuffer(cmd, &bi);
            vkCmdResetQueryPool(cmd, qp, 0, 4);

            // Mode A: GI-1.2 update + resolve + query
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
            struct { uint32_t ns, mask, fr, mode; float cs, alpha; uint32_t age, pad; } pc_gu = { train_n, gi_cap - 1u, it, 0u, 0.12f, 0.22f, 16u, 0u };
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[0]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pls[0], 0, 1, &dsets[0], 0, NULL);
            vkCmdPushConstants(cmd, pls[0], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_gu), &pc_gu);
            vkCmdDispatch(cmd, (train_n + 63u) / 64u, 1, 1);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            pc_gu.mode = 1u;
            vkCmdPushConstants(cmd, pls[0], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_gu), &pc_gu);
            vkCmdDispatch(cmd, (gi_cap + 63u) / 64u, 1, 1);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);

            struct { uint32_t width, height, mask; float cs; } pc_gq = { w, h, gi_cap - 1u, 0.12f };
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[1]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pls[1], 0, 1, &dsets[1], 0, NULL);
            vkCmdPushConstants(cmd, pls[1], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_gq), &pc_gq);
            vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);

            // Mode B1: Online NRC backprop + Adam step
            struct { uint32_t nr, mode, step; float lr, beta; uint32_t p0, p1, p2; } pc_tr = { train_n, 0u, it + 1u, 0.0035f, 0.75f, 0, 0, 0 };
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[3]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pls[3], 0, 1, &dsets[3], 0, NULL);
            vkCmdPushConstants(cmd, pls[3], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_tr), &pc_tr);
            vkCmdDispatch(cmd, (train_n + 63u) / 64u, 1, 1);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            pc_tr.mode = 1u;
            vkCmdPushConstants(cmd, pls[3], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_tr), &pc_tr);
            vkCmdDispatch(cmd, (7168u + 63u) / 64u, 1, 1);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 2);

            // Mode B2: Batched WMMA NRC inference
            uint32_t pc_inf[4] = { npix, 0u, 0u, 0u };
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipes[2]);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pls[2], 0, 1, &dsets[2], 0, NULL);
            vkCmdPushConstants(cmd, pls[2], VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc_inf), pc_inf);
            vkCmdDispatch(cmd, (npix + 15u) / 16u, 1, 1);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 3);
            vkEndCommandBuffer(cmd);

            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL };
            vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            vkQueueWaitIdle(queue);
            uint64_t ts[4] = {0};
            if (vkGetQueryPoolResults(dev, qp, 0, 4, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
                double ns_per_tick = (double)props.limits.timestampPeriod * 1e-6;
                sum_gi  += (double)(ts[1] - ts[0]) * ns_per_tick;
                sum_tr  += (double)(ts[2] - ts[1]) * ns_per_tick;
                sum_inf += (double)(ts[3] - ts[2]) * ns_per_tick;
            }
        }
        out->gi_gpu_ms        = sum_gi / (double)run_iters;
        out->nrc_train_gpu_ms = sum_tr / (double)run_iters;
        out->nrc_infer_gpu_ms = sum_inf / (double)run_iters;
        out->ran_gpu = true;
    }

    vkDestroyQueryPool(dev, qp, NULL);
    vkDestroyCommandPool(dev, cp, NULL);
    for (int p = 0; p < 4; ++p) {
        if (pipes[p]) vkDestroyPipeline(dev, pipes[p], NULL);
        vkDestroyPipelineLayout(dev, pls[p], NULL);
        vkDestroyDescriptorSetLayout(dev, dsls[p], NULL);
        vkDestroyShaderModule(dev, mods[p], NULL);
    }
    vkDestroyDescriptorPool(dev, dp, NULL);
    for (int i = 0; i < 14; ++i) { vkDestroyBuffer(dev, bufs[i], NULL); vkFreeMemory(dev, mems[i], NULL); }
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    dlclose(lib);
    return out->ran_gpu;
}

#else
static inline bool ginrc_vulkan_benchmark(const GiNrcScene *sc, const char *spv_dir,
                                          uint32_t w, uint32_t h, uint32_t train_n,
                                          uint32_t iters, GiNrcGpuMetrics *out) {
    (void)sc; (void)spv_dir; (void)w; (void)h; (void)train_n; (void)iters;
    memset(out, 0, sizeof(*out));
    return false;
}
#endif

#endif
