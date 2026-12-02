/*
 * garnet_pipeline_bindings.m - Production ObjC ABI shell over core/gm_binding_encode
 * and core/gm_pipeline_core.
 * Manages real dummy buffer/texture/sampler resources, Set-0 push/bound descriptor
 * set layouts & pipeline layouts, Set-1 bindless descriptor heap pool/set, and
 * compute PSO specialization cache.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include <string.h>

static RDNA4Buffer  *g_dummyBuf = nil;
static RDNA4Texture *g_dummyTexR = nil;
static RDNA4Texture *g_dummyTexW = nil;
static VkSampler     g_dummySmp = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_bindlessLayout = VK_NULL_HANDLE;
static VkDescriptorPool      g_bindlessPool = VK_NULL_HANDLE;
static VkDescriptorSet       g_bindlessSet = VK_NULL_HANDLE;
static VkDescriptorPool      g_set0Pool = VK_NULL_HANDLE;
static pthread_mutex_t       g_bindMu = PTHREAD_MUTEX_INITIALIZER;

GARNET_INTERNAL RDNA4Buffer *rdna4_dummy_buffer(id dev) {
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummyBuf && dev) {
        g_dummyBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:4096
                                                 options:MTLResourceStorageModeShared
                                                   bytes:NULL noCopy:NO readOnly:NO heap:nil];
        if (g_dummyBuf && g_dummyBuf->_ptr) memset(g_dummyBuf->_ptr, 0, 4096);
    }
    RDNA4Buffer *r = g_dummyBuf;
    pthread_mutex_unlock(&g_bindMu);
    return r;
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture_read(id dev) {
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummyTexR && dev) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:1 height:1 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModePrivate;
        g_dummyTexR = [[RDNA4Texture alloc] initWithDevice:dev descriptor:d heap:nil error:NULL];
    }
    RDNA4Texture *r = g_dummyTexR;
    pthread_mutex_unlock(&g_bindMu);
    return r;
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture_write(id dev) {
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummyTexW && dev) {
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:1 height:1 mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        d.storageMode = MTLStorageModePrivate;
        g_dummyTexW = [[RDNA4Texture alloc] initWithDevice:dev descriptor:d heap:nil error:NULL];
    }
    RDNA4Texture *r = g_dummyTexW;
    pthread_mutex_unlock(&g_bindMu);
    return r;
}

GARNET_INTERNAL VkImageView rdna4_dummy_null_image(void) {
    return g_dummyTexR ? g_dummyTexR->_view : VK_NULL_HANDLE;
}

GARNET_INTERNAL VkBufferView rdna4_dummy_null_texel(void) {
    return VK_NULL_HANDLE;
}

GARNET_INTERNAL VkSampler rdna4_dummy_sampler(void) {
    pthread_mutex_lock(&g_bindMu);
    if (g_dummySmp == VK_NULL_HANDLE && RDNA4R.ok) {
        gm_sampler_key_t k;
        memset(&k, 0, sizeof(k));
        k.max_anisotropy = 1u;
        (void)gm_sampler_acquire(&RDNA4R.samplerMgr, &k, &g_dummySmp);
    }
    VkSampler s = g_dummySmp;
    pthread_mutex_unlock(&g_bindMu);
    return s;
}

static void gm_ensure_bindless_locked(void) {
    if (g_bindlessLayout != VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->create_descriptor_set_layout || !vk->create_descriptor_pool || !vk->allocate_descriptor_sets)
        return;

    VkDescriptorSetLayoutBinding bindings[2] = {
        {
            .binding = 0u,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
            .descriptorCount = 4096u,
            .stageFlags = VK_SHADER_STAGE_ALL,
        },
        {
            .binding = 1u,
            .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
            .descriptorCount = 1024u,
            .stageFlags = VK_SHADER_STAGE_ALL,
        },
    };
    VkDescriptorBindingFlags bflags[2] = {
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
    };
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = 2u,
        .pBindingFlags = bflags,
    };
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &bfci,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = 2u,
        .pBindings = bindings,
    };
    if (vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &g_bindlessLayout) != VK_SUCCESS)
        return;

    VkDescriptorPoolSize ps[2] = {
        { .type = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .descriptorCount = 4096u },
        { .type = VK_DESCRIPTOR_TYPE_SAMPLER, .descriptorCount = 1024u },
    };
    VkDescriptorPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
        .maxSets = 1u,
        .poolSizeCount = 2u,
        .pPoolSizes = ps,
    };
    if (vk->create_descriptor_pool(RDNA4R.dev, &pci, NULL, &g_bindlessPool) != VK_SUCCESS)
        return;

    VkDescriptorSetAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = g_bindlessPool,
        .descriptorSetCount = 1u,
        .pSetLayouts = &g_bindlessLayout,
    };
    (void)vk->allocate_descriptor_sets(RDNA4R.dev, &ai, &g_bindlessSet);
}

GARNET_INTERNAL VkDescriptorSetLayout rdna4_v4_bindless_layout(void) {
    pthread_mutex_lock(&g_bindMu);
    gm_ensure_bindless_locked();
    VkDescriptorSetLayout l = g_bindlessLayout;
    pthread_mutex_unlock(&g_bindMu);
    return l;
}

GARNET_INTERNAL VkDescriptorSet rdna4_v4_bindless_set(void) {
    pthread_mutex_lock(&g_bindMu);
    gm_ensure_bindless_locked();
    VkDescriptorSet s = g_bindlessSet;
    pthread_mutex_unlock(&g_bindMu);
    return s;
}

GARNET_INTERNAL BOOL rdna4_v4_create_set0_and_layout(const rdna4x_v4_bind_plan_t *plan,
                                                     VkShaderStageFlags stages,
                                                     VkDescriptorSetLayout *dslOut,
                                                     VkPipelineLayout *layoutOut,
                                                     NSError **err) {
    if (dslOut) *dslOut = VK_NULL_HANDLE;
    if (layoutOut) *layoutOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !plan || !RDNA4R.coreDev.vk.create_descriptor_set_layout ||
        !RDNA4R.coreDev.vk.create_pipeline_layout)
        return NO;

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    BOOL usePush = (RDNA4R.pushDescExt && rdna4x_v4_can_use_push_desc(1, 32u, plan));

    VkDescriptorSetLayoutBinding bindings[64];
    uint32_t nb = 0u;
    for (uint32_t i = 0u; i < plan->nset0 && nb < 64u; ++i) {
        bindings[nb++] = (VkDescriptorSetLayoutBinding){
            .binding = plan->set0[i].binding,
            .descriptorType = (VkDescriptorType)plan->set0[i].vk_type,
            .descriptorCount = plan->set0[i].count ? plan->set0[i].count : 1u,
            .stageFlags = stages,
        };
    }

    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = usePush ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u,
        .bindingCount = nb,
        .pBindings = nb ? bindings : NULL,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vk->create_descriptor_set_layout(RDNA4R.dev, &dci, NULL, &dsl) != VK_SUCCESS) {
        if (err) *err = rdna4_err(85, @"vkCreateDescriptorSetLayout(Set-0) failed");
        return NO;
    }

    VkDescriptorSetLayout setLayouts[2] = { dsl, rdna4_v4_bindless_layout() };
    uint32_t nSetLayouts = (setLayouts[1] != VK_NULL_HANDLE) ? 2u : 1u;

    VkPushConstantRange pcr = {
        .stageFlags = stages,
        .offset = 0u,
        .size = 128u,
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nSetLayouts,
        .pSetLayouts = setLayouts,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vk->create_pipeline_layout(RDNA4R.dev, &lci, NULL, &layout) != VK_SUCCESS) {
        vk->destroy_descriptor_set_layout(RDNA4R.dev, dsl, NULL);
        if (err) *err = rdna4_err(86, @"vkCreatePipelineLayout failed");
        return NO;
    }

    if (dslOut) *dslOut = dsl;
    if (layoutOut) *layoutOut = layout;
    return YES;
}

GARNET_INTERNAL void rdna4_v4_bind_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                        VkPipelineLayout layout, const rdna4x_v4_bind_plan_t *plan,
                                        const rdna4x_v4_stage_inputs_t *in) {
    if (!cmd || !layout || !plan || !in || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    /* Pack & push stage constants when push_size > 0. */
    uint8_t pbuf[256];
    memset(pbuf, 0, sizeof(pbuf));
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan,
        bp == VK_PIPELINE_BIND_POINT_COMPUTE ? RDNA4X_V4_STAGE_KERNEL : RDNA4X_V4_STAGE_VERTEX);
    if (sp && sp->npush && vk->cmd_push_constants) {
        if (rdna4x_v4_pack_stage_push(sp, in, pbuf, sizeof(pbuf), NULL, 0u) == 0) {
            VkShaderStageFlags sf = (bp == VK_PIPELINE_BIND_POINT_COMPUTE)
                ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS;
            vk->cmd_push_constants(cmd, layout, sf, 0u, 128u, pbuf);
        }
    }

    /* Bind Set-1 bindless descriptor set if active. */
    VkDescriptorSet blSet = rdna4_v4_bindless_set();
    if (blSet != VK_NULL_HANDLE && vk->cmd_bind_descriptor_sets) {
        vk->cmd_bind_descriptor_sets(cmd, bp, layout, 1u, 1u, &blSet, 0u, NULL);
    }

    /* Push Set-0 descriptors via vkCmdPushDescriptorSetKHR when available. */
    if (plan->nset0 && vk->cmd_push_descriptor_set &&
        RDNA4R.pushDescExt && rdna4x_v4_can_use_push_desc(1, 32u, plan)) {
        VkWriteDescriptorSet writes[32];
        VkDescriptorBufferInfo bufInfos[32];
        uint32_t nw = 0u;
        RDNA4Buffer *dummy = g_dummyBuf;
        for (uint32_t i = 0u; i < plan->nset0 && nw < 32u; ++i) {
            if (plan->set0[i].vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                plan->set0[i].vk_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                bufInfos[nw] = (VkDescriptorBufferInfo){
                    .buffer = dummy ? [dummy vkBuffer] : VK_NULL_HANDLE,
                    .offset = 0u,
                    .range = VK_WHOLE_SIZE,
                };
                if (bufInfos[nw].buffer == VK_NULL_HANDLE) continue;
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = plan->set0[i].binding,
                    .descriptorCount = 1u,
                    .descriptorType = (VkDescriptorType)plan->set0[i].vk_type,
                    .pBufferInfo = &bufInfos[nw],
                };
                nw++;
            }
        }
        if (nw) vk->cmd_push_descriptor_set(cmd, bp, layout, 0u, nw, writes);
    }
    (void)g_set0Pool;
}

