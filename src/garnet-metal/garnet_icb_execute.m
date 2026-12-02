// garnet_icb_execute.m - GarnetMetal modular compilation unit: indirect command execution on encoders.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#ifdef GARNET_METAL_INTERNAL_H
#include "garnet_icb_expand.h"
#endif
#include "garnet_icb_internal.h"

#ifndef RDNA4_ICB_EXECUTE_INC
#define RDNA4_ICB_EXECUTE_INC

#if defined(VK_VERSION_1_0) && defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME)

@interface RDNA4DGCExecutionSet : NSObject {
@public
    VkDevice _dev;
    VkIndirectExecutionSetEXT _ies;
    uint64_t _hash;
    uint32_t _count;
    VkPipeline *_pipes;
}
@end

@implementation RDNA4DGCExecutionSet
- (void)dealloc {
    if (_ies && _dev == RDNA4R.dev && RDNA4R.ok && RDNA4R.vkDestroyIndirectExecutionSetEXT)
        RDNA4R.vkDestroyIndirectExecutionSetEXT(_dev, _ies, NULL);
    free(_pipes);
}
@end

@interface RDNA4DGCCommandsLayout : NSObject {
@public
    VkDevice _dev;
    VkIndirectCommandsLayoutEXT _icl;
    VkPipelineLayout _pl;
    VkShaderStageFlags _stages;
    VkIndirectCommandsLayoutUsageFlagsEXT _usage;
    uint32_t _stride;
    uint32_t _tokenSig;
    uint32_t _pcOffset;
    uint32_t _pcSize;
}
@end

@implementation RDNA4DGCCommandsLayout
- (void)dealloc {
    if (_icl && _dev == RDNA4R.dev && RDNA4R.ok && RDNA4R.vkDestroyIndirectCommandsLayoutEXT)
        RDNA4R.vkDestroyIndirectCommandsLayoutEXT(_dev, _icl, NULL);
}
@end

@interface RDNA4DGCPreprocessBuffer : NSObject {
@public
    VkDevice _dev;
    VkBuffer _buf;
    VkDeviceMemory _mem;
    VkDeviceAddress _va;
    VkDeviceSize _size;
}
@end

@implementation RDNA4DGCPreprocessBuffer
- (void)dealloc {
    if (_dev == RDNA4R.dev && RDNA4R.ok) {
        if (_buf) vkDestroyBuffer(_dev, _buf, NULL);
        if (_mem) vkFreeMemory(_dev, _mem, NULL);
    }
}
@end

static void rdna4_dgc_preprocess_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_COMMAND_PREPROCESS_WRITE_BIT_EXT,
        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_COMMAND_PREPROCESS_READ_BIT_EXT,
    };
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMMAND_PREPROCESS_BIT_EXT,
                         VK_PIPELINE_STAGE_COMMAND_PREPROCESS_BIT_EXT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
}

static BOOL rdna4_icb_get_dgc_packer(BOOL isCompute, VkDescriptorSetLayout *outDsl,
                                     VkPipelineLayout *outPl, VkPipeline *outPipe) {
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static VkDevice dev[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    static VkDescriptorSetLayout dsl[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    static VkPipelineLayout pl[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    static VkPipeline pipe[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    const int idx = isCompute ? 0 : 1;
    const uint32_t nbnd = isCompute ? 7u : 8u;
    if (!RDNA4R.ok) return NO;
    pthread_mutex_lock(&mu);
    if (dev[idx] != RDNA4R.dev) {
        if (dev[idx]) {
            if (pipe[idx]) vkDestroyPipeline(dev[idx], pipe[idx], NULL);
            if (pl[idx]) vkDestroyPipelineLayout(dev[idx], pl[idx], NULL);
            if (dsl[idx]) vkDestroyDescriptorSetLayout(dev[idx], dsl[idx], NULL);
        }
        dev[idx] = RDNA4R.dev;
        dsl[idx] = VK_NULL_HANDLE; pl[idx] = VK_NULL_HANDLE; pipe[idx] = VK_NULL_HANDLE;
    }
    if (!pipe[idx]) {
        VkShaderModule sm = VK_NULL_HANDLE;
        uint32_t *words = NULL; size_t nwords = 0;
        BOOL ok = NO;
        do {
            VkDescriptorSetLayoutBinding bnd[8];
            for (uint32_t i = 0; i < nbnd; i++)
                bnd[i] = (VkDescriptorSetLayoutBinding){ i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL };
            VkDescriptorSetLayoutCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = nbnd, .pBindings = bnd };
            if (vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, &dsl[idx]) != VK_SUCCESS) break;
            VkPipelineLayoutCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &dsl[idx] };
            if (vkCreatePipelineLayout(RDNA4R.dev, &pci, NULL, &pl[idx]) != VK_SUCCESS) break;
            int emitted = isCompute ? rdna4_icb_emit_compute_dgc_pack_spv(&words, &nwords)
                                    : rdna4_icb_emit_render_dgc_pack_spv(&words, &nwords);
            if (!emitted) break;
            NSError *spvErr = nil;
            sm = rdna4_spv_module(words, nwords * 4u, isCompute ? "icb-compute-dgc-pack" : "icb-render-dgc-pack", &spvErr);
            free(words); words = NULL;
            if (!sm) break;
            VkComputePipelineCreateInfo cpi = {
                .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                           .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = sm, .pName = "main" },
                .layout = pl[idx],
            };
            if (vkCreateComputePipelines(RDNA4R.dev, RDNA4R.pc, 1, &cpi, NULL, &pipe[idx]) != VK_SUCCESS) break;
            ok = YES;
        } while (0);
        if (words) free(words);
        if (sm) vkDestroyShaderModule(RDNA4R.dev, sm, NULL);
        if (!ok) {
            if (pipe[idx]) { vkDestroyPipeline(RDNA4R.dev, pipe[idx], NULL); pipe[idx] = VK_NULL_HANDLE; }
            if (pl[idx]) { vkDestroyPipelineLayout(RDNA4R.dev, pl[idx], NULL); pl[idx] = VK_NULL_HANDLE; }
            if (dsl[idx]) { vkDestroyDescriptorSetLayout(RDNA4R.dev, dsl[idx], NULL); dsl[idx] = VK_NULL_HANDLE; }
            pthread_mutex_unlock(&mu);
            return NO;
        }
    }
    *outDsl = dsl[idx]; *outPl = pl[idx]; *outPipe = pipe[idx];
    pthread_mutex_unlock(&mu);
    return YES;
}

/* Reuses cached VkIndirectExecutionSetEXT when the compute pipeline list is unchanged.
 * Evicted entries are retained by in-flight command buffers via rdna4RetainEncoded:. */
static RDNA4DGCExecutionSet *rdna4_dgc_get_ies(const VkPipeline *pipes, uint32_t count) {
    if (!pipes || !count || !RDNA4R.dgcComputeIesOn ||
        !RDNA4R.vkCreateIndirectExecutionSetEXT || !RDNA4R.vkUpdateIndirectExecutionSetPipelineEXT)
        return nil;
    uint64_t *rawHandles = (uint64_t *)calloc(count, sizeof(uint64_t));
    if (!rawHandles) return nil;
    for (uint32_t i = 0; i < count; i++) rawHandles[i] = (uint64_t)(uintptr_t)pipes[i];
    uint64_t hash = garnet_dgc_pipeline_set_hash(rawHandles, count);
    free(rawHandles);

    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static RDNA4DGCExecutionSet *cache[16];
    static uint32_t nextEvict = 0;

    pthread_mutex_lock(&mu);
    for (uint32_t i = 0; i < 16u; i++) {
        RDNA4DGCExecutionSet *e = cache[i];
        if (e && e->_dev == RDNA4R.dev && e->_hash == hash && e->_count == count &&
            memcmp(e->_pipes, pipes, count * sizeof(VkPipeline)) == 0) {
            pthread_mutex_unlock(&mu);
            return e;
        }
    }
    pthread_mutex_unlock(&mu);

    VkIndirectExecutionSetPipelineInfoEXT pinfo = {
        .sType = VK_STRUCTURE_TYPE_INDIRECT_EXECUTION_SET_PIPELINE_INFO_EXT,
        .initialPipeline = pipes[0],
        .maxPipelineCount = count,
    };
    VkIndirectExecutionSetCreateInfoEXT ci = {
        .sType = VK_STRUCTURE_TYPE_INDIRECT_EXECUTION_SET_CREATE_INFO_EXT,
        .type = VK_INDIRECT_EXECUTION_SET_INFO_TYPE_PIPELINES_EXT,
        .info.pPipelineInfo = &pinfo,
    };
    VkIndirectExecutionSetEXT ies = VK_NULL_HANDLE;
    if (RDNA4R.vkCreateIndirectExecutionSetEXT(RDNA4R.dev, &ci, NULL, &ies) != VK_SUCCESS || !ies)
        return nil;

    if (count > 1u) {
        VkWriteIndirectExecutionSetPipelineEXT *writes =
            (VkWriteIndirectExecutionSetPipelineEXT *)calloc(count - 1u, sizeof(*writes));
        if (!writes) {
            RDNA4R.vkDestroyIndirectExecutionSetEXT(RDNA4R.dev, ies, NULL);
            return nil;
        }
        for (uint32_t i = 1u; i < count; i++) {
            writes[i - 1u] = (VkWriteIndirectExecutionSetPipelineEXT){
                .sType = VK_STRUCTURE_TYPE_WRITE_INDIRECT_EXECUTION_SET_PIPELINE_EXT,
                .index = i,
                .pipeline = pipes[i],
            };
        }
        RDNA4R.vkUpdateIndirectExecutionSetPipelineEXT(RDNA4R.dev, ies, count - 1u, writes);
        free(writes);
    }

    RDNA4DGCExecutionSet *obj = [RDNA4DGCExecutionSet new];
    VkPipeline *copy = (VkPipeline *)malloc(count * sizeof(VkPipeline));
    if (!obj || !copy) {
        free(copy);
        RDNA4R.vkDestroyIndirectExecutionSetEXT(RDNA4R.dev, ies, NULL);
        return nil;
    }
    memcpy(copy, pipes, count * sizeof(VkPipeline));
    obj->_dev = RDNA4R.dev;
    obj->_ies = ies;
    obj->_hash = hash;
    obj->_count = count;
    obj->_pipes = copy;

    pthread_mutex_lock(&mu);
    cache[nextEvict++ & 15u] = obj;
    pthread_mutex_unlock(&mu);
    return obj;
}

static RDNA4DGCCommandsLayout *rdna4_dgc_get_icl(VkPipelineLayout pl,
                                                 VkShaderStageFlags stages,
                                                 VkIndirectCommandsLayoutUsageFlagsEXT usage,
                                                 uint32_t stride,
                                                 uint32_t tokenSig,
                                                 uint32_t pcOffset,
                                                 uint32_t pcSize,
                                                 uint32_t tokenCount,
                                                 const VkIndirectCommandsLayoutTokenEXT *tokens) {
    if (!RDNA4R.dgcOn || !RDNA4R.vkCreateIndirectCommandsLayoutEXT || !tokens || !tokenCount)
        return nil;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static RDNA4DGCCommandsLayout *cache[32];
    static uint32_t nextEvict = 0;

    pthread_mutex_lock(&mu);
    for (uint32_t i = 0; i < 32u; i++) {
        RDNA4DGCCommandsLayout *e = cache[i];
        if (e && e->_dev == RDNA4R.dev && e->_pl == pl && e->_stages == stages &&
            e->_usage == usage && e->_stride == stride && e->_tokenSig == tokenSig &&
            e->_pcOffset == pcOffset && e->_pcSize == pcSize) {
            pthread_mutex_unlock(&mu);
            return e;
        }
    }
    pthread_mutex_unlock(&mu);

    VkIndirectCommandsLayoutCreateInfoEXT ci = {
        .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_CREATE_INFO_EXT,
        .flags = usage,
        .shaderStages = stages,
        .indirectStride = stride,
        .pipelineLayout = pl,
        .tokenCount = tokenCount,
        .pTokens = tokens,
    };
    VkIndirectCommandsLayoutEXT icl = VK_NULL_HANDLE;
    if (RDNA4R.vkCreateIndirectCommandsLayoutEXT(RDNA4R.dev, &ci, NULL, &icl) != VK_SUCCESS || !icl)
        return nil;

    RDNA4DGCCommandsLayout *obj = [RDNA4DGCCommandsLayout new];
    if (!obj) {
        RDNA4R.vkDestroyIndirectCommandsLayoutEXT(RDNA4R.dev, icl, NULL);
        return nil;
    }
    obj->_dev = RDNA4R.dev;
    obj->_icl = icl;
    obj->_pl = pl;
    obj->_stages = stages;
    obj->_usage = usage;
    obj->_stride = stride;
    obj->_tokenSig = tokenSig;
    obj->_pcOffset = pcOffset;
    obj->_pcSize = pcSize;

    pthread_mutex_lock(&mu);
    cache[nextEvict++ & 31u] = obj;
    pthread_mutex_unlock(&mu);
    return obj;
}

/* RADV requires VK_BUFFER_USAGE_2_PREPROCESS_BUFFER_BIT_EXT so the preprocess VA lands in
 * the 32-bit address space matching vkGetGeneratedCommandsMemoryRequirementsEXT. */
static RDNA4DGCPreprocessBuffer *rdna4_dgc_alloc_preprocess_buffer(VkDeviceSize reqSize,
                                                                   VkDeviceSize reqAlign,
                                                                   uint32_t reqMemTypeBits) {
    if (!reqSize || !RDNA4R.bufferAddress || !rdna4_vkGetBufferAddress) return nil;
    uint64_t wantSize = garnet_dgc_preprocess_scratch_size((uint64_t)reqSize, (uint64_t)reqAlign, 256u);
    if (!wantSize) return nil;

    VkBufferUsageFlags2CreateInfoKHR usage2 = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR,
        .usage = VK_BUFFER_USAGE_2_PREPROCESS_BUFFER_BIT_EXT |
                 VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT_KHR |
                 VK_BUFFER_USAGE_2_INDIRECT_BUFFER_BIT_KHR |
                 VK_BUFFER_USAGE_2_STORAGE_BUFFER_BIT_KHR,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &usage2,
        .size = (VkDeviceSize)wantSize,
        .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(RDNA4R.dev, &bci, NULL, &buf) != VK_SUCCESS || !buf) return nil;

    VkMemoryRequirements bufReq = {0};
    vkGetBufferMemoryRequirements(RDNA4R.dev, buf, &bufReq);
    uint64_t allocSize = garnet_dgc_preprocess_scratch_size(
        MAX(wantSize, (uint64_t)bufReq.size),
        MAX((uint64_t)reqAlign, (uint64_t)bufReq.alignment),
        256u);
    uint32_t typeMask = bufReq.memoryTypeBits & (reqMemTypeBits ? reqMemTypeBits : bufReq.memoryTypeBits);
    uint32_t chosenType = UINT32_MAX;
    for (uint32_t i = 0; i < RDNA4R.mp.memoryTypeCount; i++) {
        if ((typeMask & (1u << i)) &&
            (RDNA4R.mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            chosenType = i;
            break;
        }
    }
    if (chosenType == UINT32_MAX) {
        for (uint32_t i = 0; i < RDNA4R.mp.memoryTypeCount; i++) {
            if (typeMask & (1u << i)) { chosenType = i; break; }
        }
    }
    if (!allocSize || chosenType == UINT32_MAX) {
        vkDestroyBuffer(RDNA4R.dev, buf, NULL);
        return nil;
    }

    VkMemoryAllocateFlagsInfo afi = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &afi,
        .allocationSize = (VkDeviceSize)allocSize,
        .memoryTypeIndex = chosenType,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(RDNA4R.dev, &mai, NULL, &mem) != VK_SUCCESS || !mem) {
        vkDestroyBuffer(RDNA4R.dev, buf, NULL);
        return nil;
    }
    if (vkBindBufferMemory(RDNA4R.dev, buf, mem, 0) != VK_SUCCESS) {
        vkDestroyBuffer(RDNA4R.dev, buf, NULL);
        vkFreeMemory(RDNA4R.dev, mem, NULL);
        return nil;
    }
    VkBufferDeviceAddressInfo bdai = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
        .buffer = buf,
    };
    VkDeviceAddress va = rdna4_vkGetBufferAddress(RDNA4R.dev, &bdai);
    if (!va) {
        vkDestroyBuffer(RDNA4R.dev, buf, NULL);
        vkFreeMemory(RDNA4R.dev, mem, NULL);
        return nil;
    }
    RDNA4DGCPreprocessBuffer *obj = [RDNA4DGCPreprocessBuffer new];
    if (!obj) {
        vkDestroyBuffer(RDNA4R.dev, buf, NULL);
        vkFreeMemory(RDNA4R.dev, mem, NULL);
        return nil;
    }
    obj->_dev = RDNA4R.dev;
    obj->_buf = buf;
    obj->_mem = mem;
    obj->_va = va;
    obj->_size = (VkDeviceSize)allocSize;
    return obj;
}
#endif

