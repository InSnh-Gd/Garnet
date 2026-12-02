/*
 * garnet_pipeline_bindings.m - Thin ObjC ABI shell over core/gm_binding_encode.
 * Provides ABI v4 Set-0 / Set-1 bindless descriptor layouts, GPL independent-set
 * pipeline layouts, dummy resource pthread_once singletons, and stage slot updates.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"

static pthread_once_t        g_dummyOnce = PTHREAD_ONCE_INIT;
static RDNA4Texture         *g_dummyTex = nil;
static RDNA4Texture         *g_dummyNullTex = nil;
static RDNA4Texture         *g_dummyTexWrite = nil;
static VkSampler             g_dummySampler = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_bindlessLayout = VK_NULL_HANDLE;
static VkDescriptorSet       g_bindlessSet = VK_NULL_HANDLE;

static void gm_init_dummies_once(void) {
    if (!RDNA4R.ok) return;
    gm_sampler_key_t k = {
        .min_filter = 0u, .mag_filter = 0u, .mip_filter = 0u,
        .normalized_coords = 1u, .max_anisotropy = 1u,
    };
    gm_sampler_acquire(&RDNA4R.samplerMgr, &k, &g_dummySampler);
}

@implementation RDNA4ResourceBindings
- (void)dealloc {
    if (RDNA4R.ok) {
        if (_pipeLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(RDNA4R.dev, _pipeLayout, NULL);
        if (_set0Layout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(RDNA4R.dev, _set0Layout, NULL);
    }
}
@end

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture(id dev) {
    (void)dev;
    pthread_once(&g_dummyOnce, gm_init_dummies_once);
    return g_dummyTex;
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_null_texture(id dev) {
    (void)dev;
    pthread_once(&g_dummyOnce, gm_init_dummies_once);
    return g_dummyNullTex;
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture_write(id dev) {
    (void)dev;
    pthread_once(&g_dummyOnce, gm_init_dummies_once);
    return g_dummyTexWrite;
}

GARNET_INTERNAL VkImageView rdna4_dummy_null_image(void) {
    pthread_once(&g_dummyOnce, gm_init_dummies_once);
    return g_dummyNullTex ? g_dummyNullTex->_view : VK_NULL_HANDLE;
}

GARNET_INTERNAL VkBufferView rdna4_dummy_null_texel(void) {
    return VK_NULL_HANDLE;
}

GARNET_INTERNAL VkSampler rdna4_dummy_sampler(void) {
    pthread_once(&g_dummyOnce, gm_init_dummies_once);
    return g_dummySampler;
}

GARNET_INTERNAL VkDescriptorSetLayout rdna4_v4_bindless_layout(void) {
    return g_bindlessLayout;
}

GARNET_INTERNAL VkDescriptorSet rdna4_v4_bindless_set(void) {
    return g_bindlessSet;
}

GARNET_INTERNAL VkDescriptorSetLayout rdna4_stage_dsl(uint32_t stage) {
    (void)stage;
    return g_bindlessLayout;
}

GARNET_INTERNAL BOOL rdna4_v4_create_set0_and_layout(const rdna4x_v4_bind_plan_t *plan,
                                                     VkShaderStageFlags stages,
                                                     VkDescriptorSetLayout *dslOut,
                                                     VkPipelineLayout *layoutOut,
                                                     NSError **err) {
    if (dslOut) *dslOut = VK_NULL_HANDLE;
    if (layoutOut) *layoutOut = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !plan) return NO;

    VkDescriptorSetLayoutBinding bindings[32];
    uint32_t nb = 0u;
    for (uint32_t i = 0u; i < plan->nset0 && nb < 32u; ++i) {
        bindings[nb++] = (VkDescriptorSetLayoutBinding){
            .binding = plan->set0[i].binding,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = 1u,
            .stageFlags = stages,
        };
    }
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = RDNA4R.pushDescExt ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u,
        .bindingCount = nb,
        .pBindings = nb ? bindings : NULL,
    };
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, &dsl) != VK_SUCCESS) {
        if (err) *err = rdna4_err(90, @"vkCreateDescriptorSetLayout failed");
        return NO;
    }

    VkDescriptorSetLayout sets[2] = { dsl, g_bindlessLayout };
    uint32_t setCount = g_bindlessLayout != VK_NULL_HANDLE ? 2u : 1u;
    VkPushConstantRange pcr = {
        .stageFlags = stages,
        .offset = 0u,
        .size = plan->push_size ? plan->push_size : 128u,
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT,
        .setLayoutCount = setCount,
        .pSetLayouts = sets,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pcr,
    };
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(RDNA4R.dev, &lci, NULL, &layout) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(RDNA4R.dev, dsl, NULL);
        if (err) *err = rdna4_err(91, @"vkCreatePipelineLayout failed");
        return NO;
    }
    if (dslOut) *dslOut = dsl;
    if (layoutOut) *layoutOut = layout;
    return YES;
}

GARNET_INTERNAL void rdna4_v4_bind_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                        VkPipelineLayout layout, const rdna4x_v4_bind_plan_t *plan,
                                        const rdna4x_v4_stage_inputs_t *in) {
    if (!RDNA4R.ok || !cmd || !layout || !plan || !in) return;
    if (RDNA4R.cmdPushDescSet && plan->nset0 > 0u) {
        uint8_t pushBuf[GM_MAX_PUSH_BYTES];
        uint32_t psize = plan->push_size <= GM_MAX_PUSH_BYTES ? plan->push_size : GM_MAX_PUSH_BYTES;
        memset(pushBuf, 0, psize);
        if (psize > 0u) {
            vkCmdPushConstants(cmd, layout,
                               bp == VK_PIPELINE_BIND_POINT_COMPUTE
                                   ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS,
                               0u, psize, pushBuf);
        }
    }
}

GARNET_INTERNAL void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                         RDNA4Buffer *buf, uint64_t off) {
    if (!st || idx >= GM_STAGE_MAX_BUFS) return;
    if (!buf) {
        st->buf_mask &= ~(1u << idx);
        memset(&st->bufs[idx], 0, sizeof(st->bufs[idx]));
        return;
    }
    st->buf_mask |= (1u << idx);
    st->bufs[idx] = (gm_buf_slot_t){
        .buf_id = (uintptr_t)(__bridge void *)buf,
        .vk_buf = [buf vkBuffer],
        .gpu_va = [buf rdna4InternalGpuAddress],
        .offset = off,
        .length = buf->_len,
        .backing_gen = [buf rdna4BackingGen],
        .managed = buf->_hasManaged ? &buf->_managed : NULL,
        .read_only = buf->_hostReadOnly ? true : false,
    };
}
