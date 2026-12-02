#ifndef NTBC_VULKAN_H
#define NTBC_VULKAN_H

#include <stdbool.h>
#include <stdint.h>
#include "ntbc_codec_pure.h"
#include "../common/garnet_demo_common.h"

typedef struct {
    bool   ran_gpu;
    bool   used_fp8;
    double decode_full_ms;
    double decode_tile256_ms;
    char   device_name[256];
} NTBCRunMetrics;

#ifdef GARNET_DEMO_ENABLE_VULKAN

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>

typedef struct {
    uint32_t tex_w, tex_h;
    uint32_t tile_x0, tile_y0;
    uint32_t tile_bx, tile_by;
    uint32_t pad0, pad1; // std430 uvec4 alignment (16B)
    uint32_t level_w[4];
    uint32_t level_h[4];
    uint32_t level_off[4];
} NTBCVkPushConsts;

static inline uint32_t *ntbc_vk_read_spv(const char *path, size_t *out_bytes) {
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

static inline uint32_t ntbc_vk_find_mem(const VkPhysicalDeviceMemoryProperties *mp,
                                        uint32_t bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0u; i < mp->memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req) return i;
    return UINT32_MAX;
}

static inline void *ntbc_vk_open_loader(void) {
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

// Decodes the NTBC asset directly into GPU BC7/BC5 blocks via Vulkan 1.4 VK_KHR_cooperative_matrix
// (selecting FP8 E4M3 when VK_EXT_shader_float8 is supported, otherwise FP16 fallback).
static inline bool ntbc_vulkan_decode(const NTBCAsset *a, const char *spv_dir,
                                      uint32_t iters,
                                      NTBCBlock16 *out_bc7_alb,
                                      NTBCBlock16 *out_bc5_nrm,
                                      NTBCBlock16 *out_bc7_orm,
                                      NTBCRunMetrics *out) {
    memset(out, 0, sizeof(*out));
    void *lib = ntbc_vk_open_loader();
    if (!lib) return false;

    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) { dlclose(lib); return false; }

    PFN_vkCreateInstance vkCreateInstance = (PFN_vkCreateInstance)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!vkCreateInstance) { dlclose(lib); return false; }

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ntbc-decode", 1, "garnet-examples", 1, VK_API_VERSION_1_4 };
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
    bool has_fp8 = false;
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0u; i < pd_cnt; ++i) {
        uint32_t ec = 0u;
        vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ec, NULL);
        VkExtensionProperties *exts = (VkExtensionProperties *)malloc(ec * sizeof(*exts));
        if (!exts) continue;
        vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ec, exts);
        bool has_cm = false, fp8 = false;
        for (uint32_t e = 0u; e < ec; ++e) {
            if (strcmp(exts[e].extensionName, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) == 0) has_cm = true;
            if (strcmp(exts[e].extensionName, "VK_EXT_shader_float8") == 0) fp8 = true;
        }
        free(exts);
        if (!has_cm) continue;

        uint32_t qc = 0u;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &qc, NULL);
        VkQueueFamilyProperties qp[16];
        if (qc > 16u) qc = 16u;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &qc, qp);
        for (uint32_t q = 0u; q < qc; ++q) {
            if (qp[q].queueFlags & VK_QUEUE_COMPUTE_BIT) {
                pd = pds[i]; comp_q = q; has_fp8 = fp8;
                vkGetPhysicalDeviceProperties(pd, &props);
                break;
            }
        }
        if (pd != VK_NULL_HANDLE) break;
    }
    if (pd == VK_NULL_HANDLE) { vkDestroyInstance(inst, NULL); dlclose(lib); return false; }

    snprintf(out->device_name, sizeof(out->device_name), "%s", props.deviceName);
    out->used_fp8 = has_fp8;

    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, comp_q, 1, &qprio };
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_feat = {0};
    cm_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
    cm_feat.cooperativeMatrix = VK_TRUE;
    VkPhysicalDeviceVulkan12Features vk12 = {0};
    vk12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    vk12.pNext = &cm_feat;
    vk12.shaderFloat16 = VK_TRUE;
    vk12.storageBuffer8BitAccess = VK_TRUE;
    vk12.vulkanMemoryModel = VK_TRUE;
    vk12.vulkanMemoryModelDeviceScope = VK_TRUE;

    const char *exts[2];
    uint32_t ext_n = 0u;
    exts[ext_n++] = VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
    if (has_fp8) exts[ext_n++] = "VK_EXT_shader_float8";
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &vk12, 0, 1, &qci, 0, NULL, ext_n, exts, NULL };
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
    LOAD_D(vkCmdDispatch);
    LOAD_D(vkCreateQueryPool); LOAD_D(vkDestroyQueryPool); LOAD_D(vkGetQueryPoolResults);
    LOAD_D(vkCmdResetQueryPool); LOAD_D(vkCmdWriteTimestamp);
