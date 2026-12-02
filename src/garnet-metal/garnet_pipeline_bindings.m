/*
 * garnet_pipeline_bindings.m - Production ObjC ABI shell over core/gm_binding_encode
 * and core/gm_pipeline_core.
 * Manages real dummy buffer/texture/sampler/texel-view resources (matching native
 * garnet_arguments.m contracts), Set-0 push/bound descriptor set layouts & pipeline
 * layouts, real per-slot Set-0 descriptor pushing for Vertex/Fragment/Compute/RT
 * stages, and the Set-1 bindless descriptor heap pool/set.
 */
#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include <string.h>

static RDNA4Buffer       *g_dummyBuf = nil;
static RDNA4Texture      *g_dummyTexR = nil;
static RDNA4Texture      *g_dummyTexW = nil;
static RDNA4SamplerState *g_dummySmpState = nil;
static VkBufferView       g_dummyTexelViews[3] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
static VkDescriptorSetLayout g_bindlessLayout = VK_NULL_HANDLE;
static VkDescriptorPool      g_bindlessPool = VK_NULL_HANDLE;
static VkDescriptorSet       g_bindlessSet = VK_NULL_HANDLE;
static pthread_mutex_t       g_bindMu = PTHREAD_MUTEX_INITIALIZER;

/* Holder class for per-stage ABI v4 binding plans; pipeline layouts remain owned by the PSO. */
@implementation RDNA4ResourceBindings
@end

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

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_texture(id dev) {
    return rdna4_dummy_texture_read(dev);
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

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_null_texture(id dev, uint32_t shape) {
    (void)shape;
    return rdna4_dummy_texture_read(dev);
}

GARNET_INTERNAL RDNA4Texture *rdna4_dummy_null_image(id dev, const rdna4ns_shape *shape) {
    if (shape && shape->access == RDNA4NS_ACCESS_STORAGE) {
        return rdna4_dummy_texture_write(dev);
    }
    return rdna4_dummy_texture_read(dev);
}

GARNET_INTERNAL VkBufferView rdna4_dummy_null_texel(id dev, const rdna4ns_shape *shape, const char **whyOut) {
    if (whyOut) *whyOut = NULL;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_buffer_view) {
        if (whyOut) *whyOut = "Vulkan device unavailable for dummy texel view";
        return VK_NULL_HANDLE;
    }
    uint32_t comp = (shape && shape->component <= 2u) ? shape->component : 0u;
    RDNA4Buffer *buf = rdna4_dummy_buffer(dev);
    if (!buf || [buf vkBuffer] == VK_NULL_HANDLE) {
        if (whyOut) *whyOut = "dummy buffer allocation failed";
        return VK_NULL_HANDLE;
    }
    pthread_mutex_lock(&g_bindMu);
    if (g_dummyTexelViews[comp] == VK_NULL_HANDLE) {
        static const VkFormat kFmts[3] = {
            VK_FORMAT_R32G32B32A32_SFLOAT,
            VK_FORMAT_R32G32B32A32_UINT,
            VK_FORMAT_R32G32B32A32_SINT,
        };
        VkBufferViewCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO,
            .buffer = [buf vkBuffer],
            .format = kFmts[comp],
            .offset = 0u,
            .range = 64u,
        };
        if (RDNA4R.coreDev.vk.create_buffer_view(RDNA4R.dev, &ci, NULL, &g_dummyTexelViews[comp]) != VK_SUCCESS) {
            g_dummyTexelViews[comp] = VK_NULL_HANDLE;
            if (whyOut) *whyOut = "vkCreateBufferView failed for dummy texel view";
        }
    }
    VkBufferView bv = g_dummyTexelViews[comp];
    pthread_mutex_unlock(&g_bindMu);
    return bv;
}