@implementation RDNA4RenderEncoder (RDNA4IndirectCommands)
- (id)rdna4ICBDevice { return [_cb device]; }
- (RDNA4CommandBuffer *)rdna4ICBCommandBuffer { return _cb; }
- (RDNA4RenderPipelineState *)rdna4ICBPipeline { return _pso; }
- (BOOL)rdna4ICBCompatiblePipeline:(id)pipeline {
    if (![pipeline isKindOfClass:[RDNA4RenderPipelineState class]]) return NO;
    RDNA4RenderPipelineState *real = [(RDNA4RenderPipelineState *)pipeline rdna4Real];
    RDNA4RenderPipelineState *use = real ?: pipeline;
    return [use rdna4DSVk] == _dsVkFmt && [use rdna4SampleCount] == _encSamples;
}
#ifdef VK_VERSION_1_0
#define RDNA4_ICB_STAGE_DECL() RDNA4RenderScratch *const icbSc = [self rdna4EnsureScratch]
#define RDNA4_ICB_SV (icbSc->sv)
#define RDNA4_ICB_SF (icbSc->sf)
#else
#define RDNA4_ICB_STAGE_DECL() ((void)0)
#define RDNA4_ICB_SV (_sv)
#define RDNA4_ICB_SF (_sf)
#endif
- (BOOL)rdna4ICBInheritedBuffersSatisfyPipeline:(id)pipeline {
    if (![pipeline isKindOfClass:[RDNA4RenderPipelineState class]]) return NO;
    RDNA4RenderPipelineState *use = [(RDNA4RenderPipelineState *)pipeline rdna4Real] ?: pipeline;
    id device = [self rdna4ICBDevice];
    RDNA4_ICB_STAGE_DECL();
#ifdef VK_VERSION_1_0
    if ([use rdna4IsTessellation]) {
        const rdna4_tess_cfg_t *cfg = [use tessCfg];
        for (uint32_t i = 0; i < cfg->num_inputs; i++) {
            const rdna4_tess_input_t *in = &cfg->inputs[i];
            if (!in->has_attr) continue;
            RDNA4Buffer *vb = RDNA4_ICB_SV.buf[in->buf_idx].b;
            NSUInteger vo = RDNA4_ICB_SV.buf[in->buf_idx].off;
            if (!vb || ![vb isKindOfClass:[RDNA4Buffer class]] || [vb device] != device ||
                vo > [vb length] || ![vb gpuAddress] || vo > UINT64_MAX - [vb gpuAddress])
                return NO;
        }
    } else
#endif
    {
        const uint32_t *needed = [use needBindings];
        uint32_t count = [use nNeed];
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t index = needed[i];
            if (index == 31) continue;
            if (index >= 31 || !RDNA4_ICB_SV.buf[index].b || RDNA4_ICB_SV.buf[index].off > [RDNA4_ICB_SV.buf[index].b length]) return NO;
        }
    }
    return rdna4icb_stage_buffers_ok([use pbV], [use npbV], &RDNA4_ICB_SV, device) &&
           rdna4icb_stage_buffers_ok([use pbF], [use npbF], &RDNA4_ICB_SF, device);
}
- (BOOL)rdna4ICBExplicitBuffersSatisfyRecord:(RDNA4ICBRecord *)record pipeline:(id)pipeline {
    if (![pipeline isKindOfClass:[RDNA4RenderPipelineState class]]) return NO;
    RDNA4RenderPipelineState *use = [(RDNA4RenderPipelineState *)pipeline rdna4Real] ?: pipeline;
    id device = [self rdna4ICBDevice];
    RDNA4StageState vertex = {0};
    RDNA4StageState fragment = {0};
    for (NSNumber *slot in record.vertexBinds) {
        NSUInteger index = slot.unsignedIntegerValue;
        RDNA4ICBBind *bind = record.vertexBinds[slot];
        if (index >= 31 || !bind.buffer || [bind.buffer device] != device ||
            bind.offset > bind.buffer.length)
            return NO;
        rdna4_stage_set_buf(&vertex, index, bind.buffer, bind.offset);
    }
    for (NSNumber *slot in record.fragmentBinds) {
        NSUInteger index = slot.unsignedIntegerValue;
        RDNA4ICBBind *bind = record.fragmentBinds[slot];
        if (index >= 31 || !bind.buffer || [bind.buffer device] != device ||
            bind.offset > bind.buffer.length)
            return NO;
        rdna4_stage_set_buf(&fragment, index, bind.buffer, bind.offset);
    }
#ifdef VK_VERSION_1_0
    if ([use rdna4IsTessellation]) {
        const rdna4_tess_cfg_t *cfg = [use tessCfg];
        for (uint32_t i = 0; i < cfg->num_inputs; i++) {
            const rdna4_tess_input_t *in = &cfg->inputs[i];
            if (!in->has_attr) continue;
            RDNA4Buffer *vb = vertex.buf[in->buf_idx].b;
            NSUInteger vo = vertex.buf[in->buf_idx].off;
            if (!vb || ![vb isKindOfClass:[RDNA4Buffer class]] || [vb device] != device ||
                vo > [vb length] || ![vb gpuAddress] || vo > UINT64_MAX - [vb gpuAddress])
                return NO;
        }
    } else
#endif
    {
        const uint32_t *needed = [use needBindings];
        uint32_t count = [use nNeed];
        for (uint32_t i = 0; i < count; ++i)
            if (needed[i] != 31 && !record.vertexBinds[@(needed[i])]) return NO;
    }
    return rdna4icb_stage_buffers_ok([use pbV], [use npbV], &vertex, device) &&
           rdna4icb_stage_buffers_ok([use pbF], [use npbF], &fragment, device);
}
- (void)rdna4ICBClearExplicitBuffers {
    RDNA4_ICB_STAGE_DECL();
    for (NSUInteger i = 0; i < 31; ++i) {
        rdna4_stage_set_buf(&RDNA4_ICB_SV, i, nil, 0);
        rdna4_stage_set_buf(&RDNA4_ICB_SF, i, nil, 0);
    }
}
- (void)rdna4ICBRetainResource:(id)resource {
#ifdef VK_VERSION_1_0
    [_cb rdna4RetainEncoded:resource];
#else
    [_cb rdna4Retain:resource];
#endif
}
#if defined(VK_VERSION_1_0) && defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME)
- (BOOL)rdna4TryExecuteRenderICBDGC:(RDNA4IndirectCommandBuffer *)icb
                         icbBacking:(RDNA4Buffer *)icbBacking
                        maxCommands:(NSUInteger)maxCommands
                                cfg:(const rdna4_icb_expand_cfg_t *)cfg
                         bucketCand:(const uint32_t *)bucketCand
                       bucketVkPipe:(const VkPipeline *)bucketVkPipe
                              cands:(NSArray<RDNA4RenderPipelineState *> *)cands
                           icbFetch:(BOOL)icbFetch
                            hasTess:(BOOL)hasTess
                        inheritPipe:(BOOL)inheritPipe
                        inheritBufs:(BOOL)inheritBufs
                           cmdTypes:(MTLIndirectCommandType)cmdTypes
                           rangeSrc:(RDNA4Buffer *)rangeSrc
                        rangeSrcOff:(NSUInteger)rangeSrcOff {
    (void)icb;
    const uint32_t nb = cfg->num_buckets;
    const uint32_t maxOutSlots = cfg->max_output_slots;
    BOOL anyBlend = NO;
    BOOL anyHasVsParams = NO;
    uint32_t minPcSize = UINT32_MAX;
    for (RDNA4RenderPipelineState *P in cands) {
        if ([P rdna4ICBHasVsParams]) anyHasVsParams = YES;
        uint32_t ps = [P rdna4IsV4] ? [P rdna4V4Plan]->push_range_size : 0u;
        if (ps < minPcSize) minPcSize = ps;
        MTLRenderPipelineDescriptor *bd = [P rdna4BaseDescriptor];
        if (!bd) {
            anyBlend = YES;
        } else {
            for (NSUInteger a = 0; a < 8u && !anyBlend; a++) {
                if (bd.colorAttachments[a].blendingEnabled) anyBlend = YES;
            }
        }
    }
    if (minPcSize == UINT32_MAX) minPcSize = 0u;

    BOOL stencilWrite = (_dsi.fWrite != 0 || _dsi.bWrite != 0) &&
                        (_dsi.f.fail != 0 || _dsi.f.dfail != 0 || _dsi.f.pass != 0 ||
                         _dsi.b.fail != 0 || _dsi.b.dfail != 0 || _dsi.b.pass != 0);
    int allOpaqueUnordered = garnet_dgc_render_is_opaque_unordered(
        anyBlend ? 1 : 0, _dsi.write ? 1 : 0, (uint32_t)_dsi.cmp, stencilWrite ? 1 : 0);

    garnet_dgc_render_input_t rin = {
        .dgc_on = RDNA4R.dgcOn ? 1 : 0,
        .kill_switch = garnet_dgc_kill_switch_active(getenv("GARNET_NO_DGC")),
        .has_framebuffer_fetch = icbFetch ? 1 : 0,
        .has_tessellation = hasTess ? 1 : 0,
        .inherit_pipeline_state = inheritPipe ? 1 : 0,
        .unique_pipelines = (uint32_t)cands.count,
        .bucket_count = nb,
        .all_opaque_unordered = allOpaqueUnordered,
        .max_sequences = maxOutSlots,
        .device_max_sequences = RDNA4R.dgcMaxSequences,
    };
    if (garnet_dgc_render_eligible(&rin) != GARNET_DGC_ELIGIBLE) return NO;

    uint32_t pcMode = 0u;
    uint32_t pcBytes = 0u;
    if (!inheritBufs || anyHasVsParams) {
        if (minPcSize >= 24u) { pcMode = 1u; pcBytes = 24u; }
        else if (minPcSize >= 4u) { pcMode = 2u; pcBytes = 4u; }
        else if (maxOutSlots > 1u) return NO;
    }

    const BOOL orderedMode = (nb == 1u && !allOpaqueUnordered);
    const BOOL indexedOnly = ((cmdTypes & MTLIndirectCommandTypeDrawIndexed) != 0) &&
                             ((cmdTypes & MTLIndirectCommandTypeDraw) == 0) && !anyHasVsParams;
    const garnet_dgc_render_draw_kind_t drawKind = indexedOnly ? GARNET_DGC_DRAW_INDEXED : GARNET_DGC_DRAW_DIRECT;
    const int incIb = indexedOnly ? 1 : 0;

    garnet_dgc_render_layout_t rl = {0};
    if (!garnet_dgc_plan_render_layout(drawKind, incIb, pcBytes,
                                       RDNA4R.dgcMaxTokens, RDNA4R.dgcMaxStride, RDNA4R.dgcMaxTokenOffset, &rl))
        return NO;

    uint64_t bucketStreamBytes = garnet_dgc_stream_buffer_size(maxOutSlots, rl.stride);
    if (!bucketStreamBytes || bucketStreamBytes > UINT64_MAX / nb) return NO;
    uint64_t totalStreamBytes = bucketStreamBytes * (uint64_t)nb;

    VkDescriptorSetLayout packDsl = VK_NULL_HANDLE;
    VkPipelineLayout packPl = VK_NULL_HANDLE;
    VkPipeline packPipe = VK_NULL_HANDLE;
    if (!rdna4_icb_get_dgc_packer(NO, &packDsl, &packPl, &packPipe)) return NO;

    VkIndirectCommandsPushConstantTokenEXT pcTok = {
        .updateRange = { .stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                         .offset = 0u, .size = pcBytes },
    };
    VkIndirectCommandsIndexBufferTokenEXT ibTok = {
        .mode = VK_INDIRECT_COMMANDS_INPUT_MODE_VULKAN_INDEX_BUFFER_EXT,
    };
    VkIndirectCommandsLayoutTokenEXT tokens[3];
    uint32_t ntok = 0u;
    if (rl.has_push_const) {
        tokens[ntok++] = (VkIndirectCommandsLayoutTokenEXT){
            .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT,
            .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_PUSH_CONSTANT_EXT,
            .data.pPushConstant = &pcTok,
            .offset = rl.push_const_offset,
        };
    }
    if (rl.has_index_buffer) {
        tokens[ntok++] = (VkIndirectCommandsLayoutTokenEXT){
            .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT,
            .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_INDEX_BUFFER_EXT,
            .data.pIndexBuffer = &ibTok,
            .offset = rl.index_buffer_offset,
        };
    }
    tokens[ntok++] = (VkIndirectCommandsLayoutTokenEXT){
        .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT,
        .type = (drawKind == GARNET_DGC_DRAW_INDEXED) ? VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_INDEXED_EXT
                                                      : VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_EXT,
        .offset = rl.draw_offset,
    };

    const VkIndirectCommandsLayoutUsageFlagsEXT iclUsage =
        VK_INDIRECT_COMMANDS_LAYOUT_USAGE_EXPLICIT_PREPROCESS_BIT_EXT |
        (orderedMode ? 0u : VK_INDIRECT_COMMANDS_LAYOUT_USAGE_UNORDERED_SEQUENCES_BIT_EXT);
    const uint32_t tokSig = ((uint32_t)drawKind & 3u) | (rl.has_index_buffer ? 4u : 0u) | (rl.has_push_const ? 8u : 0u);

    RDNA4DGCCommandsLayout *bucketIcl[RDNA4_ICB_MAX_EXPAND_BUCKETS] = {nil};
    RDNA4DGCPreprocessBuffer *bucketPrep[RDNA4_ICB_MAX_EXPAND_BUCKETS] = {nil};
    VkShaderStageFlags bucketStages[RDNA4_ICB_MAX_EXPAND_BUCKETS] = {0};
    for (uint32_t b = 0; b < nb; b++) {
        RDNA4RenderPipelineState *P = cands[bucketCand[b]];
        const VkShaderStageFlags pStages = [P rdna4HasFragment]
            ? (VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT)
            : VK_SHADER_STAGE_VERTEX_BIT;
        bucketStages[b] = pStages;
        pcTok.updateRange.stageFlags = pStages;
        bucketIcl[b] = rdna4_dgc_get_icl([P icbLayout], pStages, iclUsage, rl.stride, tokSig,
                                         rl.push_const_offset, pcBytes, ntok, tokens);
        if (!bucketIcl[b]) return NO;

        VkGeneratedCommandsPipelineInfoEXT pipeInfo = {
            .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT,
            .pipeline = bucketVkPipe[b],
        };
        VkGeneratedCommandsMemoryRequirementsInfoEXT reqInfo = {
            .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_MEMORY_REQUIREMENTS_INFO_EXT,
            .pNext = &pipeInfo,
            .indirectExecutionSet = VK_NULL_HANDLE,
            .indirectCommandsLayout = bucketIcl[b]->_icl,
            .maxSequenceCount = maxOutSlots,
            .maxDrawCount = 1u,
        };
        VkMemoryRequirements2 req2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
        RDNA4R.vkGetGeneratedCommandsMemoryRequirementsEXT(RDNA4R.dev, &reqInfo, &req2);
        if (req2.memoryRequirements.size > 0u) {
            bucketPrep[b] = rdna4_dgc_alloc_preprocess_buffer(
                req2.memoryRequirements.size, req2.memoryRequirements.alignment, req2.memoryRequirements.memoryTypeBits);
            if (!bucketPrep[b]) return NO;
        }
    }

    id dev = [_cb device];
    NSUInteger vsBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_VS_PARAMS_STRIDE;
    NSUInteger tblBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_TABLE_V2_STRIDE;
    NSUInteger cntBytes = (NSUInteger)((nb * 4u + 15u) & ~15u);
    MTLResourceOptions privOpts = MTLResourceStorageModePrivate | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0);
    NSError *bErr = nil;
    RDNA4Buffer *dgcStreamBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:(NSUInteger)totalStreamBytes options:privOpts error:&bErr];
    RDNA4Buffer *bucketCountsBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:cntBytes options:privOpts error:&bErr];
    RDNA4Buffer *outVsParams = [[RDNA4Buffer alloc] initWithDevice:dev length:vsBytes options:privOpts error:&bErr];
    RDNA4Buffer *outVTable = [[RDNA4Buffer alloc] initWithDevice:dev length:tblBytes options:privOpts error:&bErr];
    RDNA4Buffer *outFTable = [[RDNA4Buffer alloc] initWithDevice:dev length:tblBytes options:privOpts error:&bErr];
    if (!dgcStreamBuf || !bucketCountsBuf || !outVsParams || !outVTable || !outFTable ||
        ![dgcStreamBuf gpuAddress] || ![bucketCountsBuf gpuAddress] ||
        ![outVsParams gpuAddress] || ![outVTable gpuAddress] || ![outFTable gpuAddress])
        return NO;

    rdna4_icb_dgc_render_cfg_t dcfg = {0};
    dcfg.direct_location = cfg->direct_location;
    dcfg.direct_length = cfg->direct_length;
    dcfg.use_indirect_range = cfg->use_indirect_range;
    dcfg.max_output_slots = maxOutSlots;
    dcfg.inherit_pipeline = cfg->inherit_pipeline;
    dcfg.inherit_buffers = cfg->inherit_buffers;
    dcfg.num_buckets = nb;
    dcfg.ordered_mode = orderedMode ? 1u : 0u;
    dcfg.parent_pipeline_token = cfg->parent_pipeline_token;
    dcfg.vtable_base_bda = [outVTable gpuAddress];
    dcfg.ftable_base_bda = [outFTable gpuAddress];
    dcfg.vsparams_base_bda = [outVsParams gpuAddress];
    dcfg.token_stride_dwords = rl.stride / 4u;
    dcfg.draw_kind = (drawKind == GARNET_DGC_DRAW_INDEXED) ? 1u : 0u;
    dcfg.has_push_const = pcMode;
    dcfg.has_index_buffer = rl.has_index_buffer ? 1u : 0u;
    dcfg.pc_offset_dwords = rl.push_const_offset / 4u;
    dcfg.ib_offset_dwords = rl.index_buffer_offset / 4u;
    dcfg.draw_offset_dwords = rl.draw_offset / 4u;
    memcpy(dcfg.buckets, cfg->buckets, nb * sizeof(rdna4_icb_bucket_t));
    dcfg.parent_v_table = cfg->parent_v_table;
    dcfg.parent_f_table = cfg->parent_f_table;
    memcpy(dcfg.parent_vb_bda, cfg->parent_vb_bda, sizeof(dcfg.parent_vb_bda));

    RDNA4Buffer *dcfgBuf = nil; NSUInteger dcfgOff = 0;
    if (![_cb rdna4Bytes:&dcfg length:sizeof dcfg buffer:&dcfgBuf offset:&dcfgOff]) return NO;

    [_cb rdna4RetainEncoded:dcfgBuf];
    [_cb rdna4RetainEncoded:dgcStreamBuf];
    [_cb rdna4RetainEncoded:bucketCountsBuf];
    [_cb rdna4RetainEncoded:outVsParams];
    [_cb rdna4RetainEncoded:outVTable];
    [_cb rdna4RetainEncoded:outFTable];
    for (uint32_t b = 0; b < nb; b++) {
        [_cb rdna4RetainEncoded:bucketIcl[b]];
        if (bucketPrep[b]) [_cb rdna4RetainEncoded:bucketPrep[b]];
    }

    if ([_cb rdna4HasArgumentWrites]) {
        if (_inPass) [self rdna4EndPass];
        [_cb rdna4ArgumentCheckpoint];
        if ([_cb rdna4Error]) return YES;
    }
    [self rdna4SyncResourceSegment];
    [self rdna4SnapshotResources];
    if (_inPass) [self rdna4EndPass];

    VkCommandBuffer cmd = [_cb vk];
    vkCmdFillBuffer(cmd, [bucketCountsBuf vkBuffer], [bucketCountsBuf rdna4VkOffset], cntBytes, 0);
    rdna4_full_barrier(cmd);

    VkDescriptorSet packSet = [_cb rdna4AllocSet:packDsl];
    if (!packSet) return YES;
    VkDescriptorBufferInfo pBi[8] = {
        { [icbBacking vkBuffer], [icbBacking rdna4VkOffset], rdna4_icb_backing_bytes((uint32_t)maxCommands) },
        { [dcfgBuf vkBuffer], [dcfgBuf rdna4VkOffset] + dcfgOff, sizeof dcfg },
        { [rangeSrc vkBuffer], [rangeSrc rdna4VkOffset] + rangeSrcOff, 8u },
        { [dgcStreamBuf vkBuffer], [dgcStreamBuf rdna4VkOffset], (VkDeviceSize)totalStreamBytes },
        { [outVsParams vkBuffer], [outVsParams rdna4VkOffset], vsBytes },
        { [outVTable vkBuffer], [outVTable rdna4VkOffset], tblBytes },
        { [outFTable vkBuffer], [outFTable rdna4VkOffset], tblBytes },
        { [bucketCountsBuf vkBuffer], [bucketCountsBuf rdna4VkOffset], cntBytes },
    };
    VkWriteDescriptorSet pW[8];
    for (uint32_t i = 0; i < 8u; i++) {
        pW[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = packSet, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &pBi[i],
        };
    }
    vkUpdateDescriptorSets(RDNA4R.dev, 8, pW, 0, NULL);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, packPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, packPl, 0, 1, &packSet, 0, NULL);
    vkCmdDispatch(cmd, (maxOutSlots + 63u) / 64u, 1, 1);
    rdna4_dgc_preprocess_barrier(cmd);

    RDNA4RenderScratch *icbSc = [self rdna4EnsureScratch];
    void (^needTex)(RDNA4Texture *, VkImageLayout, BOOL) = ^(RDNA4Texture *t, VkImageLayout l, BOOL writable) {
        if ([t rdna4IsIOS]) (void)rdna4_ios_touch(self->_cb, t, YES, writable, ^{
            if (self->_inPass) [self rdna4EndPass]; });
        [self->_cb rdna4CBRead:t];
        if ([t rdna4DispImgOnly]) (void)[self->_cb rdna4IOFirstTouch:t];
        if (([t rdna4IsIOS] || [t rdna4DispImgOnly]) && writable) {
            [self->_cb rdna4IOWritten:t];
            [self->_cb rdna4DispNote:t bits:RDNA4DF_W_COMPUTE pso:nil];
        }
        [self rdna4Need:t layout:l];
    };

    VkDescriptorSet candSet0[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
    VkDescriptorSet candSet1[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
    VkDescriptorSet candArgSets[RDNA4_ICB_MAX_CANDIDATE_PIPELINES][3] = {{0}};
    BOOL candHasArgs[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {NO};

    for (uint32_t ci = 0; ci < (uint32_t)cands.count; ci++) {
        RDNA4RenderPipelineState *P = cands[ci];
        MTLRenderPipelineReflection *reflection = [P reflection] ?: _roReflection;
        BOOL pHasFrag = [P rdna4HasFragment];
        rdna4_each_tex([P icbPbV], [P icbNpbV], &icbSc->sv, dev, needTex);
        if (pHasFrag) rdna4_each_tex([P icbPbF], [P icbNpbF], &icbSc->sf, dev, needTex);

        NSMutableSet *argumentResources = [_argumentResources mutableCopy] ?: [NSMutableSet set];
        NSMutableSet *argumentWritable = [_argumentWritable mutableCopy] ?: [NSMutableSet set];
        rdna4_argument_stage_resources(argumentResources, argumentWritable, [P icbPbV], [P icbNpbV], &icbSc->sv,
                                       rdna4nc_stage_arguments(reflection, RDNA4NC_VERTEX));
        if (pHasFrag)
            rdna4_argument_stage_resources(argumentResources, argumentWritable, [P icbPbF], [P icbNpbF], &icbSc->sf,
                                           rdna4nc_stage_arguments(reflection, RDNA4NC_FRAGMENT));
        RDNA4ArgumentScanPrepared scan = {0};
        const RDNA4StageState *scanStages[] = { &icbSc->sv, &icbSc->sf };
        NSString *scanError = nil;
        if (!rdna4_argument_scan_prepare(&scan, scanStages, pHasFrag ? 2 : 1, argumentWritable, dev, &scanError)) {
            [_cb rdna4Fail:scanError ?: @"argument scan preparation failed"];
            return YES;
        }
        BOOL argumentsReady = [_cb rdna4PrepareArguments:[P argumentTables]
                                               resources:argumentResources
                                                writable:argumentWritable
                                                    scan:&scan
                                                textures:needTex];
        rdna4_argument_scan_prepared_destroy(&scan);
        if (!argumentsReady) return YES;
        if ([P argumentTables]->active) {
            candHasArgs[ci] = YES;
            [_cb rdna4CopyArgumentSets:candArgSets[ci]];
        }

        candSet0[ci] = [_cb rdna4AllocSet:[P icbDsl:0]];
        if (!candSet0[ci]) return YES;
        if ([P icbNpbV] && ![_cb rdna4FillSet:candSet0[ci] bindings:[P icbPbV] count:[P icbNpbV] state:&icbSc->sv stage:"icb-dgc-vertex"]) return YES;
        VkDescriptorBufferInfo dynBi0[2];
        VkWriteDescriptorSet dynW0[2];
        uint32_t nDyn0 = 0;
        dynBi0[nDyn0] = (VkDescriptorBufferInfo){ [outVTable vkBuffer], [outVTable rdna4VkOffset], sizeof(rdna4_buffer_table) };
        dynW0[nDyn0] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = candSet0[ci], .dstBinding = RDNA4_ICB_TABLE_BINDING, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &dynBi0[nDyn0] };
        nDyn0++;
        if ([P rdna4ICBHasVsParams]) {
            dynBi0[nDyn0] = (VkDescriptorBufferInfo){ [outVsParams vkBuffer], [outVsParams rdna4VkOffset], sizeof(rdna4_icb_vs_params_t) };
            dynW0[nDyn0] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = candSet0[ci], .dstBinding = RDNA4_ICB_VS_PARAMS_BINDING, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &dynBi0[nDyn0] };
            nDyn0++;
        }
        vkUpdateDescriptorSets(RDNA4R.dev, nDyn0, dynW0, 0, NULL);

        if (pHasFrag) {
            candSet1[ci] = [_cb rdna4AllocSet:[P icbDsl:1]];
            if (!candSet1[ci]) return YES;
            if ([P icbNpbF] && ![_cb rdna4FillSet:candSet1[ci] bindings:[P icbPbF] count:[P icbNpbF] state:&icbSc->sf stage:"icb-dgc-fragment"]) return YES;
            VkDescriptorBufferInfo fbi = { [outFTable vkBuffer], [outFTable rdna4VkOffset], sizeof(rdna4_buffer_table) };
            VkWriteDescriptorSet fw = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = candSet1[ci], .dstBinding = RDNA4_ICB_TABLE_BINDING, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &fbi };
            vkUpdateDescriptorSets(RDNA4R.dev, 1, &fw, 0, NULL);
        }
    }

    VkGeneratedCommandsPipelineInfoEXT pipeInfos[RDNA4_ICB_MAX_EXPAND_BUCKETS];
    VkGeneratedCommandsInfoEXT genInfos[RDNA4_ICB_MAX_EXPAND_BUCKETS];
    const VkDeviceAddress streamBaseVa = [dgcStreamBuf gpuAddress];
    const VkDeviceAddress countsBaseVa = [bucketCountsBuf gpuAddress];

    for (uint32_t b = 0; b < nb; b++) {
        pipeInfos[b] = (VkGeneratedCommandsPipelineInfoEXT){
            .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT,
            .pipeline = bucketVkPipe[b],
        };
        genInfos[b] = (VkGeneratedCommandsInfoEXT){
            .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT,
            .pNext = &pipeInfos[b],
            .shaderStages = bucketStages[b],
            .indirectExecutionSet = VK_NULL_HANDLE,
            .indirectCommandsLayout = bucketIcl[b]->_icl,
            .indirectAddress = streamBaseVa + (VkDeviceSize)b * (VkDeviceSize)bucketStreamBytes,
            .indirectAddressSize = (VkDeviceSize)bucketStreamBytes,
            .preprocessAddress = bucketPrep[b] ? bucketPrep[b]->_va : 0u,
            .preprocessSize = bucketPrep[b] ? bucketPrep[b]->_size : 0u,
            .maxSequenceCount = maxOutSlots,
            .sequenceCountAddress = countsBaseVa + (VkDeviceSize)b * 4u,
            .maxDrawCount = 1u,
        };
        RDNA4R.vkCmdPreprocessGeneratedCommandsEXT(cmd, &genInfos[b], cmd);
    }
    rdna4_dgc_preprocess_barrier(cmd);

    if (icbFetch != _fetch) _fetch = icbFetch;
    [self rdna4BeginPass];
    if ([_cb rdna4Error]) return YES;
    [self rdna4OccDraw];
    VkViewport vp = { (float)_vp.originX, (float)(_vp.originY + _vp.height), (float)_vp.width, -(float)_vp.height, (float)_vp.znear, (float)_vp.zfar };
    VkRect2D sc = { { (int32_t)_sr.x, (int32_t)_sr.y }, { (uint32_t)_sr.width, (uint32_t)_sr.height } };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdSetBlendConstants(cmd, _blend);
    if ([cands[0] rdna4HasDS]) {
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, _dsi.fRead);
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, _dsi.bRead);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, _dsi.fWrite);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, _dsi.bWrite);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, _sref[0]);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, _sref[1]);
        if ([cands[0] rdna4HasDepth]) vkCmdSetDepthBias(cmd, _bias[0], _bias[1], _bias[2]);
    }

    uint32_t curArgCand = UINT32_MAX;
    const uint32_t zeroDyn[2] = { 0u, 0u };
    for (uint32_t b = 0; b < nb; b++) {
        uint32_t ci = bucketCand[b];
        RDNA4RenderPipelineState *P = cands[ci];
        VkPipelineLayout pl = [P icbLayout];
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, bucketVkPipe[b]);
        if (candHasArgs[ci] && curArgCand != ci) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 2, 3, candArgSets[ci], 0, NULL);
            curArgCand = ci;
        }
        uint32_t ndyn0 = [P rdna4ICBHasVsParams] ? 2u : 1u;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &candSet0[ci], ndyn0, zeroDyn);
        if ([P rdna4HasFragment]) {
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 1, 1, &candSet1[ci], 1, zeroDyn);
        }
        RDNA4R.vkCmdExecuteGeneratedCommandsEXT(cmd, VK_TRUE, &genInfos[b]);
    }
    if (_dcOn) rdna4dc_enc_reset_bound(&icbSc->dc);
    _drawDirty = GARNET_DRAW_DIRTY_ALL;
    _cleanFastOk = NO;
    _vbDirtyMask = ~0u;
    return YES;
}
#endif

