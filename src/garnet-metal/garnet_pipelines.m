// garnet_pipelines.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_argument_descriptor_scan.h"
#include "garnet_buffer_registry.h"
#include "garnet_gpl.h"
#include "garnet_hotswap.h"
#include "garnet_counters.h"
#include "garnet_fragment_output.h"
#include "garnet_fallback_spv.h"
#include "garnet_vertex_divisor.h"
#include "garnet_render_pso_cache.h"
#include "garnet_pipelines_internal.h"


// ---------------------------------------------------------------------------------------------------------------
// RDNA4RenderPipelineState (10d/11e): SPIR-V from Resources/spvcache/<sha256(bitcodeData)>.spv -> VkPipeline variants.
// ---------------------------------------------------------------------------------------------------------------
_Static_assert((uint32_t)MTLVertexStepFunctionConstant == GARNET_VSTEP_CONSTANT &&
               (uint32_t)MTLVertexStepFunctionPerVertex == GARNET_VSTEP_PER_VERTEX &&
               (uint32_t)MTLVertexStepFunctionPerInstance == GARNET_VSTEP_PER_INSTANCE,
               "garnet_vertex_divisor.h step functions must match Metal");
_Static_assert((uint32_t)VK_PRIMITIVE_TOPOLOGY_POINT_LIST == GARNET_VK_TOPO_POINT_LIST &&
               (uint32_t)VK_PRIMITIVE_TOPOLOGY_LINE_LIST == GARNET_VK_TOPO_LINE_LIST &&
               (uint32_t)VK_PRIMITIVE_TOPOLOGY_LINE_STRIP == GARNET_VK_TOPO_LINE_STRIP &&
               (uint32_t)VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST == GARNET_VK_TOPO_TRIANGLE_LIST &&
               (uint32_t)VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP == GARNET_VK_TOPO_TRIANGLE_STRIP,
               "garnet_gpl.h topology constants must match Vulkan");
_Static_assert((uint32_t)VK_SHADER_STAGE_VERTEX_BIT == GARNET_VK_STAGE_VERTEX_BIT &&
               (uint32_t)VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT == GARNET_VK_STAGE_TESS_EVAL_BIT &&
               (uint32_t)VK_SHADER_STAGE_FRAGMENT_BIT == GARNET_VK_STAGE_FRAGMENT_BIT,
               "garnet_gpl.h shader stage constants must match Vulkan");
_Static_assert((uint32_t)VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT == RDNA4T_FB_VALID_BIT &&
               (uint32_t)VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT == RDNA4T_FB_CACHE_HIT_BIT &&
               (uint32_t)VK_PIPELINE_CREATION_FEEDBACK_BASE_PIPELINE_ACCELERATION_BIT == RDNA4T_FB_BASE_ACCEL_BIT,
               "garnet_t1.h pipeline feedback bits must match Vulkan 1.3");
_Static_assert((int)VK_PIPELINE_COMPILE_REQUIRED == GARNET_VK_PIPELINE_COMPILE_REQUIRED,
               "garnet_async_pso.h VK_PIPELINE_COMPILE_REQUIRED must match Vulkan 1.3");

// ---- Device-wide GPL library + canonical VkRenderPass / VkPipelineLayout cache ----
static pthread_mutex_t rdna4_gpl_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static garnet_gpl_cache_t rdna4_gpl_cache;

static void rdna4_gpl_destroy_handle_cb(uint32_t kind, uintptr_t handle, uintptr_t aux_handle, void *ctx) {
    (void)ctx;
    if (!RDNA4R.ok || !handle) return;
    if (kind == GARNET_GPL_HANDLE_PIPELINE) {
        vkDestroyPipeline(RDNA4R.dev, (VkPipeline)handle, NULL);
    } else if (kind == GARNET_GPL_HANDLE_RENDER_PASS) {
        vkDestroyRenderPass(RDNA4R.dev, (VkRenderPass)handle, NULL);
    } else if (kind == GARNET_GPL_HANDLE_PIPELINE_LAYOUT) {
        vkDestroyPipelineLayout(RDNA4R.dev, (VkPipelineLayout)handle, NULL);
        if (aux_handle) vkDestroyDescriptorSetLayout(RDNA4R.dev, (VkDescriptorSetLayout)aux_handle, NULL);
    }
}

static uint64_t rdna4_gpl_completed_epoch(void) {
    uint64_t comp = 0ull;
    pthread_mutex_lock(&RDNA4P.mu);
    if (RDNA4P.on) comp = RDNA4P.p.completed;
    pthread_mutex_unlock(&RDNA4P.mu);
    return comp;
}

static uint64_t rdna4_gpl_next_retire_epoch(void) {
    uint64_t sub = UINT64_MAX;
    pthread_mutex_lock(&RDNA4P.mu);
    if (RDNA4P.on) sub = RDNA4P.p.submitted;
    pthread_mutex_unlock(&RDNA4P.mu);
    return sub;
}

static void rdna4_gpl_drain_retired_locked(void) {
    if (!rdna4_gpl_cache.retired_count) return;
    const uint64_t comp = rdna4_gpl_completed_epoch();
    (void)garnet_gpl_cache_drain_retired(&rdna4_gpl_cache, comp, rdna4_gpl_destroy_handle_cb, NULL);
}

// Non-blocking Vulkan 1.3 cache-control probe: returns GARNET_PROBE_HIT with *outPipe populated
// on an instant cache hit, GARNET_PROBE_COMPILE_REQUIRED when compilation would block, or GARNET_PROBE_ERROR.
static garnet_vk_probe_result_t rdna4_gpl_probe_graphics_pipeline(
    VkPipelineCache pc, const VkGraphicsPipelineCreateInfo *baseCi, VkPipeline *outPipe)
{
    if (outPipe) *outPipe = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !RDNA4R.pipelineCacheControl || !baseCi || !outPipe)
        return GARNET_PROBE_COMPILE_REQUIRED;
    VkGraphicsPipelineCreateInfo probeCi = *baseCi;
    probeCi.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(RDNA4R.dev, pc, 1u, &probeCi, NULL, &p);
    garnet_vk_probe_result_t res = garnet_vk_probe_classify((int)r);
    if (res == GARNET_PROBE_HIT && p) {
        *outPipe = p;
        return GARNET_PROBE_HIT;
    }
    if (p) vkDestroyPipeline(RDNA4R.dev, p, NULL);
    return res;
}

static void rdna4_record_gfx_feedback(const VkPipelineCreationFeedback *pipeFb,
                                      const VkPipelineCreationFeedback *stageFbs,
                                      uint32_t stageCount, int *outCacheHit) {
    if (outCacheHit) *outCacheHit = -1;
    if (!RDNA4R.pipelineCreationFeedback || !pipeFb) return;
    uint64_t stageDur = 0ull;
    for (uint32_t i = 0u; i < stageCount && stageFbs; i++) {
        if (stageFbs[i].flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)
            stageDur += stageFbs[i].duration;
    }
    int hit = rdna4t_pipe_fb_record(&T1.gfxFb, (uint32_t)pipeFb->flags, pipeFb->duration, stageDur);
    if (outCacheHit) *outCacheHit = hit;
}

   // bundle 10: nd = 1 when ads[na] is the depth/stencil attachment

// Returns the cached SPIR-V for fn, or nil with *err code 40 (no bitcodeData) / 41 (miss, or RDNA4M_FORCE_FALLBACK).
// *fname gets the function name for logs; *meta the <sha>.meta.json sidecar when present. Reflection reads the entry-point name out of the SPIR-V itself.
static NSData *rdna4_spv_lookup_impl(id fn, const char *role, uint32_t rasterSamples, NSError **err, NSString **fname, NSData **metaDataOut, NSDictionary **meta) {
    (void)rasterSamples;
    if (metaDataOut) *metaDataOut = nil;
    if (meta) *meta = nil;
    NSData *bc = rdna4_fn_bitcode_data(fn);
    if (fname) *fname = (fn && [fn respondsToSelector:@selector(name)]) ? [fn name] : @"?";
    if (!bc.length) {
        RDNA4_ONCE("function '%s' (class %s) has no bitcodeData: a Core Image / stitched library function (or a binary archive function) the translator cannot see; no pipeline is built for it", (fn && [fn respondsToSelector:@selector(name)]) ? [[fn name] UTF8String] : "?", fn ? class_getName(object_getClass(fn)) : "nil");
        if (err) *err = rdna4_err(40, [NSString stringWithFormat:@"%s function has no bitcodeData", role]); return nil; }
    if (rdna4_force_fallback()) { if (err) *err = rdna4_err(41, [NSString stringWithFormat:@"RDNA4M_FORCE_FALLBACK: %s treated as a spvcache miss", role]); return nil; }
    NSString *sha = rdna4_fn_air_sha(fn) ?: rdna4_sha256hex(bc);
    NSString *path = nil; NSData *spv = nil;
    RDNA4LinkCtx *lk = rdna4_lk_for(fn);
    if (lk && lk->linkageError) {
        if (err) *err = lk->linkageError;
        return nil;
    }
    const BOOL linkedOnly = lk && lk->useStage2 && lk->requireStage2;
    NSArray<NSString *> *searchKeys = lk ? (linkedOnly ? @[ lk->lsha ] : @[ lk->lsha, sha ]) : @[ sha ];
    NSData *foundMetaData = nil;
    NSDictionary *foundMeta = nil;
    BOOL fromMem = NO;
    for (NSString *cs in searchKeys) {
        for (NSString *dir in rdna4_spv_dirs()) {
            path = [dir stringByAppendingPathComponent:[cs stringByAppendingString:@".spv"]];
            NSData *cand = [NSData dataWithContentsOfFile:path];
            if (cand.length < 20 || (cand.length & 3)) continue;
            NSString *mpath = [dir stringByAppendingPathComponent:[cs stringByAppendingString:@".meta.json"]];
            NSData *mdata = [NSData dataWithContentsOfFile:mpath];
            if (!mdata.length || !rdna4x_v4_meta_is_compatible((const char *)mdata.bytes, mdata.length, 0))
                continue;
            NSDictionary *mobj = nil;
            if (meta && (!metaDataOut || rdna4x_v4_meta_needs_json_dict((const char *)mdata.bytes, mdata.length))) {
                id parsed = [NSJSONSerialization JSONObjectWithData:mdata options:0 error:NULL];
                if (![parsed isKindOfClass:[NSDictionary class]]) continue;
                mobj = (NSDictionary *)parsed;
            }
            spv = cand;
            foundMetaData = mdata;
            foundMeta = mobj;
            break;
        }
        if (!spv && rdna4x_v4_memcache_active()) {
            NSData *mspv = nil; NSDictionary *mmeta = nil;
            if (rdna4x_v4_memcache_lookup(cs, &mspv, (meta || metaDataOut) ? &mmeta : NULL, NULL) &&
                mspv.length >= 20 && !(mspv.length & 3)) {
                spv = mspv; foundMeta = mmeta; fromMem = YES; path = @RDNA4X_MEMCACHE_DIR;
            }
        }
        if (spv) { sha = cs; break; }
    }
    if (!spv) { if (err) *err = rdna4_err(41, [NSString stringWithFormat:@"spvcache miss for %s: %@", role, [[rdna4_spv_dirs().firstObject stringByAppendingPathComponent:sha] stringByAppendingString:@".spv"]]); return nil; }
    if (metaDataOut) *metaDataOut = foundMetaData;
    if (meta) *meta = foundMeta;
    if (fromMem) {
        RDNA4LOG("spvcache hit %s: :memory:/%s (%lu bytes%s)", role, sha.UTF8String, (unsigned long)spv.length, (foundMeta || foundMetaData) ? ", meta" : ", no meta");
        return spv;
    }
    rdna4x_touch_hit(path, sha);
    RDNA4LOG("spvcache hit %s: %s (%lu bytes%s)", role, path.UTF8String, (unsigned long)spv.length, (foundMeta || foundMetaData) ? ", meta" : ", no meta");
    return spv;
}

GARNET_INTERNAL NSData *rdna4_spv_lookup_raw(id fn, const char *role, uint32_t rasterSamples, NSError **err, NSString **fname, NSData **metaData, NSDictionary **meta) {
    uint64_t t_ = rdna4_now(); NSData *d = rdna4_spv_lookup_impl(fn, role, rasterSamples, err, fname, metaData, meta); rdna4t_add(&T1.spv, rdna4_now() - t_); return d;
}

GARNET_INTERNAL NSData *rdna4_spv_lookup_samples(id fn, const char *role, uint32_t rasterSamples, NSError **err, NSString **fname, NSDictionary **meta) {
    return rdna4_spv_lookup_raw(fn, role, rasterSamples, err, fname, NULL, meta);
}

GARNET_INTERNAL NSData *rdna4_spv_lookup(id fn, const char *role, NSError **err, NSString **fname, NSDictionary **meta) {
    return rdna4_spv_lookup_samples(fn, role, 0u, err, fname, meta);
}

GARNET_INTERNAL VkShaderModule rdna4_spv_module(const void *code, size_t bytes, const char *role, NSError **err) {
    VkShaderModuleCreateInfo smc = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = bytes, .pCode = code };
    VkShaderModule m = VK_NULL_HANDLE; uint64_t t_ = rdna4_now(); VkResult r = vkCreateShaderModule(RDNA4R.dev, &smc, NULL, &m); rdna4t_add(&T1.shm, rdna4_now() - t_);
    if (r != VK_SUCCESS) { if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"vkCreateShaderModule(%s) = %d", role, r]); return VK_NULL_HANDLE; }
    return m;
}

// ---- Shared ABI v4 layout, Set-0 descriptor, and PushField input helpers ----
GARNET_INTERNAL BOOL rdna4_v4_create_set0_and_layout(
    const rdna4x_v4_bind_plan_t *plan, VkDescriptorSetLayout *outSet0Dsl, VkPipelineLayout *outPl,
    VkSampler outSamps[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS], uint32_t outIdx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS],
    BOOL *outUsePushDesc, NSError **err)
{
    if (!plan || !outSet0Dsl || !outPl) return NO;
    *outSet0Dsl = VK_NULL_HANDLE;
    *outPl = VK_NULL_HANDLE;
    const BOOL usePushDesc = rdna4x_v4_can_use_push_desc(
        (RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet) ? 1 : 0, RDNA4R.maxPushDesc, plan) ? YES : NO;
    if (outUsePushDesc) *outUsePushDesc = usePushDesc;
    VkDescriptorSetLayoutBinding bnd[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0; i < plan->nset0 && i < RDNA4X_V4_MAX_SET0; i++) {
        bnd[i] = (VkDescriptorSetLayoutBinding){
            .binding = plan->set0[i].binding,
            .descriptorType = (VkDescriptorType)plan->set0[i].vk_type,
            .descriptorCount = plan->set0[i].count ? plan->set0[i].count : 1u,
            .stageFlags = (VkShaderStageFlags)(plan->set0[i].stage_mask ? plan->set0[i].stage_mask : VK_SHADER_STAGE_ALL),
        };
    }
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = usePushDesc ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0u,
        .bindingCount = plan->nset0,
        .pBindings = plan->nset0 ? bnd : NULL,
    };
    VkResult vr = vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, outSet0Dsl);
    if (vr != VK_SUCCESS) {
        if (err) *err = rdna4_err(50, [NSString stringWithFormat:@"v4 vkCreateDescriptorSetLayout(set0) = %d", (int)vr]);
        return NO;
    }
    if (plan->uses_bindless_heap || plan->nconstexpr > 0u) {
        if (!rdna4_v4_bindless_ensure(err)) {
            vkDestroyDescriptorSetLayout(RDNA4R.dev, *outSet0Dsl, NULL);
            *outSet0Dsl = VK_NULL_HANDLE;
            return NO;
        }
    }
    for (uint32_t i = 0; i < plan->nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++) {
        if (!rdna4_v4_register_constexpr_sampler(&plan->constexpr_samplers[i], &outSamps[i], &outIdx[i], err)) {
            for (uint32_t j = 0; j < i; j++) {
                rdna4_v4_release_constexpr_sampler(outIdx[j], outSamps[j]);
                outIdx[j] = 0u; outSamps[j] = VK_NULL_HANDLE;
            }
            vkDestroyDescriptorSetLayout(RDNA4R.dev, *outSet0Dsl, NULL);
            *outSet0Dsl = VK_NULL_HANDLE;
            return NO;
        }
    }
    VkDescriptorSetLayout sets[2] = { *outSet0Dsl, rdna4_v4_bindless_layout() };
    const uint32_t nsets = plan->uses_bindless_heap ? 2u : (plan->nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = (VkShaderStageFlags)(plan->push_stage_mask ? plan->push_stage_mask : VK_SHADER_STAGE_ALL),
        .offset = plan->push_range_offset,
        .size = plan->push_range_size,
    };
    const BOOL isGfxPlan = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL) == NULL;
    VkPipelineLayoutCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .flags = (RDNA4R.gplExt && isGfxPlan) ? VK_PIPELINE_LAYOUT_CREATE_INDEPENDENT_SETS_BIT_EXT : 0u,
        .setLayoutCount = nsets,
        .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = plan->push_range_size ? 1u : 0u,
        .pPushConstantRanges = plan->push_range_size ? &pcr : NULL,
    };
    vr = vkCreatePipelineLayout(RDNA4R.dev, &pci, NULL, outPl);
    if (vr != VK_SUCCESS) {
        for (uint32_t i = 0; i < plan->nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++) {
            rdna4_v4_release_constexpr_sampler(outIdx[i], outSamps[i]);
            outIdx[i] = 0u; outSamps[i] = VK_NULL_HANDLE;
        }
        vkDestroyDescriptorSetLayout(RDNA4R.dev, *outSet0Dsl, NULL);
        *outSet0Dsl = VK_NULL_HANDLE;
        if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"v4 vkCreatePipelineLayout = %d", (int)vr]);
        return NO;
    }
    return YES;
}

