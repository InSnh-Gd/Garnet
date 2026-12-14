// garnet_dgc_execute.m - GarnetMetal modular compilation unit: VK_EXT_device_generated_commands
// compute and render indirect command buffer execution.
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

#ifndef RDNA4_DGC_EXECUTE_INC
#define RDNA4_DGC_EXECUTE_INC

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
    if (!reqSize || !RDNA4R.bufferAddress || RDNA4R.coreDev.vk.get_buffer_device_address == NULL) return nil;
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

@implementation RDNA4RenderEncoder (RDNA4DGCExecute)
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
        .kill_switch = rdna4_dgc_kill_switch_cached(),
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
        } else if (writable && t) {
            RDNA4Texture *wroot = t;
            while (wroot->_parentTex) wroot = wroot->_parentTex;
            if (wroot->_parentBuf) [self->_cb rdna4IOWritten:t];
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
    gm_draw_dirty_on_subcb_rollover(&_dd);
    _cleanFastOk = NO;
    _vbDirtyMask = ~0u;
    return YES;
}
@end

@implementation RDNA4ComputeEncoder (RDNA4DGCExecute)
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
        .kill_switch = rdna4_dgc_kill_switch_cached(),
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
    if ([primary rdna4ICBUsesV4Slots]) return NO;
    VkPipelineLayout sharedPl = [primary icbLayout];
    VkDescriptorSetLayout sharedDsl = [primary icbDsl];
    if (!sharedPl || !sharedDsl) return NO;
    for (RDNA4ComputePipelineState *P in cands) {
        if ([P rdna4ICBUsesV4Slots] || [P icbLayout] != sharedPl || [P icbDsl] != sharedDsl) return NO;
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

    /* RADV IES requires VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT on ICB compute pipelines (wire when rdna4PrepareICBGPUVariant is re-enabled). */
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
@end
#endif

#endif /* RDNA4_DGC_EXECUTE_INC */