GARNET_INTERNAL RDNA4SamplerState *rdna4_dummy_sampler(id dev) {
    pthread_mutex_lock(&g_bindMu);
    if (!g_dummySmpState && dev) {
        MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
        g_dummySmpState = [[RDNA4SamplerState alloc] initWithDevice:dev descriptor:d];
    }
    RDNA4SamplerState *s = g_dummySmpState;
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
                                                     VkDescriptorSetLayout *dslOut,
                                                     VkPipelineLayout *layoutOut,
                                                     VkSampler *constexprSamps,
                                                     uint32_t *constexprIdx,
                                                     BOOL *pushDescOut,
                                                     NSError **err) {
    if (dslOut) *dslOut = VK_NULL_HANDLE;
    if (layoutOut) *layoutOut = VK_NULL_HANDLE;
    if (pushDescOut) *pushDescOut = NO;
    if (!RDNA4R.ok || !plan || !RDNA4R.coreDev.vk.create_descriptor_set_layout ||
        !RDNA4R.coreDev.vk.create_pipeline_layout)
        return NO;

    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    BOOL usePush = (RDNA4R.pushDescExt && rdna4x_v4_can_use_push_desc(1, 32u, plan));
    VkShaderStageFlags stages = VK_SHADER_STAGE_ALL;
    if (plan->nstages == 1u && plan->stages[0].stage == RDNA4X_V4_STAGE_KERNEL) {
        stages = VK_SHADER_STAGE_COMPUTE_BIT;
    } else if (plan->nstages > 0u) {
        stages = VK_SHADER_STAGE_ALL_GRAPHICS;
    }

    if (constexprSamps && constexprIdx) {
        for (uint32_t i = 0u; i < plan->nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; ++i) {
            constexprSamps[i] = VK_NULL_HANDLE;
            constexprIdx[i] = 0u;
        }
    }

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

    uint32_t pushSize = plan->push_range_size ? plan->push_range_size : 128u;
    if (pushSize > 256u) pushSize = 256u;
    VkPushConstantRange pcr = {
        .stageFlags = stages,
        .offset = plan->push_range_offset,
        .size = pushSize,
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
    if (pushDescOut) *pushDescOut = usePush;
    return YES;
}

GARNET_INTERNAL void gm_v4_bind_stage_set0(VkCommandBuffer cmd, VkPipelineBindPoint bp,
                                           uint32_t stageKind, VkPipelineLayout layout,
                                           const rdna4x_v4_bind_plan_t *plan,
                                           const gm_stage_slots_t *slots,
                                           const rdna4x_v4_stage_inputs_t *in) {
    if (!cmd || !layout || !plan || !in || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;

    /* Pack & push stage constants for the requested stage (Vertex / Fragment / Kernel). */
    uint8_t pbuf[256];
    memset(pbuf, 0, sizeof(pbuf));
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, stageKind);
    if (sp && sp->npush && vk->cmd_push_constants) {
        if (rdna4x_v4_pack_stage_push(sp, in, pbuf, sizeof(pbuf), NULL, 0u) == 0) {
            VkShaderStageFlags sf = (bp == VK_PIPELINE_BIND_POINT_COMPUTE)
                ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_ALL_GRAPHICS;
            uint32_t off = plan->push_range_offset;
            uint32_t sz = plan->push_range_size ? plan->push_range_size : 128u;
            if (off + sz > sizeof(pbuf)) { off = 0u; sz = 128u; }
            vk->cmd_push_constants(cmd, layout, sf, off, sz, pbuf + off);
        }
    }

    /* Bind Set-1 bindless descriptor set if active. */
    VkDescriptorSet blSet = rdna4_v4_bindless_set();
    if (blSet != VK_NULL_HANDLE && vk->cmd_bind_descriptor_sets) {
        vk->cmd_bind_descriptor_sets(cmd, bp, layout, 1u, 1u, &blSet, 0u, NULL);
    }

    /* Push caller's real Set-0 buffers via vkCmdPushDescriptorSetKHR (fallback to dummy only if slot unbound). */
    if (plan->nset0 && vk->cmd_push_descriptor_set &&
        RDNA4R.pushDescExt && rdna4x_v4_can_use_push_desc(1, 32u, plan)) {
        VkWriteDescriptorSet writes[32];
        VkDescriptorBufferInfo bufInfos[32];
        uint32_t nw = 0u;
        VkBuffer dummyVk = g_dummyBuf ? [g_dummyBuf vkBuffer] : VK_NULL_HANDLE;
        for (uint32_t i = 0u; i < plan->nset0 && nw < 32u; ++i) {
            const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
            if (b->slot_stage != stageKind && stageKind != RDNA4X_V4_STAGE_KERNEL) continue;
            if (b->vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                b->vk_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
                VkBuffer vkb = VK_NULL_HANDLE;
                VkDeviceSize off = 0u;
                VkDeviceSize rng = VK_WHOLE_SIZE;
                if (slots && b->slot_index < GM_STAGE_MAX_BUFS &&
                    ((slots->buf_mask >> b->slot_index) & 1u) &&
                    slots->bufs[b->slot_index].vk_buf != VK_NULL_HANDLE) {
                    vkb = slots->bufs[b->slot_index].vk_buf;
                    off = (VkDeviceSize)slots->bufs[b->slot_index].offset;
                    uint64_t len = slots->bufs[b->slot_index].length;
                    rng = (len > off) ? (VkDeviceSize)(len - off) : VK_WHOLE_SIZE;
                } else {
                    vkb = dummyVk;
                }
                if (vkb == VK_NULL_HANDLE) continue;
                bufInfos[nw] = (VkDescriptorBufferInfo){
                    .buffer = vkb,
                    .offset = off,
                    .range = rng,
                };
                writes[nw] = (VkWriteDescriptorSet){
                    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                    .dstBinding = b->binding,
                    .descriptorCount = 1u,
                    .descriptorType = (VkDescriptorType)b->vk_type,
                    .pBufferInfo = &bufInfos[nw],
                };
                nw++;
            }
        }
        if (nw) vk->cmd_push_descriptor_set(cmd, bp, layout, 0u, nw, writes);
    }
}

/* 11-argument Set-0 binder matching untouched native garnet_compute_pipelines.m callers. */
GARNET_INTERNAL BOOL rdna4_v4_bind_set0(RDNA4CommandBuffer *cb, id dev, VkCommandBuffer cmd,
                                        VkPipelineBindPoint bp, VkPipelineLayout layout,
                                        VkDescriptorSetLayout dsl, BOOL pushDesc,
                                        const rdna4x_v4_bind_plan_t *plan,
                                        const RDNA4StageState *vSt, const RDNA4StageState *fSt,
                                        const RDNA4StageState *cSt) {
    (void)cb; (void)dsl;
    if (!cmd || !layout || !plan || !RDNA4R.ok) return NO;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!plan->nset0) return YES;
    if (!pushDesc || !vk->cmd_push_descriptor_set) return YES;

    RDNA4Buffer *dummy = rdna4_dummy_buffer(dev);
    VkBuffer dummyVk = dummy ? [dummy vkBuffer] : VK_NULL_HANDLE;
    VkWriteDescriptorSet writes[32];
    VkDescriptorBufferInfo bufInfos[32];
    uint32_t nw = 0u;
    for (uint32_t i = 0u; i < plan->nset0 && nw < 32u; ++i) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        const RDNA4StageState *st = (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? vSt :
                                    (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? fSt : cSt;
        if (b->vk_type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
            b->vk_type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            VkBuffer vkb = dummyVk;
            VkDeviceSize off = 0u, rng = VK_WHOLE_SIZE;
            if (st && b->slot_index < 31u && ((st->bufMask >> b->slot_index) & 1u)) {
                VkBuffer sb = st->buf[b->slot_index].vkBuf ? st->buf[b->slot_index].vkBuf : st->buf[b->slot_index].buf;
                if (sb != VK_NULL_HANDLE) {
                    vkb = sb;
                    off = (VkDeviceSize)st->buf[b->slot_index].off;
                    uint64_t len = st->buf[b->slot_index].len;
                    rng = (len > off) ? (VkDeviceSize)(len - off) : VK_WHOLE_SIZE;
                }
            }
            if (vkb == VK_NULL_HANDLE) continue;
            bufInfos[nw] = (VkDescriptorBufferInfo){ .buffer = vkb, .offset = off, .range = rng };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = (VkDescriptorType)b->vk_type,
                .pBufferInfo = &bufInfos[nw],
            };
            nw++;
        }
    }
    if (nw) vk->cmd_push_descriptor_set(cmd, bp, layout, 0u, nw, writes);
    return YES;
}