#ifdef VK_VERSION_1_0
- (void)rdna4ExecuteICBGPU:(RDNA4IndirectCommandBuffer *)icb
               directRange:(NSRange)range
            indirectBuffer:(id)indirectBuf
            indirectOffset:(NSUInteger)indirectOff
               useIndirect:(BOOL)useIndirect {
    if (!vkCmdDrawIndirect || !RDNA4R.indirectFirstInstance || !RDNA4R.bufferAddress) {
        [_cb rdna4Fail:@"GPU ICB execution requires indirect drawing and bufferDeviceAddress"];
        return;
    }
    id dev = [_cb device];
    if ([icb device] != dev) {
        [_cb rdna4Fail:@"indirect command buffer belongs to a different device"];
        return;
    }
    if (icb->_isCompute) {
        [_cb rdna4Fail:@"cannot execute a compute indirect command buffer on a render encoder"];
        return;
    }
    if (useIndirect) {
        if (![indirectBuf isKindOfClass:[RDNA4Buffer class]] || [(RDNA4Buffer *)indirectBuf device] != dev ||
            (indirectOff & 3) || indirectOff > [(RDNA4Buffer *)indirectBuf length] ||
            8 > [(RDNA4Buffer *)indirectBuf length] - indirectOff) {
            [_cb rdna4Fail:@"GPU ICB indirect range buffer, alignment or range is invalid"];
            return;
        }
        if (!rdna4nc_vk_offset_ok([(RDNA4Buffer *)indirectBuf rdna4VkOffset] + indirectOff, 4, RDNA4NC_ALIGN_INDIRECT)) {
            [_cb rdna4Fail:@"GPU ICB indirect range Vulkan offset must be a multiple of 4"];
            return;
        }
    } else {
        NSString *rangeProblem = rdna4icb_range_problem(range, icb->_commandCount, YES);
        if (rangeProblem) {
            [_cb rdna4Fail:[NSString stringWithFormat:@"executeCommandsInBuffer [%lu,+%lu): %@",
                            (unsigned long)range.location, (unsigned long)range.length, rangeProblem]];
            return;
        }
        if (!range.length) {
            [_cb rdna4RetainEncoded:icb];
            id bk = [icb rdna4GPUBacking];
            if (bk) [_cb rdna4RetainEncoded:bk];
            return;
        }
    }
    if (![icb rdna4EnsureGPUBackingAddress]) {
        [_cb rdna4Fail:@"cannot allocate GPU backing for indirect command buffer"];
        return;
    }
    NSError *syncErr = nil;
    if (![icb rdna4SyncCPUWritesToGPU:&syncErr]) {
        [_cb rdna4Fail:syncErr.localizedDescription ?: @"cannot synchronize ICB CPU writes to GPU"];
        return;
    }
    pthread_mutex_lock(&icb->_mu);
    NSString *fatal = icb->_fatalError;
    RDNA4Buffer *icbBacking = icb->_gpuBacking;
    NSUInteger maxCommands = icb->_commandCount;
    BOOL inheritPipe = icb->_inheritPipelineState;
    BOOL inheritBufs = icb->_inheritBuffers;
    BOOL icbGpuProduced = icb->_gpuProduced;
    MTLIndirectCommandType cmdTypes = icb->_commandTypes;
    NSArray<RDNA4RenderPipelineState *> *rawCands = inheritPipe ? nil : [icb->_candidatePipelines copy];
    NSArray *retainedRes = [icb->_gpuRetained allObjects];
    uint32_t cpuPrimMask = 0u;
    if (!icbGpuProduced) {
        for (RDNA4ICBRecord *rec in icb->_records.allValues) {
            if ((rec.kind == RDNA4ICBCommandDraw || rec.kind == RDNA4ICBCommandDrawIndexed) &&
                rec.primitiveType <= MTLPrimitiveTypeTriangleStrip) {
                cpuPrimMask |= (1u << (uint32_t)rec.primitiveType);
            }
        }
    }
    pthread_mutex_unlock(&icb->_mu);
    if (fatal) { [_cb rdna4Fail:fatal]; return; }
    if (!icbBacking) { [_cb rdna4Fail:@"indirect command buffer lacks GPU backing"]; return; }

    [_cb rdna4RetainEncoded:icb];
    [_cb rdna4RetainEncoded:icbBacking];
    for (id res in retainedRes) [_cb rdna4RetainEncoded:res];
    if (useIndirect) [_cb rdna4RetainEncoded:indirectBuf];

    uint32_t maxOutSlots = useIndirect ? (uint32_t)MIN(maxCommands, (NSUInteger)RDNA4ICB_MAX_EXECUTION_RANGE) : (uint32_t)range.length;
    if (!maxOutSlots) return;

    NSMutableArray<RDNA4RenderPipelineState *> *cands = [NSMutableArray array];
    uint64_t parentToken = 0;
    if (inheritPipe) {
        if (!_pso) { [_cb rdna4Fail:@"executeCommandsInBuffer with inheritPipelineState requires a bound render pipeline"]; return; }
        RDNA4RenderPipelineState *use = [_pso rdna4Real] ?: _pso;
        if (![use supportIndirectCommandBuffers] || ![self rdna4ICBCompatiblePipeline:use]) {
            [_cb rdna4Fail:@"inherited pipeline is not ICB-capable or incompatible with the render pass"];
            return;
        }
        parentToken = [use rdna4ICBToken];
        if (!parentToken) { [_cb rdna4Fail:@"inherited pipeline has no ICB token"]; return; }
        [cands addObject:use];
    } else {
        for (RDNA4RenderPipelineState *raw in rawCands) {
            RDNA4RenderPipelineState *use = [raw rdna4Real] ?: raw;
            if (![use supportIndirectCommandBuffers] || ![self rdna4ICBCompatiblePipeline:use] || ![use rdna4ICBToken]) {
                [_cb rdna4Fail:@"candidate pipeline is not ICB-capable or incompatible with the render pass"];
                return;
            }
            [cands addObject:use];
        }
        if (!cands.count) return;
    }

    BOOL icbFetch = [cands[0] fetch];
    for (RDNA4RenderPipelineState *P in cands) {
        if ([P fetch] != icbFetch) {
            [_cb rdna4Fail:@"mixing framebuffer-fetch and non-fetch pipelines in one ICB execution is not supported"];
            return;
        }
        if ([P fetch] && [P fetchMax] >= _na) {
            [_cb rdna4Fail:[NSString stringWithFormat:@"ICB pipeline reads [[color(%u)]] but pass has %u attachment(s)", [P fetchMax], _na]];
            return;
        }
        [_cb rdna4RetainEncoded:P];
    }

    VkCullModeFlags cull = _cull == MTLCullModeFront ? VK_CULL_MODE_FRONT_BIT : _cull == MTLCullModeBack ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
    VkFrontFace front = _wind == MTLWindingCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    rdna4_icb_expand_cfg_t cfg = {0};
    uint32_t bucketCand[RDNA4_ICB_MAX_EXPAND_BUCKETS];
    VkPipeline bucketVkPipe[RDNA4_ICB_MAX_EXPAND_BUCKETS];
    uint32_t nb = 0;

    BOOL hasTess = (cmdTypes & (RDNA4ICB_TYPE_DRAW_PATCHES | RDNA4ICB_TYPE_DRAW_INDEXED_PATCHES)) != 0;
    for (uint32_t ci = 0; ci < (uint32_t)cands.count; ci++) {
        RDNA4RenderPipelineState *P = cands[ci];
        NSError *prepErr = nil;
        if (![P rdna4PrepareICBGPUVariant:&prepErr]) {
            [_cb rdna4Fail:prepErr.localizedDescription ?: @"cannot prepare GPU ICB pipeline variant"];
            return;
        }
        uint32_t dk = [P rdna4DSKey:&_dsi];
        uint64_t tok = [P rdna4ICBToken];
        if ([P rdna4IsTessellation]) {
            hasTess = YES;
            if (!(cmdTypes & (RDNA4ICB_TYPE_DRAW_PATCHES | RDNA4ICB_TYPE_DRAW_INDEXED_PATCHES))) continue;
            VkPipeline vkp = [P icbPipelineForTopology:VK_PRIMITIVE_TOPOLOGY_PATCH_LIST cull:cull front:front ds:dk];
            if (!vkp) { [_cb rdna4Fail:@"cannot build GPU ICB tessellation pipeline variant"]; return; }
            if (nb >= RDNA4_ICB_MAX_EXPAND_BUCKETS) { [_cb rdna4Fail:@"GPU ICB bucket overflow"]; return; }
            cfg.buckets[nb] = (rdna4_icb_bucket_t){ .token = tok, .is_tess = 1u, .prim_type = 0u };
            bucketCand[nb] = ci; bucketVkPipe[nb] = vkp; nb++;
        } else {
            if (!(cmdTypes & (MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed))) continue;
            for (uint32_t pt = 0; pt < 5; pt++) {
                if (!icbGpuProduced && cpuPrimMask && ((cpuPrimMask & (1u << pt)) == 0u)) continue;
                VkPipeline vkp = [P icbPipelineForTopology:rdna4_topo((MTLPrimitiveType)pt) cull:cull front:front ds:dk];
                if (!vkp) { [_cb rdna4Fail:@"cannot build GPU ICB render pipeline variant"]; return; }
                if (nb >= RDNA4_ICB_MAX_EXPAND_BUCKETS) { [_cb rdna4Fail:@"GPU ICB bucket overflow"]; return; }
                cfg.buckets[nb] = (rdna4_icb_bucket_t){ .token = tok, .is_tess = 0u, .prim_type = pt };
                bucketCand[nb] = ci; bucketVkPipe[nb] = vkp; nb++;
            }
        }
    }
    if (!nb) return;
    (void)hasTess;

    cfg.direct_location = useIndirect ? 0u : (uint32_t)range.location;
    cfg.direct_length = useIndirect ? 0u : (uint32_t)range.length;
    cfg.use_indirect_range = useIndirect ? 1u : 0u;
    cfg.max_output_slots = maxOutSlots;
    cfg.inherit_pipeline = inheritPipe ? 1u : 0u;
    cfg.inherit_buffers = inheritBufs ? 1u : 0u;
    cfg.num_buckets = nb;
    cfg.parent_pipeline_token = parentToken;
    cfg.parent_tess_factor_scale = _tessFactorScale;
    if ([_tessFactorBuf isKindOfClass:[RDNA4Buffer class]] && [(RDNA4Buffer *)_tessFactorBuf device] == dev &&
        _tessFactorOff <= [(RDNA4Buffer *)_tessFactorBuf length] && [(RDNA4Buffer *)_tessFactorBuf gpuAddress]) {
        cfg.parent_tess_factor_bda = [(RDNA4Buffer *)_tessFactorBuf gpuAddress] + _tessFactorOff;
        cfg.parent_tess_factor_size = [(RDNA4Buffer *)_tessFactorBuf length] - _tessFactorOff;
        cfg.parent_tess_factor_stride = (uint32_t)_tessFactorStride;
        [_cb rdna4RetainEncoded:_tessFactorBuf];
    }
    RDNA4RenderScratch *icbSc = [self rdna4EnsureScratch];
    for (uint32_t j = 0; j < 31; j++) {
        if (icbSc->sv.buf[j].b && [icbSc->sv.buf[j].b gpuAddress]) {
            if ([icbSc->sv.buf[j].b device] != dev ||
                !rdna4_buffer_table_set(&cfg.parent_v_table, j, [icbSc->sv.buf[j].b gpuAddress],
                                        icbSc->sv.buf[j].b.length, icbSc->sv.buf[j].off, [icbSc->sv.buf[j].b rdna4HostReadOnly])) {
                [_cb rdna4Fail:@"parent vertex buffer slot is invalid for ICB execution"];
                return;
            }
            cfg.parent_vb_bda[j] = [icbSc->sv.buf[j].b gpuAddress] + icbSc->sv.buf[j].off;
            cfg.parent_vb_size[j] = icbSc->sv.buf[j].b.length - icbSc->sv.buf[j].off;
            [_cb rdna4RetainEncoded:icbSc->sv.buf[j].b];
        }
        if (icbSc->sf.buf[j].b && [icbSc->sf.buf[j].b gpuAddress]) {
            if ([icbSc->sf.buf[j].b device] != dev ||
                !rdna4_buffer_table_set(&cfg.parent_f_table, j, [icbSc->sf.buf[j].b gpuAddress],
                                        icbSc->sf.buf[j].b.length, icbSc->sf.buf[j].off, [icbSc->sf.buf[j].b rdna4HostReadOnly])) {
                [_cb rdna4Fail:@"parent fragment buffer slot is invalid for ICB execution"];
                return;
            }
            [_cb rdna4RetainEncoded:icbSc->sf.buf[j].b];
        }
    }

    RDNA4Buffer *dummyRangeBuf = nil; NSUInteger dummyRangeOff = 0;
    if (!useIndirect) {
        uint32_t zeroRange[2] = { 0u, 0u };
        if (![_cb rdna4Bytes:zeroRange length:sizeof zeroRange buffer:&dummyRangeBuf offset:&dummyRangeOff]) return;
        [_cb rdna4RetainEncoded:dummyRangeBuf];
    }

#ifdef VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME
    if ([self rdna4TryExecuteRenderICBDGC:icb
                               icbBacking:icbBacking
                              maxCommands:maxCommands
                                      cfg:&cfg
                               bucketCand:bucketCand
                             bucketVkPipe:bucketVkPipe
                                    cands:cands
                                 icbFetch:icbFetch
                                  hasTess:hasTess
                              inheritPipe:inheritPipe
                              inheritBufs:inheritBufs
                                 cmdTypes:cmdTypes
                                 rangeSrc:(useIndirect ? (RDNA4Buffer *)indirectBuf : dummyRangeBuf)
                              rangeSrcOff:(useIndirect ? indirectOff : dummyRangeOff)]) {
        return;
    }
#endif

    if ((uint64_t)maxOutSlots * (uint64_t)nb > RDNA4_ICB_MAX_GPU_EXPANDED_DRAWS) {
        [_cb rdna4Fail:@"GPU ICB expanded draw count exceeds limit"];
        return;
    }

    RDNA4Buffer *cfgBuf = nil; NSUInteger cfgOff = 0;
    if (![_cb rdna4Bytes:&cfg length:sizeof cfg buffer:&cfgBuf offset:&cfgOff]) return;

    NSUInteger drawsBytes = (NSUInteger)maxOutSlots * (NSUInteger)nb * sizeof(VkDrawIndirectCommand);
    NSUInteger vsBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_VS_PARAMS_STRIDE;
    NSUInteger tessBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_TESS_PARAMS_STRIDE;
    NSUInteger tblBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_TABLE_V2_STRIDE;
    MTLResourceOptions privOpts = MTLResourceStorageModePrivate | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0);
    NSError *bErr = nil;
    RDNA4Buffer *outDraws = [[RDNA4Buffer alloc] initWithDevice:dev length:drawsBytes options:privOpts error:&bErr];
    RDNA4Buffer *outVsParams = [[RDNA4Buffer alloc] initWithDevice:dev length:vsBytes options:privOpts error:&bErr];
    RDNA4Buffer *outTessParams = [[RDNA4Buffer alloc] initWithDevice:dev length:tessBytes options:privOpts error:&bErr];
    RDNA4Buffer *outVTable = [[RDNA4Buffer alloc] initWithDevice:dev length:tblBytes options:privOpts error:&bErr];
    RDNA4Buffer *outFTable = [[RDNA4Buffer alloc] initWithDevice:dev length:tblBytes options:privOpts error:&bErr];
    if (!outDraws || !outVsParams || !outTessParams || !outVTable || !outFTable) {
        [_cb rdna4Fail:bErr.localizedDescription ?: @"cannot allocate GPU ICB expansion buffers"];
        return;
    }
    [_cb rdna4RetainEncoded:cfgBuf];
    if (dummyRangeBuf) [_cb rdna4RetainEncoded:dummyRangeBuf];
    [_cb rdna4RetainEncoded:outDraws];
    [_cb rdna4RetainEncoded:outVsParams];
    [_cb rdna4RetainEncoded:outTessParams];
    [_cb rdna4RetainEncoded:outVTable];
    [_cb rdna4RetainEncoded:outFTable];

    VkDescriptorSetLayout expDsl = VK_NULL_HANDLE;
    VkPipelineLayout expPl = VK_NULL_HANDLE;
    VkPipeline expPipe = VK_NULL_HANDLE;
    NSError *expErr = nil;
    if (!rdna4_icb_get_expander(&expDsl, &expPl, &expPipe, &expErr)) {
        [_cb rdna4Fail:expErr.localizedDescription ?: @"cannot build GPU ICB expander pipeline"];
        return;
    }

    if ([_cb rdna4HasArgumentWrites]) {
        if (_inPass) [self rdna4EndPass];
        [_cb rdna4ArgumentCheckpoint];
        if ([_cb rdna4Error]) return;
    }
    [self rdna4SyncResourceSegment];
    [self rdna4SnapshotResources];
    if (_inPass) [self rdna4EndPass];

    VkCommandBuffer cmd = [_cb vk];
    rdna4_full_barrier(cmd);
    VkDescriptorSet expSet = [_cb rdna4AllocSet:expDsl];
    if (!expSet) return;
    RDNA4Buffer *rangeSrc = useIndirect ? (RDNA4Buffer *)indirectBuf : dummyRangeBuf;
    NSUInteger rangeSrcOff = useIndirect ? indirectOff : dummyRangeOff;
    VkDescriptorBufferInfo expBi[8] = {
        { [icbBacking vkBuffer], [icbBacking rdna4VkOffset], rdna4_icb_backing_bytes((uint32_t)maxCommands) },
        { [cfgBuf vkBuffer], [cfgBuf rdna4VkOffset] + cfgOff, sizeof cfg },
        { [rangeSrc vkBuffer], [rangeSrc rdna4VkOffset] + rangeSrcOff, 8u },
        { [outDraws vkBuffer], [outDraws rdna4VkOffset], drawsBytes },
        { [outVsParams vkBuffer], [outVsParams rdna4VkOffset], vsBytes },
        { [outTessParams vkBuffer], [outTessParams rdna4VkOffset], tessBytes },
        { [outVTable vkBuffer], [outVTable rdna4VkOffset], tblBytes },
        { [outFTable vkBuffer], [outFTable rdna4VkOffset], tblBytes },
    };
    VkWriteDescriptorSet expW[8];
    for (uint32_t i = 0; i < 8; i++) {
        expW[i] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = expSet, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &expBi[i] };
    }
    vkUpdateDescriptorSets(RDNA4R.dev, 8, expW, 0, NULL);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, expPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, expPl, 0, 1, &expSet, 0, NULL);
    vkCmdDispatch(cmd, (maxOutSlots + 63u) / 64u, 1, 1);
    rdna4_full_barrier(cmd);

    void (^needTex)(RDNA4Texture *, VkImageLayout, BOOL) = ^(RDNA4Texture *t, VkImageLayout l, BOOL writable) {
        if ([t rdna4IsIOS]) (void)rdna4_ios_touch(self->_cb, t, YES, writable, ^{
            if (self->_inPass) [self rdna4EndPass]; });
        [self->_cb rdna4CBRead:t];
        if ([t rdna4DispImgOnly]) (void)[self->_cb rdna4IOFirstTouch:t];
        if (([t rdna4IsIOS] || [t rdna4DispImgOnly]) && writable) {
            [self->_cb rdna4IOWritten:t];
            [self->_cb rdna4DispNote:t bits:RDNA4DF_W_COMPUTE pso:nil];
        }
        [self rdna4Need:t layout:l];
    };

    VkDescriptorSet candSet0[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
    VkDescriptorSet candSet1[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
    VkDescriptorSet candTessSet[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
    VkDescriptorSet candArgSets[RDNA4_ICB_MAX_CANDIDATE_PIPELINES][3] = {{0}};
    BOOL candHasArgs[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {NO};

    for (uint32_t ci = 0; ci < (uint32_t)cands.count; ci++) {
        RDNA4RenderPipelineState *P = cands[ci];
        MTLRenderPipelineReflection *reflection = [P reflection] ?: _roReflection;
        BOOL pHasFrag = [P rdna4HasFragment];
        rdna4_each_tex([P icbPbV], [P icbNpbV], &icbSc->sv, dev, needTex);
        if (pHasFrag) rdna4_each_tex([P icbPbF], [P icbNpbF], &icbSc->sf, dev, needTex);

        NSMutableSet *argumentResources = [_argumentResources mutableCopy] ?: [NSMutableSet set];
        NSMutableSet *argumentWritable = [_argumentWritable mutableCopy] ?: [NSMutableSet set];
        rdna4_argument_stage_resources(argumentResources, argumentWritable, [P icbPbV], [P icbNpbV], &icbSc->sv,
                                       rdna4nc_stage_arguments(reflection, RDNA4NC_VERTEX));
        if (pHasFrag)
            rdna4_argument_stage_resources(argumentResources, argumentWritable, [P icbPbF], [P icbNpbF], &icbSc->sf,
                                           rdna4nc_stage_arguments(reflection, RDNA4NC_FRAGMENT));
        RDNA4ArgumentScanPrepared scan = {0};
        const RDNA4StageState *scanStages[] = { &icbSc->sv, &icbSc->sf };
        NSString *scanError = nil;
        if (!rdna4_argument_scan_prepare(&scan, scanStages, pHasFrag ? 2 : 1, argumentWritable, dev, &scanError)) {
            [_cb rdna4Fail:scanError ?: @"argument scan preparation failed"];
            return;
        }
        BOOL argumentsReady = [_cb rdna4PrepareArguments:[P argumentTables]
                                               resources:argumentResources
                                                writable:argumentWritable
                                                    scan:&scan
                                                textures:needTex];
        rdna4_argument_scan_prepared_destroy(&scan);
        if (!argumentsReady) return;
        if ([P argumentTables]->active) {
            candHasArgs[ci] = YES;
            [_cb rdna4CopyArgumentSets:candArgSets[ci]];
        }

        candSet0[ci] = [_cb rdna4AllocSet:[P icbDsl:0]];
        if (!candSet0[ci]) return;
        if ([P icbNpbV] && ![_cb rdna4FillSet:candSet0[ci] bindings:[P icbPbV] count:[P icbNpbV] state:&icbSc->sv stage:"icb-vertex"]) return;
        VkDescriptorBufferInfo dynBi0[2];
        VkWriteDescriptorSet dynW0[2];
        uint32_t nDyn0 = 0;
        dynBi0[nDyn0] = (VkDescriptorBufferInfo){ [outVTable vkBuffer], [outVTable rdna4VkOffset], sizeof(rdna4_buffer_table) };
        dynW0[nDyn0] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = candSet0[ci], .dstBinding = RDNA4_ICB_TABLE_BINDING, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &dynBi0[nDyn0] };
        nDyn0++;
        if ([P rdna4ICBHasVsParams]) {
            dynBi0[nDyn0] = (VkDescriptorBufferInfo){ [outVsParams vkBuffer], [outVsParams rdna4VkOffset], sizeof(rdna4_icb_vs_params_t) };
            dynW0[nDyn0] = (VkWriteDescriptorSet){ .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = candSet0[ci], .dstBinding = RDNA4_ICB_VS_PARAMS_BINDING, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &dynBi0[nDyn0] };
            nDyn0++;
        }
        vkUpdateDescriptorSets(RDNA4R.dev, nDyn0, dynW0, 0, NULL);

        if (pHasFrag) {
            candSet1[ci] = [_cb rdna4AllocSet:[P icbDsl:1]];
            if (!candSet1[ci]) return;
            if ([P icbNpbF] && ![_cb rdna4FillSet:candSet1[ci] bindings:[P icbPbF] count:[P icbNpbF] state:&icbSc->sf stage:"icb-fragment"]) return;
            VkDescriptorBufferInfo fbi = { [outFTable vkBuffer], [outFTable rdna4VkOffset], sizeof(rdna4_buffer_table) };
            VkWriteDescriptorSet fw = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = candSet1[ci], .dstBinding = RDNA4_ICB_TABLE_BINDING, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &fbi };
            vkUpdateDescriptorSets(RDNA4R.dev, 1, &fw, 0, NULL);
        }

        if ([P rdna4IsTessellation]) {
            candTessSet[ci] = [_cb rdna4AllocSet:[P icbTessDsl]];
            if (!candTessSet[ci]) return;
            VkDescriptorBufferInfo tbi = { [outTessParams vkBuffer], [outTessParams rdna4VkOffset], sizeof(rdna4_tess_draw_params_t) };
            VkWriteDescriptorSet tw = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = candTessSet[ci], .dstBinding = 0, .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &tbi };
            vkUpdateDescriptorSets(RDNA4R.dev, 1, &tw, 0, NULL);
        }
    }

    if (icbFetch != _fetch) _fetch = icbFetch;
    [self rdna4BeginPass];
    if ([_cb rdna4Error]) return;
    [self rdna4OccDraw];
    VkViewport vp = { (float)_vp.originX, (float)(_vp.originY + _vp.height), (float)_vp.width, -(float)_vp.height, (float)_vp.znear, (float)_vp.zfar };
    VkRect2D sc = { { (int32_t)_sr.x, (int32_t)_sr.y }, { (uint32_t)_sr.width, (uint32_t)_sr.height } };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdSetBlendConstants(cmd, _blend);
    if ([cands[0] rdna4HasDS]) {
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, _dsi.fRead);
        vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, _dsi.bRead);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, _dsi.fWrite);
        vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, _dsi.bWrite);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, _sref[0]);
        vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, _sref[1]);
        if ([cands[0] rdna4HasDepth]) vkCmdSetDepthBias(cmd, _bias[0], _bias[1], _bias[2]);
    }

    VkPipeline curPipe = VK_NULL_HANDLE;
    uint32_t curArgCand = UINT32_MAX;
    for (uint32_t k = 0; k < maxOutSlots; k++) {
        if (_fetch) {
            VkMemoryBarrier fmb = { .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT };
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_DEPENDENCY_BY_REGION_BIT, 1, &fmb, 0, NULL, 0, NULL);
        }
        for (uint32_t b = 0; b < nb; b++) {
            uint32_t ci = bucketCand[b];
            RDNA4RenderPipelineState *P = cands[ci];
            VkPipeline vkp = bucketVkPipe[b];
            if (vkp != curPipe) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vkp);
                curPipe = vkp;
                curArgCand = UINT32_MAX;
            }
            VkPipelineLayout pl = [P icbLayout];
            if (candHasArgs[ci] && curArgCand != ci) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 2, 3, candArgSets[ci], 0, NULL);
                curArgCand = ci;
            }
            uint32_t dyn0[2] = { k * RDNA4_ICB_TABLE_V2_STRIDE, k * RDNA4_ICB_VS_PARAMS_STRIDE };
            uint32_t ndyn0 = [P rdna4ICBHasVsParams] ? 2u : 1u;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &candSet0[ci], ndyn0, dyn0);
            if ([P rdna4HasFragment]) {
                uint32_t fdyn = k * RDNA4_ICB_TABLE_V2_STRIDE;
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 1, 1, &candSet1[ci], 1, &fdyn);
            }
            if ([P rdna4IsTessellation]) {
                uint32_t tdyn = k * RDNA4_ICB_TESS_PARAMS_STRIDE;
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, [P tessSet], 1, &candTessSet[ci], 1, &tdyn);
            }
            VkDeviceSize cmdOff = [outDraws rdna4VkOffset] + ((VkDeviceSize)k * (VkDeviceSize)nb + (VkDeviceSize)b) * sizeof(VkDrawIndirectCommand);
            vkCmdDrawIndirect(cmd, [outDraws vkBuffer], cmdOff, 1, sizeof(VkDrawIndirectCommand));
        }
    }
    if (_dcOn) rdna4dc_enc_reset_bound(&icbSc->dc);
    _drawDirty = GARNET_DRAW_DIRTY_ALL;
    _cleanFastOk = NO;
    _vbDirtyMask = ~0u;
}
#endif
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer withRange:(NSRange)executionRange {
    if (_hostWriteDropped) return;
    if (_ended || [_cb rdna4Error]) {
        [_cb rdna4Fail:@"executeCommandsInBuffer after endEncoding or after an earlier encode error"];
        return;
    }
    if (![indirectCommandBuffer isKindOfClass:[RDNA4IndirectCommandBuffer class]]) {
        [_cb rdna4Fail:@"executeCommandsInBuffer requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    RDNA4IndirectCommandBuffer *icb = (RDNA4IndirectCommandBuffer *)indirectCommandBuffer;
    if (icb->_isCompute) {
        [_cb rdna4Fail:@"cannot execute a compute indirect command buffer on a render encoder"];
        return;
    }
#ifdef VK_VERSION_1_0
    pthread_mutex_lock(&icb->_mu);
    BOOL useGPU = (icb->_gpuProduced || icb->_gpuBacking != nil);
    pthread_mutex_unlock(&icb->_mu);
    if (useGPU) {
        [self rdna4ExecuteICBGPU:icb directRange:executionRange indirectBuffer:nil indirectOffset:0 useIndirect:NO];
        return;
    }
#endif
    NSString *problem = nil;
    RDNA4_ICB_STAGE_DECL();
    RDNA4RenderPipelineState *parentPipeline = _pso;
    MTLRenderPipelineReflection *parentReflection = _roReflection;
    RDNA4StageState parentVertex = RDNA4_ICB_SV;
    RDNA4StageState parentFragment = RDNA4_ICB_SF;
#ifdef VK_VERSION_1_0
    id parentTessBuf = _tessFactorBuf;
    NSUInteger parentTessOff = _tessFactorOff;
    NSUInteger parentTessStride = _tessFactorStride;
    [_cb rdna4RetainEncoded:icb];
#else
    [_cb rdna4Retain:icb];
#endif
    NSUInteger replayed = [icb rdna4ExecuteOnEncoder:self range:executionRange reason:&problem];
    _pso = parentPipeline;
    _roReflection = parentReflection;
    RDNA4_ICB_SV = parentVertex;
    RDNA4_ICB_SF = parentFragment;
#ifdef VK_VERSION_1_0
    if (parentPipeline) {
        [parentPipeline rdna4FillFast:&_psoFast];
        [self rdna4OwnResource:parentPipeline kind:RDNA4_RESOURCE_PIPELINE fragment:NO index:0];
    }
    for (uint32_t bi = 0; bi < 31; bi++) {
        if (parentVertex.buf[bi].b) [self rdna4OwnResource:parentVertex.buf[bi].b kind:RDNA4_RESOURCE_BUFFER fragment:NO index:bi];
        if (parentFragment.buf[bi].b) [self rdna4OwnResource:parentFragment.buf[bi].b kind:RDNA4_RESOURCE_BUFFER fragment:YES index:bi];
    }
    _drawDirty = GARNET_DRAW_DIRTY_ALL;
    _cleanFastOk = NO;
    _vbDirtyMask = ~0u;
    _tessFactorBuf = parentTessBuf;
    _tessFactorOff = parentTessOff;
    _tessFactorStride = parentTessStride;
#endif
    if (problem) {
        [_cb rdna4Fail:[NSString stringWithFormat:@"executeCommandsInBuffer [%lu,+%lu): %@",
                        (unsigned long)executionRange.location, (unsigned long)executionRange.length, problem]];
        return;
    }
    RDNA4LOGR("executeCommandsInBuffer: replayed %lu command(s)", (unsigned long)replayed);
}
- (void)executeCommandsInBuffer:(id<MTLIndirectCommandBuffer>)indirectCommandBuffer
                 indirectBuffer:(id<MTLBuffer>)indirectRangeBuffer
             indirectBufferOffset:(NSUInteger)indirectBufferOffset {
    if (_hostWriteDropped) return;
    if (_ended || [_cb rdna4Error]) {
        [_cb rdna4Fail:@"executeCommandsInBuffer:indirectBuffer: after endEncoding or after an earlier encode error"];
        return;
    }
    if (![indirectCommandBuffer isKindOfClass:[RDNA4IndirectCommandBuffer class]]) {
        [_cb rdna4Fail:@"executeCommandsInBuffer:indirectBuffer: requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    RDNA4IndirectCommandBuffer *icb = (RDNA4IndirectCommandBuffer *)indirectCommandBuffer;
    if (icb->_isCompute) {
        [_cb rdna4Fail:@"cannot execute a compute indirect command buffer on a render encoder"];
        return;
    }
#ifdef VK_VERSION_1_0
    [self rdna4ExecuteICBGPU:icb
                 directRange:NSMakeRange(0, 0)
              indirectBuffer:indirectRangeBuffer
              indirectOffset:indirectBufferOffset
                 useIndirect:YES];
#else
    (void)indirectRangeBuffer; (void)indirectBufferOffset;
    [_cb rdna4Fail:@"GPU-read indirect execution ranges require the Vulkan runtime"];
#endif
}
@end

#ifdef VK_VERSION_1_0
static void rdna4_icb_add_local(const rdna4dc_caps *caps, uint32_t (*locals)[3], uint32_t *nLoc,
                                uint32_t maxLoc, uint32_t lx, uint32_t ly, uint32_t lz) {
    if (*nLoc >= maxLoc || *nLoc >= 48u) return;
    if (!rdna4dc_workgroup_ok(caps, lx, ly, lz)) return;
    for (uint32_t q = 0; q < *nLoc; q++) {
        if (locals[q][0] == lx && locals[q][1] == ly && locals[q][2] == lz) return;
    }
    locals[*nLoc][0] = lx;
    locals[*nLoc][1] = ly;
    locals[*nLoc][2] = lz;
    (*nLoc)++;
}

@implementation RDNA4ComputeEncoder (RDNA4IndirectCommands)
- (id)rdna4ICBDevice { return [_cb device]; }
- (RDNA4CommandBuffer *)rdna4ICBCommandBuffer { return _cb; }
- (RDNA4ComputePipelineState *)rdna4ICBComputePipeline { return _pso; }
- (BOOL)rdna4ICBInheritedComputeBuffersSatisfyPipeline:(id)pipeline {
    if (![pipeline isKindOfClass:[RDNA4ComputePipelineState class]]) return NO;
    RDNA4ComputePipelineState *use = [(RDNA4ComputePipelineState *)pipeline rdna4Real] ?: (RDNA4ComputePipelineState *)pipeline;
    return rdna4icb_stage_buffers_ok([use pb], [use npb], &_st, [self rdna4ICBDevice]);
}
- (BOOL)rdna4ICBExplicitComputeBuffersSatisfyRecord:(RDNA4ICBRecord *)record pipeline:(id)pipeline {
    if (![pipeline isKindOfClass:[RDNA4ComputePipelineState class]]) return NO;
    RDNA4ComputePipelineState *use = [(RDNA4ComputePipelineState *)pipeline rdna4Real] ?: (RDNA4ComputePipelineState *)pipeline;
    id device = [self rdna4ICBDevice];
    RDNA4StageState kernel = {0};
    for (NSNumber *slot in record.kernelBinds) {
        NSUInteger index = slot.unsignedIntegerValue;
        RDNA4ICBBind *bind = record.kernelBinds[slot];
        if (index >= 31 || !bind.buffer || [bind.buffer device] != device ||
            bind.offset > bind.buffer.length)
            return NO;
        rdna4_stage_set_buf(&kernel, index, bind.buffer, bind.offset);
    }
    return rdna4icb_stage_buffers_ok([use pb], [use npb], &kernel, device);
}
- (void)rdna4ICBClearExplicitComputeBuffers {
    for (NSUInteger i = 0; i < 31; ++i) {
        _st.buf[i].b = nil;
        _st.buf[i].off = 0;
        [self rdna4OwnResource:nil kind:RDNA4_RESOURCE_BUFFER fragment:NO index:i];
    }
    _st.roBufMask = 0;
}
- (void)rdna4ICBResetPerSlotComputeState {
    _threadgroupBytes = 0;
    memset(_tgMemLengths, 0, sizeof _tgMemLengths);
    _stageInRegion = MTLRegionMake3D(0, 0, 0, 0, 0, 0);
    _hasStageInRegion = NO;
}
- (void)rdna4ICBRetainResource:(id)resource {
    [_cb rdna4RetainEncoded:resource];
}
#ifdef VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME
- (BOOL)rdna4TryExecuteComputeICBDGC:(RDNA4IndirectCommandBuffer *)icb
                          icbBacking:(RDNA4Buffer *)icbBacking
                         maxCommands:(NSUInteger)maxCommands
                             directLoc:(uint32_t)directLoc
                             directLen:(uint32_t)directLen
                           useIndirect:(BOOL)useIndirect
                           maxOutSlots:(uint32_t)maxOutSlots
                           inheritPipe:(BOOL)inheritPipe
                           inheritBufs:(BOOL)inheritBufs
                           parentToken:(uint64_t)parentToken
                         parentKTable:(const rdna4_buffer_table *)parentKTable
                              buckets:(const rdna4_icb_compute_bucket_t *)buckets
                         bucketVkPipe:(const VkPipeline *)bucketVkPipe
                           numBuckets:(uint32_t)nb
                                cands:(NSArray<RDNA4ComputePipelineState *> *)cands
                           hasBarrier:(BOOL)hasBarrier
                           dynamicLds:(uint32_t)dynamicLds
                               maxLds:(uint32_t)maxLds
                             rangeSrc:(RDNA4Buffer *)rangeSrc
                          rangeSrcOff:(NSUInteger)rangeSrcOff {
    (void)icb;
    garnet_dgc_compute_input_t cin = {
        .dgc_on = RDNA4R.dgcOn ? 1 : 0,
        .compute_ies_on = RDNA4R.dgcComputeIesOn ? 1 : 0,
        .kill_switch = garnet_dgc_kill_switch_active(getenv("GARNET_NO_DGC")),
        .has_barrier = hasBarrier ? 1 : 0,
        .dynamic_lds_bytes = dynamicLds,
        .max_lds_bytes = maxLds,
        .unique_pipelines = nb,
        .max_ies_pipelines = RDNA4R.dgcMaxPipelines,
        .max_sequences = maxOutSlots,
        .device_max_sequences = RDNA4R.dgcMaxSequences,
    };
    if (garnet_dgc_compute_eligible(&cin) != GARNET_DGC_ELIGIBLE) return NO;

    RDNA4ComputePipelineState *primary = cands[0];
    VkPipelineLayout sharedPl = [primary icbLayout];
    VkDescriptorSetLayout sharedDsl = [primary icbDsl];
    if (!sharedPl || !sharedDsl) return NO;
    for (RDNA4ComputePipelineState *P in cands) {
        if ([P icbLayout] != sharedPl || [P icbDsl] != sharedDsl) return NO;
    }

    uint32_t pcSize = [primary rdna4IsV4] ? [primary rdna4V4Plan]->push_range_size : [primary pcSize];
    if (!inheritBufs && pcSize < 8u) return NO;
    uint32_t pcBytes = (pcSize >= 8u) ? 8u : 0u;

    garnet_dgc_compute_layout_t cl = {0};
    if (!garnet_dgc_plan_compute_layout(1, pcBytes, RDNA4R.dgcMaxTokens, RDNA4R.dgcMaxStride, RDNA4R.dgcMaxTokenOffset, &cl))
        return NO;

    uint64_t streamBytes = garnet_dgc_stream_buffer_size(maxOutSlots, cl.stride);
    if (!streamBytes) return NO;

    VkDescriptorSetLayout packDsl = VK_NULL_HANDLE;
    VkPipelineLayout packPl = VK_NULL_HANDLE;
    VkPipeline packPipe = VK_NULL_HANDLE;
    if (!rdna4_icb_get_dgc_packer(YES, &packDsl, &packPl, &packPipe)) return NO;

    /* shortcut: RADV IES requires VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT on ICB compute pipelines, wire when rdna4PrepareICBGPUVariant is re-enabled */
    RDNA4DGCExecutionSet *iesObj = rdna4_dgc_get_ies(bucketVkPipe, nb);
    if (!iesObj) return NO;

    VkIndirectCommandsExecutionSetTokenEXT iesTok = {
        .type = VK_INDIRECT_EXECUTION_SET_INFO_TYPE_PIPELINES_EXT,
        .shaderStages = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    VkIndirectCommandsPushConstantTokenEXT pcTok = {
        .updateRange = { .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .offset = 0u, .size = pcBytes },
    };
    VkIndirectCommandsLayoutTokenEXT tokens[3];
    uint32_t ntok = 0u;
    tokens[ntok++] = (VkIndirectCommandsLayoutTokenEXT){
        .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT,
        .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_EXECUTION_SET_EXT,
        .data.pExecutionSet = &iesTok,
        .offset = cl.ies_offset,
    };
    if (cl.has_push_const) {
        tokens[ntok++] = (VkIndirectCommandsLayoutTokenEXT){
            .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT,
            .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_PUSH_CONSTANT_EXT,
            .data.pPushConstant = &pcTok,
            .offset = cl.push_const_offset,
        };
    }
    tokens[ntok++] = (VkIndirectCommandsLayoutTokenEXT){
        .sType = VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT,
        .type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DISPATCH_EXT,
        .offset = cl.dispatch_offset,
    };

    const VkIndirectCommandsLayoutUsageFlagsEXT iclUsage =
        VK_INDIRECT_COMMANDS_LAYOUT_USAGE_EXPLICIT_PREPROCESS_BIT_EXT |
        VK_INDIRECT_COMMANDS_LAYOUT_USAGE_UNORDERED_SEQUENCES_BIT_EXT;
    const uint32_t tokSig = 0x100u | (cl.has_push_const ? 2u : 0u);
    RDNA4DGCCommandsLayout *iclObj = rdna4_dgc_get_icl(sharedPl, VK_SHADER_STAGE_COMPUTE_BIT, iclUsage,
                                                       cl.stride, tokSig, cl.push_const_offset, pcBytes, ntok, tokens);
    if (!iclObj) return NO;

    VkGeneratedCommandsMemoryRequirementsInfoEXT reqInfo = {
        .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_MEMORY_REQUIREMENTS_INFO_EXT,
        .indirectExecutionSet = iesObj->_ies,
        .indirectCommandsLayout = iclObj->_icl,
        .maxSequenceCount = maxOutSlots,
        .maxDrawCount = 0u,
    };
    VkMemoryRequirements2 req2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2 };
    RDNA4R.vkGetGeneratedCommandsMemoryRequirementsEXT(RDNA4R.dev, &reqInfo, &req2);

    RDNA4DGCPreprocessBuffer *prepBuf = nil;
    if (req2.memoryRequirements.size > 0u) {
        prepBuf = rdna4_dgc_alloc_preprocess_buffer(
            req2.memoryRequirements.size, req2.memoryRequirements.alignment, req2.memoryRequirements.memoryTypeBits);
        if (!prepBuf) return NO;
    }

    id dev = [_cb device];
    NSUInteger tblBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_TABLE_V2_STRIDE;
    NSUInteger bucketsBytes = (NSUInteger)nb * sizeof(rdna4_icb_compute_bucket_t);
    MTLResourceOptions privOpts = MTLResourceStorageModePrivate | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0);
    NSError *bErr = nil;
    RDNA4Buffer *dgcStreamBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:(NSUInteger)streamBytes options:privOpts error:&bErr];
    RDNA4Buffer *counterBuf = [[RDNA4Buffer alloc] initWithDevice:dev length:16u options:privOpts error:&bErr];
    RDNA4Buffer *outKTable = [[RDNA4Buffer alloc] initWithDevice:dev length:tblBytes options:privOpts error:&bErr];
    if (!dgcStreamBuf || !counterBuf || !outKTable ||
        ![dgcStreamBuf gpuAddress] || ![counterBuf gpuAddress] || ![outKTable gpuAddress])
        return NO;

    RDNA4Buffer *bucketsBuf = nil; NSUInteger bucketsOff = 0;
    if (![_cb rdna4Bytes:buckets length:bucketsBytes buffer:&bucketsBuf offset:&bucketsOff]) return NO;

    rdna4_icb_dgc_compute_cfg_t dcfg = {0};
    dcfg.direct_location = directLoc;
    dcfg.direct_length = directLen;
    dcfg.use_indirect_range = useIndirect ? 1u : 0u;
    dcfg.max_output_slots = maxOutSlots;
    dcfg.inherit_pipeline = inheritPipe ? 1u : 0u;
    dcfg.inherit_buffers = inheritBufs ? 1u : 0u;
    dcfg.num_buckets = nb;
    dcfg.token_stride_dwords = cl.stride / 4u;
    dcfg.parent_pipeline_token = parentToken;
    dcfg.ktable_base_bda = [outKTable gpuAddress];
    dcfg.ies_offset_dwords = cl.ies_offset / 4u;
    dcfg.pc_offset_dwords = cl.push_const_offset / 4u;
    dcfg.disp_offset_dwords = cl.dispatch_offset / 4u;
    dcfg.has_push_const = cl.has_push_const ? 1u : 0u;
    if (parentKTable) dcfg.parent_k_table = *parentKTable;

    RDNA4Buffer *dcfgBuf = nil; NSUInteger dcfgOff = 0;
    if (![_cb rdna4Bytes:&dcfg length:sizeof dcfg buffer:&dcfgBuf offset:&dcfgOff]) return NO;

    [_cb rdna4RetainEncoded:iesObj];
    [_cb rdna4RetainEncoded:iclObj];
    if (prepBuf) [_cb rdna4RetainEncoded:prepBuf];
    [_cb rdna4RetainEncoded:dcfgBuf];
    [_cb rdna4RetainEncoded:bucketsBuf];
    [_cb rdna4RetainEncoded:dgcStreamBuf];
    [_cb rdna4RetainEncoded:counterBuf];
    [_cb rdna4RetainEncoded:outKTable];

    if ([_cb rdna4HasArgumentWrites]) {
        [_cb rdna4ArgumentCheckpoint];
        if ([_cb rdna4Error]) return YES;
    }
    [self rdna4SnapshotResources];

    VkCommandBuffer cmd = [_cb vk];
    vkCmdFillBuffer(cmd, [counterBuf vkBuffer], [counterBuf rdna4VkOffset], 16u, 0);
    rdna4_full_barrier(cmd);

    VkDescriptorSet packSet = [_cb rdna4AllocSet:packDsl];
    if (!packSet) return YES;
    VkDescriptorBufferInfo pBi[7] = {
        { [icbBacking vkBuffer], [icbBacking rdna4VkOffset], rdna4_icb_backing_bytes((uint32_t)maxCommands) },
        { [dcfgBuf vkBuffer], [dcfgBuf rdna4VkOffset] + dcfgOff, sizeof dcfg },
        { [rangeSrc vkBuffer], [rangeSrc rdna4VkOffset] + rangeSrcOff, 8u },
        { [dgcStreamBuf vkBuffer], [dgcStreamBuf rdna4VkOffset], (VkDeviceSize)streamBytes },
        { [outKTable vkBuffer], [outKTable rdna4VkOffset], tblBytes },
        { [counterBuf vkBuffer], [counterBuf rdna4VkOffset], 16u },
        { [bucketsBuf vkBuffer], [bucketsBuf rdna4VkOffset] + bucketsOff, bucketsBytes },
    };
    VkWriteDescriptorSet pW[7];
    for (uint32_t i = 0; i < 7u; i++) {
        pW[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = packSet, .dstBinding = i, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &pBi[i],
        };
    }
    vkUpdateDescriptorSets(RDNA4R.dev, 7, pW, 0, NULL);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, packPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, packPl, 0, 1, &packSet, 0, NULL);
    vkCmdDispatch(cmd, (maxOutSlots + 63u) / 64u, 1, 1);
    rdna4_dgc_preprocess_barrier(cmd);

    void (^needTex)(RDNA4Texture *, VkImageLayout, BOOL) = ^(RDNA4Texture *t, VkImageLayout l, BOOL writable) {
        rdna4_ios_usek(self->_cb, t, YES, writable, RDNA4DF_W_COMPUTE);
        rdna4_tex_to([self->_cb vk], t, l);
    };

    VkDescriptorSet primarySet0 = VK_NULL_HANDLE;
    VkDescriptorSet primaryArgSets[3] = {0};
    BOOL primaryHasArgs = NO;
    for (uint32_t ci = 0; ci < (uint32_t)cands.count; ci++) {
        RDNA4ComputePipelineState *P = cands[ci];
        if (![P icbDsl]) continue;
        MTLComputePipelineReflection *reflection = [P reflection] ?: _roReflection;
        rdna4_each_tex([P icbPb], [P icbNpb], &_st, dev, needTex);

        NSMutableSet *argumentResources = [_argumentResources mutableCopy] ?: [NSMutableSet set];
        NSMutableSet *argumentWritable = [_argumentWritable mutableCopy] ?: [NSMutableSet set];
        rdna4_argument_stage_resources(argumentResources, argumentWritable, [P icbPb], [P icbNpb], &_st,
                                       rdna4nc_stage_arguments(reflection, RDNA4NC_COMPUTE));
        RDNA4ArgumentScanPrepared scan = {0};
        const RDNA4StageState *scanStages[] = { &_st };
        NSString *scanError = nil;
        if (!rdna4_argument_scan_prepare(&scan, scanStages, 1, argumentWritable, dev, &scanError)) {
            [_cb rdna4Fail:scanError ?: @"argument scan preparation failed"];
            return YES;
        }
        BOOL argumentsReady = [_cb rdna4PrepareArguments:[P argumentTables]
                                               resources:argumentResources
                                                writable:argumentWritable
                                                    scan:&scan
                                                textures:needTex];
        rdna4_argument_scan_prepared_destroy(&scan);
        if (!argumentsReady) return YES;
        if (ci == 0u && [P argumentTables]->active) {
            primaryHasArgs = YES;
            [_cb rdna4CopyArgumentSets:primaryArgSets];
        }
    }

    primarySet0 = [_cb rdna4AllocSet:sharedDsl];
    if (!primarySet0) return YES;
    for (RDNA4ComputePipelineState *P in cands) {
        if ([P icbNpb] && ![_cb rdna4FillSet:primarySet0 bindings:[P icbPb] count:[P icbNpb] state:&_st stage:"icb-dgc-compute"])
            return YES;
    }
    VkDescriptorBufferInfo dynBi = { [outKTable vkBuffer], [outKTable rdna4VkOffset], sizeof(rdna4_buffer_table) };
    VkWriteDescriptorSet dynW = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = primarySet0, .dstBinding = RDNA4_ICB_TABLE_BINDING, .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, .pBufferInfo = &dynBi,
    };
    vkUpdateDescriptorSets(RDNA4R.dev, 1, &dynW, 0, NULL);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bucketVkPipe[0]);
    if (primaryHasArgs)
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sharedPl, 2, 3, primaryArgSets, 0, NULL);
    uint32_t zeroDyn = 0u;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, sharedPl, 0, 1, &primarySet0, 1, &zeroDyn);

    VkGeneratedCommandsInfoEXT genInfo = {
        .sType = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT,
        .shaderStages = VK_SHADER_STAGE_COMPUTE_BIT,
        .indirectExecutionSet = iesObj->_ies,
        .indirectCommandsLayout = iclObj->_icl,
        .indirectAddress = [dgcStreamBuf gpuAddress],
        .indirectAddressSize = (VkDeviceSize)streamBytes,
        .preprocessAddress = prepBuf ? prepBuf->_va : 0u,
        .preprocessSize = prepBuf ? prepBuf->_size : 0u,
        .maxSequenceCount = maxOutSlots,
        .sequenceCountAddress = [counterBuf gpuAddress],
        .maxDrawCount = 0u,
    };
    RDNA4R.vkCmdPreprocessGeneratedCommandsEXT(cmd, &genInfo, cmd);
    rdna4_dgc_preprocess_barrier(cmd);
    RDNA4R.vkCmdExecuteGeneratedCommandsEXT(cmd, VK_TRUE, &genInfo);
    rdna4_full_barrier(cmd);
    [_cb rdna4ArgumentCheckpoint];
    return YES;
}
#endif
- (void)rdna4ExecuteComputeICBGPU:(RDNA4IndirectCommandBuffer *)icb
                      directRange:(NSRange)range
                   indirectBuffer:(id)indirectBuf
                   indirectOffset:(NSUInteger)indirectOff
                      useIndirect:(BOOL)useIndirect {
    if (!vkCmdDispatchIndirect || !RDNA4R.bufferAddress) {
        [_cb rdna4Fail:@"GPU compute ICB execution requires vkCmdDispatchIndirect and bufferDeviceAddress"];
        return;
    }
    id dev = [_cb device];
    if ([icb device] != dev) {
        [_cb rdna4Fail:@"indirect command buffer belongs to a different device"];
        return;
    }
    if (!icb->_isCompute) {
        [_cb rdna4Fail:@"cannot execute a render indirect command buffer on a compute encoder"];
        return;
    }
    if (useIndirect) {
        if (![indirectBuf isKindOfClass:[RDNA4Buffer class]] || [(RDNA4Buffer *)indirectBuf device] != dev ||
            (indirectOff & 3) || indirectOff > [(RDNA4Buffer *)indirectBuf length] ||
            8 > [(RDNA4Buffer *)indirectBuf length] - indirectOff) {
            [_cb rdna4Fail:@"GPU compute ICB indirect range buffer, alignment or range is invalid"];
            return;
        }
        if (!rdna4nc_vk_offset_ok([(RDNA4Buffer *)indirectBuf rdna4VkOffset] + indirectOff, 4, RDNA4NC_ALIGN_INDIRECT)) {
            [_cb rdna4Fail:@"GPU compute ICB indirect range Vulkan offset must be a multiple of 4"];
            return;
        }
    } else {
        NSString *rangeProblem = rdna4icb_range_problem(range, icb->_commandCount, YES);
        if (rangeProblem) {
            [_cb rdna4Fail:[NSString stringWithFormat:@"compute executeCommandsInBuffer [%lu,+%lu): %@",
                            (unsigned long)range.location, (unsigned long)range.length, rangeProblem]];
            return;
        }
        if (!range.length) {
            [_cb rdna4RetainEncoded:icb];
            id bk = [icb rdna4GPUBacking];
            if (bk) [_cb rdna4RetainEncoded:bk];
            return;
        }
    }
    if (![icb rdna4EnsureGPUBackingAddress]) {
        [_cb rdna4Fail:@"cannot allocate GPU backing for compute indirect command buffer"];
        return;
    }
    NSError *syncErr = nil;
    if (![icb rdna4SyncCPUWritesToGPU:&syncErr]) {
        [_cb rdna4Fail:syncErr.localizedDescription ?: @"cannot synchronize compute ICB CPU writes to GPU"];
        return;
    }

    uint32_t cpuTgs[32][3];
    uint32_t nCpuTgs = 0;
    BOOL cpuHasBarrier = NO;
    uint32_t maxDynamicLds = 0u;
    pthread_mutex_lock(&icb->_mu);
    NSString *fatal = icb->_fatalError;
    RDNA4Buffer *icbBacking = icb->_gpuBacking;
    NSUInteger maxCommands = icb->_commandCount;
    BOOL inheritPipe = icb->_inheritPipelineState;
    BOOL inheritBufs = icb->_inheritBuffers;
    NSArray *rawCands = inheritPipe ? nil : [icb->_candidatePipelines copy];
    NSArray *retainedRes = [icb->_gpuRetained allObjects];
    for (RDNA4ICBRecord *rec in icb->_records.allValues) {
        if (rec.hasBarrier) cpuHasBarrier = YES;
        uint64_t recLds = 0u;
        for (NSNumber *lenNum in rec.threadgroupMemLengths.allValues) {
            recLds += (uint64_t)lenNum.unsignedIntegerValue;
        }
        uint32_t recLds32 = recLds > UINT32_MAX ? UINT32_MAX : (uint32_t)recLds;
        if (recLds32 > maxDynamicLds) maxDynamicLds = recLds32;
        if ((rec.kind == RDNA4ICBCommandConcurrentDispatch || rec.kind == RDNA4ICBCommandConcurrentDispatchThreads) &&
            rec.threadgroupSize.width && rec.threadgroupSize.height && rec.threadgroupSize.depth && nCpuTgs < 32u) {
            uint32_t lx = (uint32_t)rec.threadgroupSize.width;
            uint32_t ly = (uint32_t)rec.threadgroupSize.height;
            uint32_t lz = (uint32_t)rec.threadgroupSize.depth;
            BOOL seen = NO;
            for (uint32_t t = 0; t < nCpuTgs; t++) {
                if (cpuTgs[t][0] == lx && cpuTgs[t][1] == ly && cpuTgs[t][2] == lz) { seen = YES; break; }
            }
            if (!seen) {
                cpuTgs[nCpuTgs][0] = lx; cpuTgs[nCpuTgs][1] = ly; cpuTgs[nCpuTgs][2] = lz;
                nCpuTgs++;
            }
        }
    }
    pthread_mutex_unlock(&icb->_mu);
    (void)cpuHasBarrier;
    (void)maxDynamicLds;

    if (fatal) { [_cb rdna4Fail:fatal]; return; }
    if (!icbBacking) { [_cb rdna4Fail:@"compute indirect command buffer lacks GPU backing"]; return; }

    [_cb rdna4RetainEncoded:icb];
    [_cb rdna4RetainEncoded:icbBacking];
    for (id res in retainedRes) [_cb rdna4RetainEncoded:res];
    if (useIndirect) [_cb rdna4RetainEncoded:indirectBuf];

    uint32_t maxOutSlots = useIndirect ? (uint32_t)MIN(maxCommands, (NSUInteger)RDNA4ICB_MAX_EXECUTION_RANGE) : (uint32_t)range.length;
    if (!maxOutSlots) return;

    BOOL dgcComputeCandidate = NO;
    uint32_t maxCandLimit = RDNA4_ICB_MAX_CANDIDATE_PIPELINES;
    uint32_t maxBucketCap = RDNA4_ICB_MAX_COMPUTE_BUCKETS;
#ifdef VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME
    if (RDNA4R.dgcOn && RDNA4R.dgcComputeIesOn &&
        !garnet_dgc_kill_switch_active(getenv("GARNET_NO_DGC")) && !cpuHasBarrier) {
        uint32_t iesCap = RDNA4R.dgcMaxPipelines < GARNET_DGC_MAX_IES_PIPELINES
            ? RDNA4R.dgcMaxPipelines : GARNET_DGC_MAX_IES_PIPELINES;
        if (iesCap > 0u) {
            dgcComputeCandidate = YES;
            if (iesCap > maxCandLimit) maxCandLimit = iesCap;
            if (iesCap > maxBucketCap) maxBucketCap = iesCap;
        }
    }
#endif

    NSMutableArray<RDNA4ComputePipelineState *> *cands = [NSMutableArray array];
    uint64_t parentToken = 0;
    BOOL fromExplicitCands = YES;
    if (inheritPipe) {
        if (!_pso) { [_cb rdna4Fail:@"compute executeCommandsInBuffer with inheritPipelineState requires a bound compute pipeline"]; return; }
        RDNA4ComputePipelineState *use = [_pso rdna4Real] ?: _pso;
        if (![use supportIndirectCommandBuffers] || ![use rdna4ICBToken]) {
            [_cb rdna4Fail:@"inherited compute pipeline does not support indirect command buffers"];
            return;
        }
        parentToken = [use rdna4ICBToken];
        [cands addObject:use];
    } else {
        if (!rawCands.count) {
            rawCands = rdna4_icb_compute_reg_for_device(dev);
            fromExplicitCands = NO;
        }
        for (id raw in rawCands) {
            if (![raw isKindOfClass:[RDNA4ComputePipelineState class]]) {
                if (fromExplicitCands) {
                    [_cb rdna4Fail:@"candidate pipeline is not a compute pipeline"];
                    return;
                }
                continue;
            }
            RDNA4ComputePipelineState *use = [(RDNA4ComputePipelineState *)raw rdna4Real] ?: (RDNA4ComputePipelineState *)raw;
            if (![use supportIndirectCommandBuffers] || ![use rdna4ICBToken] || [use noop]) {
                if (fromExplicitCands) {
                    [_cb rdna4Fail:@"candidate compute pipeline does not support indirect command buffers"];
                    return;
                }
                continue;
            }
            BOOL dup = NO;
            uint64_t tok = [use rdna4ICBToken];
            for (RDNA4ComputePipelineState *ex in cands) {
                if ([ex rdna4ICBToken] == tok) { dup = YES; break; }
            }
            if (!dup && cands.count < maxCandLimit) [cands addObject:use];
        }
        if (!cands.count) return;
    }

    for (RDNA4ComputePipelineState *P in cands) [_cb rdna4RetainEncoded:P];

    rdna4dc_caps caps = rdna4_device_caps();
    uint32_t *bucketCand = (uint32_t *)calloc(maxBucketCap, sizeof(uint32_t));
    VkPipeline *bucketVkPipe = (VkPipeline *)calloc(maxBucketCap, sizeof(VkPipeline));
    rdna4_icb_compute_bucket_t *dynBuckets = (rdna4_icb_compute_bucket_t *)calloc(maxBucketCap, sizeof(rdna4_icb_compute_bucket_t));
    if (!bucketCand || !bucketVkPipe || !dynBuckets) {
        free(bucketCand); free(bucketVkPipe); free(dynBuckets);
        [_cb rdna4Fail:@"cannot allocate GPU compute ICB bucket tables"];
        return;
    }
    uint32_t nb = 0;

    static const uint32_t stdLocalsFull[][3] = {
        {1,1,1}, {4,1,1}, {8,1,1}, {16,1,1}, {32,1,1}, {64,1,1}, {128,1,1}, {256,1,1},
        {8,8,1}, {16,16,1}
    };
    static const uint32_t stdLocalsCompact[][3] = {
        {1,1,1}, {32,1,1}, {64,1,1}, {128,1,1}, {256,1,1}, {8,8,1}
    };
    uint64_t maxBucketsByDispatches = dgcComputeCandidate
        ? (uint64_t)maxBucketCap
        : (RDNA4_ICB_MAX_GPU_EXPANDED_DISPATCHES / (uint64_t)maxOutSlots);
    if (maxBucketsByDispatches > maxBucketCap) maxBucketsByDispatches = maxBucketCap;
    if (maxBucketsByDispatches < (uint64_t)cands.count) {
        free(bucketCand); free(bucketVkPipe); free(dynBuckets);
        [_cb rdna4Fail:@"GPU compute ICB expanded dispatch count exceeds limit"];
        return;
    }
    uint32_t maxPerCand = (uint32_t)(maxBucketsByDispatches / (uint64_t)cands.count);
    if (!maxPerCand) maxPerCand = 1u;

    for (uint32_t ci = 0; ci < (uint32_t)cands.count; ci++) {
        RDNA4ComputePipelineState *P = cands[ci];
        NSError *prepErr = nil;
        if (![P rdna4PrepareICBGPUVariant:&prepErr]) {
            if (fromExplicitCands) {
                free(bucketCand); free(bucketVkPipe); free(dynBuckets);
                [_cb rdna4Fail:prepErr.localizedDescription ?: @"cannot prepare GPU compute ICB pipeline variant"];
                return;
            }
            continue;
        }
        uint64_t tok = [P rdna4ICBToken];
        const uint32_t *nom = [P nominalLocal];
        uint32_t candLocals[48][3];
        uint32_t nLoc = 0;
        rdna4_icb_add_local(&caps, candLocals, &nLoc, maxPerCand, nom[0], nom[1], nom[2]);
        if ([P mode] == 1) {
            for (uint32_t t = 0; t < nCpuTgs; t++)
                rdna4_icb_add_local(&caps, candLocals, &nLoc, maxPerCand, cpuTgs[t][0], cpuTgs[t][1], cpuTgs[t][2]);
            uint32_t compiled[32][3];
            uint32_t nComp = [P rdna4CopyCompiledLocals:compiled maxCount:32u];
            for (uint32_t t = 0; t < nComp; t++)
                rdna4_icb_add_local(&caps, candLocals, &nLoc, maxPerCand, compiled[t][0], compiled[t][1], compiled[t][2]);
            if (cands.count <= 16u) {
                for (size_t s = 0; s < sizeof(stdLocalsFull) / sizeof(stdLocalsFull[0]); s++)
                    rdna4_icb_add_local(&caps, candLocals, &nLoc, maxPerCand, stdLocalsFull[s][0], stdLocalsFull[s][1], stdLocalsFull[s][2]);
            } else {
                for (size_t s = 0; s < sizeof(stdLocalsCompact) / sizeof(stdLocalsCompact[0]); s++)
                    rdna4_icb_add_local(&caps, candLocals, &nLoc, maxPerCand, stdLocalsCompact[s][0], stdLocalsCompact[s][1], stdLocalsCompact[s][2]);
            }
        }
        for (uint32_t li = 0; li < nLoc; li++) {
            VkPipeline vkp = [P icbPipelineForLocal:candLocals[li]];
            if (!vkp) {
                if (li == 0 && fromExplicitCands) {
                    free(bucketCand); free(bucketVkPipe); free(dynBuckets);
                    [_cb rdna4Fail:@"cannot build GPU compute ICB pipeline variant"];
                    return;
                }
                continue;
            }
            if (nb >= maxBucketCap) {
                free(bucketCand); free(bucketVkPipe); free(dynBuckets);
                [_cb rdna4Fail:@"GPU compute ICB bucket overflow"];
                return;
            }
            uint32_t bflags = (li == 0 && [P rdna4ICBAllowFallback]) ? RDNA4_ICB_COMPUTE_BUCKET_ALLOW_FALLBACK : 0u;
            dynBuckets[nb] = (rdna4_icb_compute_bucket_t){
                .token = tok,
                .local_x = candLocals[li][0],
                .local_y = candLocals[li][1],
                .local_z = candLocals[li][2],
                .flags = bflags,
            };
            bucketCand[nb] = ci;
            bucketVkPipe[nb] = vkp;
            nb++;
        }
    }
    if (!nb) {
        free(bucketCand); free(bucketVkPipe); free(dynBuckets);
        return;
    }

    rdna4_buffer_table parentKTable = {0};
    if (inheritBufs) {
        for (uint32_t j = 0; j < 31; j++) {
            if (_st.buf[j].b && [_st.buf[j].b gpuAddress]) {
                if ([_st.buf[j].b device] != dev ||
                    !rdna4_buffer_table_set(&parentKTable, j, [_st.buf[j].b gpuAddress],
                                            _st.buf[j].b.length, _st.buf[j].off, [_st.buf[j].b rdna4HostReadOnly])) {
                    free(bucketCand); free(bucketVkPipe); free(dynBuckets);
                    [_cb rdna4Fail:@"parent compute buffer slot is invalid for ICB execution"];
                    return;
                }
                [_cb rdna4RetainEncoded:_st.buf[j].b];
            }
        }
    }

    RDNA4Buffer *dummyRangeBuf = nil; NSUInteger dummyRangeOff = 0;
    if (!useIndirect) {
        uint32_t zeroRange[2] = { 0u, 0u };
        if (![_cb rdna4Bytes:zeroRange length:sizeof zeroRange buffer:&dummyRangeBuf offset:&dummyRangeOff]) {
            free(bucketCand); free(bucketVkPipe); free(dynBuckets);
            return;
        }
        [_cb rdna4RetainEncoded:dummyRangeBuf];
    }

#ifdef VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME
    if ([self rdna4TryExecuteComputeICBDGC:icb
                                icbBacking:icbBacking
                               maxCommands:maxCommands
                                 directLoc:(useIndirect ? 0u : (uint32_t)range.location)
                                 directLen:(useIndirect ? 0u : (uint32_t)range.length)
                               useIndirect:useIndirect
                               maxOutSlots:maxOutSlots
                               inheritPipe:inheritPipe
                               inheritBufs:inheritBufs
                               parentToken:parentToken
                              parentKTable:&parentKTable
                                   buckets:dynBuckets
                              bucketVkPipe:bucketVkPipe
                                numBuckets:nb
                                     cands:cands
                                hasBarrier:cpuHasBarrier
                                dynamicLds:maxDynamicLds
                                    maxLds:caps.shared_memory
                                  rangeSrc:(useIndirect ? (RDNA4Buffer *)indirectBuf : dummyRangeBuf)
                               rangeSrcOff:(useIndirect ? indirectOff : dummyRangeOff)]) {
        free(bucketCand); free(bucketVkPipe); free(dynBuckets);
        return;
    }
#endif

    if (dgcComputeCandidate && cands.count <= RDNA4_ICB_MAX_CANDIDATE_PIPELINES &&
        (nb > RDNA4_ICB_MAX_COMPUTE_BUCKETS ||
         (uint64_t)maxOutSlots * (uint64_t)nb > RDNA4_ICB_MAX_GPU_EXPANDED_DISPATCHES)) {
        uint64_t legCap = RDNA4_ICB_MAX_GPU_EXPANDED_DISPATCHES / (uint64_t)maxOutSlots;
        if (legCap > RDNA4_ICB_MAX_COMPUTE_BUCKETS) legCap = RDNA4_ICB_MAX_COMPUTE_BUCKETS;
        if (legCap >= (uint64_t)cands.count) {
            uint32_t legPerCand = (uint32_t)(legCap / (uint64_t)cands.count);
            if (!legPerCand) legPerCand = 1u;
            uint32_t perCandSeen[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
            uint32_t outNb = 0u;
            for (uint32_t i = 0; i < nb; i++) {
                uint32_t ci = bucketCand[i];
                if (ci < RDNA4_ICB_MAX_CANDIDATE_PIPELINES && perCandSeen[ci] < legPerCand) {
                    perCandSeen[ci]++;
                    dynBuckets[outNb] = dynBuckets[i];
                    bucketCand[outNb] = bucketCand[i];
                    bucketVkPipe[outNb] = bucketVkPipe[i];
                    outNb++;
                }
            }
            nb = outNb;
        }
    }

    if (cands.count > RDNA4_ICB_MAX_CANDIDATE_PIPELINES ||
        nb > RDNA4_ICB_MAX_COMPUTE_BUCKETS ||
        (uint64_t)maxOutSlots * (uint64_t)nb > RDNA4_ICB_MAX_GPU_EXPANDED_DISPATCHES) {
        free(bucketCand); free(bucketVkPipe); free(dynBuckets);
        [_cb rdna4Fail:@"GPU compute ICB expanded dispatch count exceeds limit"];
        return;
    }

    rdna4_icb_compute_expand_cfg_t cfg = {0};
    cfg.direct_location = useIndirect ? 0u : (uint32_t)range.location;
    cfg.direct_length = useIndirect ? 0u : (uint32_t)range.length;
    cfg.use_indirect_range = useIndirect ? 1u : 0u;
    cfg.max_output_slots = maxOutSlots;
    cfg.inherit_pipeline = inheritPipe ? 1u : 0u;
    cfg.inherit_buffers = inheritBufs ? 1u : 0u;
    cfg.num_buckets = nb;
    cfg.parent_pipeline_token = parentToken;
    cfg.parent_k_table = parentKTable;
    memcpy(cfg.buckets, dynBuckets, nb * sizeof(rdna4_icb_compute_bucket_t));
    free(dynBuckets);

    RDNA4Buffer *cfgBuf = nil; NSUInteger cfgOff = 0;
    if (![_cb rdna4Bytes:&cfg length:sizeof cfg buffer:&cfgBuf offset:&cfgOff]) {
        free(bucketCand); free(bucketVkPipe);
        return;
    }

    NSUInteger dispatchesBytes = (NSUInteger)maxOutSlots * (NSUInteger)nb * sizeof(VkDispatchIndirectCommand);
    NSUInteger tblBytes = (NSUInteger)maxOutSlots * RDNA4_ICB_TABLE_V2_STRIDE;
    MTLResourceOptions privOpts = MTLResourceStorageModePrivate | (RDNA4P.on ? RDNA4_OPT_NOZERO : 0);
    NSError *bErr = nil;
    RDNA4Buffer *outDispatches = [[RDNA4Buffer alloc] initWithDevice:dev length:dispatchesBytes options:privOpts error:&bErr];
    RDNA4Buffer *outKTable = [[RDNA4Buffer alloc] initWithDevice:dev length:tblBytes options:privOpts error:&bErr];
    if (!outDispatches || !outKTable) {
        free(bucketCand); free(bucketVkPipe);
        [_cb rdna4Fail:bErr.localizedDescription ?: @"cannot allocate GPU compute ICB expansion buffers"];
        return;
    }
    [_cb rdna4RetainEncoded:cfgBuf];
    if (dummyRangeBuf) [_cb rdna4RetainEncoded:dummyRangeBuf];
    [_cb rdna4RetainEncoded:outDispatches];
    [_cb rdna4RetainEncoded:outKTable];

    VkDescriptorSetLayout expDsl = VK_NULL_HANDLE;
    VkPipelineLayout expPl = VK_NULL_HANDLE;
    VkPipeline expPipe = VK_NULL_HANDLE;
    NSError *expErr = nil;
    if (!rdna4_icb_get_compute_expander(&expDsl, &expPl, &expPipe, &expErr)) {
        free(bucketCand); free(bucketVkPipe);
        [_cb rdna4Fail:expErr.localizedDescription ?: @"cannot build GPU compute ICB expander pipeline"];
        return;
    }

    if ([_cb rdna4HasArgumentWrites]) {
        [_cb rdna4ArgumentCheckpoint];
        if ([_cb rdna4Error]) { free(bucketCand); free(bucketVkPipe); return; }
    }
    [self rdna4SnapshotResources];

    VkCommandBuffer cmd = [_cb vk];
    rdna4_full_barrier(cmd);
    VkDescriptorSet expSet = [_cb rdna4AllocSet:expDsl];
    if (!expSet) { free(bucketCand); free(bucketVkPipe); return; }
    RDNA4Buffer *rangeSrc = useIndirect ? (RDNA4Buffer *)indirectBuf : dummyRangeBuf;
    NSUInteger rangeSrcOff = useIndirect ? indirectOff : dummyRangeOff;
    VkDescriptorBufferInfo expBi[5] = {
        { [icbBacking vkBuffer], [icbBacking rdna4VkOffset], rdna4_icb_backing_bytes((uint32_t)maxCommands) },
        { [cfgBuf vkBuffer], [cfgBuf rdna4VkOffset] + cfgOff, sizeof cfg },
        { [rangeSrc vkBuffer], [rangeSrc rdna4VkOffset] + rangeSrcOff, 8u },
        { [outDispatches vkBuffer], [outDispatches rdna4VkOffset], dispatchesBytes },
        { [outKTable vkBuffer], [outKTable rdna4VkOffset], tblBytes },
    };
    VkWriteDescriptorSet expW[5];
    for (uint32_t i = 0; i < 5; i++) {
        expW[i] = (VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = expSet,
            .dstBinding = i,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .pBufferInfo = &expBi[i],
        };
    }
    vkUpdateDescriptorSets(RDNA4R.dev, 5, expW, 0, NULL);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, expPipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, expPl, 0, 1, &expSet, 0, NULL);
    vkCmdDispatch(cmd, (maxOutSlots + 63u) / 64u, 1, 1);
    rdna4_full_barrier(cmd);

    void (^needTex)(RDNA4Texture *, VkImageLayout, BOOL) = ^(RDNA4Texture *t, VkImageLayout l, BOOL writable) {
        rdna4_ios_usek(self->_cb, t, YES, writable, RDNA4DF_W_COMPUTE);
        rdna4_tex_to([self->_cb vk], t, l);
    };

    VkDescriptorSet candSet0[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {0};
    VkDescriptorSet candArgSets[RDNA4_ICB_MAX_CANDIDATE_PIPELINES][3] = {{0}};
    BOOL candHasArgs[RDNA4_ICB_MAX_CANDIDATE_PIPELINES] = {NO};

    for (uint32_t ci = 0; ci < (uint32_t)cands.count; ci++) {
        RDNA4ComputePipelineState *P = cands[ci];
        if (![P icbDsl]) continue;
        MTLComputePipelineReflection *reflection = [P reflection] ?: _roReflection;
        rdna4_each_tex([P icbPb], [P icbNpb], &_st, dev, needTex);

        NSMutableSet *argumentResources = [_argumentResources mutableCopy] ?: [NSMutableSet set];
        NSMutableSet *argumentWritable = [_argumentWritable mutableCopy] ?: [NSMutableSet set];
        rdna4_argument_stage_resources(argumentResources, argumentWritable, [P icbPb], [P icbNpb], &_st,
                                       rdna4nc_stage_arguments(reflection, RDNA4NC_COMPUTE));
        RDNA4ArgumentScanPrepared scan = {0};
        const RDNA4StageState *scanStages[] = { &_st };
        NSString *scanError = nil;
        if (!rdna4_argument_scan_prepare(&scan, scanStages, 1, argumentWritable, dev, &scanError)) {
            free(bucketCand); free(bucketVkPipe);
            [_cb rdna4Fail:scanError ?: @"argument scan preparation failed"];
            return;
        }
        BOOL argumentsReady = [_cb rdna4PrepareArguments:[P argumentTables]
                                               resources:argumentResources
                                                writable:argumentWritable
                                                    scan:&scan
                                                textures:needTex];
        rdna4_argument_scan_prepared_destroy(&scan);
        if (!argumentsReady) { free(bucketCand); free(bucketVkPipe); return; }
        if ([P argumentTables]->active) {
            candHasArgs[ci] = YES;
            [_cb rdna4CopyArgumentSets:candArgSets[ci]];
        }

        candSet0[ci] = [_cb rdna4AllocSet:[P icbDsl]];
        if (!candSet0[ci]) { free(bucketCand); free(bucketVkPipe); return; }
        if ([P icbNpb] && ![_cb rdna4FillSet:candSet0[ci] bindings:[P icbPb] count:[P icbNpb] state:&_st stage:"icb-compute"]) {
            free(bucketCand); free(bucketVkPipe);
            return;
        }
        VkDescriptorBufferInfo dynBi = { [outKTable vkBuffer], [outKTable rdna4VkOffset], sizeof(rdna4_buffer_table) };
        VkWriteDescriptorSet dynW = {
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
            .dstSet = candSet0[ci],
            .dstBinding = RDNA4_ICB_TABLE_BINDING,
            .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC,
            .pBufferInfo = &dynBi,
        };
        vkUpdateDescriptorSets(RDNA4R.dev, 1, &dynW, 0, NULL);
    }

    VkPipeline curPipe = VK_NULL_HANDLE;
    uint32_t curArgCand = UINT32_MAX;
    for (uint32_t k = 0; k < maxOutSlots; k++) {
        if (k > 0) [self rdna4ICBComputeBarrier];
        for (uint32_t b = 0; b < nb; b++) {
            uint32_t ci = bucketCand[b];
            RDNA4ComputePipelineState *P = cands[ci];
            VkPipeline vkp = bucketVkPipe[b];
            if (vkp != curPipe) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, vkp);
                curPipe = vkp;
                curArgCand = UINT32_MAX;
            }
            VkPipelineLayout pl = [P icbLayout];
            if (candHasArgs[ci] && curArgCand != ci) {
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 2, 3, candArgSets[ci], 0, NULL);
                curArgCand = ci;
            }
            uint32_t dyn0 = k * RDNA4_ICB_TABLE_V2_STRIDE;
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &candSet0[ci], 1, &dyn0);
            VkDeviceSize cmdOff = [outDispatches rdna4VkOffset] + ((VkDeviceSize)k * (VkDeviceSize)nb + (VkDeviceSize)b) * sizeof(VkDispatchIndirectCommand);
            vkCmdDispatchIndirect(cmd, [outDispatches vkBuffer], cmdOff);
        }
    }
    free(bucketCand); free(bucketVkPipe);
    rdna4_full_barrier(cmd);
    [_cb rdna4ArgumentCheckpoint];
}
@end
#endif