#undef LOAD_D

    char spv_path[512];
    snprintf(spv_path, sizeof(spv_path), "%s/%s", spv_dir, has_fp8 ? "ntbc_decode_fp8.spv" : "ntbc_decode_fp16.spv");
    size_t spv_sz = 0;
    uint32_t *spv = ntbc_vk_read_spv(spv_path, &spv_sz);
    if (!spv) { vkDestroyDevice(dev, NULL); vkDestroyInstance(inst, NULL); dlclose(lib); return false; }

    VkShaderModule sm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, spv_sz, spv };
    vkCreateShaderModule(dev, &smci, NULL, &sm);
    free(spv);

    // Flatten latent pyramid & weights into 6 storage buffers.
    uint32_t level_off[4];
    size_t total_lat = 0u;
    for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
        level_off[l] = (uint32_t)total_lat;
        total_lat += (size_t)a->lw[l] * (size_t)a->lh[l] * (size_t)kNtbcLevelCh[l];
    }
    const size_t n_w = NTBC_IN_DIM * NTBC_HIDDEN_DIM + NTBC_HIDDEN_DIM * NTBC_HIDDEN_DIM * 2u + NTBC_HIDDEN_DIM * NTBC_OUT_DIM;
    const size_t n_b = NTBC_HIDDEN_DIM * 3u + NTBC_OUT_DIM;
    const size_t elem_sz = has_fp8 ? 1u : 2u;
    const uint32_t bx_full = a->width / 4u, by_full = a->height / 4u;
    const size_t out_bytes = (size_t)bx_full * by_full * sizeof(NTBCBlock16);

    VkDeviceSize sizes[6] = {
        total_lat * elem_sz, n_w * elem_sz, n_b * sizeof(uint16_t),
        out_bytes, out_bytes, out_bytes
    };
    VkBuffer bufs[6] = {0};
    VkDeviceMemory mems[6] = {0};
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkMemoryPropertyFlags host_fl = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;

    for (int i = 0; i < 6; ++i) {
        VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, sizes[i], VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
        vkCreateBuffer(dev, &bci, NULL, &bufs[i]);
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(dev, bufs[i], &mr);
        VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size, ntbc_vk_find_mem(&mp, mr.memoryTypeBits, host_fl) };
        vkAllocateMemory(dev, &mai, NULL, &mems[i]);
        vkBindBufferMemory(dev, bufs[i], mems[i], 0);
    }

    // Upload latents, weights, biases
    void *ptr = NULL;
    vkMapMemory(dev, mems[0], 0, sizes[0], 0, &ptr);
    if (has_fp8) {
        uint8_t *dst = (uint8_t *)ptr;
        for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
            size_t cnt = (size_t)a->lw[l] * a->lh[l] * kNtbcLevelCh[l];
            memcpy(dst + level_off[l], a->latents_fp8[l], cnt);
        }
    } else {
        uint16_t *dst = (uint16_t *)ptr;
        for (uint32_t l = 0u; l < NTBC_NUM_LEVELS; ++l) {
            size_t cnt = (size_t)a->lw[l] * a->lh[l] * kNtbcLevelCh[l];
            for (size_t i = 0u; i < cnt; ++i)
                dst[level_off[l] + i] = ntbc_f32_to_f16(ntbc_fp8_e4m3_to_f32(a->latents_fp8[l][i]));
        }
    }
    vkUnmapMemory(dev, mems[0]);

    vkMapMemory(dev, mems[1], 0, sizes[1], 0, &ptr);
    if (has_fp8) {
        memcpy(ptr, a->w_fp8.w0, n_w);
    } else {
        uint16_t *dst = (uint16_t *)ptr;
        const uint8_t *src = a->w_fp8.w0;
        for (size_t i = 0u; i < n_w; ++i) dst[i] = ntbc_f32_to_f16(ntbc_fp8_e4m3_to_f32(src[i]));
    }
    vkUnmapMemory(dev, mems[1]);

    vkMapMemory(dev, mems[2], 0, sizes[2], 0, &ptr);
    memcpy(ptr, a->w_fp8.b0, n_b * sizeof(uint16_t));
    vkUnmapMemory(dev, mems[2]);

    VkDescriptorSetLayoutBinding dslb[6];
    for (uint32_t i = 0u; i < 6u; ++i) {
        VkDescriptorSetLayoutBinding b = { i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
        dslb[i] = b;
    }
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 6, dslb };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);
    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &dps };
    VkDescriptorPool dp = VK_NULL_HANDLE;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(dev, &dsai, &ds);
    VkDescriptorBufferInfo dbi[6];
    VkWriteDescriptorSet wds[6];
    for (uint32_t i = 0u; i < 6u; ++i) {
        dbi[i].buffer = bufs[i]; dbi[i].offset = 0; dbi[i].range = sizes[i];
        VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, i, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi[i], NULL };
        wds[i] = w;
    }
    vkUpdateDescriptorSets(dev, 6, wds, 0, NULL);

    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(NTBCVkPushConsts) };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);
    VkPipelineShaderStageCreateInfo st = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm, "main", NULL };
    VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, NULL, 0, st, pl, VK_NULL_HANDLE, -1 };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult pr = vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, NULL, &pipe);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, comp_q, 0, &queue);
    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cmdpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, comp_q };
    vkCreateCommandPool(dev, &cmdpci, NULL, &cp);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(dev, &cbai, &cmd);
    VkQueryPool qp = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0 };
    vkCreateQueryPool(dev, &qpci, NULL, &qp);

    if (pr == VK_SUCCESS) {
        NTBCVkPushConsts pc;
        memset(&pc, 0, sizeof(pc));
        pc.tex_w = a->width; pc.tex_h = a->height;
        for (uint32_t l = 0u; l < 4u; ++l) {
            pc.level_w[l] = a->lw[l]; pc.level_h[l] = a->lh[l]; pc.level_off[l] = level_off[l];
        }
        uint32_t run_iters = iters > 0u ? iters : 1u;

        // Pass 1: full texture decode benchmark
        pc.tile_bx = bx_full; pc.tile_by = by_full;
        double sum_full = 0.0;
        for (uint32_t it = 0u; it < run_iters; ++it) {
            VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
            vkBeginCommandBuffer(cmd, &bi);
            vkCmdResetQueryPool(cmd, qp, 0, 2);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, pc.tile_bx, pc.tile_by, 1u);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL };
            double t0 = gdemo_now_ms();
            vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            vkQueueWaitIdle(queue);
            double wall = gdemo_now_ms() - t0;
            uint64_t ts[2] = {0, 0};
            if (vkGetQueryPoolResults(dev, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0])
                sum_full += (double)(ts[1] - ts[0]) * (double)props.limits.timestampPeriod * 1e-6;
            else
                sum_full += wall;
        }
        out->decode_full_ms = sum_full / (double)run_iters;

        // Read back full BCn blocks if requested
        if (out_bc7_alb) { vkMapMemory(dev, mems[3], 0, out_bytes, 0, &ptr); memcpy(out_bc7_alb, ptr, out_bytes); vkUnmapMemory(dev, mems[3]); }
        if (out_bc5_nrm) { vkMapMemory(dev, mems[4], 0, out_bytes, 0, &ptr); memcpy(out_bc5_nrm, ptr, out_bytes); vkUnmapMemory(dev, mems[4]); }
        if (out_bc7_orm) { vkMapMemory(dev, mems[5], 0, out_bytes, 0, &ptr); memcpy(out_bc7_orm, ptr, out_bytes); vkUnmapMemory(dev, mems[5]); }

        // Pass 2: 256x256 streaming virtual-texture page decode benchmark
        pc.tile_bx = (bx_full < 64u) ? bx_full : 64u;
        pc.tile_by = (by_full < 64u) ? by_full : 64u;
        double sum_tile = 0.0;
        for (uint32_t it = 0u; it < run_iters; ++it) {
            VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
            vkBeginCommandBuffer(cmd, &bi);
            vkCmdResetQueryPool(cmd, qp, 0, 2);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, pc.tile_bx, pc.tile_by, 1u);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL };
            double t0 = gdemo_now_ms();
            vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            vkQueueWaitIdle(queue);
            double wall = gdemo_now_ms() - t0;
            uint64_t ts[2] = {0, 0};
            if (vkGetQueryPoolResults(dev, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0])
                sum_tile += (double)(ts[1] - ts[0]) * (double)props.limits.timestampPeriod * 1e-6;
            else
                sum_tile += wall;
        }
        out->decode_tile256_ms = sum_tile / (double)run_iters;
        out->ran_gpu = true;
    }

    vkDestroyQueryPool(dev, qp, NULL);
    vkDestroyCommandPool(dev, cp, NULL);
    if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorPool(dev, dp, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    for (int i = 0; i < 6; ++i) { vkDestroyBuffer(dev, bufs[i], NULL); vkFreeMemory(dev, mems[i], NULL); }
    vkDestroyShaderModule(dev, sm, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    dlclose(lib);
    return out->ran_gpu;
}

#else
static inline bool ntbc_vulkan_decode(const NTBCAsset *a, const char *spv_dir,
                                      uint32_t iters,
                                      NTBCBlock16 *out_bc7_alb,
                                      NTBCBlock16 *out_bc5_nrm,
                                      NTBCBlock16 *out_bc7_orm,
                                      NTBCRunMetrics *out) {
    (void)a; (void)spv_dir; (void)iters; (void)out_bc7_alb; (void)out_bc5_nrm; (void)out_bc7_orm;
    memset(out, 0, sizeof(*out));
    return false;
}
#endif

#endif