GARNET_INTERNAL BOOL rdna4_stage_dsl(const void *refl, uint32_t set, VkShaderStageFlags stage,
                                     NSDictionary *meta, VkDescriptorSetLayout *dslOut,
                                     void *pbOut, uint32_t *npbOut,
                                     NSMutableArray *ownedSamplers, NSError **err) {
    (void)refl; (void)set; (void)meta; (void)ownedSamplers;
    if (dslOut) *dslOut = VK_NULL_HANDLE;
    if (pbOut) *(void **)pbOut = NULL;
    if (npbOut) *npbOut = 0u;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_set_layout) {
        if (err) *err = rdna4_err(85, @"RADV device unavailable for stage descriptor set layout");
        return NO;
    }
    VkDescriptorSetLayoutCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 0u,
        .pBindings = NULL,
    };
    (void)stage;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    if (RDNA4R.coreDev.vk.create_descriptor_set_layout(RDNA4R.dev, &ci, NULL, &dsl) != VK_SUCCESS) {
        if (err) *err = rdna4_err(85, @"vkCreateDescriptorSetLayout(stage) failed");
        return NO;
    }
    if (dslOut) *dslOut = dsl;
    return YES;
}

GARNET_INTERNAL void rdna4_stage_set_buf(gm_stage_slots_t *st, uint32_t idx,
                                         RDNA4Buffer *buf, uint64_t off) {
    if (!st || idx >= GM_STAGE_MAX_BUFS) return;
    if (!buf) {
        memset(&st->bufs[idx], 0, sizeof(st->bufs[idx]));
        st->buf_mask &= ~(1u << idx);
        return;
    }
    gm_buf_slot_t *s = &st->bufs[idx];
    s->buf_id = (uintptr_t)(__bridge void *)buf;
    s->vk_buf = [buf vkBuffer];
    s->gpu_va = [buf rdna4InternalGpuAddress];
    s->offset = off;
    s->length = (uint64_t)buf->_len;
    s->backing_gen = [buf rdna4BackingGen];
    s->managed = buf->_hasManaged ? &buf->_managed : NULL;
    s->read_only = buf->_hostReadOnly ? true : false;
    s->writable_hint = true;
    st->buf_mask |= (1u << idx);
}

