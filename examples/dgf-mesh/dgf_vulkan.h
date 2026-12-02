#ifndef DGF_VULKAN_H
#define DGF_VULKAN_H

#include <stdbool.h>
#include <stdint.h>
#include "dgf_block_pure.h"
#include "../common/garnet_demo_common.h"

typedef struct {
    bool   ran_gpu;
    double gpu_ms_per_frame;
    double decode_upload_ms;
    char   device_name[256];
} DGFRunMetrics;

#ifdef GARNET_DEMO_ENABLE_VULKAN

#define VK_NO_PROTOTYPES
#ifdef __APPLE__
#define VK_USE_PLATFORM_METAL_EXT
#endif
#include <vulkan/vulkan.h>
#include <dlfcn.h>

typedef struct {
    float    mvp[16];
    float    frustum_planes[24];
    uint32_t num_blocks;
    uint32_t show_clusters;
    uint32_t pad0;
    uint32_t pad1;
} DGFVkPushConsts;

static inline void dgf_extract_frustum_planes(const float m[16], float planes[24]) {
    // Gribb-Hartmann plane extraction from column-major MVP matrix.
    const float rows[4][4] = {
        { m[0], m[4], m[8],  m[12] },
        { m[1], m[5], m[9],  m[13] },
        { m[2], m[6], m[10], m[14] },
        { m[3], m[7], m[11], m[15] },
    };
    float p[6][4];
    for (int i = 0; i < 4; ++i) {
        p[0][i] = rows[3][i] + rows[0][i]; // left
        p[1][i] = rows[3][i] - rows[0][i]; // right
        p[2][i] = rows[3][i] + rows[1][i]; // bottom
        p[3][i] = rows[3][i] - rows[1][i]; // top
        p[4][i] = rows[2][i];              // near [0,1]
        p[5][i] = rows[3][i] - rows[2][i]; // far
    }
    for (int j = 0; j < 6; ++j) {
        float l = sqrtf(p[j][0] * p[j][0] + p[j][1] * p[j][1] + p[j][2] * p[j][2]);
        float inv = (l > 1e-8f) ? (1.0f / l) : 1.0f;
        for (int i = 0; i < 4; ++i) planes[j * 4 + i] = p[j][i] * inv;
    }
}

static inline uint32_t *dgf_vk_read_spv(const char *path, size_t *out_bytes) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz <= 0 || (sz & 3) != 0) { fclose(f); return NULL; }
    rewind(f);
    uint32_t *buf = (uint32_t *)malloc((size_t)sz);
    if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf); fclose(f); return NULL;
    }
    fclose(f);
    *out_bytes = (size_t)sz;
    return buf;
}

static inline uint32_t dgf_vk_find_mem(const VkPhysicalDeviceMemoryProperties *mp,
                                       uint32_t type_bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0u; i < mp->memoryTypeCount; ++i) {
        if ((type_bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & req) == req)
            return i;
    }
    return UINT32_MAX;
}

static inline void *dgf_vk_open_loader(void) {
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

// Runs Vulkan 1.4 VK_EXT_mesh_shader offscreen benchmark over the encoded 128B DGF blocks.
// Returns true if executed on a live Vulkan 1.4 mesh-shader GPU, false if unavailable (caller falls back to CPU ref).
static inline bool dgf_vulkan_run_headless(const DGFEncodedMesh *enc, const char *spv_dir,
                                           uint32_t width, uint32_t height, uint32_t frames,
                                           bool show_clusters, const char *dump_ppm,
                                           DGFRunMetrics *out) {
    memset(out, 0, sizeof(*out));
    void *lib = dgf_vk_open_loader();
    if (!lib) return false;

    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr =
        (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!vkGetInstanceProcAddr) { dlclose(lib); return false; }

#define LOAD_GLOBAL(fn) PFN_##fn fn = (PFN_##fn)vkGetInstanceProcAddr(VK_NULL_HANDLE, #fn); if (!fn) { dlclose(lib); return false; }
    LOAD_GLOBAL(vkCreateInstance);
#undef LOAD_GLOBAL

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "dgf-mesh", 1, "garnet-examples", 1, VK_API_VERSION_1_4 };
    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL };
    VkInstance inst = VK_NULL_HANDLE;
    if (vkCreateInstance(&ici, NULL, &inst) != VK_SUCCESS) { dlclose(lib); return false; }