#ifndef GARNET_METAL_INTERNAL_H
@interface RDNA4BlitEncoder (RDNA4IndirectCommands)
@end
#endif

@implementation RDNA4BlitEncoder (RDNA4IndirectCommands)
- (void)resetCommandsInBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    if (_ended) { [_cb rdna4Fail:@"resetCommandsInBuffer after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![buffer isKindOfClass:[RDNA4IndirectCommandBuffer class]]) {
        [_cb rdna4Fail:@"resetCommandsInBuffer requires an RDNA4IndirectCommandBuffer"];
        return;
    }
    NSString *problem = nil;
    if (![(RDNA4IndirectCommandBuffer *)buffer rdna4RecordResetRange:range
                                                       commandBuffer:_cb
                                                              reason:&problem])
        [_cb rdna4Fail:[NSString stringWithFormat:@"resetCommandsInBuffer [%lu,+%lu): %@",
                        (unsigned long)range.location, (unsigned long)range.length, problem]];
}
- (void)copyIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)source
                     sourceRange:(NSRange)sourceRange
                     destination:(id<MTLIndirectCommandBuffer>)destination
                destinationIndex:(NSUInteger)destinationIndex {
    if (_ended) { [_cb rdna4Fail:@"copyIndirectCommandBuffer after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![source isKindOfClass:[RDNA4IndirectCommandBuffer class]] ||
        ![destination isKindOfClass:[RDNA4IndirectCommandBuffer class]]) {
        [_cb rdna4Fail:@"copyIndirectCommandBuffer requires RDNA4IndirectCommandBuffers"];
        return;
    }
    NSString *problem = nil;
    if (![(RDNA4IndirectCommandBuffer *)source rdna4RecordCopyRange:sourceRange
                                                    ofBuffer:(RDNA4IndirectCommandBuffer *)source
                                               toDestination:(RDNA4IndirectCommandBuffer *)destination
                                            destinationIndex:destinationIndex
                                                 commandBuffer:_cb
                                                        reason:&problem])
        [_cb rdna4Fail:[NSString stringWithFormat:@"copyIndirectCommandBuffer [%lu,+%lu) -> %lu: %@",
                        (unsigned long)sourceRange.location, (unsigned long)sourceRange.length,
                        (unsigned long)destinationIndex, problem]];
}
- (void)optimizeIndirectCommandBuffer:(id<MTLIndirectCommandBuffer>)buffer withRange:(NSRange)range {
    if (_ended) { [_cb rdna4Fail:@"optimizeIndirectCommandBuffer after endEncoding"]; return; }
    if ([_cb rdna4Error]) return;
    if (![buffer isKindOfClass:[RDNA4IndirectCommandBuffer class]]) {
        [_cb rdna4Fail:@"optimizeIndirectCommandBuffer requires an RDNA4IndirectCommandBuffer"];
        return;
    }
#ifdef VK_VERSION_1_0
    [_cb rdna4RetainEncoded:buffer];
#else
    [_cb rdna4Retain:buffer];
#endif
    NSString *problem = nil;
    if (![(RDNA4IndirectCommandBuffer *)buffer rdna4ValidateRange:range reason:&problem])
        [_cb rdna4Fail:[NSString stringWithFormat:@"optimizeIndirectCommandBuffer [%lu,+%lu): %@",
                        (unsigned long)range.location, (unsigned long)range.length, problem]];
    // The CPU representation has no driver command stream to reorder.
}
@end

#ifndef GARNET_METAL_INTERNAL_H
@interface GarnetDevice (RDNA4IndirectCommandBuffers)
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                                       maxCommandCount:(NSUInteger)maxCommandCount
                                                                options:(MTLResourceOptions)options;
@end
#endif

@implementation GarnetDevice (RDNA4IndirectCommandBuffers)
- (id<MTLIndirectCommandBuffer>)newIndirectCommandBufferWithDescriptor:(MTLIndirectCommandBufferDescriptor *)descriptor
                                                       maxCommandCount:(NSUInteger)maxCommandCount
                                                                options:(MTLResourceOptions)options {
    NSError *error = nil;
    RDNA4IndirectCommandBuffer *buffer = [[RDNA4IndirectCommandBuffer alloc] initWithDevice:self
                                                                                 descriptor:descriptor
                                                                           maxCommandCount:maxCommandCount
                                                                                    options:options
                                                                                      error:&error];
    if (!buffer) {
        RDNA4LOG_WARN("newIndirectCommandBufferWithDescriptor: refused: %s", error.localizedDescription.UTF8String);
        return nil;
    }
    if ([buffer rdna4IsComputeICB]) {
        NSUInteger maxKernelBinds = 0;
        (void)rdna4icb_read_uint(descriptor, @selector(maxKernelBufferBindCount), &maxKernelBinds);
        RDNA4LOG("newIndirectCommandBufferWithDescriptor: %lu compute command(s), %lu bytes, commandTypes 0x%lx inheritPipeline %d inheritBuffers %d kernelBindCount %lu",
                 (unsigned long)maxCommandCount, (unsigned long)buffer.size,
                 (unsigned long)descriptor.commandTypes, descriptor.inheritPipelineState,
                 descriptor.inheritBuffers, (unsigned long)maxKernelBinds);
    } else {
        RDNA4LOG("newIndirectCommandBufferWithDescriptor: %lu command(s), %lu bytes, commandTypes 0x%lx inheritPipeline %d inheritBuffers %d bind counts %lu/%lu",
                 (unsigned long)maxCommandCount, (unsigned long)buffer.size,
                 (unsigned long)descriptor.commandTypes, descriptor.inheritPipelineState,
                 descriptor.inheritBuffers, (unsigned long)descriptor.maxVertexBufferBindCount,
                 (unsigned long)descriptor.maxFragmentBufferBindCount);
    }
    return (id<MTLIndirectCommandBuffer>)buffer;
}
@end


#endif