GARNET_INTERNAL void rdna4_v4_fill_stage_inputs(
    const rdna4x_v4_stage_plan_t *sp, const RDNA4StageState *st, const uint32_t *constexprIdx, uint64_t zeroAddr, rdna4x_v4_stage_inputs_t *out)
{
    /* Only zero the small scalar tail; every array slot read by rdna4x_v4_pack_stage_push is filled on demand from sp->push[]. */
    memset(&out->fetched_color, 0, sizeof(*out) - offsetof(rdna4x_v4_stage_inputs_t, fetched_color));
    out->zero_addr = zeroAddr;
    if (!sp || sp->npush == 0u) return;
    for (uint32_t fi = 0u; fi < sp->npush; fi++) {
        const rdna4x_v4_push_entry_t *f = &sp->push[fi];
        const uint32_t i = f->slot_index;
        switch (f->kind) {
        case RDNA4X_V4_PF_SLOT_GUEST_BASE:
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER && i < 31u) {
                if (st && ((st->bufMask >> i) & 1u) && st->buf[i].b) {
                    out->buf_gpu_addr[i] = [st->buf[i].b gpuAddress];
                    out->buf_bind_offset[i] = (uint64_t)st->buf[i].off;
                } else {
                    out->buf_gpu_addr[i] = 0ull;
                    out->buf_bind_offset[i] = 0ull;
                }
            } else if (f->slot_class == RDNA4X_V4_SLOT_TEXTURE && i < 128u) {
                RDNA4Texture *t = (st && st->tex[i]) ? st->tex[i] : nil;
                out->tex_res_id[i] = t ? rdna4_v4_texture_resource_id(t) : 0ull;
            } else if (f->slot_class == RDNA4X_V4_SLOT_SAMPLER && i < 16u) {
                RDNA4SamplerStorage *storage = (st && st->smp[i]) ? [st->smp[i] rdna4Storage] : nil;
                out->samp_res_id[i] = storage ? rdna4_v4_sampler_storage_resource_id(storage) : 0ull;
            }
            break;
        case RDNA4X_V4_PF_SLOT_BOUNDS:
            if (f->slot_class == RDNA4X_V4_SLOT_BUFFER && i < 31u) {
                if (st && ((st->bufMask >> i) & 1u) && st->buf[i].b) {
                    out->buf_gpu_addr[i] = [st->buf[i].b gpuAddress];
                    out->buf_bind_offset[i] = (uint64_t)st->buf[i].off;
                    out->buf_length[i] = (uint64_t)st->buf[i].len;
                } else {
                    out->buf_gpu_addr[i] = 0ull;
                    out->buf_bind_offset[i] = 0ull;
                    out->buf_length[i] = 0ull;
                }
            }
            break;
        case RDNA4X_V4_PF_SLOT_BIND_OFFSET:
            if (i < 31u) {
                uint32_t residual = 0u;
                if (st && ((st->bufMask >> i) & 1u) && st->buf[i].b) {
                    uint64_t vo = 0ull, vr = 0ull;
                    int uz = 0;
                    if (rdna4x_v4_compute_set0_buf_window((uint64_t)st->buf[i].vkOff, (uint64_t)st->buf[i].off,
                                                          (uint64_t)st->buf[i].len,
                                                          RDNA4R.lim.minStorageBufferOffsetAlignment,
                                                          RDNA4R.lim.maxStorageBufferRange,
                                                          &vo, &vr, &residual, &uz) && uz)
                        residual = 0u;
                }
                out->buf_desc_residual[i] = residual;
            }
            break;
        case RDNA4X_V4_PF_TEX_LEVELS:
            if (i < 128u) out->tex_levels[i] = (st && st->tex[i]) ? (uint32_t)[st->tex[i] mipmapLevelCount] : 0u;
            break;
        case RDNA4X_V4_PF_TEX_LEVEL_BASE:
            if (i < 128u) out->tex_level_base[i] = (st && st->tex[i]) ? rdna4_v4_texture_level_base(st->tex[i]) : 0u;
            break;
        case RDNA4X_V4_PF_TEX_INT_CHANNELS:
            if (i < 128u) {
                RDNA4Texture *t = (st && st->tex[i]) ? st->tex[i] : nil;
                const rdna4x_v4_xlib *xl = t ? rdna4x_v4_ensure_xlib(NULL) : NULL;
                out->tex_int_channels[i] = t ? rdna4x_v4_query_int_channels(xl, (uint32_t)[t pixelFormat]) : 0u;
            }
            break;
        case RDNA4X_V4_PF_BICUBIC_TEXELS:
            if (i < 128u) {
                RDNA4Texture *t = (st && st->tex[i]) ? st->tex[i] : nil;
                if (!t) {
                    out->tex_bicubic[i] = RDNA4X_V4_BICUBIC_TEXELS_UNBOUND;
                } else {
                    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
                    out->tex_bicubic[i] = rdna4x_v4_query_bicubic_texels(xl, (uint32_t)[t pixelFormat], [t swizzleKey]);
                }
            }
            break;
        case RDNA4X_V4_PF_CONSTEXPR_SAMPLER:
            if (i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS)
                out->constexpr_samp_idx[i] = constexprIdx ? constexprIdx[i] : 0u;
            break;
        case RDNA4X_V4_PF_VBUF_STRIDE:
        case RDNA4X_V4_PF_STAGE_IN_STRIDE:
            if (i < 31u) out->vbuf_stride[i] = (st && ((st->bufMask >> i) & 1u)) ? st->buf[i].attrStride : 0u;
            break;
        case RDNA4X_V4_PF_INSTANCE_COUNT:
        case RDNA4X_V4_PF_RT_SIDECAR_ADDR:
            if (i < 31u) {
                out->as_instance_count[i] = 0u;
                out->rt_sidecar_bda[i] = 0ull;
                out->rt_sidecar_curve_off[i] = 0u;
                out->rt_sidecar_motion_off[i] = 0u;
                id asObj = (st && i < RDNA4RTR_MAX_BUFFER_SLOTS) ? st->rt.as[i] : nil;
                GarnetASPrimData *pd = asObj ? [(id<GarnetASInternal>)asObj rdna4CurrentPrimData] : nil;
                if (pd) {
                    if (pd->_kind != RDNA4RT_PRIM_KIND_BLAS) {
                        out->as_instance_count[i] = pd->_count;
                        /* shortcut: multi-BLAS TLAS curve/motion sidecars require prim-registry BDA lookup per instance;
                         * unwrap single-BLAS TLAS directly until multi-BLAS sidecar dispatch table lands. */
                        if (pd->_referencedPrimData.count == 1u) pd = pd->_referencedPrimData[0];
                    }
                    if (pd->_kind == RDNA4RT_PRIM_KIND_BLAS && pd->_bda != 0ull) {
                        out->rt_sidecar_bda[i] = (uint64_t)pd->_bda;
                        out->rt_sidecar_curve_off[i] = pd->_entryStride;
                        out->rt_sidecar_motion_off[i] = pd->_refOffset;
                    }
                }
            }
            break;
        default:
            break;
        }
    }
}

GARNET_INTERNAL BOOL rdna4_v4_bind_set0(
    RDNA4CommandBuffer *cb, id dev, VkCommandBuffer cmd, VkPipelineBindPoint bp,
    VkPipelineLayout layout, VkDescriptorSetLayout dsl, BOOL usePushDesc, const rdna4x_v4_bind_plan_t *plan,
    const RDNA4StageState *vSt, const RDNA4StageState *fSt, const RDNA4StageState *cSt)
{
    if (!plan || plan->nset0 == 0u) return YES;
    const BOOL doPush = usePushDesc && RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet != NULL;
    VkDescriptorSet set0 = VK_NULL_HANDLE;
    if (!doPush) {
        set0 = [cb rdna4AllocSet:dsl];
        if (!set0) { [cb rdna4Fail:@"v4 failed to allocate Set-0 descriptor set"]; return NO; }
    }
    RDNA4Buffer *zbuf = nil;
    VkWriteDescriptorSet writes[RDNA4X_V4_MAX_SET0];
    VkDescriptorBufferInfo bufInfos[RDNA4X_V4_MAX_SET0];
    VkDescriptorImageInfo imgInfos[RDNA4X_V4_MAX_SET0];
    VkWriteDescriptorSetAccelerationStructureKHR asInfos[RDNA4X_V4_MAX_SET0];
    VkAccelerationStructureKHR asHandles[RDNA4X_V4_MAX_SET0];
    uint32_t nw = 0u;
    for (uint32_t i = 0; i < plan->nset0 && i < RDNA4X_V4_MAX_SET0; i++) {
        const rdna4x_v4_set0_binding_t *b = &plan->set0[i];
        const RDNA4StageState *st = (b->slot_stage == RDNA4X_V4_STAGE_VERTEX) ? vSt
                                  : (b->slot_stage == RDNA4X_V4_STAGE_FRAGMENT) ? fSt : cSt;
        if (b->source_kind == RDNA4X_V4_SET0_SRC_BUFFER) {
            VkBuffer vb = VK_NULL_HANDLE;
            VkDeviceSize voff = 0u;
            VkDeviceSize vlen = 0u;
            BOOL bound = NO;
            if (st && b->slot_index < 31u && ((st->bufMask >> b->slot_index) & 1u) && st->buf[b->slot_index].b) {
                const RDNA4BufSlot sl = st->buf[b->slot_index];
                if (sl.dev != dev) {
                    [cb rdna4Fail:[NSString stringWithFormat:@"v4 Set-0 buffer slot %u belongs to another device", b->slot_index]];
                    return NO;
                }
                uint64_t wo = 0ull, wr = 0ull;
                uint32_t wres = 0u;
                int useZero = 0;
                if (!rdna4x_v4_compute_set0_buf_window((uint64_t)sl.vkOff, (uint64_t)sl.off, (uint64_t)sl.len,
                                                       RDNA4R.lim.minStorageBufferOffsetAlignment,
                                                       RDNA4R.lim.maxStorageBufferRange,
                                                       &wo, &wr, &wres, &useZero)) {
                    [cb rdna4Fail:[NSString stringWithFormat:@"v4 Set-0 buffer slot %u offset %lu exceeds length %lu",
                                   b->slot_index, (unsigned long)sl.off, (unsigned long)sl.len]];
                    return NO;
                }
                if (!useZero) {
                    [cb rdna4RetainEncoded:sl.b];
                    vb = sl.vkBuf;
                    voff = (VkDeviceSize)wo;
                    vlen = (VkDeviceSize)wr;
                    bound = YES;
                }
            }
            if (!bound) {
                if (!zbuf) {
                    NSError *e = nil;
                    zbuf = rdna4_v4_zero_buffer(dev, &e);
                    if (!zbuf) { [cb rdna4Fail:e.localizedDescription ?: @"v4 zero buffer unavailable"]; return NO; }
                    [cb rdna4RetainEncoded:zbuf];
                }
                vb = [zbuf vkBuffer];
                voff = [zbuf rdna4VkOffset];
                vlen = [zbuf length];
            }
            bufInfos[nw] = (VkDescriptorBufferInfo){ .buffer = vb, .offset = voff, .range = vlen };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set0,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = (VkDescriptorType)b->vk_type,
                .pBufferInfo = &bufInfos[nw],
            };
            nw++;
        } else if (b->source_kind == RDNA4X_V4_SET0_SRC_AS) {
            VkAccelerationStructureKHR h = VK_NULL_HANDLE;
            if (st && b->slot_index < RDNA4RTR_MAX_BUFFER_SLOTS && st->rt.as[b->slot_index]) {
                id<GarnetASInternal> asObj = (id<GarnetASInternal>)st->rt.as[b->slot_index];
                const uint32_t depth = [asObj rdna4NestingDepth];
                if (depth > 1u && !plan->uses_multi_level_rt) {
                    [cb rdna4Fail:[NSString stringWithFormat:
                        @"v4 multi-level acceleration structure (depth %u) requires a pipeline compiled with MSL 3.2 max_levels<3>",
                        depth]];
                    return NO;
                }
                GarnetASHandle *ash = [asObj rdna4CurrentHandle];
                if (ash) {
                    h = ash->_vkAS;
                    [cb rdna4RetainEncoded:ash];
                }
                GarnetASPrimData *pd = [asObj rdna4CurrentPrimData];
                if (pd) [cb rdna4RetainEncoded:pd];
            }
            if (!h) {
                [cb rdna4Fail:[NSString stringWithFormat:@"v4 Set-0 acceleration structure slot %u unbound", b->slot_index]];
                return NO;
            }
            asHandles[nw] = h;
            asInfos[nw] = (VkWriteDescriptorSetAccelerationStructureKHR){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR,
                .accelerationStructureCount = 1u,
                .pAccelerationStructures = &asHandles[nw],
            };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = &asInfos[nw],
                .dstSet = set0,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR,
            };
            nw++;
        } else if (b->source_kind == RDNA4X_V4_SET0_SRC_INPUT) {
            RDNA4Texture *att = (st && b->slot_index < 8u) ? st->att[b->slot_index] : nil;
            if (!att) {
                [cb rdna4Fail:[NSString stringWithFormat:@"v4 Set-0 input attachment %u unbound", b->slot_index]];
                return NO;
            }
            VkImageView av = [att rdna4AttViewLevel:0u];
            imgInfos[nw] = (VkDescriptorImageInfo){ .imageView = av ?: [att vkView], .imageLayout = VK_IMAGE_LAYOUT_GENERAL };
            writes[nw] = (VkWriteDescriptorSet){
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .dstSet = set0,
                .dstBinding = b->binding,
                .descriptorCount = 1u,
                .descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                .pImageInfo = &imgInfos[nw],
            };
            nw++;
        }
    }
    if (doPush) {
        if (nw) RDNA4R.cmdPushDescSet(cmd, bp, layout, 0u, nw, writes);
    } else {
        if (nw) vkUpdateDescriptorSets(RDNA4R.dev, nw, writes, 0u, NULL);
        vkCmdBindDescriptorSets(cmd, bp, layout, 0u, 1u, &set0, 0u, NULL);
    }
    return YES;
}

static os_unfair_lock rdna4_render_pso_cache_lock = OS_UNFAIR_LOCK_INIT;
static garnet_render_pso_cache_t rdna4_render_pso_cache;

static BOOL rdna4_render_pso_cache_disabled(void) {
    const char *env = getenv("GARNET_NO_RENDER_PSO_CACHE");
    return (env && env[0] == '1' && env[1] == '\0') ? YES : NO;
}