#define LOAD_INST(fn) PFN_##fn fn = (PFN_##fn)vkGetInstanceProcAddr(inst, #fn)
    LOAD_INST(vkDestroyInstance);
    LOAD_INST(vkEnumeratePhysicalDevices);
    LOAD_INST(vkGetPhysicalDeviceProperties);
    LOAD_INST(vkGetPhysicalDeviceMemoryProperties);
    LOAD_INST(vkGetPhysicalDeviceQueueFamilyProperties);
    LOAD_INST(vkEnumerateDeviceExtensionProperties);
    LOAD_INST(vkCreateDevice);
    LOAD_INST(vkGetDeviceProcAddr);
#undef LOAD_INST

    uint32_t pd_cnt = 0u;
    vkEnumeratePhysicalDevices(inst, &pd_cnt, NULL);
    if (pd_cnt == 0u) { vkDestroyInstance(inst, NULL); dlclose(lib); return false; }
    VkPhysicalDevice pds[8];
    if (pd_cnt > 8u) pd_cnt = 8u;
    vkEnumeratePhysicalDevices(inst, &pd_cnt, pds);

    VkPhysicalDevice pd = VK_NULL_HANDLE;
    uint32_t gfx_q = UINT32_MAX;
    VkPhysicalDeviceProperties props;
    for (uint32_t i = 0u; i < pd_cnt; ++i) {
        uint32_t ext_cnt = 0u;
        vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ext_cnt, NULL);
        VkExtensionProperties *exts = (VkExtensionProperties *)malloc(ext_cnt * sizeof(*exts));
        if (!exts) continue;
        vkEnumerateDeviceExtensionProperties(pds[i], NULL, &ext_cnt, exts);
        bool has_mesh = false;
        for (uint32_t e = 0u; e < ext_cnt; ++e)
            if (strcmp(exts[e].extensionName, VK_EXT_MESH_SHADER_EXTENSION_NAME) == 0) has_mesh = true;
        free(exts);
        if (!has_mesh) continue;

        uint32_t qcnt = 0u;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &qcnt, NULL);
        VkQueueFamilyProperties qprops[16];
        if (qcnt > 16u) qcnt = 16u;
        vkGetPhysicalDeviceQueueFamilyProperties(pds[i], &qcnt, qprops);
        for (uint32_t q = 0u; q < qcnt; ++q) {
            if (qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
                pd = pds[i];
                gfx_q = q;
                vkGetPhysicalDeviceProperties(pd, &props);
                break;
            }
        }
        if (pd != VK_NULL_HANDLE) break;
    }
    if (pd == VK_NULL_HANDLE) { vkDestroyInstance(inst, NULL); dlclose(lib); return false; }

    snprintf(out->device_name, sizeof(out->device_name), "%s", props.deviceName);
    float qprio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, NULL, 0, gfx_q, 1, &qprio };
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh_feat = {0};
    mesh_feat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT;
    mesh_feat.taskShader = VK_TRUE;
    mesh_feat.meshShader = VK_TRUE;
    VkPhysicalDeviceVulkan13Features vk13 = {0};
    vk13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    vk13.pNext = &mesh_feat;
    vk13.dynamicRendering = VK_TRUE;
    vk13.synchronization2 = VK_TRUE;
    const char *dev_exts[] = { VK_EXT_MESH_SHADER_EXTENSION_NAME };
    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &vk13, 0, 1, &qci, 0, NULL, 1, dev_exts, NULL };
    VkDevice dev = VK_NULL_HANDLE;
    if (vkCreateDevice(pd, &dci, NULL, &dev) != VK_SUCCESS) {
        vkDestroyInstance(inst, NULL); dlclose(lib); return false;
    }