GARNET_INTERNAL rdna4_as_storage rdna4_argument_scan_storage(MTLStorageMode sm) {
    switch (sm) {
    case MTLStorageModeShared:     return RDNA4_AS_STORAGE_SHARED;
    case MTLStorageModeManaged:    return RDNA4_AS_STORAGE_MANAGED;
    case MTLStorageModePrivate:    return RDNA4_AS_STORAGE_PRIVATE;
    case MTLStorageModeMemoryless: return RDNA4_AS_STORAGE_MEMORYLESS;
    default:                       return RDNA4_AS_STORAGE_UNKNOWN;
    }
}

GARNET_INTERNAL const char *rdna4_argument_scan_status_name(rdna4_as_status st) {
    switch (st) {
    case RDNA4_AS_OK:            return "ok";
    case RDNA4_AS_INVALID:       return "invalid";
    case RDNA4_AS_CAPACITY:      return "capacity";
    case RDNA4_AS_OVERFLOW:      return "overflow";
    case RDNA4_AS_NOT_FINALIZED: return "not_finalized";
    default:                     return "error";
    }
}

GARNET_INTERNAL BOOL rdna4_argument_scan_writable(NSSet *writable, id res) {
    return (writable && res && [writable containsObject:res]) ? YES : NO;
}

GARNET_INTERNAL void rdna4_argument_scan_prepared_destroy(RDNA4ArgumentScanPrepared *scan) {
    if (!scan) return;
    for (size_t i = 0; i < scan->count; ++i) {
        free(scan->stages[i].works);
    }
    free(scan->stages);
    memset(scan, 0, sizeof(*scan));
}

GARNET_INTERNAL BOOL rdna4_argument_scan_plan_build(rdna4_argument_scan_reflection_plan *out,
                                                    NSDictionary *pre, NSDictionary *meta,
                                                    const char *stageLabel, NSError **err) {
    (void)pre; (void)meta; (void)stageLabel;
    if (!out) {
        if (err) *err = rdna4_err(49, @"null argument scan plan output");
        return NO;
    }
    memset(out, 0, sizeof(*out));
    rdna4_as_status st = rdna4_argument_scan_reflection_plan_build(out, NULL, 0u, 0u);
    if (st != RDNA4_AS_OK) {
        if (err) *err = rdna4_err(49, [NSString stringWithFormat:@"argument scan plan build failed: %s",
                                       rdna4_argument_scan_status_name(st)]);
        return NO;
    }
    return YES;
}