static BOOL rdna4_render_pso_build_key(id dev, MTLRenderPipelineDescriptor *d,
                                       RDNA4LinkCtx *vlk, RDNA4LinkCtx *flk,
                                       garnet_render_pso_key_t *out) {
    if (!dev || !d || !d.vertexFunction || !out) return NO;
    if ([d respondsToSelector:@selector(binaryArchives)] && d.binaryArchives.count > 0u) return NO;
    if ([d.vertexFunction respondsToSelector:@selector(patchType)] &&
        [(id<MTLFunction>)d.vertexFunction patchType] != MTLPatchTypeNone)
        return NO;
    if ((vlk && (vlk->visibleFns.count || vlk->intersectionFns.count)) ||
        (flk && (flk->visibleFns.count || flk->intersectionFns.count)))
        return NO;

    id vfn = d.vertexFunction, ffn = d.fragmentFunction;
    NSData *vbc = rdna4_fn_bitcode_data(vfn);
    if (!vbc.length) return NO;
    NSData *fbc = ffn ? rdna4_fn_bitcode_data(ffn) : nil;
    if (ffn && !fbc.length) return NO;

    NSString *vsha = rdna4_fn_air_sha(vfn);
    if (vsha.length != 64u) return NO;
    NSString *fsha = fbc ? rdna4_fn_air_sha(ffn) : nil;
    if (ffn && fsha.length != 64u) return NO;

    garnet_render_pso_key_init(out, (uint64_t)(uintptr_t)(__bridge const void *)dev);
    memcpy(out->vsha, vsha.UTF8String, 64u);
    if (vlk && vlk->lsha.length == 64u) {
        memcpy(out->vlsha, vlk->lsha.UTF8String, 64u);
        out->vlink_flags = 1u | (vlk->useStage2 ? 2u : 0u) | (vlk->requireStage2 ? 4u : 0u);
    }
    if (ffn) {
        out->has_frag = 1u;
        memcpy(out->fsha, fsha.UTF8String, 64u);
        if (flk && flk->lsha.length == 64u) {
            memcpy(out->flsha, flk->lsha.UTF8String, 64u);
            out->flink_flags = 1u | (flk->useStage2 ? 2u : 0u) | (flk->requireStage2 ? 4u : 0u);
        }
    }

    NSString *vname = [vfn respondsToSelector:@selector(name)] ? [vfn name] : @"?";
    NSString *fname = (ffn && [ffn respondsToSelector:@selector(name)]) ? [ffn name] : @"(none)";
    if (!garnet_render_pso_copy_str(out->vname, sizeof out->vname, vname.UTF8String ?: "?")) return NO;
    if (!garnet_render_pso_copy_str(out->fname, sizeof out->fname, fname.UTF8String ?: "(none)")) return NO;
    if (d.label) {
        out->has_label = 1u;
        if (!garnet_render_pso_copy_str(out->label, sizeof out->label, d.label.UTF8String ?: "")) return NO;
    }

    out->raster_enabled = d.isRasterizationEnabled ? 1u : 0u;
    out->alpha_to_coverage = d.isAlphaToCoverageEnabled ? 1u : 0u;
    out->alpha_to_one = ([d respondsToSelector:@selector(isAlphaToOneEnabled)] && d.isAlphaToOneEnabled) ? 1u : 0u;
    out->sample_count = (uint32_t)(d.rasterSampleCount ?: 1u);
    out->max_amp = (uint32_t)([d respondsToSelector:@selector(maxVertexAmplificationCount)] ? d.maxVertexAmplificationCount : 1u);
    out->input_topology = [d respondsToSelector:@selector(inputPrimitiveTopology)] ? (uint32_t)d.inputPrimitiveTopology : 0u;
    out->depth_pf = (uint32_t)d.depthAttachmentPixelFormat;
    out->stencil_pf = (uint32_t)d.stencilAttachmentPixelFormat;

    for (uint32_t i = 0; i < GARNET_RPSO_MAX_COLORS; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (!ca || ca.pixelFormat == MTLPixelFormatInvalid) continue;
        garnet_render_pso_set_color(
            out, i, (uint32_t)ca.pixelFormat, (uint8_t)ca.writeMask,
            ca.isBlendingEnabled ? 1u : 0u,
            (uint8_t)ca.sourceRGBBlendFactor, (uint8_t)ca.destinationRGBBlendFactor,
            (uint8_t)ca.rgbBlendOperation,
            (uint8_t)ca.sourceAlphaBlendFactor, (uint8_t)ca.destinationAlphaBlendFactor,
            (uint8_t)ca.alphaBlendOperation);
    }

    MTLVertexDescriptor *mvd = d.vertexDescriptor;
    if (mvd) {
        uint32_t usedBufMask = 0u;
        for (uint32_t loc = 0u; loc < GARNET_RPSO_MAX_VSLOTS; loc++) {
            MTLVertexAttributeDescriptor *a = mvd.attributes[loc];
            if (!a || a.format == MTLVertexFormatInvalid || a.bufferIndex >= GARNET_RPSO_MAX_VSLOTS) continue;
            out->attrs[out->nattrs++] = (garnet_rpso_vattr_t){
                .format = (uint32_t)a.format,
                .offset = (uint32_t)(a.offset > UINT32_MAX ? UINT32_MAX : a.offset),
                .attribute_index = (uint8_t)loc,
                .buffer_index = (uint8_t)a.bufferIndex,
            };
            usedBufMask |= (1u << (uint32_t)a.bufferIndex);
        }
        for (uint32_t bi = 0u; bi < GARNET_RPSO_MAX_VSLOTS; bi++) {
            MTLVertexBufferLayoutDescriptor *l = mvd.layouts[bi];
            if (!l) continue;
            const BOOL needed = ((usedBufMask >> bi) & 1u) != 0u;
            if (!needed && l.stride == 0u && l.stepFunction == MTLVertexStepFunctionPerVertex && l.stepRate == 1u)
                continue;
            out->layouts[out->nlayouts++] = (garnet_rpso_vlayout_t){
                .stride = (l.stride >= (NSUInteger)UINT32_MAX) ? UINT32_MAX : (uint32_t)l.stride,
                .step_rate = (l.stepRate > (NSUInteger)UINT32_MAX) ? UINT32_MAX : (uint32_t)l.stepRate,
                .buffer_index = (uint8_t)bi,
                .step_function = (uint8_t)l.stepFunction,
            };
        }
    }

    garnet_render_pso_key_finalize(out);
    return YES;
}

static RDNA4RenderPipelineState *rdna4_render_pso_cache_get(id dev, const garnet_render_pso_key_t *key) {
    CFTypeRef hitRef = NULL;
    os_unfair_lock_lock(&rdna4_render_pso_cache_lock);
    void *raw = garnet_render_pso_cache_get(&rdna4_render_pso_cache, key);
    if (raw) hitRef = CFRetain((CFTypeRef)raw);
    os_unfair_lock_unlock(&rdna4_render_pso_cache_lock);
    if (!hitRef) return nil;
    RDNA4RenderPipelineState *hit = (__bridge_transfer RDNA4RenderPipelineState *)hitRef;
    return [hit device] == dev ? hit : nil;
}

static void rdna4_render_pso_cache_put(const garnet_render_pso_key_t *key, RDNA4RenderPipelineState *pso) {
    if (!key || !pso) return;
    CFTypeRef retained = CFBridgingRetain(pso);
    void *evicted = NULL;
    os_unfair_lock_lock(&rdna4_render_pso_cache_lock);
    garnet_render_pso_cache_put(&rdna4_render_pso_cache, key, (void *)retained, &evicted);
    os_unfair_lock_unlock(&rdna4_render_pso_cache_lock);
    if (evicted) CFRelease((CFTypeRef)evicted);
}

@implementation RDNA4RenderPipelineState
static _Atomic uint64_t rdna4_icb_pso_seq;
- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err { return [self initWithDevice:dev descriptor:d options:0 noFallback:NO error:err]; }
- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d noFallback:(BOOL)nofb error:(NSError **)err { return [self initWithDevice:dev descriptor:d options:0 noFallback:nofb error:err]; }
- (const char *)rdna4VName { return _vnm; }
- (const char *)rdna4FName { return _fnm; }
- (uint32_t)rdna4DrawBits { return _drawBits; }
- (BOOL)rdna4HasFragment { return _hasFrag; }
- (BOOL)rdna4IsRenderFallback { return _fallback; }
- (void)rdna4FillFast:(RDNA4RenderPSOFast *)out {
    out->layout = _pl;
    out->dsl[0] = _dsl[0];
    out->dsl[1] = _dsl[1];
    out->pbV = _pbV; out->pbF = _pbF;
    out->npbV = _npbV; out->npbF = _npbF;
    out->need = _need; out->nNeed = _nneed;
    out->argTables = &_argumentTables;
    out->dsVk = _dsVk;
    out->sampleCount = _pc.samples;
    out->maxAmp = _maxAmp ? _maxAmp : 1u;
    out->drawBits = _drawBits;
    out->fetchMax = _fetchMax;
    out->hasFrag = _hasFrag ? 1u : 0u;
    out->hasDS = (_dsVk != VK_FORMAT_UNDEFINED) ? 1u : 0u;
    out->hasDepth = (_dpf != MTLPixelFormatInvalid) ? 1u : 0u;
    out->fetch = _fetch ? 1u : 0u;
    out->isFallback = _fallback ? 1u : 0u;
    out->isTess = _isTess ? 1u : 0u;
    out->isMesh = [self rdna4IsMeshPipeline] ? 1u : 0u;
    out->hasAddrReg = _hasAddressRegistry ? 1u : 0u;
    out->useGpl = _useGpl ? 1u : 0u;
    out->isV4 = _isV4 ? 1u : 0u;
    out->pushStage[0] = _pushStage[0];
    out->pushStage[1] = _pushStage[1];
    out->hasEmbeddedTex[0] = _hasEmbeddedTex[0];
    out->hasEmbeddedTex[1] = _hasEmbeddedTex[1];
}
- (RDNA4RenderPipelineState *)rdna4Real {
    if (_asyncPlaceholder) {
        uintptr_t ap = garnet_async_pso_load_real(&_asyncState);
        if (ap) return (__bridge RDNA4RenderPipelineState *)(void *)ap;
    }
    uintptr_t p = rdna4hs_load(&_realp);
    return p ? (__bridge RDNA4RenderPipelineState *)(void *)p : nil;
}
- (BOOL)rdna4ShouldSkipAsyncDraw {
    return _asyncPlaceholder && garnet_async_pso_should_skip_draw(&_asyncState) ? YES : NO;
}
- (instancetype)initAsyncPlaceholderWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    _dev = dev; _lock = [NSLock new]; _variants = [NSMutableDictionary dictionary];
    _icbVariants = [NSMutableDictionary dictionary]; _gplVsLibs = [NSMutableDictionary dictionary];
    _gplVsShared = [NSMutableSet set]; _owned = [NSMutableArray array];
    if (d.label) _lbl = [d.label copy];
    _fallback = YES;
    _asyncPlaceholder = YES;
    garnet_async_pso_init_pending(&_asyncState);
    _hasFrag = d.fragmentFunction != nil;
    _rastOff = !d.isRasterizationEnabled;
    if (!rdna4_radv_open(err)) return nil;
    NSString *vname = (d.vertexFunction && [d.vertexFunction respondsToSelector:@selector(name)]) ? [d.vertexFunction name] : @"?";
    NSString *fname = (_hasFrag && [d.fragmentFunction respondsToSelector:@selector(name)]) ? [d.fragmentFunction name] : @"(none)";
    strlcpy(_vnm, vname.UTF8String ?: "?", sizeof _vnm);
    strlcpy(_fnm, fname.UTF8String ?: "(none)", sizeof _fnm);
    _drawBits = rdna4df_draw_bits(_fnm);
    _maxAmp = (uint32_t)([d respondsToSelector:@selector(maxVertexAmplificationCount)] ? d.maxVertexAmplificationCount : 1u);
    const char *pcwhy = NULL;
    if (!rdna4pc_config(d.depthAttachmentPixelFormat != MTLPixelFormatInvalid,
                        d.stencilAttachmentPixelFormat != MTLPixelFormatInvalid,
                        (unsigned long)d.rasterSampleCount,
                        d.alphaToCoverageEnabled ? 1 : 0, rdna4_ms_mask(), &_pc, &pcwhy)) {
        if (err) *err = rdna4_err(44, [NSString stringWithFormat:@"async placeholder sampleCount: %s", pcwhy ?: "unsupported"]);
        return nil;
    }
    _dpf = d.depthAttachmentPixelFormat; _spf = d.stencilAttachmentPixelFormat;
    _dsVk = VK_FORMAT_UNDEFINED; _dsAsp = 0u;
    if (_dpf != MTLPixelFormatInvalid || _spf != MTLPixelFormatInvalid) {
        MTLPixelFormat dsp = _dpf != MTLPixelFormatInvalid ? _dpf : _spf;
        rdna4dp_fmt_t df;
        const RDNA4Fmt *dsf = rdna4dp_fmt((unsigned long)dsp, &df) ? rdna4_fmt_ds(dsp) : NULL;
        if (dsf) { _dsVk = dsf->vk; _dsAsp = df.aspects; }
    }
    MTLRenderPipelineDescriptor *savedDesc = [d copy];
    _hsDesc = savedDesc;
    __weak RDNA4RenderPipelineState *weakSelf = self;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            RDNA4RenderPipelineState *strongSelf = weakSelf;
            if (!strongSelf) return;
            NSError *be = nil;
            RDNA4_LK_SCOPE;
            rdna4x_linkage_render(savedDesc);
            RDNA4RenderPipelineState *real = [[RDNA4RenderPipelineState alloc] initWithDevice:dev descriptor:savedDesc options:0 noFallback:YES error:&be];
            if (!real) {
                garnet_async_pso_mark_failed(&strongSelf->_asyncState);
                RDNA4LOG_WARN("async render PSO build failed for %s/%s: %s",
                              strongSelf->_vnm, strongSelf->_fnm, be.localizedDescription.UTF8String ?: "error");
                return;
            }
            uintptr_t ptr = (uintptr_t)CFBridgingRetain(real);
            if (!garnet_async_pso_publish_ready(&strongSelf->_asyncState, ptr))
                CFRelease((CFTypeRef)ptr);
            if ([real rdna4IsRenderCacheable] && !rdna4_render_pso_cache_disabled()) {
                garnet_render_pso_key_t ckey;
                RDNA4LinkCtx *vlk = rdna4_lk_for(savedDesc.vertexFunction);
                RDNA4LinkCtx *flk = savedDesc.fragmentFunction ? rdna4_lk_for(savedDesc.fragmentFunction) : nil;
                if (rdna4_render_pso_build_key(dev, savedDesc, vlk, flk, &ckey))
                    rdna4_render_pso_cache_put(&ckey, real);
            }
        }
    });
    return self;
}
// Runs on the watcher queue. Builds a complete NEW pipeline object from the recorded descriptor (no fallback allowed, no AIR dump) and publishes it.
- (BOOL)rdna4HotRebuild {
    if (!_hsDesc) return NO;
    NSError *e = nil;
    RDNA4_LK_SCOPE; rdna4x_linkage_render(_hsDesc);   // build 18 (P3): the rebuild re-reads the descriptor's linkage on the watcher thread, so it looks under the same linked key
    RDNA4RenderPipelineState *r = [[RDNA4RenderPipelineState alloc] initWithDevice:_dev descriptor:_hsDesc noFallback:YES error:&e];
    if (!r) { RDNA4LOG_ERR("HOT-SWAP rebuild failed: %s", e.localizedDescription.UTF8String); return NO; }
    r->_lbl = _lbl;
    r->_icbToken = _icbToken;
    r->_maxAmp = _maxAmp;
    uintptr_t v = (uintptr_t)CFBridgingRetain(r);
    if (!rdna4hs_install(&_realp, v)) { CFRelease((CFTypeRef)v); return NO; }   // lost a race (cannot happen: one watcher): keep the first
    return YES;
}
- (BOOL)rdna4IsRenderCacheable {
    return !_fallback && !_icb && !_isTess && ![self rdna4IsMeshPipeline] &&
           !_vftV.present && !_vftF.present && !_vftV.table_count && !_vftF.table_count &&
           !rdna4rtr_refl_uses_raytracing(&_rtV) && !rdna4rtr_refl_uses_raytracing(&_rtF) &&
           !_reflection;
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLRenderPipelineDescriptor *)d options:(NSUInteger)options noFallback:(BOOL)nofb error:(NSError **)err {
    self = [super init];
    if (!self) return nil;
    const uint64_t tInit = rdna4_now();
    NSError *vlkErr = rdna4_lk_error(d.vertexFunction);
    if (vlkErr) { if (err) *err = vlkErr; return nil; }
    NSError *flkErr = d.fragmentFunction ? rdna4_lk_error(d.fragmentFunction) : nil;
    if (flkErr) { if (err) *err = flkErr; return nil; }
    garnet_render_pso_key_t cacheKey;
    BOOL cacheEligible = NO;
    if (!nofb && options == 0 && !d.supportIndirectCommandBuffers &&
        !rdna4_force_fallback() && !rdna4_render_pso_cache_disabled()) {
        RDNA4LinkCtx *vlk = rdna4_lk_for(d.vertexFunction);
        RDNA4LinkCtx *flk = d.fragmentFunction ? rdna4_lk_for(d.fragmentFunction) : nil;
        cacheEligible = rdna4_render_pso_build_key(dev, d, vlk, flk, &cacheKey);
        if (cacheEligible) {
            RDNA4RenderPipelineState *hit = rdna4_render_pso_cache_get(dev, &cacheKey);
            if (hit) return hit;
        }
    }
    _dev = dev; _lock = [NSLock new]; _variants = [NSMutableDictionary dictionary]; _icbVariants = [NSMutableDictionary dictionary]; _gplVsLibs = [NSMutableDictionary dictionary]; _gplVsShared = [NSMutableSet set]; _owned = [NSMutableArray array];
    garnet_async_pso_init_sync(&_asyncState);
    if (d.label) _lbl = [d.label copy];
    _icb = d.supportIndirectCommandBuffers;
    if (_icb) _icbToken = RDNA4_ICB_PSO_TOKEN_TAG | (atomic_fetch_add(&rdna4_icb_pso_seq, 1) + 1);
    const NSUInteger reqMaxAmp = [d respondsToSelector:@selector(maxVertexAmplificationCount)]
        ? d.maxVertexAmplificationCount : 1u;
    const char *ampWhy = NULL;
    if (!rdna4amp_pipeline_count_ok((uint64_t)reqMaxAmp, RDNA4AMP_MAX_SUPPORTED_COUNT, 0, &ampWhy)) {
        if (err) *err = rdna4_err(57, [NSString stringWithFormat:@"maxVertexAmplificationCount %lu: %s",
                                       (unsigned long)reqMaxAmp, ampWhy ?: "unsupported"]);
        return nil;
    }
    _maxAmp = (uint32_t)reqMaxAmp;
    if (!rdna4_vft_validate_render_footnote10(d, NO, NO, NO, err)) return nil;
    const BOOL hasFrag = d.fragmentFunction != nil;
    _hasFrag = hasFrag;
    _rastOff = !d.isRasterizationEnabled;
    if (!rdna4_radv_open(err)) return nil;

    NSString *vname = (d.vertexFunction && [d.vertexFunction respondsToSelector:@selector(name)]) ? [d.vertexFunction name] : @"?";
    NSString *fname = (hasFrag && [d.fragmentFunction respondsToSelector:@selector(name)]) ? [d.fragmentFunction name] : @"(none)";
    strlcpy(_vnm, vname.UTF8String ?: "?", sizeof _vnm);
    strlcpy(_fnm, fname.UTF8String ?: "(none)", sizeof _fnm);
    _drawBits = rdna4df_draw_bits(_fnm);

    NSData *vSpv = nil, *fSpv = nil, *metaData = nil;
    NSString *renderSha = nil;
    BOOL baHit = NO;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    NSDictionary *mv_ = nil, *mf_ = nil;
    NSData *baVk = nil; rdna4ba_fingerprint_t baFp = {0}; NSError *baErr = nil;
    if (!rdna4_ba_lookup_render(dev, d, options, &vSpv, &mv_, &fSpv, &mf_, &baVk, &baFp, &baHit, &baErr)) {
        if (err) *err = baErr;
        return nil;
    }
    if (baHit) {
        (void)mf_;
        if (mv_) metaData = [NSJSONSerialization dataWithJSONObject:mv_ options:0 error:NULL];
        if (!metaData.length) {
            if (err) *err = rdna4_err(42, @"binary archive render entry missing ABI v4 bind_plan metadata");
            return nil;
        }
    }
#else
    if (options & ((NSUInteger)1u << 2)) {
        if (err) *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
            code:(NSInteger)MTLBinaryArchiveErrorCompilationFailure
            userInfo:@{ NSLocalizedDescriptionKey: @"Render pipeline missed binary archive (MTLPipelineOptionFailOnBinaryArchiveMiss)" }];
        return nil;
    }