#define LOAD_DEV(fn) PFN_##fn fn = (PFN_##fn)vkGetDeviceProcAddr(dev, #fn)
    LOAD_DEV(vkDestroyDevice);
    LOAD_DEV(vkGetDeviceQueue);
    LOAD_DEV(vkCreateBuffer); LOAD_DEV(vkDestroyBuffer); LOAD_DEV(vkGetBufferMemoryRequirements); LOAD_DEV(vkBindBufferMemory);
    LOAD_DEV(vkCreateImage); LOAD_DEV(vkDestroyImage); LOAD_DEV(vkGetImageMemoryRequirements); LOAD_DEV(vkBindImageMemory);
    LOAD_DEV(vkCreateImageView); LOAD_DEV(vkDestroyImageView);
    LOAD_DEV(vkAllocateMemory); LOAD_DEV(vkFreeMemory); LOAD_DEV(vkMapMemory); LOAD_DEV(vkUnmapMemory);
    LOAD_DEV(vkCreateShaderModule); LOAD_DEV(vkDestroyShaderModule);
    LOAD_DEV(vkCreateDescriptorSetLayout); LOAD_DEV(vkDestroyDescriptorSetLayout);
    LOAD_DEV(vkCreateDescriptorPool); LOAD_DEV(vkDestroyDescriptorPool);
    LOAD_DEV(vkAllocateDescriptorSets); LOAD_DEV(vkUpdateDescriptorSets);
    LOAD_DEV(vkCreatePipelineLayout); LOAD_DEV(vkDestroyPipelineLayout);
    LOAD_DEV(vkCreateGraphicsPipelines); LOAD_DEV(vkDestroyPipeline);
    LOAD_DEV(vkCreateCommandPool); LOAD_DEV(vkDestroyCommandPool);
    LOAD_DEV(vkAllocateCommandBuffers); LOAD_DEV(vkBeginCommandBuffer); LOAD_DEV(vkEndCommandBuffer);
    LOAD_DEV(vkQueueSubmit); LOAD_DEV(vkQueueWaitIdle);
    LOAD_DEV(vkCmdBeginRendering); LOAD_DEV(vkCmdEndRendering);
    LOAD_DEV(vkCmdBindPipeline); LOAD_DEV(vkCmdBindDescriptorSets); LOAD_DEV(vkCmdPushConstants);
    LOAD_DEV(vkCmdSetViewport); LOAD_DEV(vkCmdSetScissor);
    LOAD_DEV(vkCmdDrawMeshTasksEXT);
    LOAD_DEV(vkCmdPipelineBarrier2); LOAD_DEV(vkCmdCopyImageToBuffer);
    LOAD_DEV(vkCreateQueryPool); LOAD_DEV(vkDestroyQueryPool); LOAD_DEV(vkGetQueryPoolResults);
    LOAD_DEV(vkCmdResetQueryPool); LOAD_DEV(vkCmdWriteTimestamp);