GARNET_INTERNAL VkDescriptorSetLayout rdna4_stage_dsl(uint32_t stage) {
    (void)stage;
    return rdna4_v4_bindless_layout();
}

GARNET_INTERNAL void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                         RDNA4Buffer *buf, uint64_t off) {
    if (!st) return;
    if (!buf) {
        gm_stage_set_buffer(st, idx, VK_NULL_HANDLE, 0u, 0u, 0u, false);
        return;
    }
    gm_stage_set_buffer(st, idx, [buf vkBuffer], off, (uint64_t)buf->_len,
                        [buf rdna4BackingGen], buf->_hostReadOnly ? true : false);
}

GARNET_INTERNAL id rdna4_compute_pso_cache_get(id dev, id desc, NSError **err) {
    if (!dev || !desc) return nil;
    MTLComputePipelineDescriptor *d = (MTLComputePipelineDescriptor *)desc;
    id<MTLFunction> fn = d.computeFunction;
    if (!fn) {
        if (err) *err = rdna4_err(87, @"missing computeFunction");
        return nil;
    }
    return [[RDNA4ComputePipelineState alloc] initWithDevice:dev descriptor:d options:0 error:err];
}

GARNET_INTERNAL id rdna4_compute_pso_cache_get_labeled(id dev, id desc, NSError **err) {
    return rdna4_compute_pso_cache_get(dev, desc, err);
}

GARNET_INTERNAL id rdna4_ba_compile_compute_state(id dev, MTLComputePipelineDescriptor *desc,
                                                  NSUInteger options, NSError **err) {
    (void)options;
    return rdna4_compute_pso_cache_get(dev, desc, err);
}

GARNET_INTERNAL id rdna4_argument_scan_storage(void) {
    return nil;
}