#endif

    BOOL fb = NO;
    const BOOL isTessDesc = ([d respondsToSelector:@selector(maxTessellationFactor)] && d.maxTessellationFactor > 1) ||
                            ([d respondsToSelector:@selector(tessellationPartitionMode)] && d.tessellationPartitionMode != MTLTessellationPartitionModePow2);
    const BOOL hasBinaryArchives = ([d respondsToSelector:@selector(binaryArchives)] && d.binaryArchives.count > 0u);
    if (!baHit && !hasBinaryArchives && !(options & ((NSUInteger)1u << 2)) && d.vertexFunction && rdna4x_active() &&
        garnet_async_pso_enabled(rdna4_is_ws() ? 1 : 0, 0, nofb ? 1 : 0, (options & 3u) ? 1 : 0,
                                 _icb ? 1 : 0, isTessDesc ? 1 : 0, getenv("GARNET_APP_ASYNC_PSO"))) {
        RDNA4RenderPipelineState *placeholder = [[RDNA4RenderPipelineState alloc] initAsyncPlaceholderWithDevice:dev descriptor:d error:err];
        if (placeholder) return placeholder;
    }
    if (!baHit) {
        NSError *te = nil;
        if (!rdna4x_v4_translate_render_pair(d, &vSpv, &fSpv, &metaData, &renderSha, &te)) {
            const BOOL canSyncWait = (!nofb && te.code == 41 && !rdna4x_active());
            NSError *dumpFailure = canSyncWait ? rdna4_dump_pipeline(d, YES, hasFrag) : nil;
            if (canSyncWait && renderSha &&
                rdna4g_syncwait_applies(rdna4_is_ws(), atomic_load(&rdna4_app_admitted), rdna4_force_fallback(), rdna4_test_fb_as_ws())) {
                if (rdna4_sync_wait("render", @[ renderSha ], NO)) {
                    te = nil;
                    (void)rdna4x_v4_translate_render_pair(d, &vSpv, &fSpv, &metaData, &renderSha, &te);
                }
            }
            if (!vSpv || !metaData || (hasFrag && !fSpv)) {
                RDNA4LinkCtx *vlk = rdna4_lk_for(d.vertexFunction);
                RDNA4LinkCtx *flk = hasFrag ? rdna4_lk_for(d.fragmentFunction) : nil;
                const BOOL noStage2Fallback = ((vlk && vlk->requireStage2) || (flk && flk->requireStage2)) ? YES : NO;
                if (!nofb && (te.code == 41 || te.code == 42) && !noStage2Fallback && rdna4_fallback_ok()) {
                    fb = YES; _fallback = YES; _isV4 = NO;
                    memset(&_v4Plan, 0, sizeof _v4Plan);
                    vSpv = nil; fSpv = nil; metaData = nil;
                    RDNA4LOG_WARN("FALLBACK %s / %s (%s)", _vnm, _fnm, te.localizedDescription.UTF8String ?: "v4 miss");
                } else {
                    if (err) *err = dumpFailure ?: (te ?: rdna4_err(41, @"ABI v4 render pipeline translation failed"));
                    return nil;
                }
            }
        }
    }

    if (fb) {
        strlcpy(_vep, "main", sizeof _vep);
        strlcpy(_fep, "main", sizeof _fep);
        _vs = rdna4_spv_module(rdna4_fb_vs_spv, sizeof rdna4_fb_vs_spv, "vertex", err);
        if (!_vs) return nil;
        if (hasFrag) {
            _fs = rdna4_spv_module(rdna4_fb_fs_spv, sizeof rdna4_fb_fs_spv, "fragment", err);
            if (!_fs) return nil;
        }
    } else {
        char perr[256] = "";
        if (rdna4x_v4_bind_plan_parse((const char *)metaData.bytes, metaData.length, &_v4Plan, perr, sizeof perr) != 0) {
            if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"v4 render bind_plan parse failed: %s", perr[0] ? perr : "invalid"]);
            return nil;
        }
        if (_v4Plan.uses_shader_log)
            _v4LogDict = [[RDNA4LogDictionary alloc] initWithMetadataJSON:metaData];
        const rdna4x_v4_stage_plan_t *vsp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_VERTEX);
        const rdna4x_v4_stage_plan_t *fsp = hasFrag ? rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_FRAGMENT) : NULL;
        if (!vsp || (hasFrag && (!fsp || !fSpv.length))) {
            if (err) *err = rdna4_err(42, @"v4 render bind_plan missing vertex or fragment stage");
            return nil;
        }
        strlcpy(_vep, vsp->entry[0] ? vsp->entry : "main", sizeof _vep);
        strlcpy(_fep, (fsp && fsp->entry[0]) ? fsp->entry : "main", sizeof _fep);
        _vs = rdna4_spv_module(vSpv.bytes, vSpv.length, "vertex-v4", err);
        if (!_vs) return nil;
        if (hasFrag) {
            _fs = rdna4_spv_module(fSpv.bytes, fSpv.length, "fragment-v4", err);
            if (!_fs) return nil;
        }
        _isV4 = YES;
        NSString *vShaTmp = rdna4_fn_sha(d.vertexFunction);
        NSString *fShaTmp = hasFrag ? rdna4_fn_sha(d.fragmentFunction) : nil;
        if (vShaTmp.length == 64u) memcpy(_vsha, vShaTmp.UTF8String, 65u);
        if (fShaTmp.length == 64u) memcpy(_fsha, fShaTmp.UTF8String, 65u);
        NSDictionary *metaDict = nil;
        if (metaData.length && rdna4x_v4_meta_needs_json_dict((const char *)metaData.bytes, metaData.length)) {
            id parsed = [NSJSONSerialization JSONObjectWithData:metaData options:0 error:NULL];
            if ([parsed isKindOfClass:[NSDictionary class]]) metaDict = parsed;
        }
        _vftOwnerToken = rdna4_vft_next_owner_token();
        if (metaDict) {
            if (!rdna4x_parse_vft_from_meta(metaDict, &_vftV, err)) return nil;
            if (hasFrag && !rdna4x_parse_vft_from_meta(metaDict, &_vftF, err)) return nil;
        } else {
            rdna4vft_refl_init(&_vftV);
            rdna4vft_refl_init(&_vftF);
        }
        _iftOwnerToken = rdna4_vft_next_owner_token();
        if (metaDict) {
            if (!rdna4_rt_parse_meta(metaDict, &_rtV, err)) return nil;
            if (hasFrag && !rdna4_rt_parse_meta(metaDict, &_rtF, err)) return nil;
        } else {
            memset(&_rtV, 0, sizeof(_rtV));
            memset(&_rtF, 0, sizeof(_rtF));
        }
        BOOL hasVftMeta = (_vftV.present || _vftF.present || _vftV.table_count > 0u || _vftF.table_count > 0u) ? YES : NO;
        BOOL hasRenderRT = (rdna4rtr_refl_uses_raytracing(&_rtV) || rdna4rtr_refl_uses_raytracing(&_rtF)) ? YES : NO;
        if ((hasVftMeta || hasRenderRT) &&
            !rdna4_vft_validate_render_footnote10(d, NO, hasVftMeta, hasRenderRT, err))
            return nil;
    }

    const char *pcwhy = NULL;
    if (!rdna4pc_config(d.depthAttachmentPixelFormat != MTLPixelFormatInvalid,
                        d.stencilAttachmentPixelFormat != MTLPixelFormatInvalid,
                        (unsigned long)d.rasterSampleCount,
                        d.alphaToCoverageEnabled ? 1 : 0, rdna4_ms_mask(), &_pc, &pcwhy)) {
        RDNA4LOG_WARN("pipeline: rasterSampleCount %lu refused: %s (device mask 0x%x)", (unsigned long)d.rasterSampleCount, pcwhy, rdna4_ms_mask());
        if (err) *err = rdna4_err(44, [NSString stringWithFormat:@"rasterSampleCount %lu: %s", (unsigned long)d.rasterSampleCount, pcwhy ?: "unsupported"]);
        return nil;
    }

    VkAttachmentDescription ads[9];
    VkAttachmentReference refs[8];
    uint32_t na = 0u;
    uint32_t dualSrcUsed = 0u;
    for (NSUInteger i = 0; i < 8u; i++) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[i];
        if (ca.pixelFormat == MTLPixelFormatInvalid) continue;
        const RDNA4Fmt *f = rdna4_fmt(ca.pixelFormat);
        if (!f || (f->flags & (RDNA4F_A8 | RDNA4F_BC))) {
            if (err) *err = rdna4_err(43, [NSString stringWithFormat:@"unsupported colour attachment format %lu", (unsigned long)ca.pixelFormat]);
            return nil;
        }
        {
            const VkFormatFeatureFlags ff = rdna4_fmt_feats(f);
            const VkFormatFeatureFlags nd = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                (ca.isBlendingEnabled ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT : 0);
            if ((ff & nd) != nd) {
                if (err) *err = rdna4_err(43, [NSString stringWithFormat:@"unsupported colour attachment format %lu (RADV lacks attachment%s support)", (unsigned long)ca.pixelFormat, ca.isBlendingEnabled ? "/blend" : ""]);
                return nil;
            }
        }
        ads[na] = (VkAttachmentDescription){
            .format = f->vk, .samples = (VkSampleCountFlagBits)_pc.samples,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        };
        refs[na] = (VkAttachmentReference){ na, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkColorComponentFlags wm = 0u;
        MTLColorWriteMask m = ca.writeMask;
        if (m & MTLColorWriteMaskRed) wm |= VK_COLOR_COMPONENT_R_BIT;
        if (m & MTLColorWriteMaskGreen) wm |= VK_COLOR_COMPONENT_G_BIT;
        if (m & MTLColorWriteMaskBlue) wm |= VK_COLOR_COMPONENT_B_BIT;
        if (m & MTLColorWriteMaskAlpha) wm |= VK_COLOR_COMPONENT_A_BIT;
        wm = rdna4if_write_mask(fb, (f->flags & (RDNA4F_UINT | RDNA4F_SINT)) != 0, wm);
        if (!hasFrag) wm = 0u;
        _cba[na] = (VkPipelineColorBlendAttachmentState){ .colorWriteMask = wm };
        if (ca.isBlendingEnabled) {
            BOOL bad = NO;
            BOOL (^isDualFactor)(MTLBlendFactor) = ^(MTLBlendFactor bf) {
                return (BOOL)(bf == MTLBlendFactorSource1Color || bf == MTLBlendFactorOneMinusSource1Color ||
                              bf == MTLBlendFactorSource1Alpha || bf == MTLBlendFactorOneMinusSource1Alpha);
            };
            if (isDualFactor(ca.sourceRGBBlendFactor) || isDualFactor(ca.destinationRGBBlendFactor) ||
                isDualFactor(ca.sourceAlphaBlendFactor) || isDualFactor(ca.destinationAlphaBlendFactor)) {
                dualSrcUsed++;
                if (!RDNA4R.dualSrcBlend || na >= RDNA4R.lim.maxFragmentDualSrcAttachments ||
                    dualSrcUsed > RDNA4R.lim.maxFragmentDualSrcAttachments)
                    bad = YES;
            }
            _cba[na].blendEnable = VK_TRUE;
            _cba[na].srcColorBlendFactor = rdna4_bf(ca.sourceRGBBlendFactor, &bad);
            _cba[na].dstColorBlendFactor = rdna4_bf(ca.destinationRGBBlendFactor, &bad);
            _cba[na].srcAlphaBlendFactor = rdna4_bf(ca.sourceAlphaBlendFactor, &bad);
            _cba[na].dstAlphaBlendFactor = rdna4_bf(ca.destinationAlphaBlendFactor, &bad);
            _cba[na].colorBlendOp = rdna4_bo(ca.rgbBlendOperation, &bad);
            _cba[na].alphaBlendOp = rdna4_bo(ca.alphaBlendOperation, &bad);
            if (bad) { if (err) *err = rdna4_err(56, @"blend factor/operation or dual-source attachment limit not supported"); return nil; }
        }
        na++;
    }
    _na = na;

    uint32_t nd = 0u;
    VkAttachmentReference dref = { 0u, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    _dpf = d.depthAttachmentPixelFormat; _spf = d.stencilAttachmentPixelFormat; _dsVk = VK_FORMAT_UNDEFINED; _dsAsp = 0u;
    if (_dpf != MTLPixelFormatInvalid || _spf != MTLPixelFormatInvalid) {
        MTLPixelFormat dsp = _dpf != MTLPixelFormatInvalid ? _dpf : _spf;
        rdna4dp_fmt_t df;
        const char *dwhy = NULL;
        if (_dpf != MTLPixelFormatInvalid && _spf != MTLPixelFormatInvalid && _dpf != _spf)
            dwhy = "separate depth and stencil attachment formats are not supported (use one combined format such as Depth32Float_Stencil8)";
        else if (!rdna4dp_fmt((unsigned long)dsp, &df)) dwhy = df.why;
        else if (_dpf != MTLPixelFormatInvalid && !(df.aspects & RDNA4DP_ASP_DEPTH)) dwhy = "depthAttachmentPixelFormat is a stencil-only format";
        else if (_spf != MTLPixelFormatInvalid && !(df.aspects & RDNA4DP_ASP_STENCIL)) dwhy = "stencilAttachmentPixelFormat has no stencil aspect";
        const RDNA4Fmt *dsf = dwhy ? NULL : rdna4_fmt_ds(dsp);
        if (!dwhy && !dsf) dwhy = "no Vulkan mapping";
        if (!dwhy && !(rdna4_fmt_feats(dsf) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
            dwhy = "the device lacks depth/stencil attachment support for this format";
        if (dwhy) {
            if (err) *err = rdna4_err(44, [NSString stringWithFormat:@"unsupported depth/stencil attachment (depth pf %lu, stencil pf %lu): %s", (unsigned long)_dpf, (unsigned long)_spf, dwhy]);
            return nil;
        }
        _dsVk = dsf->vk; _dsAsp = df.aspects; nd = 1u; dref.attachment = na;
        ads[na] = (VkAttachmentDescription){
            .format = dsf->vk, .samples = (VkSampleCountFlagBits)_pc.samples,
            .loadOp = (df.aspects & RDNA4DP_ASP_DEPTH) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .storeOp = (df.aspects & RDNA4DP_ASP_DEPTH) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .stencilLoadOp = (df.aspects & RDNA4DP_ASP_STENCIL) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
            .stencilStoreOp = (df.aspects & RDNA4DP_ASP_STENCIL) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
        };
    }

    if (!fb) {
        for (uint32_t i = 0; i < _v4Plan.nset0; i++) {
            if (_v4Plan.set0[i].source_kind == RDNA4X_V4_SET0_SRC_INPUT) {
                _fetch = YES;
                if (_v4Plan.set0[i].slot_index > _fetchMax) _fetchMax = _v4Plan.set0[i].slot_index;
            }
        }
        if (_fetch && _fetchMax >= na) {
            if (err) *err = rdna4_err(59, [NSString stringWithFormat:@"fragment reads [[color(%u)]] but the pipeline has %u colour attachment(s)", _fetchMax, na]);
            return nil;
        }
        if (_fetch && _pc.samples > 1u) {
            if (err) *err = rdna4_err(59, @"framebuffer fetch ([[color(n)]]) on a multisample pipeline is not supported");
            return nil;
        }
    }

    // Acquire canonical shared VkRenderPass (enables cross-PSO GPL library reuse across blend/state variants).
    garnet_gpl_rp_key_t rpKey;
    memset(&rpKey, 0, sizeof rpKey);
    rpKey.color_count = na;
    for (uint32_t i = 0u; i < na && i < 8u; i++) rpKey.color_vk_fmt[i] = (uint32_t)ads[i].format;
    rpKey.samples = _pc.samples;
    rpKey.has_ds = nd ? 1u : 0u;
    rpKey.ds_vk_fmt = (uint32_t)_dsVk;
    rpKey.ds_aspects = (uint32_t)_dsAsp;
    rpKey.fetch = _fetch ? 1u : 0u;

    pthread_mutex_lock(&rdna4_gpl_cache_mu);
    rdna4_gpl_drain_retired_locked();
    _rp = (VkRenderPass)garnet_gpl_rp_get(&rdna4_gpl_cache, &rpKey, &_gplRpId);
    pthread_mutex_unlock(&rdna4_gpl_cache_mu);
    if (_rp) {
        _rpShared = YES;
    } else {
        if (_fetch) {
            for (uint32_t i = 0; i < na; i++) ads[i].initialLayout = ads[i].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
            _rp = rdna4_mk_rp(ads, na, nd, YES);
            if (!_rp) { if (err) *err = rdna4_err(45, @"vkCreateRenderPass (framebuffer fetch)"); return nil; }
        } else {
            VkSubpassDescription sp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = na, .pColorAttachments = refs, .pDepthStencilAttachment = nd ? &dref : NULL };
            VkRenderPassCreateInfo rpc = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = na + nd, .pAttachments = ads, .subpassCount = 1u, .pSubpasses = &sp };
            VkResult r = vkCreateRenderPass(RDNA4R.dev, &rpc, NULL, &_rp);
            if (r != VK_SUCCESS) { if (err) *err = rdna4_err(45, [NSString stringWithFormat:@"vkCreateRenderPass = %d", (int)r]); return nil; }
        }
        pthread_mutex_lock(&rdna4_gpl_cache_mu);
        int putRc = garnet_gpl_rp_put(&rdna4_gpl_cache, &rpKey, (uintptr_t)_rp, rdna4_gpl_next_retire_epoch(), &_gplRpId);
        if (putRc == 1) {
            _rpShared = YES;
        } else if (putRc == -1) {
            VkRenderPass existing = (VkRenderPass)garnet_gpl_rp_get(&rdna4_gpl_cache, &rpKey, &_gplRpId);
            if (existing) {
                garnet_gpl_rp_release(&rdna4_gpl_cache, (uintptr_t)existing); /* drop extra ref from putRc==-1 */
                VkRenderPass dup = _rp;
                _rp = existing;
                _rpShared = YES;
                pthread_mutex_unlock(&rdna4_gpl_cache_mu);
                vkDestroyRenderPass(RDNA4R.dev, dup, NULL);
                goto rp_ready;
            }
        }
        pthread_mutex_unlock(&rdna4_gpl_cache_mu);
    }
rp_ready:

    if (fb) {
        VkPipelineLayoutCreateInfo plc = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        VkResult r = vkCreatePipelineLayout(RDNA4R.dev, &plc, NULL, &_pl);
        if (r != VK_SUCCESS) { if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"vkCreatePipelineLayout(fallback) = %d", (int)r]); return nil; }
    } else {
        BOOL usePush0 = rdna4x_v4_can_use_push_desc(
            (RDNA4R.pushDescExt && RDNA4R.cmdPushDescSet) ? 1 : 0, RDNA4R.maxPushDesc, &_v4Plan) ? YES : NO;
        garnet_gpl_layout_key_t lkey;
        memset(&lkey, 0, sizeof lkey);
        const BOOL canCacheLayout = (_v4Plan.nset0 <= GARNET_GPL_MAX_SET0);
        if (canCacheLayout) {
            lkey.nset0 = _v4Plan.nset0;
            for (uint32_t i = 0u; i < _v4Plan.nset0; i++) {
                lkey.set0[i] = (garnet_gpl_set0_sig_t){
                    .binding = _v4Plan.set0[i].binding,
                    .vk_type = _v4Plan.set0[i].vk_type,
                    .count = _v4Plan.set0[i].count ? _v4Plan.set0[i].count : 1u,
                    .stage_mask = _v4Plan.set0[i].stage_mask ? _v4Plan.set0[i].stage_mask : (uint32_t)VK_SHADER_STAGE_ALL,
                };
            }
            lkey.uses_push_desc = usePush0 ? 1u : 0u;
            lkey.uses_bindless_heap = _v4Plan.uses_bindless_heap ? 1u : 0u;
            lkey.push_stage_mask = _v4Plan.push_stage_mask ? _v4Plan.push_stage_mask : (uint32_t)VK_SHADER_STAGE_ALL;
            lkey.push_range_offset = _v4Plan.push_range_offset;
            lkey.push_range_size = _v4Plan.push_range_size;
            lkey.is_gfx = 1u;
            uintptr_t cachedDsl = 0u;
            pthread_mutex_lock(&rdna4_gpl_cache_mu);
            _pl = (VkPipelineLayout)garnet_gpl_layout_get(&rdna4_gpl_cache, &lkey, &cachedDsl, &_gplLayoutId);
            pthread_mutex_unlock(&rdna4_gpl_cache_mu);
            if (_pl) {
                _dsl[0] = (VkDescriptorSetLayout)cachedDsl;
                _plShared = YES;
                if (_v4Plan.uses_bindless_heap || _v4Plan.nconstexpr > 0u) {
                    if (!rdna4_v4_bindless_ensure(err)) return nil;
                }
                for (uint32_t i = 0u; i < _v4Plan.nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++) {
                    if (!rdna4_v4_register_constexpr_sampler(&_v4Plan.constexpr_samplers[i], &_v4ConstexprSamps[i], &_v4ConstexprIdx[i], err))
                        return nil;
                }
            }
        }
        if (!_pl) {
            if (!rdna4_v4_create_set0_and_layout(&_v4Plan, &_dsl[0], &_pl, _v4ConstexprSamps, _v4ConstexprIdx, &usePush0, err))
                return nil;
            if (canCacheLayout) {
                pthread_mutex_lock(&rdna4_gpl_cache_mu);
                int lrc = garnet_gpl_layout_put(&rdna4_gpl_cache, &lkey, (uintptr_t)_pl, (uintptr_t)_dsl[0],
                                                rdna4_gpl_next_retire_epoch(), &_gplLayoutId);
                if (lrc == 1) {
                    _plShared = YES;
                } else if (lrc == -1) {
                    uintptr_t existingDsl = 0u;
                    VkPipelineLayout existingPl = (VkPipelineLayout)garnet_gpl_layout_get(&rdna4_gpl_cache, &lkey, &existingDsl, &_gplLayoutId);
                    if (existingPl) {
                        garnet_gpl_layout_release(&rdna4_gpl_cache, (uintptr_t)existingPl);
                        VkPipelineLayout dupPl = _pl;
                        VkDescriptorSetLayout dupDsl = _dsl[0];
                        _pl = existingPl;
                        _dsl[0] = (VkDescriptorSetLayout)existingDsl;
                        _plShared = YES;
                        pthread_mutex_unlock(&rdna4_gpl_cache_mu);
                        vkDestroyPipelineLayout(RDNA4R.dev, dupPl, NULL);
                        if (dupDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, dupDsl, NULL);
                        goto layout_ready;
                    }
                }
                pthread_mutex_unlock(&rdna4_gpl_cache_mu);
            }
        }
layout_ready:
        _pushStage[0] = usePush0 ? 1u : 0u;
        _pcs = _v4Plan.push_range_size;
        _pcf = (VkShaderStageFlags)_v4Plan.push_stage_mask;
        if (_v4Plan.nvtx_bindings > 0u || _v4Plan.nvtx_attrs > 0u) {
            MTLVertexDescriptor *vd = d.vertexDescriptor;
            const garnet_vdiv_caps_t vdivCaps = {
                .supported = RDNA4R.vertexDivisorExt ? 1u : 0u,
                .zero_divisor = RDNA4R.vertexZeroDivisor ? 1u : 0u,
                .max_divisor = RDNA4R.maxVertexDivisor,
            };
            for (uint32_t i = 0; i < _v4Plan.nvtx_bindings && _nvib < 32u; i++) {
                const rdna4x_v4_vtx_binding_t *vb = &_v4Plan.vtx_bindings[i];
                uint32_t stride = vb->stride;
                VkVertexInputRate rate = vb->per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;
                if (vd && vb->buffer_index < 31u) {
                    MTLVertexBufferLayoutDescriptor *l = vd.layouts[vb->buffer_index];
                    if (l && (l.stepFunction == MTLVertexStepFunctionConstant ||
                              (l.stepFunction == MTLVertexStepFunctionPerInstance && l.stepRate != 1u))) {
                        uint32_t div = 1u;
                        int needDivExt = 0;
                        if (!garnet_vdiv_validate((uint32_t)l.stepFunction, (uint64_t)l.stepRate, &vdivCaps, &div, &needDivExt)) {
                            if (err) *err = rdna4_err(58, [NSString stringWithFormat:@"v4 vertex buffer layout %u: unsupported step function %lu rate %lu", vb->buffer_index, (unsigned long)l.stepFunction, (unsigned long)l.stepRate]);
                            return nil;
                        }
                        if (l.stepFunction == MTLVertexStepFunctionConstant) stride = 0u;
                        if (needDivExt && _nvibDiv < 32u)
                            _vibDiv[_nvibDiv++] = (VkVertexInputBindingDivisorDescriptionEXT){ vb->binding, div };
                    }
                }
                _vib[_nvib++] = (VkVertexInputBindingDescription){ vb->binding, stride, rate };
            }
            for (uint32_t i = 0; i < _v4Plan.nvtx_attrs && _nvia < 32u; i++) {
                const rdna4x_v4_vtx_attr_t *va = &_v4Plan.vtx_attrs[i];
                _via[_nvia++] = (VkVertexInputAttributeDescription){ va->location, va->binding, (VkFormat)va->vk_format, va->offset };
            }
        }
    }