#undef LOAD_DEV

    char p_task[512], p_mesh[512], p_frag[512];
    snprintf(p_task, sizeof(p_task), "%s/dgf_task.spv", spv_dir);
    snprintf(p_mesh, sizeof(p_mesh), "%s/dgf_mesh.spv", spv_dir);
    snprintf(p_frag, sizeof(p_frag), "%s/dgf_frag.spv", spv_dir);
    size_t sz_task = 0, sz_mesh = 0, sz_frag = 0;
    uint32_t *spv_task = dgf_vk_read_spv(p_task, &sz_task);
    uint32_t *spv_mesh = dgf_vk_read_spv(p_mesh, &sz_mesh);
    uint32_t *spv_frag = dgf_vk_read_spv(p_frag, &sz_frag);
    if (!spv_task || !spv_mesh || !spv_frag || !vkCmdDrawMeshTasksEXT) {
        free(spv_task); free(spv_mesh); free(spv_frag);
        vkDestroyDevice(dev, NULL); vkDestroyInstance(inst, NULL); dlclose(lib);
        return false;
    }

    VkShaderModule sm_task = VK_NULL_HANDLE, sm_mesh = VK_NULL_HANDLE, sm_frag = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, NULL, 0, sz_task, spv_task };
    vkCreateShaderModule(dev, &smci, NULL, &sm_task);
    smci.codeSize = sz_mesh; smci.pCode = spv_mesh;
    vkCreateShaderModule(dev, &smci, NULL, &sm_mesh);
    smci.codeSize = sz_frag; smci.pCode = spv_frag;
    vkCreateShaderModule(dev, &smci, NULL, &sm_frag);
    free(spv_task); free(spv_mesh); free(spv_frag);

    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, gfx_q, 0, &queue);

    // Upload 128B blocks and cluster bounds to HOST_VISIBLE buffers (simple zero-staging path).
    double t_up0 = gdemo_now_ms();
    VkDeviceSize blk_bytes = (VkDeviceSize)enc->num_blocks * sizeof(DGFBlock);
    VkDeviceSize bnd_bytes = (VkDeviceSize)enc->num_blocks * sizeof(DGFBlockBounds);
    VkDeviceSize rb_bytes = (VkDeviceSize)width * (VkDeviceSize)height * 4u;

    VkBuffer b_blk = VK_NULL_HANDLE, b_bnd = VK_NULL_HANDLE, b_rb = VK_NULL_HANDLE;
    VkDeviceMemory m_blk = VK_NULL_HANDLE, m_bnd = VK_NULL_HANDLE, m_rb = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, NULL, 0, blk_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL };
    vkCreateBuffer(dev, &bci, NULL, &b_blk);
    bci.size = bnd_bytes; vkCreateBuffer(dev, &bci, NULL, &b_bnd);
    bci.size = rb_bytes; bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; vkCreateBuffer(dev, &bci, NULL, &b_rb);

    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, 0, 0 };
    VkMemoryPropertyFlags host_fl = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    vkGetBufferMemoryRequirements(dev, b_blk, &mr);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = dgf_vk_find_mem(&mp, mr.memoryTypeBits, host_fl);
    vkAllocateMemory(dev, &mai, NULL, &m_blk); vkBindBufferMemory(dev, b_blk, m_blk, 0);
    void *ptr = NULL; vkMapMemory(dev, m_blk, 0, blk_bytes, 0, &ptr); memcpy(ptr, enc->blocks, blk_bytes); vkUnmapMemory(dev, m_blk);

    vkGetBufferMemoryRequirements(dev, b_bnd, &mr);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = dgf_vk_find_mem(&mp, mr.memoryTypeBits, host_fl);
    vkAllocateMemory(dev, &mai, NULL, &m_bnd); vkBindBufferMemory(dev, b_bnd, m_bnd, 0);
    vkMapMemory(dev, m_bnd, 0, bnd_bytes, 0, &ptr); memcpy(ptr, enc->bounds, bnd_bytes); vkUnmapMemory(dev, m_bnd);

    vkGetBufferMemoryRequirements(dev, b_rb, &mr);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = dgf_vk_find_mem(&mp, mr.memoryTypeBits, host_fl);
    vkAllocateMemory(dev, &mai, NULL, &m_rb); vkBindBufferMemory(dev, b_rb, m_rb, 0);
    out->decode_upload_ms = gdemo_now_ms() - t_up0;

    // Offscreen RGBA8 color + D32 depth targets.
    VkImage img_col = VK_NULL_HANDLE, img_dep = VK_NULL_HANDLE;
    VkDeviceMemory m_col = VK_NULL_HANDLE, m_dep = VK_NULL_HANDLE;
    VkImageCreateInfo imci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, 0, VK_IMAGE_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM,
        { width, height, 1 }, 1, 1, VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_TILING_OPTIMAL,
        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    vkCreateImage(dev, &imci, NULL, &img_col);
    vkGetImageMemoryRequirements(dev, img_col, &mr);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = dgf_vk_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    vkAllocateMemory(dev, &mai, NULL, &m_col); vkBindImageMemory(dev, img_col, m_col, 0);

    imci.format = VK_FORMAT_D32_SFLOAT; imci.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    vkCreateImage(dev, &imci, NULL, &img_dep);
    vkGetImageMemoryRequirements(dev, img_dep, &mr);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = dgf_vk_find_mem(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    vkAllocateMemory(dev, &mai, NULL, &m_dep); vkBindImageMemory(dev, img_dep, m_dep, 0);

    VkImageView iv_col = VK_NULL_HANDLE, iv_dep = VK_NULL_HANDLE;
    VkImageViewCreateInfo ivci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, NULL, 0, img_col, VK_IMAGE_VIEW_TYPE_2D,
        VK_FORMAT_R8G8B8A8_UNORM, {0,0,0,0}, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
    vkCreateImageView(dev, &ivci, NULL, &iv_col);
    ivci.image = img_dep; ivci.format = VK_FORMAT_D32_SFLOAT; ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    vkCreateImageView(dev, &ivci, NULL, &iv_dep);

    // Descriptors + Pipeline
    VkDescriptorSetLayoutBinding dslb[2] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_MESH_BIT_EXT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_TASK_BIT_EXT, NULL }
    };
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, NULL, 0, 2, dslb };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    vkCreateDescriptorSetLayout(dev, &dslci, NULL, &dsl);

    VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, NULL, 0, 1, 1, &dps };
    VkDescriptorPool dp = VK_NULL_HANDLE;
    vkCreateDescriptorPool(dev, &dpci, NULL, &dp);
    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, NULL, dp, 1, &dsl };
    VkDescriptorSet ds = VK_NULL_HANDLE;
    vkAllocateDescriptorSets(dev, &dsai, &ds);
    VkDescriptorBufferInfo dbi[2] = { { b_blk, 0, blk_bytes }, { b_bnd, 0, bnd_bytes } };
    VkWriteDescriptorSet wds[2] = {
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi[0], NULL },
        { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, NULL, ds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, NULL, &dbi[1], NULL }
    };
    vkUpdateDescriptorSets(dev, 2, wds, 0, NULL);

    VkPushConstantRange pcr = { VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DGFVkPushConsts) };
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, NULL, 0, 1, &dsl, 1, &pcr };
    VkPipelineLayout pl = VK_NULL_HANDLE;
    vkCreatePipelineLayout(dev, &plci, NULL, &pl);

    VkPipelineShaderStageCreateInfo stages[3] = {
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_TASK_BIT_EXT, sm_task, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_MESH_BIT_EXT, sm_mesh, "main", NULL },
        { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, NULL, 0, VK_SHADER_STAGE_FRAGMENT_BIT, sm_frag, "main", NULL }
    };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, NULL, 0, 1, NULL, 1, NULL };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_FALSE, VK_POLYGON_MODE_FILL, VK_CULL_MODE_NONE, VK_FRONT_FACE_COUNTER_CLOCKWISE, VK_FALSE, 0, 0, 0, 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, NULL, 0, VK_SAMPLE_COUNT_1_BIT, VK_FALSE, 0, NULL, VK_FALSE, VK_FALSE };
    VkPipelineDepthStencilStateCreateInfo dss = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, NULL, 0, VK_TRUE, VK_TRUE, VK_COMPARE_OP_LESS, VK_FALSE, VK_FALSE, {0}, {0}, 0, 1 };
    VkPipelineColorBlendAttachmentState cba = { VK_FALSE, 0, 0, 0, 0, 0, 0, 0xf };
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, NULL, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba, {0,0,0,0} };
    VkDynamicState dyn_s[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, NULL, 0, 2, dyn_s };
    VkFormat col_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo prci = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, NULL, 0, 1, &col_fmt, VK_FORMAT_D32_SFLOAT, VK_FORMAT_UNDEFINED };
    VkGraphicsPipelineCreateInfo gpci = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &prci, 0, 3, stages, NULL, NULL, NULL, &vp, &rs, &ms, &dss, &cb, &dyn, pl, VK_NULL_HANDLE, 0, VK_NULL_HANDLE, -1 };
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult pr = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpci, NULL, &pipe);

    VkCommandPool cp = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, gfx_q };
    vkCreateCommandPool(dev, &cpci, NULL, &cp);
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, cp, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    vkAllocateCommandBuffers(dev, &cbai, &cmd);

    VkQueryPool qp = VK_NULL_HANDLE;
    VkQueryPoolCreateInfo qpci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, NULL, 0, VK_QUERY_TYPE_TIMESTAMP, 2, 0 };
    vkCreateQueryPool(dev, &qpci, NULL, &qp);

    if (pr == VK_SUCCESS) {
        GDemoMat4 proj = gdemo_mat4_perspective(0.85f, (float)width / (float)height, 0.05f, 100.0f);
        GDemoMat4 view = gdemo_mat4_lookat(gdemo_v3(2.2f, 1.4f, 2.2f), gdemo_v3(0, 0, 0), gdemo_v3(0, 1, 0));
        GDemoMat4 mvp = gdemo_mat4_mul(proj, view);
        DGFVkPushConsts pc;
        memcpy(pc.mvp, mvp.m, sizeof(pc.mvp));
        dgf_extract_frustum_planes(pc.mvp, pc.frustum_planes);
        pc.num_blocks = enc->num_blocks;
        pc.show_clusters = show_clusters ? 1u : 0u;
        pc.pad0 = pc.pad1 = 0u;

        double total_ms = 0.0;
        uint32_t run_frames = frames > 0u ? frames : 1u;
        for (uint32_t f = 0u; f < run_frames; ++f) {
            VkCommandBufferBeginInfo cbbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
            vkBeginCommandBuffer(cmd, &cbbi);
            vkCmdResetQueryPool(cmd, qp, 0, 2);

            VkImageMemoryBarrier2 b_init[2] = {
                { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img_col, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } },
                { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img_dep, { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 } }
            };
            VkDependencyInfo dep = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 2, b_init };
            vkCmdPipelineBarrier2(cmd, &dep);

            VkRenderingAttachmentInfo col_att = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, iv_col, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_STORE, { .color = { .float32 = { 0.06f, 0.07f, 0.10f, 1.0f } } } };
            VkRenderingAttachmentInfo dep_att = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, NULL, iv_dep, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, 0, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED, VK_ATTACHMENT_LOAD_OP_CLEAR, VK_ATTACHMENT_STORE_OP_DONT_CARE, { .depthStencil = { 1.0f, 0 } } };
            VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO, NULL, 0, { {0,0}, {width, height} }, 1, 0, 1, &col_att, &dep_att, NULL };

            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
            vkCmdBeginRendering(cmd, &ri);
            VkViewport viewport = { 0, 0, (float)width, (float)height, 0.0f, 1.0f };
            VkRect2D scissor = { {0,0}, {width, height} };
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
            vkCmdPushConstants(cmd, pl, pcr.stageFlags, 0, sizeof(pc), &pc);
            uint32_t task_groups = (enc->num_blocks + 31u) / 32u;
            vkCmdDrawMeshTasksEXT(cmd, task_groups, 1u, 1u);
            vkCmdEndRendering(cmd);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);

            if (dump_ppm && f + 1u == run_frames) {
                VkImageMemoryBarrier2 b_cp = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, NULL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img_col, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 } };
                VkDependencyInfo dep2 = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO, NULL, 0, 0, NULL, 0, NULL, 1, &b_cp };
                vkCmdPipelineBarrier2(cmd, &dep2);
                VkBufferImageCopy bic = { 0, 0, 0, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, {0,0,0}, {width, height, 1} };
                vkCmdCopyImageToBuffer(cmd, img_col, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, b_rb, 1, &bic);
            }
            vkEndCommandBuffer(cmd);
            VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL, 0, NULL, NULL, 1, &cmd, 0, NULL };
            double t0 = gdemo_now_ms();
            vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
            vkQueueWaitIdle(queue);
            double wall_ms = gdemo_now_ms() - t0;

            uint64_t ts[2] = { 0, 0 };
            if (vkGetQueryPoolResults(dev, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && ts[1] > ts[0]) {
                total_ms += (double)(ts[1] - ts[0]) * (double)props.limits.timestampPeriod * 1e-6;
            } else {
                total_ms += wall_ms;
            }
        }
        out->ran_gpu = true;
        out->gpu_ms_per_frame = total_ms / (double)run_frames;

        if (dump_ppm) {
            uint8_t *rgba = NULL;
            if (vkMapMemory(dev, m_rb, 0, rb_bytes, 0, (void **)&rgba) == VK_SUCCESS) {
                uint8_t *rgb = (uint8_t *)malloc((size_t)width * height * 3u);
                if (rgb) {
                    for (size_t i = 0; i < (size_t)width * height; ++i) {
                        rgb[3 * i + 0] = rgba[4 * i + 0];
                        rgb[3 * i + 1] = rgba[4 * i + 1];
                        rgb[3 * i + 2] = rgba[4 * i + 2];
                    }
                    gdemo_write_ppm(dump_ppm, width, height, rgb);
                    free(rgb);
                }
                vkUnmapMemory(dev, m_rb);
            }
        }
    }

    vkDestroyQueryPool(dev, qp, NULL);
    vkDestroyCommandPool(dev, cp, NULL);
    if (pipe != VK_NULL_HANDLE) vkDestroyPipeline(dev, pipe, NULL);
    vkDestroyPipelineLayout(dev, pl, NULL);
    vkDestroyDescriptorPool(dev, dp, NULL);
    vkDestroyDescriptorSetLayout(dev, dsl, NULL);
    vkDestroyImageView(dev, iv_col, NULL); vkDestroyImageView(dev, iv_dep, NULL);
    vkDestroyImage(dev, img_col, NULL); vkDestroyImage(dev, img_dep, NULL);
    vkFreeMemory(dev, m_col, NULL); vkFreeMemory(dev, m_dep, NULL);
    vkDestroyBuffer(dev, b_blk, NULL); vkDestroyBuffer(dev, b_bnd, NULL); vkDestroyBuffer(dev, b_rb, NULL);
    vkFreeMemory(dev, m_blk, NULL); vkFreeMemory(dev, m_bnd, NULL); vkFreeMemory(dev, m_rb, NULL);
    vkDestroyShaderModule(dev, sm_task, NULL); vkDestroyShaderModule(dev, sm_mesh, NULL); vkDestroyShaderModule(dev, sm_frag, NULL);
    vkDestroyDevice(dev, NULL);
    vkDestroyInstance(inst, NULL);
    dlclose(lib);
    return out->ran_gpu;
}

#else
static inline bool dgf_vulkan_run_headless(const DGFEncodedMesh *enc, const char *spv_dir,
                                           uint32_t width, uint32_t height, uint32_t frames,
                                           bool show_clusters, const char *dump_ppm,
                                           DGFRunMetrics *out) {
    (void)enc; (void)spv_dir; (void)width; (void)height; (void)frames; (void)show_clusters; (void)dump_ppm;
    memset(out, 0, sizeof(*out));
    return false;
}
#endif

#endif