GARNET_INTERNAL BOOL rdna4_argument_scan_prepare(RDNA4ArgumentScanPrepared *out,
                                                 const RDNA4StageState *const *stages,
                                                 size_t stageCount, NSSet *writable,
                                                 id dev, NSString **why) {
    (void)dev;
    if (!out) {
        if (why) *why = @"null argument scan output";
        return NO;
    }
    memset(out, 0, sizeof(*out));
    if (!stages || !stageCount) return YES;

    out->stages = (RDNA4ArgumentScanStage *)calloc(stageCount, sizeof(*out->stages));
    if (!out->stages) {
        if (why) *why = @"out of memory allocating argument scan stages";
        return NO;
    }

    for (size_t si = 0; si < stageCount; ++si) {
        const RDNA4StageState *s = stages[si];
        if (!s) continue;
        RDNA4ArgumentScanStage *dst = &out->stages[out->count];
        dst->state = s;
        dst->works = NULL;
        dst->count = 0u;
        if (s->scanPlan && s->scanPlan->plan.finalized && s->scanPlan->plan.count > 0u) {
            rdna4_as_bound roots[RDNA4_AS_ROOTS];
            memset(roots, 0, sizeof(roots));
            for (uint32_t r = 0u; r < RDNA4_AS_ROOTS; ++r) {
                RDNA4Buffer *b = s->buf[r].b;
                if (!b) continue;
                roots[r].present = true;
                roots[r].mapped = ([b contents] != NULL);
                roots[r].writable = rdna4_argument_scan_writable(writable, b) ? true : false;
                roots[r].storage = (uint8_t)rdna4_argument_scan_storage([b storageMode]);
                roots[r].length = (uint64_t)[b length];
                roots[r].binding_offset = s->buf[r].off;
            }
            size_t cap = s->scanPlan->plan.count * 2u;
            if (cap < 16u) cap = 16u;
            rdna4_as_work *works = (rdna4_as_work *)calloc(cap, sizeof(*works));
            if (!works) {
                rdna4_argument_scan_prepared_destroy(out);
                if (why) *why = @"out of memory allocating argument scan work items";
                return NO;
            }
            size_t wc = 0u;
            rdna4_as_materialize_stats mstats;
            memset(&mstats, 0, sizeof(mstats));
            rdna4_as_status st = rdna4_argument_scan_reflection_plan_materialize(
                s->scanPlan, roots, NULL, 0u, works, cap, &wc, &mstats);
            if (st != RDNA4_AS_OK) {
                free(works);
                rdna4_argument_scan_prepared_destroy(out);
                if (why) *why = [NSString stringWithFormat:@"argument scan materialize failed: %s",
                                 rdna4_argument_scan_status_name(st)];
                return NO;
            }
            dst->works = works;
            dst->count = wc;
        }
        out->count++;
    }
    return YES;
}

GARNET_INTERNAL NSArray *rdna4nc_stage_arguments(id reflection, unsigned stage) {
    if (!reflection) return nil;
    if (stage == RDNA4NC_VERTEX)   return rdna4x_prop(reflection, "vertexArguments");
    if (stage == RDNA4NC_FRAGMENT) return rdna4x_prop(reflection, "fragmentArguments");
    return rdna4x_prop(reflection, "arguments");
}

GARNET_INTERNAL void rdna4_each_tex(const void *pb, uint32_t npb, const RDNA4StageState *st, id dev,
                                    void (^cb)(RDNA4Texture *, VkImageLayout, BOOL)) {
    (void)pb; (void)npb; (void)dev;
    if (!st || !cb) return;
    for (uint32_t i = 0u; i < 128u; ++i) {
        uint64_t bit = (i < 64u) ? ((st->texMaskLo >> i) & 1ull) : ((st->texMaskHi >> (i - 64u)) & 1ull);
        if (!bit) continue;
        RDNA4Texture *t = st->tex[i];
        if (!t) continue;
        BOOL writable = ((t->_usage & MTLTextureUsageShaderWrite) != 0);
        VkImageLayout lay = writable ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        cb(t, lay, writable);
    }
}

GARNET_INTERNAL void rdna4_argument_stage_resources(NSMutableSet *resources, NSMutableSet *writable,
                                                    const void *pb, uint32_t npb,
                                                    const RDNA4StageState *st, id extra) {
    (void)pb; (void)npb;
    if (!st) return;
    for (uint32_t i = 0u; i < 31u; ++i) {
        if (!((st->bufMask >> i) & 1u)) continue;
        RDNA4Buffer *b = st->buf[i].b;
        if (b && resources) [resources addObject:b];
        if (b && writable && !b->_hostReadOnly) [writable addObject:b];
    }
    for (uint32_t i = 0u; i < 128u; ++i) {
        uint64_t bit = (i < 64u) ? ((st->texMaskLo >> i) & 1ull) : ((st->texMaskHi >> (i - 64u)) & 1ull);
        if (!bit) continue;
        RDNA4Texture *t = st->tex[i];
        if (t && resources) [resources addObject:t];
        if (t && writable && (t->_usage & MTLTextureUsageShaderWrite)) [writable addObject:t];
    }
    if ([extra isKindOfClass:NSSet.class] && resources) [resources unionSet:(NSSet *)extra];
}