#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    const BOOL useBaCache = baHit && baVk.length > 0;
#else
    const BOOL useBaCache = NO;
#endif
    const int gplKill = garnet_gpl_disabled_env(getenv("GARNET_GPL"));
    _useGpl = garnet_gpl_eligible(RDNA4R.gplExt ? 1 : 0, hasFrag ? 1 : 0, 0, _icb ? 1 : 0,
                                  fb ? 1 : 0, _rastOff ? 1 : 0, 0,
                                  useBaCache ? 1 : 0, gplKill) ? YES : NO;
    if (_useGpl && ![self rdna4InitGplLibraries]) _useGpl = NO;

    uint32_t dk0 = [self rdna4DSKey:NULL];
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    rdna4_ba_vkcache_scope_t baScope;
    if (useBaCache) rdna4_ba_vkcache_scope_begin(&baScope, baVk, &baFp);
#endif
    NSError *ve = nil;
    VkPipeline p0 = [self rdna4Build:VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST cull:VK_CULL_MODE_NONE front:VK_FRONT_FACE_CLOCKWISE ds:dk0 error:&ve];
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    if (useBaCache) rdna4_ba_vkcache_scope_end(&baScope);
#endif
    if (!p0) { if (err) *err = ve; return nil; }
    uint64_t key0 = _useGpl
        ? garnet_gpl_variant_key((uint32_t)VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, (uint32_t)VK_CULL_MODE_NONE, (uint32_t)VK_FRONT_FACE_CLOCKWISE, dk0, 0u, 1, RDNA4R.eds3PolyMode ? 1 : 0, RDNA4R.eds3DepthClamp ? 1 : 0)
        : ((uint64_t)VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST | ((uint64_t)VK_CULL_MODE_NONE << 8) | ((uint64_t)VK_FRONT_FACE_CLOCKWISE << 16) | ((uint64_t)dk0 << 24));
    _variants[@(key0)] = [NSValue valueWithPointer:(void *)p0];
    atomic_store_explicit(&_fastKey, key0, memory_order_relaxed);
    atomic_store_explicit(&_fastPipe, (uintptr_t)p0, memory_order_release);
    rdna4_pc_maybe_save_after_compile(rdna4_now() - tInit, "gfx-pipeline-init");
    RDNA4LOG("RDNA4RenderPipelineState(v4) %p '%s'/'%s': pipeline %p (att=%u set0=%u bindless=%u push=%u..+%uB%s%s%s)",
             (__bridge void *)self, _vnm, _fnm, (void *)p0, na, _v4Plan.nset0, _v4Plan.uses_bindless_heap,
             _v4Plan.push_range_offset, _v4Plan.push_range_size,
             fb ? ", FALLBACK no-write" : "", _fetch ? ", FRAMEBUFFER FETCH" : "", _useGpl ? ", GPL" : "");
    if (fb && renderSha) {
        _hsDesc = [d copy];
        rdna4hs_register(self, @[ renderSha ], YES, [NSString stringWithFormat:@"%@ / %@", vname, fname], ^BOOL(id o) { return [(RDNA4RenderPipelineState *)o rdna4HotRebuild]; });
    } else {
        _specDesc = [d copy];
        if (cacheEligible && !fb && !baHit && [self rdna4IsRenderCacheable])
            rdna4_render_pso_cache_put(&cacheKey, self);
    }
    return self;
}
- (uint32_t)rdna4DSKey:(const void *)dsinfo {
    RDNA4DSInfo di = dsinfo ? *(const RDNA4DSInfo *)dsinfo : rdna4_dsinfo_default();
    return rdna4ds_key(_dpf != MTLPixelFormatInvalid, _spf != MTLPixelFormatInvalid, di.cmp, di.write, &di.f, &di.b);
}
- (BOOL)rdna4HasDS { return _dsVk != VK_FORMAT_UNDEFINED; }
- (BOOL)rdna4HasDepth { return _dpf != MTLPixelFormatInvalid; }
- (BOOL)rdna4HasStencil { return _spf != MTLPixelFormatInvalid; }
- (VkFormat)rdna4DSVk { return _dsVk; }
- (unsigned)rdna4SampleCount { return _pc.samples; }
- (void)rdna4DestroyICBGPUState {
    if (RDNA4R.ok) {
        for (NSValue *v in _icbVariants.allValues) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        if (_icbPl) vkDestroyPipelineLayout(RDNA4R.dev, _icbPl, NULL);
        for (int i = 0; i < 2; i++) if (_icbDsl[i]) vkDestroyDescriptorSetLayout(RDNA4R.dev, _icbDsl[i], NULL);
        if (_icbTessDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _icbTessDsl, NULL);
        if (_icbVs) vkDestroyShaderModule(RDNA4R.dev, _icbVs, NULL);
        if (_icbTes) vkDestroyShaderModule(RDNA4R.dev, _icbTes, NULL);
        if (_icbFs) vkDestroyShaderModule(RDNA4R.dev, _icbFs, NULL);
    }
    [_icbVariants removeAllObjects];
    _icbPl = VK_NULL_HANDLE;
    _icbDsl[0] = _icbDsl[1] = _icbTessDsl = VK_NULL_HANDLE;
    _icbVs = _icbTes = _icbFs = VK_NULL_HANDLE;
    free(_icbPbV); _icbPbV = NULL; _icbNpbV = 0;
    free(_icbPbF); _icbPbF = NULL; _icbNpbF = 0;
    _icbGpuReady = NO;
    _icbHasVsParams = NO;
}
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err {
    if (err) *err = rdna4_err(49, @"GPU render ICB lowering is unavailable under ABI v4");
    return NO;
}
- (BOOL)rdna4InitGplLibraries {
    VkPipelineCache pc = RDNA4R.pc;
    VkSpecializationMapEntry v4MeF[RDNA4X_V4_MAX_SPEC];
    uint32_t v4ValF[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo v4SiF = {0};
    if (_isV4) {
        rdna4x_v4_spec_ctx_t sctx;
        memset(&sctx, 0, sizeof sctx);
        sctx.local_xyz[0] = 1u; sctx.local_xyz[1] = 1u; sctx.local_xyz[2] = 1u;
        sctx.sample_count = _pc.samples ? _pc.samples : 1u;
        sctx.amp_count = _maxAmp ? _maxAmp : 1u;
        const rdna4x_v4_stage_plan_t *fsp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_FRAGMENT);
        if (fsp) (void)rdna4x_v4_build_vk_spec(fsp, &sctx, v4MeF, v4ValF, &v4SiF);
    }

    const BOOL canCacheFs = (_rpShared && _plShared && _fsha[0] != '\0');
    garnet_gpl_fs_key_t fsKey;
    memset(&fsKey, 0, sizeof fsKey);
    if (canCacheFs) {
        memcpy(fsKey.fsha, _fsha, 64u);
        strlcpy(fsKey.entry, _fep, sizeof fsKey.entry);
        uint64_t sh = 1469598103934665603ULL;
        if (v4SiF.mapEntryCount) {
            sh = garnet_gpl_fnv64_mix(sh, v4MeF, v4SiF.mapEntryCount * sizeof(v4MeF[0]));
            sh = garnet_gpl_fnv64_mix(sh, v4ValF, v4SiF.mapEntryCount * sizeof(v4ValF[0]));
        }
        fsKey.spec_hash = sh;
        fsKey.layout_id = _gplLayoutId;
        fsKey.rp_id = _gplRpId;
        fsKey.samples = _pc.samples;
        fsKey.alpha_to_cov = _pc.alphaToCoverage ? 1u : 0u;
        fsKey.has_ds = _pc.hasDS ? 1u : 0u;
        pthread_mutex_lock(&rdna4_gpl_cache_mu);
        _gplFsLib = (VkPipeline)garnet_gpl_fs_get(&rdna4_gpl_cache, &fsKey);
        pthread_mutex_unlock(&rdna4_gpl_cache_mu);
        if (_gplFsLib) _gplFsShared = YES;
    }

    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = (VkSampleCountFlagBits)_pc.samples,
        .alphaToCoverageEnable = _pc.alphaToCoverage ? VK_TRUE : VK_FALSE };

    if (!_gplFsLib) {
        VkGraphicsPipelineLibraryCreateInfoEXT fsInfo = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
            .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT };
        VkPipelineCreationFeedback pipeFb = {0}, stageFb = {0};
        VkPipelineCreationFeedbackCreateInfo fbCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
            .pNext = &fsInfo,
            .pPipelineCreationFeedback = &pipeFb,
            .pipelineStageCreationFeedbackCount = 1u,
            .pPipelineStageCreationFeedbacks = &stageFb };
        VkPipelineShaderStageCreateInfo fsSt = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = _fs, .pName = _fep,
            .pSpecializationInfo = v4SiF.mapEntryCount ? &v4SiF : NULL };
        VkPipelineDepthStencilStateCreateInfo dss = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
        VkDynamicState dynFs[8] = {
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
            VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
        VkPipelineDynamicStateCreateInfo dsFs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = _pc.hasDS ? 8u : 0u, .pDynamicStates = _pc.hasDS ? dynFs : NULL };
        VkGraphicsPipelineCreateInfo gpcFs = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
            .pNext = RDNA4R.pipelineCreationFeedback ? (const void *)&fbCi : (const void *)&fsInfo,
            .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
            .stageCount = 1, .pStages = &fsSt, .pMultisampleState = &ms,
            .pDepthStencilState = _pc.hasDS ? &dss : NULL, .pDynamicState = &dsFs,
            .layout = _pl, .renderPass = _rp };
        uint64_t t_ = rdna4_now();
        VkResult r = vkCreateGraphicsPipelines(RDNA4R.dev, pc, 1, &gpcFs, NULL, &_gplFsLib);
        rdna4t_add(&T1.gfx, rdna4_now() - t_);
        if (r != VK_SUCCESS) {
            RDNA4LOG_WARN("GPL: FS library failed (%d) for %s, falling back to monolithic", (int)r, _fnm);
            _gplFsLib = VK_NULL_HANDLE;
            return NO;
        }
        int fbHit = -1;
        rdna4_record_gfx_feedback(&pipeFb, &stageFb, 1u, &fbHit);
        if (fbHit != 1) atomic_fetch_add(&rdna4_pipes_new, 1);
        if (canCacheFs) {
            pthread_mutex_lock(&rdna4_gpl_cache_mu);
            int prc = garnet_gpl_fs_put(&rdna4_gpl_cache, &fsKey, (uintptr_t)_gplFsLib, rdna4_gpl_next_retire_epoch());
            if (prc == 1) {
                _gplFsShared = YES;
            } else if (prc == -1) {
                VkPipeline existing = (VkPipeline)garnet_gpl_fs_get(&rdna4_gpl_cache, &fsKey);
                if (existing) {
                    garnet_gpl_fs_release(&rdna4_gpl_cache, (uintptr_t)existing);
                    VkPipeline dup = _gplFsLib;
                    _gplFsLib = existing;
                    _gplFsShared = YES;
                    pthread_mutex_unlock(&rdna4_gpl_cache_mu);
                    vkDestroyPipeline(RDNA4R.dev, dup, NULL);
                    goto fs_ready;
                }
            }
            pthread_mutex_unlock(&rdna4_gpl_cache_mu);
        }
    }
fs_ready:;

    const BOOL canCacheFo = _rpShared;
    garnet_gpl_fo_key_t foKey;
    memset(&foKey, 0, sizeof foKey);
    if (canCacheFo) {
        foKey.na = _na;
        foKey.cba_hash = _na ? garnet_gpl_fnv64(_cba, _na * sizeof(_cba[0])) : 0ull;
        foKey.ordered_color_access = (_fetch && RDNA4R.orderedColorAccess) ? 1u : 0u;
        foKey.samples = _pc.samples;
        foKey.alpha_to_cov = _pc.alphaToCoverage ? 1u : 0u;
        foKey.rp_id = _gplRpId;
        pthread_mutex_lock(&rdna4_gpl_cache_mu);
        _gplFoLib = (VkPipeline)garnet_gpl_fo_get(&rdna4_gpl_cache, &foKey);
        pthread_mutex_unlock(&rdna4_gpl_cache_mu);
        if (_gplFoLib) _gplFoShared = YES;
    }

    if (!_gplFoLib) {
        VkGraphicsPipelineLibraryCreateInfoEXT foInfo = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
            .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT };
        VkPipelineColorBlendStateCreateInfo cb = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
            .flags = _fetch && RDNA4R.orderedColorAccess ? VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT : 0,
            .attachmentCount = _na, .pAttachments = _cba };
        VkDynamicState dynFo[1] = { VK_DYNAMIC_STATE_BLEND_CONSTANTS };
        VkPipelineDynamicStateCreateInfo dsFo = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
            .dynamicStateCount = 1u, .pDynamicStates = dynFo };
        VkGraphicsPipelineCreateInfo gpcFo = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &foInfo,
            .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
            .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &dsFo,
            .renderPass = _rp };
        VkResult r = vkCreateGraphicsPipelines(RDNA4R.dev, pc, 1, &gpcFo, NULL, &_gplFoLib);
        if (r != VK_SUCCESS) {
            RDNA4LOG_WARN("GPL: FO library failed (%d) for %s, falling back to monolithic", (int)r, _fnm);
            if (_gplFsShared) {
                pthread_mutex_lock(&rdna4_gpl_cache_mu);
                garnet_gpl_fs_release(&rdna4_gpl_cache, (uintptr_t)_gplFsLib);
                pthread_mutex_unlock(&rdna4_gpl_cache_mu);
                _gplFsShared = NO;
            } else {
                vkDestroyPipeline(RDNA4R.dev, _gplFsLib, NULL);
            }
            _gplFsLib = VK_NULL_HANDLE;
            _gplFoLib = VK_NULL_HANDLE;
            return NO;
        }
        if (canCacheFo) {
            pthread_mutex_lock(&rdna4_gpl_cache_mu);
            int prc = garnet_gpl_fo_put(&rdna4_gpl_cache, &foKey, (uintptr_t)_gplFoLib, rdna4_gpl_next_retire_epoch());
            if (prc == 1) {
                _gplFoShared = YES;
            } else if (prc == -1) {
                VkPipeline existing = (VkPipeline)garnet_gpl_fo_get(&rdna4_gpl_cache, &foKey);
                if (existing) {
                    garnet_gpl_fo_release(&rdna4_gpl_cache, (uintptr_t)existing);
                    VkPipeline dup = _gplFoLib;
                    _gplFoLib = existing;
                    _gplFoShared = YES;
                    pthread_mutex_unlock(&rdna4_gpl_cache_mu);
                    vkDestroyPipeline(RDNA4R.dev, dup, NULL);
                    return YES;
                }
            }
            pthread_mutex_unlock(&rdna4_gpl_cache_mu);
        }
    }
    return YES;
}
- (VkPipeline)rdna4BuildGpl:(VkPrimitiveTopology)topo rflags:(uint32_t)rflags error:(NSError **)err {
    const BOOL fillLine = (rflags & 1u) != 0;
    const BOOL depthClamp = (rflags & 2u) != 0;
    const uint32_t vpCount = ((rflags >> 3) & 0xFu) + 1u;
    const uint64_t vkey = garnet_gpl_vslib_key((uint32_t)topo, rflags, RDNA4R.eds3PolyMode ? 1 : 0, RDNA4R.eds3DepthClamp ? 1 : 0);
    VkPipelineCache pc = RDNA4R.pc;
    uint64_t t_ = rdna4_now();
    NSValue *vv = _gplVsLibs[@(vkey)];
    VkPipeline vsLib = vv ? (VkPipeline)vv.pointerValue : VK_NULL_HANDLE;
    if (!vsLib) {
        VkSpecializationMapEntry v4MeV[RDNA4X_V4_MAX_SPEC];
        uint32_t v4ValV[RDNA4X_V4_MAX_SPEC];
        VkSpecializationInfo v4SiV = {0};
        if (_isV4) {
            rdna4x_v4_spec_ctx_t sctx;
            memset(&sctx, 0, sizeof sctx);
            sctx.local_xyz[0] = 1u; sctx.local_xyz[1] = 1u; sctx.local_xyz[2] = 1u;
            sctx.sample_count = _pc.samples ? _pc.samples : 1u;
            sctx.amp_count = _maxAmp ? _maxAmp : 1u;
            const rdna4x_v4_stage_plan_t *vsp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_VERTEX);
            if (vsp) (void)rdna4x_v4_build_vk_spec(vsp, &sctx, v4MeV, v4ValV, &v4SiV);
        }
        const BOOL canCacheVs = (_rpShared && _plShared && _vsha[0] != '\0');
        garnet_gpl_vs_key_t vsKey;
        memset(&vsKey, 0, sizeof vsKey);
        if (canCacheVs) {
            memcpy(vsKey.vsha, _vsha, 64u);
            strlcpy(vsKey.entry, _vep, sizeof vsKey.entry);
            uint64_t sh = 1469598103934665603ULL;
            if (v4SiV.mapEntryCount) {
                sh = garnet_gpl_fnv64_mix(sh, v4MeV, v4SiV.mapEntryCount * sizeof(v4MeV[0]));
                sh = garnet_gpl_fnv64_mix(sh, v4ValV, v4SiV.mapEntryCount * sizeof(v4ValV[0]));
            }
            vsKey.spec_hash = sh;
            uint64_t vh = 1469598103934665603ULL;
            vh = garnet_gpl_fnv64_mix(vh, &_nvib, sizeof _nvib);
            if (_nvib) vh = garnet_gpl_fnv64_mix(vh, _vib, _nvib * sizeof(_vib[0]));
            vh = garnet_gpl_fnv64_mix(vh, &_nvia, sizeof _nvia);
            if (_nvia) vh = garnet_gpl_fnv64_mix(vh, _via, _nvia * sizeof(_via[0]));
            vh = garnet_gpl_fnv64_mix(vh, &_nvibDiv, sizeof _nvibDiv);
            if (_nvibDiv) vh = garnet_gpl_fnv64_mix(vh, _vibDiv, _nvibDiv * sizeof(_vibDiv[0]));
            vsKey.vinput_hash = vh;
            vsKey.vslib_key = vkey;
            vsKey.depth_bias = _pc.depthBias ? 1u : 0u;
            vsKey.layout_id = _gplLayoutId;
            vsKey.rp_id = _gplRpId;
            pthread_mutex_lock(&rdna4_gpl_cache_mu);
            vsLib = (VkPipeline)garnet_gpl_vs_get(&rdna4_gpl_cache, &vsKey);
            pthread_mutex_unlock(&rdna4_gpl_cache_mu);
            if (vsLib) {
                NSValue *val = [NSValue valueWithPointer:(void *)vsLib];
                _gplVsLibs[@(vkey)] = val;
                [_gplVsShared addObject:val];
            }
        }
        if (!vsLib) {
            VkGraphicsPipelineLibraryCreateInfoEXT vsInfo = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
                .flags = VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT |
                         VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT };
            VkPipelineCreationFeedback vsPipeFb = {0}, vsStageFb = {0};
            VkPipelineCreationFeedbackCreateInfo vsFbCi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
                .pNext = &vsInfo,
                .pPipelineCreationFeedback = &vsPipeFb,
                .pipelineStageCreationFeedbackCount = 1u,
                .pPipelineStageCreationFeedbacks = &vsStageFb };
            VkPipelineShaderStageCreateInfo vsSt = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = _vs, .pName = _vep,
                .pSpecializationInfo = v4SiV.mapEntryCount ? &v4SiV : NULL };
            VkPipelineVertexInputDivisorStateCreateInfoEXT viDiv = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
                .vertexBindingDivisorCount = _nvibDiv, .pVertexBindingDivisors = _vibDiv };
            VkPipelineVertexInputStateCreateInfo vi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                .pNext = _nvibDiv ? &viDiv : NULL,
                .vertexBindingDescriptionCount = _nvib, .pVertexBindingDescriptions = _vib,
                .vertexAttributeDescriptionCount = _nvia, .pVertexAttributeDescriptions = _via };
            VkPrimitiveTopology topoBase = (VkPrimitiveTopology)garnet_gpl_topo_class((uint32_t)topo);
            VkPipelineInputAssemblyStateCreateInfo ia = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                .topology = topoBase, .primitiveRestartEnable = VK_FALSE };
            VkPipelineViewportStateCreateInfo vps = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                .viewportCount = vpCount, .scissorCount = vpCount };
            VkPipelineRasterizationStateCreateInfo rs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .depthClampEnable = (!RDNA4R.eds3DepthClamp && depthClamp && RDNA4R.depthClamp) ? VK_TRUE : VK_FALSE,
                .polygonMode = (!RDNA4R.eds3PolyMode && fillLine) ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
                .rasterizerDiscardEnable = VK_FALSE,
                .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f,
                .depthBiasEnable = _pc.depthBias ? VK_TRUE : VK_FALSE };
            VkDynamicState dynVs[10]; uint32_t nd = 0;
            dynVs[nd++] = VK_DYNAMIC_STATE_VIEWPORT;
            dynVs[nd++] = VK_DYNAMIC_STATE_SCISSOR;
            dynVs[nd++] = VK_DYNAMIC_STATE_CULL_MODE;
            dynVs[nd++] = VK_DYNAMIC_STATE_FRONT_FACE;
            dynVs[nd++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
            dynVs[nd++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE;
            if (_pc.depthBias) dynVs[nd++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
            if (RDNA4R.eds3PolyMode) dynVs[nd++] = VK_DYNAMIC_STATE_POLYGON_MODE_EXT;
            if (RDNA4R.eds3DepthClamp) dynVs[nd++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
            VkPipelineDynamicStateCreateInfo dsVs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                .dynamicStateCount = nd, .pDynamicStates = dynVs };
            VkGraphicsPipelineCreateInfo gpcVs = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .pNext = RDNA4R.pipelineCreationFeedback ? (const void *)&vsFbCi : (const void *)&vsInfo,
                .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
                .stageCount = 1, .pStages = &vsSt, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                .pViewportState = &vps, .pRasterizationState = &rs, .pDynamicState = &dsVs,
                .layout = _pl, .renderPass = _rp };
            VkResult vr = vkCreateGraphicsPipelines(RDNA4R.dev, pc, 1, &gpcVs, NULL, &vsLib);
            if (vr != VK_SUCCESS) {
                if (err) *err = rdna4_err(47, [NSString stringWithFormat:@"vkCreateGraphicsPipelines(gpl-vs) = %d", vr]);
                return VK_NULL_HANDLE;
            }
            rdna4_record_gfx_feedback(&vsPipeFb, &vsStageFb, 1u, NULL);
            BOOL sharedVs = NO;
            if (canCacheVs) {
                pthread_mutex_lock(&rdna4_gpl_cache_mu);
                int prc = garnet_gpl_vs_put(&rdna4_gpl_cache, &vsKey, (uintptr_t)vsLib, rdna4_gpl_next_retire_epoch());
                if (prc == 1) {
                    sharedVs = YES;
                } else if (prc == -1) {
                    VkPipeline existing = (VkPipeline)garnet_gpl_vs_get(&rdna4_gpl_cache, &vsKey);
                    if (existing) {
                        garnet_gpl_vs_release(&rdna4_gpl_cache, (uintptr_t)existing);
                        VkPipeline dup = vsLib;
                        vsLib = existing;
                        sharedVs = YES;
                        pthread_mutex_unlock(&rdna4_gpl_cache_mu);
                        vkDestroyPipeline(RDNA4R.dev, dup, NULL);
                        goto vs_ready;
                    }
                }
                pthread_mutex_unlock(&rdna4_gpl_cache_mu);
            }
vs_ready:;
            NSValue *val = [NSValue valueWithPointer:(void *)vsLib];
            _gplVsLibs[@(vkey)] = val;
            if (sharedVs) [_gplVsShared addObject:val];
        }
    }
    VkPipeline libs[3] = { vsLib, _gplFsLib, _gplFoLib };
    VkPipelineLibraryCreateInfoKHR linkInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR,
        .libraryCount = 3, .pLibraries = libs };
    VkPipelineCreationFeedback linkFb = {0};
    VkPipelineCreationFeedbackCreateInfo linkFbCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
        .pNext = &linkInfo,
        .pPipelineCreationFeedback = &linkFb };
    VkGraphicsPipelineCreateInfo gpcLink = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = RDNA4R.pipelineCreationFeedback ? (const void *)&linkFbCi : (const void *)&linkInfo,
        .layout = _pl };
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(RDNA4R.dev, pc, 1, &gpcLink, NULL, &p);
    rdna4t_add(&T1.gfx, rdna4_now() - t_);
    int linkHit = -1;
    if (r == VK_SUCCESS) rdna4_record_gfx_feedback(&linkFb, NULL, 0u, &linkHit);
    if (linkHit != 1) atomic_fetch_add(&rdna4_pipes_new, 1);
    if (r != VK_SUCCESS) {
        if (err) *err = rdna4_err(47, [NSString stringWithFormat:@"vkCreateGraphicsPipelines(gpl-link) = %d", r]);
        return VK_NULL_HANDLE;
    }
    return p;
}
- (VkPipeline)rdna4Build:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk error:(NSError **)err {
    return [self rdna4Build:topo cull:cull front:front ds:dk rflags:0 icb:NO error:err];
}
- (VkPipeline)rdna4Build:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk icb:(BOOL)icb error:(NSError **)err {
    return [self rdna4Build:topo cull:cull front:front ds:dk rflags:0 icb:icb error:err];
}
- (VkPipeline)rdna4Build:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk rflags:(uint32_t)rflags icb:(BOOL)icb error:(NSError **)err {
    BOOL fillLine = (rflags & 1u) != 0;
    BOOL depthClamp = (rflags & 2u) != 0;
    BOOL sampleLoc = (rflags & 4u) != 0;
    uint32_t vpCount = ((rflags >> 3) & 0xFu) + 1u;
    if (fillLine && !RDNA4R.fillModeNonSolid) {
        if (err) *err = rdna4_err(47, @"MTLTriangleFillModeLines requires fillModeNonSolid");
        return VK_NULL_HANDLE;
    }
    if (vpCount > (RDNA4R.maxViewports ?: 1u)) {
        if (err) *err = rdna4_err(47, [NSString stringWithFormat:@"viewportCount %u exceeds RADV max %u", vpCount, RDNA4R.maxViewports]);
        return VK_NULL_HANDLE;
    }
    if (sampleLoc && (!RDNA4R.sampleLocationsExt || !(RDNA4R.sampleLocationCounts & _pc.samples))) {
        if (err) *err = rdna4_err(47, @"programmable sample positions unsupported for sample count");
        return VK_NULL_HANDLE;
    }
    if (_useGpl && !icb && !sampleLoc && _gplFsLib && _gplFoLib) {
        return [self rdna4BuildGpl:topo rflags:rflags error:err];
    }
    VkPipelineShaderStageCreateInfo st[4];
    uint32_t stCount = 0;
    VkShaderModule vsMod = (icb && !_isTess) ? _icbVs : _vs;
    VkShaderModule tesMod = (icb && _isTess) ? _icbTes : _tes;
    VkShaderModule fsMod = (icb && _hasFrag) ? _icbFs : _fs;
    VkSpecializationMapEntry v4MeV[RDNA4X_V4_MAX_SPEC], v4MeF[RDNA4X_V4_MAX_SPEC];
    uint32_t v4ValV[RDNA4X_V4_MAX_SPEC], v4ValF[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo v4SiV = {0}, v4SiF = {0};
    if (_isV4) {
        rdna4x_v4_spec_ctx_t sctx;
        memset(&sctx, 0, sizeof sctx);
        sctx.local_xyz[0] = 1u; sctx.local_xyz[1] = 1u; sctx.local_xyz[2] = 1u;
        sctx.sample_count = _pc.samples ? _pc.samples : 1u;
        sctx.amp_count = _maxAmp ? _maxAmp : 1u;
        const rdna4x_v4_stage_plan_t *vsp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_VERTEX);
        const rdna4x_v4_stage_plan_t *fsp = _hasFrag ? rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_FRAGMENT) : NULL;
        if (vsp) (void)rdna4x_v4_build_vk_spec(vsp, &sctx, v4MeV, v4ValV, &v4SiV);
        if (fsp) (void)rdna4x_v4_build_vk_spec(fsp, &sctx, v4MeF, v4ValF, &v4SiF);
    }
    if (_isTess) {
        st[stCount++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = _vs, .pName = "main" };
        st[stCount++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, .module = _tcs, .pName = "main" };
        st[stCount++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, .module = tesMod, .pName = _vep };
        if (fsMod) st[stCount++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsMod, .pName = _fep };
    } else {
        st[stCount++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vsMod, .pName = _vep, .pSpecializationInfo = v4SiV.mapEntryCount ? &v4SiV : NULL };
        if (fsMod) st[stCount++] = (VkPipelineShaderStageCreateInfo){ .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsMod, .pName = _fep, .pSpecializationInfo = v4SiF.mapEntryCount ? &v4SiF : NULL };
    }
    VkPipelineVertexInputDivisorStateCreateInfoEXT viDiv = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT,
        .vertexBindingDivisorCount = _nvibDiv, .pVertexBindingDivisors = _vibDiv };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
        .pNext = (!icb && _nvibDiv) ? &viDiv : NULL,
        .vertexBindingDescriptionCount = icb ? 0 : _nvib, .pVertexBindingDescriptions = icb ? NULL : _vib,
        .vertexAttributeDescriptionCount = icb ? 0 : _nvia, .pVertexAttributeDescriptions = icb ? NULL : _via };
    BOOL strip = !icb && (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP);   // Metal restarts indexed strips at the max index value
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = topo, .primitiveRestartEnable = strip };
    VkPipelineTessellationDomainOriginStateCreateInfo tdo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO,
        .domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT };
    VkPipelineTessellationStateCreateInfo ts = { .sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, .pNext = &tdo, .patchControlPoints = 1 };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = vpCount, .scissorCount = vpCount };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .depthClampEnable = (depthClamp && RDNA4R.depthClamp) ? VK_TRUE : VK_FALSE,
        .polygonMode = fillLine ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL,
        .rasterizerDiscardEnable = _rastOff ? VK_TRUE : VK_FALSE,
        .cullMode = cull, .frontFace = front, .lineWidth = 1.0f, .depthBiasEnable = _pc.depthBias ? VK_TRUE : VK_FALSE };   // bundle 10: the bias VALUES are dynamic (setDepthBias:), on for depth pipelines only
    VkSampleLocationEXT defSL[8];
    for (uint32_t s = 0; s < _pc.samples && s < 8; s++) defSL[s] = (VkSampleLocationEXT){ 0.5f, 0.5f };
    VkPipelineSampleLocationsStateCreateInfoEXT psli = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT,
        .sampleLocationsEnable = VK_TRUE,
        .sampleLocationsInfo = { .sType = VK_STRUCTURE_TYPE_SAMPLE_LOCATIONS_INFO_EXT,
            .sampleLocationsPerPixel = (VkSampleCountFlagBits)_pc.samples,
            .sampleLocationGridSize = { 1, 1 },
            .sampleLocationsCount = _pc.samples, .pSampleLocations = defSL } };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .pNext = sampleLoc ? &psli : NULL,
        .rasterizationSamples = (VkSampleCountFlagBits)_pc.samples, .alphaToCoverageEnable = _pc.alphaToCoverage ? VK_TRUE : VK_FALSE };
    rdna4ds_vk_t dv; rdna4ds_decode(dk, &dv);
    VkPipelineDepthStencilStateCreateInfo dss = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
        .depthTestEnable = dv.depthTest ? VK_TRUE : VK_FALSE, .depthWriteEnable = dv.depthWrite ? VK_TRUE : VK_FALSE, .depthCompareOp = (VkCompareOp)dv.depthCompareOp, .stencilTestEnable = dv.stencilTest ? VK_TRUE : VK_FALSE,
        .front = { (VkStencilOp)dv.front.failOp, (VkStencilOp)dv.front.passOp, (VkStencilOp)dv.front.depthFailOp, (VkCompareOp)dv.front.compareOp, 0, 0, 0 },
        .back = { (VkStencilOp)dv.back.failOp, (VkStencilOp)dv.back.passOp, (VkStencilOp)dv.back.depthFailOp, (VkCompareOp)dv.back.compareOp, 0, 0, 0 } };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .flags = _fetch && RDNA4R.orderedColorAccess ? VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT : 0,
        .attachmentCount = _na, .pAttachments = _cba };
    VkDynamicState dyn[9]; uint32_t ndyn = 0;
    for (unsigned i = 0; i < _pc.ndyn && i < 8; i++) dyn[ndyn++] = (VkDynamicState)_pc.dyn[i];
    if (sampleLoc) dyn[ndyn++] = VK_DYNAMIC_STATE_SAMPLE_LOCATIONS_EXT;
    VkPipelineDynamicStateCreateInfo ds = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn };
    VkPipelineCreationFeedback monoFb = {0};
    VkPipelineCreationFeedback monoStageFb[4] = {{0}};
    VkPipelineCreationFeedbackCreateInfo monoFbCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
        .pPipelineCreationFeedback = &monoFb,
        .pipelineStageCreationFeedbackCount = stCount,
        .pPipelineStageCreationFeedbacks = monoStageFb };
    VkGraphicsPipelineCreateInfo gpc = { .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = RDNA4R.pipelineCreationFeedback ? &monoFbCi : NULL,
        .stageCount = stCount, .pStages = st, .pVertexInputState = &vi,
        .pInputAssemblyState = &ia, .pTessellationState = _isTess ? &ts : NULL, .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pDepthStencilState = _pc.hasDS ? &dss : NULL, .pColorBlendState = &cb,
        .pDynamicState = &ds, .layout = icb ? _icbPl : _pl, .renderPass = _rp };
    VkPipelineCache pc = RDNA4R.pc;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    pc = rdna4_ba_vkcache();
#endif
    VkPipeline p = VK_NULL_HANDLE; uint64_t t_ = rdna4_now(); VkResult r = vkCreateGraphicsPipelines(RDNA4R.dev, pc, 1, &gpc, NULL, &p); rdna4t_add(&T1.gfx, rdna4_now() - t_);
    int monoHit = -1;
    if (r == VK_SUCCESS) rdna4_record_gfx_feedback(&monoFb, monoStageFb, stCount, &monoHit);
    if (monoHit != 1) atomic_fetch_add(&rdna4_pipes_new, 1);
    if (r != VK_SUCCESS) { if (err) *err = rdna4_err(47, [NSString stringWithFormat:@"vkCreateGraphicsPipelines = %d", r]); return VK_NULL_HANDLE; }
    return p;
}
- (VkPipeline)pipelineForTopology:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front { return [self pipelineForTopology:topo cull:cull front:front ds:[self rdna4DSKey:NULL] rflags:0]; }
- (VkPipeline)pipelineForTopology:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk { return [self pipelineForTopology:topo cull:cull front:front ds:dk rflags:0]; }
- (VkPipeline)pipelineForTopology:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk rflags:(uint32_t)rflags {
    const uint64_t key = garnet_gpl_variant_key((uint32_t)topo, (uint32_t)cull, (uint32_t)front, dk, rflags,
                                                _useGpl ? 1 : 0, RDNA4R.eds3PolyMode ? 1 : 0, RDNA4R.eds3DepthClamp ? 1 : 0);
    // Single-variant lock-free fast path: _fastKey is written once before _fastPipe is published with release semantics.
    uintptr_t fp = atomic_load_explicit(&_fastPipe, memory_order_acquire);
    if (fp && atomic_load_explicit(&_fastKey, memory_order_relaxed) == key)
        return (VkPipeline)fp;
    NSNumber *k = @(key);
    uint64_t compileNs = 0; BOOL builtNew = NO;
    [_lock lock];
    NSValue *v = _variants[k];
    if (!v) {
        uint64_t bt0 = rdna4_now();
        NSError *e = nil; VkPipeline p = [self rdna4Build:topo cull:cull front:front ds:dk rflags:rflags icb:NO error:&e];
        compileNs = rdna4_now() - bt0;
        if (!p) RDNA4LOG_ERR("pipeline variant (topology %d cull %d front %d rflags 0x%x) failed: %s", topo, cull, front, rflags, e.localizedDescription.UTF8String);
        else {
            builtNew = YES;
            v = [NSValue valueWithPointer:(void *)p]; _variants[k] = v;
            if (!atomic_load_explicit(&_fastPipe, memory_order_relaxed)) {
                atomic_store_explicit(&_fastKey, key, memory_order_relaxed);
                atomic_store_explicit(&_fastPipe, (uintptr_t)p, memory_order_release);
            }
            RDNA4LOG("pipeline variant topology %d cull %d front %d rflags 0x%x created", topo, cull, front, rflags);
        }
    }
    [_lock unlock];
    if (builtNew) rdna4_pc_maybe_save_after_compile(compileNs, "gfx-pipeline");
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}
- (VkPipeline)icbPipelineForTopology:(VkPrimitiveTopology)topo cull:(VkCullModeFlags)cull front:(VkFrontFace)front ds:(uint32_t)dk {
    NSNumber *k = @((uint64_t)topo | ((uint64_t)cull << 8) | ((uint64_t)front << 16) | ((uint64_t)dk << 24));
    uint64_t compileNs = 0; BOOL builtNew = NO;
    [_lock lock];
    if (!_icbGpuReady) { [_lock unlock]; return VK_NULL_HANDLE; }
    NSValue *v = _icbVariants[k];
    if (!v) {
        uint64_t bt0 = rdna4_now();
        NSError *e = nil; VkPipeline p = [self rdna4Build:topo cull:cull front:front ds:dk rflags:0 icb:YES error:&e];
        compileNs = rdna4_now() - bt0;
        if (!p) RDNA4LOG_ERR("icb pipeline variant (topology %d cull %d front %d) failed: %s", topo, cull, front, e.localizedDescription.UTF8String);
        else { builtNew = YES; v = [NSValue valueWithPointer:(void *)p]; _icbVariants[k] = v; RDNA4LOG("icb pipeline variant topology %d cull %d front %d created", topo, cull, front); }
    }
    [_lock unlock];
    if (builtNew) rdna4_pc_maybe_save_after_compile(compileNs, "icb-gfx-pipeline");
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}
- (void)dealloc {
    [self rdna4DestroyICBGPUState];
    if (RDNA4R.ok) {
        if (_isV4) {
            for (uint32_t i = 0; i < _v4Plan.nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++) {
                rdna4_v4_release_constexpr_sampler(_v4ConstexprIdx[i], _v4ConstexprSamps[i]);
                _v4ConstexprIdx[i] = 0u;
                _v4ConstexprSamps[i] = VK_NULL_HANDLE;
            }
        }
        for (NSValue *v in _variants.allValues) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        pthread_mutex_lock(&rdna4_gpl_cache_mu);
        for (NSValue *v in _gplVsLibs.allValues) {
            if ([_gplVsShared containsObject:v]) garnet_gpl_vs_release(&rdna4_gpl_cache, (uintptr_t)v.pointerValue);
            else vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        }
        if (_gplFoLib) {
            if (_gplFoShared) garnet_gpl_fo_release(&rdna4_gpl_cache, (uintptr_t)_gplFoLib);
            else vkDestroyPipeline(RDNA4R.dev, _gplFoLib, NULL);
        }
        if (_gplFsLib) {
            if (_gplFsShared) garnet_gpl_fs_release(&rdna4_gpl_cache, (uintptr_t)_gplFsLib);
            else vkDestroyPipeline(RDNA4R.dev, _gplFsLib, NULL);
        }
        if (_gplVsPl) vkDestroyPipelineLayout(RDNA4R.dev, _gplVsPl, NULL);
        if (_gplFsPl) vkDestroyPipelineLayout(RDNA4R.dev, _gplFsPl, NULL);
        if (_pl) {
            if (_plShared) garnet_gpl_layout_release(&rdna4_gpl_cache, (uintptr_t)_pl);
            else vkDestroyPipelineLayout(RDNA4R.dev, _pl, NULL);
        }
        for (int i = 0; i < 2; i++) {
            if (_dsl[i] && !(i == 0 && _plShared)) vkDestroyDescriptorSetLayout(RDNA4R.dev, _dsl[i], NULL);
        }
        if (_tessDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _tessDsl, NULL);
        rdna4_argument_tables_destroy(&_argumentTables);
        for (NSValue *v in _owned) rdna4_destroy_sampler((VkSampler)v.pointerValue, NULL);
        if (_rp) {
            if (_rpShared) garnet_gpl_rp_release(&rdna4_gpl_cache, (uintptr_t)_rp);
            else vkDestroyRenderPass(RDNA4R.dev, _rp, NULL);
        }
        rdna4_gpl_drain_retired_locked();
        pthread_mutex_unlock(&rdna4_gpl_cache_mu);
        if (_vs) vkDestroyShaderModule(RDNA4R.dev, _vs, NULL);
        if (_tcs) vkDestroyShaderModule(RDNA4R.dev, _tcs, NULL);
        if (_tes) vkDestroyShaderModule(RDNA4R.dev, _tes, NULL);
        if (_fs) vkDestroyShaderModule(RDNA4R.dev, _fs, NULL);
    }
    rdna4_argument_scan_reflection_plan_destroy(&_scanV);
    rdna4_argument_scan_reflection_plan_destroy(&_scanF);
    rdna4vft_refl_destroy(&_vftV);
    rdna4vft_refl_destroy(&_vftF);
    rdna4rtr_refl_destroy(&_rtV);
    rdna4rtr_refl_destroy(&_rtF);
    free(_pbV); free(_pbF);
    uintptr_t rp = rdna4hs_load(&_realp); if (rp) CFRelease((CFTypeRef)rp);   // the published real object
    uintptr_t ap = garnet_async_pso_load_real(&_asyncState); if (ap) CFRelease((CFTypeRef)ap);
}
RDNA4_DNR(RDNA4RenderPipelineState)
- (VkPipeline)vkPipeline { return [self pipelineForTopology:_isTess ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST cull:VK_CULL_MODE_NONE front:VK_FRONT_FACE_CLOCKWISE]; }
- (id)reflection { return _reflection; }
- (void)rdna4SetReflection:(MTLRenderPipelineReflection *)reflection { _reflection = reflection; }
- (BOOL)rdna4IsTessellation { return _isTess; }
- (const rdna4_tess_cfg_t *)tessCfg { return &_tessCfg; }
- (VkDescriptorSetLayout)tessDsl { return _tessDsl; }
- (uint32_t)tessSet { return _tessSet; }
- (uint64_t)tessCacheKey { return _tessKey; }
- (VkPipelineLayout)layout { return _pl; }
- (VkDescriptorSetLayout)dsl:(int)i { return _dsl[i]; }
- (BOOL)rdna4IsV4 { return _isV4; }
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan { return &_v4Plan; }
- (const uint32_t *)rdna4V4ConstexprIndices { return _v4ConstexprIdx; }
- (RDNA4LogDictionary *)rdna4V4LogDict { return _v4LogDict; }
- (uint64_t)rdna4ICBToken { return _icbToken; }
- (BOOL)rdna4ICBHasVsParams { return _icbHasVsParams; }
- (VkPipelineLayout)icbLayout { return _icbPl; }
- (VkDescriptorSetLayout)icbDsl:(int)i { return _icbDsl[i]; }
- (VkDescriptorSetLayout)icbTessDsl { return _icbTessDsl; }
- (const RDNA4PB *)icbPbV { return _icbPbV; } - (uint32_t)icbNpbV { return _icbNpbV; } - (const RDNA4PB *)icbPbF { return _icbPbF; } - (uint32_t)icbNpbF { return _icbNpbF; }
- (const RDNA4ArgumentTables *)argumentTables { return &_argumentTables; }
- (const rdna4_argument_scan_reflection_plan *)scanPlanV { return &_scanV; }
- (const rdna4_argument_scan_reflection_plan *)scanPlanF { return &_scanF; }
- (BOOL)rdna4HasAddressRegistry { return _hasAddressRegistry; }
- (BOOL)fetch { return _fetch; } - (uint32_t)fetchMax { return _fetchMax; }
- (const RDNA4PB *)pbV { return _pbV; } - (uint32_t)npbV { return _npbV; } - (const RDNA4PB *)pbF { return _pbF; } - (uint32_t)npbF { return _npbF; }
- (const uint32_t *)needBindings { return _need; } - (uint32_t)nNeed { return _nneed; }
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return 0; }
- (NSUInteger)threadgroupSizeMatchesTileSize { return 0; }
- (NSUInteger)imageblockSampleLength { return 0; }
- (BOOL)supportIndirectCommandBuffers { return _icb; }
- (uint32_t)rdna4MaxVertexAmplificationCount { return _maxAmp ? _maxAmp : 1u; }
- (BOOL)rdna4IsMeshPipeline { return NO; }
- (const rdna4rtr_as_reflection_t *)rdna4RtAsReflV { return &_rtV.as; }
- (const rdna4rtr_as_reflection_t *)rdna4RtAsReflF { return &_rtF.as; }
- (MTLRenderPipelineDescriptor *)rdna4BaseDescriptor {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real) return [real rdna4BaseDescriptor];
    return _specDesc ?: _hsDesc;
}
- (id<MTLFunctionHandle>)functionHandleWithBinaryFunction:(id)binaryFunction stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real) return [real functionHandleWithBinaryFunction:binaryFunction stage:stage];
    SEL sel = sel_registerName("rdna4Function");
    if (!binaryFunction || ![binaryFunction respondsToSelector:sel]) return nil;
    id<MTLFunction> fn = ((id<MTLFunction> (*)(id, SEL))objc_msgSend)(binaryFunction, sel);
    return fn ? [self functionHandleWithFunction:fn stage:stage] : nil;
}
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real) return [real functionHandleWithFunction:function stage:stage];
    if (function && [function respondsToSelector:@selector(functionType)] &&
        [function functionType] == MTLFunctionTypeIntersection) {
        const rdna4rtr_ift_reflection_t *ir = (stage == MTLRenderStageVertex) ? &_rtV.ift :
            (stage == MTLRenderStageFragment) ? &_rtF.ift : NULL;
        return rdna4_rt_pipeline_function_handle(self, _dev, _iftOwnerToken, ir, function, (NSUInteger)stage);
    }
    const rdna4vft_reflection_t *r = (stage == MTLRenderStageVertex) ? &_vftV :
        (stage == MTLRenderStageFragment) ? &_vftF : NULL;
    return rdna4_vft_pipeline_handle(self, _dev, _vftOwnerToken, r, function, (NSUInteger)stage);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real) return [real newVisibleFunctionTableWithDescriptor:descriptor stage:stage];
    if (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment) return nil;
    const rdna4vft_reflection_t *r = (stage == MTLRenderStageVertex) ? &_vftV : &_vftF;
    return rdna4_vft_pipeline_new_table(self, _dev, _vftOwnerToken, r, descriptor, (NSUInteger)stage);
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor stage:(MTLRenderStages)stage {
    RDNA4RenderPipelineState *real = [self rdna4Real];
    if (real) return [real newIntersectionFunctionTableWithDescriptor:descriptor stage:stage];
    if (stage != MTLRenderStageVertex && stage != MTLRenderStageFragment) return nil;
    const rdna4rtr_ift_reflection_t *ir = (stage == MTLRenderStageVertex) ? &_rtV.ift : &_rtF.ift;
    return rdna4_rt_pipeline_new_ift(self, _dev, _iftOwnerToken, ir, descriptor, (NSUInteger)stage);
}
@end

static void rdna4_gpl_prewarm_v4_one_fmt(
    VkShaderModule fsMod, const rdna4x_v4_stage_plan_t *fsp, VkPipelineLayout pl,
    uint32_t na, BOOL fetch, VkFormat colorFmt, BOOL withDepth,
    _Atomic unsigned *done, _Atomic unsigned *misses)
{
    VkAttachmentDescription ads[9];
    VkAttachmentReference refs[8];
    for (uint32_t a = 0u; a < na; a++) {
        VkImageLayout lay = fetch ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ads[a] = (VkAttachmentDescription){
            .format = colorFmt, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = lay, .finalLayout = lay };
        refs[a] = (VkAttachmentReference){ a, lay };
    }
    uint32_t nd = 0u;
    VkAttachmentReference dref = { na, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    if (withDepth) {
        nd = 1u;
        ads[na] = (VkAttachmentDescription){
            .format = VK_FORMAT_D32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT,
            .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
            .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
            .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
            .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    }
    VkRenderPass rp = VK_NULL_HANDLE;
    if (fetch) rp = rdna4_mk_rp(ads, na, nd, YES);
    else {
        VkSubpassDescription sp = {
            .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
            .colorAttachmentCount = na, .pColorAttachments = refs,
            .pDepthStencilAttachment = nd ? &dref : NULL };
        VkRenderPassCreateInfo rpc = {
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
            .attachmentCount = na + nd, .pAttachments = ads, .subpassCount = 1u, .pSubpasses = &sp };
        if (vkCreateRenderPass(RDNA4R.dev, &rpc, NULL, &rp) != VK_SUCCESS) rp = VK_NULL_HANDLE;
    }
    if (!rp) return;

    rdna4x_v4_spec_ctx_t sctx;
    memset(&sctx, 0, sizeof sctx);
    sctx.local_xyz[0] = 1u; sctx.local_xyz[1] = 1u; sctx.local_xyz[2] = 1u;
    sctx.sample_count = 1u; sctx.amp_count = 1u;
    VkSpecializationMapEntry v4MeF[RDNA4X_V4_MAX_SPEC];
    uint32_t v4ValF[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo v4SiF = {0};
    (void)rdna4x_v4_build_vk_spec(fsp, &sctx, v4MeF, v4ValF, &v4SiF);

    VkGraphicsPipelineLibraryCreateInfoEXT fsInfo = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT,
        .flags = VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT };
    VkPipelineCreationFeedback pipeFb = {0}, stageFb = {0};
    VkPipelineCreationFeedbackCreateInfo fbCi = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO,
        .pNext = &fsInfo,
        .pPipelineCreationFeedback = &pipeFb,
        .pipelineStageCreationFeedbackCount = 1u,
        .pPipelineStageCreationFeedbacks = &stageFb };
    VkPipelineShaderStageCreateInfo fsSt = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fsMod,
        .pName = fsp->entry[0] ? fsp->entry : "main",
        .pSpecializationInfo = v4SiF.mapEntryCount ? &v4SiF : NULL };
    VkPipelineMultisampleStateCreateInfo ms = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineDepthStencilStateCreateInfo dss = { .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkDynamicState dynFs[8] = {
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    VkPipelineDynamicStateCreateInfo ds = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
        .dynamicStateCount = withDepth ? 8u : 0u, .pDynamicStates = withDepth ? dynFs : NULL };
    VkGraphicsPipelineCreateInfo gpc = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = RDNA4R.pipelineCreationFeedback ? (const void *)&fbCi : (const void *)&fsInfo,
        .flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR,
        .stageCount = 1u, .pStages = &fsSt, .pMultisampleState = &ms,
        .pDepthStencilState = withDepth ? &dss : NULL,
        .pDynamicState = &ds, .layout = pl, .renderPass = rp };
    VkPipeline lib = VK_NULL_HANDLE;
    // Fast non-blocking cache probe avoids queuing redundant compiles on warm boots.
    if (rdna4_gpl_probe_graphics_pipeline(RDNA4R.pc, &gpc, &lib) == GARNET_PROBE_HIT && lib) {
        atomic_fetch_add_explicit(done, 1u, memory_order_relaxed);
        vkDestroyPipeline(RDNA4R.dev, lib, NULL);
        vkDestroyRenderPass(RDNA4R.dev, rp, NULL);
        return;
    }
    uint64_t t0 = rdna4_now();
    VkResult pr = vkCreateGraphicsPipelines(RDNA4R.dev, RDNA4R.pc, 1u, &gpc, NULL, &lib);
    uint64_t dt = rdna4_now() - t0;
    if (pr == VK_SUCCESS) {
        atomic_fetch_add_explicit(done, 1u, memory_order_relaxed);
        int fbHit = -1;
        rdna4_record_gfx_feedback(&pipeFb, &stageFb, 1u, &fbHit);
        const BOOL isMiss = (fbHit == 0) || (fbHit < 0 && dt >= 5000000ULL);
        if (isMiss) {
            atomic_fetch_add_explicit(misses, 1u, memory_order_relaxed);
            atomic_fetch_add(&rdna4_pipes_new, 1);
        }
        vkDestroyPipeline(RDNA4R.dev, lib, NULL);
    }
    vkDestroyRenderPass(RDNA4R.dev, rp, NULL);
}

static void rdna4_gpl_prewarm_v4_one(NSString *fspvPath, _Atomic unsigned *done, _Atomic unsigned *misses) {
    if (!fspvPath.length || !RDNA4R.ok || !RDNA4R.pc) return;
    NSString *prefix = [fspvPath substringToIndex:fspvPath.length - 6u]; // strip ".f.spv"
    NSString *metaPath = [prefix stringByAppendingString:@".meta.json"];
    NSData *fSpv = [NSData dataWithContentsOfFile:fspvPath];
    NSData *mData = [NSData dataWithContentsOfFile:metaPath];
    if (fSpv.length < 20u || (fSpv.length & 3u) || !mData.length) return;
    rdna4x_v4_bind_plan_t plan;
    if (rdna4x_v4_bind_plan_parse((const char *)mData.bytes, mData.length, &plan, NULL, 0u) != 0) return;
    const rdna4x_v4_stage_plan_t *fsp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_FRAGMENT);
    if (!fsp) return;

    BOOL fetch = NO; uint32_t fetchMax = 0u;
    for (uint32_t i = 0; i < plan.nset0; i++) {
        if (plan.set0[i].source_kind == RDNA4X_V4_SET0_SRC_INPUT) {
            fetch = YES;
            if (plan.set0[i].slot_index > fetchMax) fetchMax = plan.set0[i].slot_index;
        }
    }
    const uint32_t na = fetch ? (fetchMax + 1u) : 1u;
    if (na > 8u) return;
    VkShaderModule fsMod = rdna4_spv_module(fSpv.bytes, fSpv.length, "gpl-prewarm-v4", NULL);
    if (!fsMod) return;

    VkDescriptorSetLayout set0Dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkSampler cSamps[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS] = {0};
    uint32_t cIdx[RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS] = {0};
    if (rdna4_v4_create_set0_and_layout(&plan, &set0Dsl, &pl, cSamps, cIdx, NULL, NULL)) {
        // Pre-warm SDR (BGRA8Unorm), HDR (RGBA16Float, BGR10A2Unorm), and depth-enabled compositor variants.
        static const struct { VkFormat fmt; BOOL depth; } kVariants[] = {
            { VK_FORMAT_B8G8R8A8_UNORM, NO },
            { VK_FORMAT_B8G8R8A8_UNORM, YES },
            { VK_FORMAT_R16G16B16A16_SFLOAT, NO },
            { VK_FORMAT_A2R10G10B10_UNORM_PACK32, NO },
        };
        for (size_t vi = 0u; vi < sizeof(kVariants) / sizeof(kVariants[0]); vi++) {
            if (!RDNA4R.ok || !RDNA4R.pc) break;
            rdna4_gpl_prewarm_v4_one_fmt(fsMod, fsp, pl, na, fetch, kVariants[vi].fmt, kVariants[vi].depth, done, misses);
        }
        vkDestroyPipelineLayout(RDNA4R.dev, pl, NULL);
        vkDestroyDescriptorSetLayout(RDNA4R.dev, set0Dsl, NULL);
        for (uint32_t i = 0; i < plan.nconstexpr && i < RDNA4X_V4_MAX_CONSTEXPR_SAMPLERS; i++)
            rdna4_v4_release_constexpr_sampler(cIdx[i], cSamps[i]);
    }
    vkDestroyShaderModule(RDNA4R.dev, fsMod, NULL);
}

// Background pre-warm of bundled ABI v4 spvcache fragment libraries in WindowServer.
// Parallelized via dispatch_apply capped at min(ncpu/2, 4) workers; runs at USER_INITIATED for up to 2 s
// wall time (largest shaders first), then demotes any remaining work to UTILITY.
GARNET_INTERNAL void rdna4_gpl_prewarm_start(void) {
    if (!rdna4_is_ws() || !RDNA4R.ok || !RDNA4R.gplExt || !RDNA4R.pc) return;
    if (garnet_async_prewarm_disabled_env(getenv("GARNET_ASYNC_PREWARM")) ||
        rdna4_sb_access_exists(GARNET_NOPREWARM_FILE)) {
        RDNA4LOG("GPL prewarm: disabled (GARNET_ASYNC_PREWARM=0 or %s)", GARNET_NOPREWARM_FILE);
        return;
    }
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            @autoreleasepool {
                NSFileManager *fm = [NSFileManager defaultManager];
                NSMutableArray<NSDictionary *> *items = [NSMutableArray array];
                NSMutableSet<NSString *> *seen = [NSMutableSet set];
                for (NSString *dir in rdna4_spv_dirs()) {
                    NSArray<NSString *> *names = [fm contentsOfDirectoryAtPath:dir error:NULL];
                    for (NSString *nm in names) {
                        if (![nm hasSuffix:@".f.spv"] || [seen containsObject:nm]) continue;
                        [seen addObject:nm];
                        NSString *full = [dir stringByAppendingPathComponent:nm];
                        NSDictionary *attr = [fm attributesOfItemAtPath:full error:NULL];
                        [items addObject:@{ @"p": full, @"s": attr[NSFileSize] ?: @0 }];
                    }
                }
                [items sortUsingComparator:^NSComparisonResult(NSDictionary *a, NSDictionary *b) {
                    return [b[@"s"] compare:a[@"s"]];
                }];
                const unsigned total = (unsigned)items.count;
                if (total == 0u) {
                    RDNA4LOG("GPL prewarm: 0 ABI v4 fragment libraries found in spvcache");
                    return;
                }
                long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
                size_t workers = (ncpu > 2) ? (size_t)(ncpu / 2) : 1u;
                if (workers > 4u) workers = 4u;
                if (workers > total) workers = total;

                uint64_t tStart = rdna4_now();
                __block _Atomic unsigned done = 0u, misses = 0u, nextIdx = 0u;
                __block _Atomic int stopInit = 0;
                NSArray<NSDictionary *> *snapItems = [items copy];
                dispatch_apply(workers, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t wid) {
                    (void)wid;
                    @autoreleasepool {
                        for (;;) {
                            if (!RDNA4R.ok || !RDNA4R.pc) break;
                            if (atomic_load_explicit(&stopInit, memory_order_relaxed)) break;
                            unsigned i = atomic_fetch_add_explicit(&nextIdx, 1u, memory_order_relaxed);
                            if (i >= total) break;
                            rdna4_gpl_prewarm_v4_one(snapItems[i][@"p"], &done, &misses);
                            if ((rdna4_now() - tStart) >= 2000000000ULL) {
                                atomic_store_explicit(&stopInit, 1, memory_order_relaxed);
                                break;
                            }
                        }
                    }
                });
                const unsigned resumeIdx = atomic_load_explicit(&nextIdx, memory_order_acquire);
                if (resumeIdx < total && RDNA4R.ok && RDNA4R.pc) {
                    const unsigned initDone = atomic_load_explicit(&done, memory_order_relaxed);
                    const unsigned initMisses = atomic_load_explicit(&misses, memory_order_relaxed);
                    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                        @autoreleasepool {
                            __block _Atomic unsigned uDone = initDone, uMisses = initMisses, uNext = resumeIdx;
                            dispatch_apply(workers, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^(size_t wid) {
                                (void)wid;
                                @autoreleasepool {
                                    for (;;) {
                                        if (!RDNA4R.ok || !RDNA4R.pc) break;
                                        unsigned j = atomic_fetch_add_explicit(&uNext, 1u, memory_order_relaxed);
                                        if (j >= total) break;
                                        rdna4_gpl_prewarm_v4_one(snapItems[j][@"p"], &uDone, &uMisses);
                                    }
                                }
                            });
                            unsigned fd = atomic_load_explicit(&uDone, memory_order_relaxed);
                            unsigned fm2 = atomic_load_explicit(&uMisses, memory_order_relaxed);
                            RDNA4LOG("GPL prewarm: %u/%u fragment variants ready in %.2f ms (cache misses=%u, workers=%zu)",
                                     fd, total, (double)(rdna4_now() - tStart) / 1e6, fm2, workers);
                            if (fm2 > 0u) rdna4_pc_save("prewarm");
                        }
                    });
                    return;
                }
                unsigned fd = atomic_load_explicit(&done, memory_order_relaxed);
                unsigned fm2 = atomic_load_explicit(&misses, memory_order_relaxed);
                RDNA4LOG("GPL prewarm: %u/%u fragment variants ready in %.2f ms (cache misses=%u, workers=%zu)",
                         fd, total, (double)(rdna4_now() - tStart) / 1e6, fm2, workers);
                if (fm2 > 0u) rdna4_pc_save("prewarm");
            }
        });
    });
}

