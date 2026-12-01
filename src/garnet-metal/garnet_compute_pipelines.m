// garnet_compute_pipelines.m - GarnetMetal modular compilation unit.
#if !defined(GARNET_INTERNAL) && !defined(GARNET_METAL_MODULAR_BUILD)
#define GARNET_INTERNAL static
#endif
#ifdef GARNET_METAL_MODULAR_BUILD
#include "garnet_metal_internal.h"
#endif
#include "garnet_arguments_internal.h"
#include "garnet_rt_internal.h"
#include "garnet_buffer_registry.h"
#include "garnet_hotswap.h"
#include "garnet_pipelines_internal.h"
#include "garnet_luma_workgroup.h"
#include "garnet_indirect_compute.h"
#include "garnet_tensor_matrix_pure.h"

// ---------------------------------------------------------------------------------------------------------------
// RDNA4ComputePipelineState (11e R2): SPIR-V + meta sidecar from spvcache; ThreadsDynamic modules take the local size as spec ids 0..2.
// ---------------------------------------------------------------------------------------------------------------

static _Atomic uint64_t rdna4_icb_compute_pso_seq;
// Serialize heavy (>= 1 MiB SPIR-V) vkCreateComputePipelines calls so concurrent
// shader compile threads (e.g. Blender Cycles) do not multiply peak RADV/ACO RAM
// on 16 GiB systems. Strictly a leaf lock (order: PSO._lock -> rdna4_heavy_compute_pipe_mu);
// NEVER acquires any PSO _lock or other GarnetMetal mutex while held.
#define RDNA4_HEAVY_COMPUTE_SPV_BYTES (1u << 20)
static pthread_mutex_t rdna4_heavy_compute_pipe_mu = PTHREAD_MUTEX_INITIALIZER;

static VkResult rdna4_create_compute_pipeline_guarded(
    VkDevice dev, VkPipelineCache pc, const VkComputePipelineCreateInfo *ci,
    size_t spvBytes, VkPipeline *out) {
    const BOOL serialize = (spvBytes >= RDNA4_HEAVY_COMPUTE_SPV_BYTES);
    if (serialize) pthread_mutex_lock(&rdna4_heavy_compute_pipe_mu);
    VkResult r = vkCreateComputePipelines(dev, pc, 1, ci, NULL, out);
    if (serialize) pthread_mutex_unlock(&rdna4_heavy_compute_pipe_mu);
    return r;
}

static pthread_mutex_t rdna4_icb_compute_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static NSHashTable *rdna4_icb_compute_reg;

static void rdna4_icb_compute_reg_add(id pso) {
    if (!pso) return;
    pthread_mutex_lock(&rdna4_icb_compute_reg_mu);
    if (!rdna4_icb_compute_reg) rdna4_icb_compute_reg = [NSHashTable weakObjectsHashTable];
    [rdna4_icb_compute_reg addObject:pso];
    pthread_mutex_unlock(&rdna4_icb_compute_reg_mu);
}

GARNET_INTERNAL NSArray *rdna4_icb_compute_reg_for_device(id dev) {
    if (!dev) return @[];
    NSMutableArray *out = [NSMutableArray array];
    pthread_mutex_lock(&rdna4_icb_compute_reg_mu);
    for (id obj in rdna4_icb_compute_reg) {
        if ([obj device] == dev && [(id<MTLComputePipelineState>)obj supportIndirectCommandBuffers]) {
            [out addObject:obj];
            if (out.count >= RDNA4_ICB_MAX_CANDIDATE_PIPELINES) break;
        }
    }
    pthread_mutex_unlock(&rdna4_icb_compute_reg_mu);
    return out;
}


#include "garnet_rt_triangle_pipeline.h"
#include "garnet_rt_triangle_spv.h"

@implementation RDNA4ComputePipelineState {
    BOOL _wmmaFastPath;
}
- (instancetype)initPlaceholderWithDevice:(id)dev function:(id)fn {
    self = [super init]; if (!self) return nil;
    _dev = dev; _lock = [NSLock new]; _variants = [NSMutableDictionary dictionary]; _icbVariants = [NSMutableDictionary dictionary]; _owned = [NSMutableArray array]; _noop = YES;
    NSString *sha = rdna4_fn_sha(fn);
    if (sha) {
        _hsFn = fn; _hsLk = rdna4_lk_for(fn);
        rdna4hs_register(self, @[ sha ], YES, [NSString stringWithFormat:@"kernel %@", [fn respondsToSelector:@selector(name)] ? [fn name] : @"?"], ^BOOL(id o) { return [(RDNA4ComputePipelineState *)o rdna4HotRebuild]; });
    }
    return self;
}
- (RDNA4ComputePipelineState *)rdna4Real { uintptr_t p = rdna4hs_load(&_realp); return p ? (__bridge RDNA4ComputePipelineState *)(void *)p : nil; }
// Runs on the watcher queue: a NEW pipeline object through the normal init (a miss or an unusable .meta.json fails it, nothing is published).
- (BOOL)rdna4HotRebuild {
    if (!_hsFn) return NO;
    NSError *e = nil;
    RDNA4_LK_SCOPE; if (_hsLk) rdna4_lk_install(2, _hsLk);   // build 18 (P3)
    RDNA4ComputePipelineState *r = [[RDNA4ComputePipelineState alloc] initWithDevice:_dev function:_hsFn error:&e];
    if (!r) { RDNA4LOG_ERR("HOT-SWAP kernel rebuild failed: %s", e.localizedDescription.UTF8String); return NO; }
    r->_lbl = _lbl;
    r->_icb = _icb;
    r->_icbToken = _icbToken;
    if (r->_icb) rdna4_icb_compute_reg_add(r);
    uintptr_t v = (uintptr_t)CFBridgingRetain(r);
    if (!rdna4hs_install(&_realp, v)) { CFRelease((CFTypeRef)v); return NO; }
    return YES;
}
- (void)rdna4EnableICBForDescriptor:(MTLComputePipelineDescriptor *)descriptor {
    if (!descriptor || ![descriptor respondsToSelector:@selector(supportIndirectCommandBuffers)] ||
        !descriptor.supportIndirectCommandBuffers)
        return;
    _icb = YES;
    if (!_icbToken) {
        uint64_t seq = (atomic_fetch_add(&rdna4_icb_compute_pso_seq, 1) % UINT64_C(0x7FFFFFFF)) + 1ull;
        _icbToken = RDNA4_ICB_PSO_TOKEN_TAG | RDNA4_ICB_COMPUTE_PSO_BIT | seq;
    }
    if (!_icbVariants) _icbVariants = [NSMutableDictionary dictionary];
    rdna4_icb_compute_reg_add(self);
}
- (BOOL)noop { return _noop; }
- (BOOL)rdna4LumaWorkgroup { return _lumaWorkgroup; }
- (const RDNA4WorkgroupSpec *)rdna4WorkgroupSpec { return &_wgSpec; }
- (instancetype)initWithDevice:(id)dev function:(id)fn error:(NSError **)err {
    // #12 R1: the cache lookup comes first, so a miss (placeholder case) needs no Vulkan device.
    NSString *fname = nil; NSDictionary *meta = nil; NSError *e = nil;
    NSData *spv = rdna4_spv_lookup(fn, "kernel", &e, &fname, &meta);
    if (!spv) { if (err) *err = e; return nil; }
    return [self initWithDevice:dev function:fn spv:spv meta:meta fname:fname error:err];
}
- (instancetype)initWithDevice:(id)dev descriptor:(MTLComputePipelineDescriptor *)descriptor options:(NSUInteger)options error:(NSError **)err {
    if (!descriptor || !descriptor.computeFunction) {
        if (err) *err = rdna4_err(61, @"compute pipeline descriptor has no computeFunction");
        return nil;
    }
    id fn = descriptor.computeFunction;
    BOOL installedLk = NO;
    if (rdna4_lk_for(fn) == nil) {
        rdna4x_linkage_compute(descriptor);
        installedLk = (rdna4_lk_for(fn) != nil);
    }
    NSError *lkErr = rdna4_lk_error(fn);
    if (lkErr) {
        if (installedLk) rdna4_lk_install(2, nil);
        if (err) *err = lkErr;
        return nil;
    }
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
    NSData *baSpv = nil, *baVk = nil;
    NSDictionary *baMeta = nil;
    rdna4ba_fingerprint_t baFp = {0};
    BOOL baHit = NO;
    NSError *baErr = nil;
    if (!rdna4_ba_lookup_compute(dev, descriptor, options, &baSpv, &baMeta, &baVk, &baFp, &baHit, &baErr)) {
        if (installedLk) rdna4_lk_install(2, nil);
        if (err) *err = baErr;
        return nil;
    }
    if (baHit) {
        if (!rdna4_radv_open(err)) {
            if (installedLk) rdna4_lk_install(2, nil);
            return nil;
        }
        NSString *fname = [fn respondsToSelector:@selector(name)] ? [fn name] : @"?";
        rdna4_ba_vkcache_scope_t vcScope;
        rdna4_ba_vkcache_scope_begin(&vcScope, baVk, &baFp);
        self = [self initWithDevice:dev function:fn spv:baSpv meta:baMeta fname:fname error:err];
        rdna4_ba_vkcache_scope_end(&vcScope);
        if (installedLk) rdna4_lk_install(2, nil);
        if (self) {
            if (descriptor.label) _lbl = [descriptor.label copy];
            [self rdna4EnableICBForDescriptor:descriptor];
        }
        return self;
    }
#else
    if (options & ((NSUInteger)1u << 2)) {
        if (installedLk) rdna4_lk_install(2, nil);
        if (err) *err = [NSError errorWithDomain:MTLBinaryArchiveDomain
            code:(NSInteger)MTLBinaryArchiveErrorCompilationFailure
            userInfo:@{ NSLocalizedDescriptionKey: @"Compute pipeline missed binary archive (MTLPipelineOptionFailOnBinaryArchiveMiss)" }];
        return nil;
    }
#endif
    self = [self initWithDevice:dev function:fn error:err];
    if (installedLk) rdna4_lk_install(2, nil);
    if (self) {
        if (descriptor.label) _lbl = [descriptor.label copy];
        [self rdna4EnableICBForDescriptor:descriptor];
    }
    return self;
}
- (instancetype)rdna4InitV4WithDevice:(id)dev function:(id)fn spv:(NSData *)spv meta:(NSDictionary *)meta fname:(NSString *)fname error:(NSError **)err {
    (void)dev; (void)fn;
    NSError *jErr = nil;
    NSData *metaJson = [NSJSONSerialization dataWithJSONObject:meta options:0 error:&jErr];
    if (!metaJson.length) {
        if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"v4 compute '%@': failed to serialize meta: %@", fname, jErr.localizedDescription ?: @"unknown"]);
        return nil;
    }
    char perr[256] = "";
    if (rdna4x_v4_bind_plan_parse((const char *)metaJson.bytes, metaJson.length, &_v4Plan, perr, sizeof perr) != 0) {
        if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"v4 compute '%@': bind_plan parse failed: %s", fname, perr[0] ? perr : "invalid"]);
        return nil;
    }
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp) {
        if (err) *err = rdna4_err(64, [NSString stringWithFormat:@"v4 compute '%@': bind_plan lacks kernel stage", fname]);
        return nil;
    }
    if (!rdna4_v4_create_set0_and_layout(&_v4Plan, &_dsl, &_pl, _v4ConstexprSamps, _v4ConstexprIdx, err)) {
        return nil;
    }
    _sm = rdna4_spv_module(spv.bytes, spv.length, "kernel-v4", err);
    if (!_sm) return nil;
    _spv = spv;
    _isV4 = YES;
    _mode = 1;
    _local[0] = 1u; _local[1] = 1u; _local[2] = 1u;
    _pcOff = _v4Plan.push_range_offset;
    _pcSize = _v4Plan.push_range_size;
    strlcpy(_ep, sp->entry[0] ? sp->entry : "main", sizeof _ep);
    const rdna4rtr_pipeline_mode_t rtMode = rdna4rtr_parse_pipeline_mode(
        rdna4_is_ws() ? true : false, garnet_getenv("GARNET_RT_PIPELINE", NULL));
    if (RDNA4R.tracePipeline &&
        rdna4rtr_rt_pipeline_mlas_allowed(_v4Plan.uses_multi_level_rt != 0u, RDNA4R.multiLevelRayTracing ? 1 : 0) &&
        rtMode != RDNA4RTR_PIPELINE_OFF) {
        const rdna4x_v4_xlib *xlib = rdna4x_v4_ensure_xlib(NULL);
        SEL sel = NSSelectorFromString(@"bitcodeData");
        NSData *bc = (fn && [fn respondsToSelector:sel]) ? ((NSData *(*)(id, SEL))objc_msgSend)(fn, sel) : nil;
        if (xlib && xlib->rt_pipeline_profile && xlib->lower_rt_raygen && bc.length) {
            const uint32_t profile = xlib->rt_pipeline_profile((const uint8_t *)bc.bytes, bc.length);
            char xerr[256] = "";
            if (profile != 0u &&
                rdna4rtr_pipeline_profile_enabled(rtMode, profile) &&
                (profile & RDNA4RTR_PROFILE_TRIANGLE_MASK) &&
                !(profile & RDNA4RTR_PROFILE_PROCEDURAL_ANY_HIT)) {
                uint8_t *rgSpv = NULL; size_t rgLen = 0u;
                if (xlib->lower_rt_raygen((const uint8_t *)spv.bytes, spv.length, 0u,
                                          &rgSpv, &rgLen, xerr, sizeof xerr) == 0 &&
                    rgSpv && rgLen >= 20u && !(rgLen & 3u)) {
                    NSData *trace = [NSData dataWithBytes:rgSpv length:rgLen];
                    xlib->freep(rgSpv, rgLen);
                    [self rdna4BuildV4TriangleTrace:trace profile:profile];
                } else if (rgSpv) {
                    xlib->freep(rgSpv, rgLen);
                }
            }
        }
    }
    RDNA4LOG("RDNA4ComputePipelineState(v4) %p '%s': set0=%u bindless=%u push=%u..+%uB argTbl=%uB spec=%u sg=%u mlas=%u%s",
             (__bridge void *)self, fname.UTF8String, _v4Plan.nset0, _v4Plan.uses_bindless_heap,
             _v4Plan.push_range_offset, _v4Plan.push_range_size, sp->argument_table_size, sp->nspec,
             sp->required_subgroup_size, _v4Plan.uses_multi_level_rt,
             _tracePipeline ? " [rt-pipeline:v4-triangle]" : "");
    return self;
}
- (void)rdna4BuildV4TriangleTrace:(NSData *)trace profile:(uint32_t)profile {
    VkDescriptorSetLayoutBinding bindings[RDNA4X_V4_MAX_SET0];
    for (uint32_t i = 0; i < _v4Plan.nset0 && i < RDNA4X_V4_MAX_SET0; i++) {
        const rdna4x_v4_set0_binding_t *b = &_v4Plan.set0[i];
        bindings[i] = (VkDescriptorSetLayoutBinding){
            .binding = b->binding,
            .descriptorType = (VkDescriptorType)b->vk_type,
            .descriptorCount = b->count ? b->count : 1u,
            .stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        };
    }
    VkDescriptorSetLayoutCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = _v4Plan.nset0,
        .pBindings = _v4Plan.nset0 ? bindings : NULL,
    };
    if (vkCreateDescriptorSetLayout(RDNA4R.dev, &dci, NULL, &_traceDsl) != VK_SUCCESS) return;
    VkDescriptorSetLayout sets[2] = { _traceDsl, rdna4_v4_bindless_layout() };
    const uint32_t nsets = _v4Plan.uses_bindless_heap ? 2u : (_v4Plan.nset0 ? 1u : 0u);
    VkPushConstantRange pcr = {
        .stageFlags = VK_SHADER_STAGE_RAYGEN_BIT_KHR,
        .offset = _v4Plan.push_range_offset,
        .size = _v4Plan.push_range_size,
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = nsets,
        .pSetLayouts = nsets ? sets : NULL,
        .pushConstantRangeCount = _v4Plan.push_range_size ? 1u : 0u,
        .pPushConstantRanges = _v4Plan.push_range_size ? &pcr : NULL,
    };
    if (vkCreatePipelineLayout(RDNA4R.dev, &lci, NULL, &_traceLayout) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(RDNA4R.dev, _traceDsl, NULL);
        _traceDsl = VK_NULL_HANDLE;
        return;
    }
    VkShaderModule raygen = rdna4_spv_module(trace.bytes, trace.length, "v4 triangle raygen", NULL);
    VkShaderModule miss = rdna4_spv_module(rdna4_triangle_miss_spv, sizeof(rdna4_triangle_miss_spv), "v4 triangle miss", NULL);
    VkShaderModule hit = rdna4_spv_module(rdna4_triangle_hit_spv, sizeof(rdna4_triangle_hit_spv), "v4 triangle hit", NULL);
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint64_t compileStart = rdna4_now();
    if (raygen && miss && hit) {
        const rdna4rtr_rt_hit_group_desc hg = {
            .procedural = false, .closest_hit = hit, .closest_hit_entry = "main",
        };
        const rdna4rtr_rt_pipeline_desc desc = {
            .raygen = raygen, .raygen_entry = _ep,
            .miss = miss, .miss_entry = "main",
            .hit_groups = &hg, .hit_group_count = 1u,
            .max_recursion_depth = 1u,
            .allow_multi_level = rdna4rtr_rt_pipeline_allow_multi_level(
                _v4Plan.uses_multi_level_rt != 0u, RDNA4R.multiLevelRayTracing ? 1 : 0) != 0,
        };
        result = rdna4rtr_rt_pipeline_create(RDNA4R.createTracePipeline, RDNA4R.dev, RDNA4R.pc,
                                             _traceLayout, &desc, &pipeline);
    }
    uint64_t compileNs = rdna4_now() - compileStart;
    if (raygen) vkDestroyShaderModule(RDNA4R.dev, raygen, NULL);
    if (miss) vkDestroyShaderModule(RDNA4R.dev, miss, NULL);
    if (hit) vkDestroyShaderModule(RDNA4R.dev, hit, NULL);
    if (result == VK_SUCCESS) {
        const VkPhysicalDeviceRayTracingPipelinePropertiesKHR props = RDNA4R.traceProperties;
        const rdna4rtr_sbt_limits limits = {
            props.shaderGroupHandleSize, props.shaderGroupHandleAlignment,
            props.shaderGroupBaseAlignment, props.maxShaderGroupStride
        };
        const VkDeviceSize cap = rdna4rtr_sbt_capacity(&limits, 1u, 0u);
        _traceSBT = cap ? [[RDNA4Buffer alloc] initWithDevice:_dev length:cap options:MTLResourceStorageModeShared error:NULL] : nil;
        result = _traceSBT ? rdna4rtr_triangle_sbt(RDNA4R.traceGroupHandles, RDNA4R.dev, pipeline, &limits,
            [_traceSBT gpuAddress], cap, [_traceSBT contents], _traceRegions) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (result == VK_SUCCESS) {
        _tracePipeline = pipeline;
        _traceProfile = profile;
        _traceHitGroupCount = 1u;
        rdna4_pc_maybe_save_after_compile(compileNs, "v4-triangle-trace-compile");
    } else {
        if (pipeline) vkDestroyPipeline(RDNA4R.dev, pipeline, NULL);
        _traceSBT = nil;
        vkDestroyPipelineLayout(RDNA4R.dev, _traceLayout, NULL); _traceLayout = VK_NULL_HANDLE;
        vkDestroyDescriptorSetLayout(RDNA4R.dev, _traceDsl, NULL); _traceDsl = VK_NULL_HANDLE;
        RDNA4LOG("v4 triangle tracing unavailable (%d); using ray query", result);
    }
}
- (BOOL)rdna4V4TraceCommand:(VkCommandBuffer)cmd cb:(RDNA4CommandBuffer *)cb dev:(id)dev stageState:(const RDNA4StageState *)st pushBuf:(const uint8_t *)pushBuf extent:(const uint32_t *)extent {
    if (!_isV4 || !_tracePipeline || !_traceLayout || !RDNA4R.cmdTraceRays || !extent) return NO;
    if (_v4Plan.nset0 > 0u) {
        if (!rdna4_v4_bind_set0(cb, dev, cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _traceLayout, _traceDsl, &_v4Plan, NULL, NULL, st))
            return NO;
    }
    if (_v4Plan.uses_bindless_heap) {
        VkDescriptorSet heapSet = rdna4_v4_bindless_set();
        if (!heapSet) return NO;
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _traceLayout, 1u, 1u, &heapSet, 0u, NULL);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _tracePipeline);
    if (_v4Plan.push_range_size > 0u && pushBuf) {
        vkCmdPushConstants(cmd, _traceLayout, VK_SHADER_STAGE_RAYGEN_BIT_KHR,
                           _v4Plan.push_range_offset, _v4Plan.push_range_size,
                           pushBuf + _v4Plan.push_range_offset);
    }
    RDNA4R.cmdTraceRays(cmd, &_traceRegions[0], &_traceRegions[1], &_traceRegions[2], &_traceRegions[3],
                        extent[0], extent[1], extent[2]);
    return YES;
}
- (VkPipeline)rdna4V4PipelineForLocal:(const uint32_t *)l multiRegion:(BOOL)multiRegion tgLengths:(const uint32_t *)tgLens tgCount:(uint32_t)tgCount {
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
    if (!sp || !l) return VK_NULL_HANDLE;
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, l[0], l[1], l[2])) {
        RDNA4LOG("v4 compute pipeline: local size %u,%u,%u exceeds device limits", l[0], l[1], l[2]);
        return VK_NULL_HANDLE;
    }
    uint64_t key = (uint64_t)l[0] | ((uint64_t)l[1] << 20) | ((uint64_t)l[2] << 40) | ((uint64_t)(multiRegion ? 1u : 0u) << 62);
    NSMutableArray *ka = nil;
    for (uint32_t i = 0; i < sp->nspec; i++) {
        if (sp->spec[i].kind == RDNA4X_V4_SPEC_TG_LENGTH) {
            if (!ka) { ka = [NSMutableArray arrayWithObject:@(key)]; }
            const uint32_t idx = sp->spec[i].index;
            const uint32_t val = (tgLens && idx < tgCount) ? tgLens[idx] : sp->spec[i].default_val;
            [ka addObject:@(val)];
        }
    }
    id<NSCopying> k = ka ? (id<NSCopying>)[ka copy] : (id<NSCopying>)@(key);
    uint64_t compileNs = 0; BOOL compiledOk = NO;
    [_lock lock];
    NSValue *v = _variants[k];
    if (!v) {
        rdna4x_v4_spec_ctx_t sctx;
        memset(&sctx, 0, sizeof sctx);
        sctx.local_xyz[0] = l[0]; sctx.local_xyz[1] = l[1]; sctx.local_xyz[2] = l[2];
        sctx.multi_region = multiRegion ? 1 : 0;
        sctx.tg_lengths = tgLens;
        sctx.tg_length_count = tgCount;
        VkSpecializationMapEntry entries[RDNA4X_V4_MAX_SPEC];
        uint32_t vals[RDNA4X_V4_MAX_SPEC];
        VkSpecializationInfo si;
        if (rdna4x_v4_build_vk_spec(sp, &sctx, entries, vals, &si) != 0) {
            [_lock unlock];
            return VK_NULL_HANDLE;
        }
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi;
        VkPipelineShaderStageCreateFlags stageFlags = 0u;
        int chainSg = 0;
        rdna4x_v4_compute_subgroup_config(
            sp->required_subgroup_size,
            sp->require_full_subgroups != 0u ? 1 : 0,
            sp->allow_varying_subgroup_size != 0u ? 1 : 0,
            RDNA4R.subgroupSizeControl ? 1 : 0,
            RDNA4R.computeFullSubgroups ? 1 : 0,
            RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
            l, &sgCi, &stageFlags, &chainSg);
        rdna4x_v4_pipeline_flags2_t mlasFlags2;
        const void *pipeNext = rdna4x_v4_fill_mlas_create_flags2(
            &mlasFlags2, NULL, (_v4Plan.uses_multi_level_rt && RDNA4R.multiLevelRayTracing) ? 1 : 0);
        VkComputePipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .pNext = pipeNext,
            .layout = _pl,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = chainSg ? &sgCi : NULL,
                .flags = stageFlags,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = _sm,
                .pName = _ep,
                .pSpecializationInfo = si.mapEntryCount ? &si : NULL,
            },
        };
        VkPipelineCache pc = RDNA4R.pc;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        pc = rdna4_ba_vkcache();
#endif
        VkPipeline p = VK_NULL_HANDLE;
        uint64_t t_ = rdna4_now();
        VkResult r = rdna4_create_compute_pipeline_guarded(RDNA4R.dev, pc, &ci, _spv.length, &p);
        compileNs = rdna4_now() - t_;
        rdna4t_add(&T1.cmp, compileNs);
        atomic_fetch_add(&rdna4_pipes_new, 1);
        if (r != VK_SUCCESS) {
            RDNA4LOG_ERR("v4 vkCreateComputePipelines(local %u,%u,%u) = %d", l[0], l[1], l[2], (int)r);
        } else {
            compiledOk = YES;
            v = [NSValue valueWithPointer:(void *)p];
            _variants[k] = v;
        }
    }
    [_lock unlock];
    if (compiledOk) rdna4_pc_maybe_save_after_compile(compileNs, "compute-v4-compile");
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}
- (instancetype)initWithDevice:(id)dev function:(id)fn spv:(NSData *)spv meta:(NSDictionary *)meta fname:(NSString *)fname error:(NSError **)err {
    self = [super init]; if (!self) return nil;
    _dev = dev; _lock = [NSLock new]; _variants = [NSMutableDictionary dictionary]; _icbVariants = [NSMutableDictionary dictionary]; _owned = [NSMutableArray array];
    if (!spv) { if (err) *err = rdna4_err(41, @"compute function SPIR-V is nil"); return nil; }
    if (!fname) fname = @"?";
    NSError *e = nil;
    if (!rdna4_radv_open(err)) return nil;
    if (rdna4x_v4_active() && [meta[@"abi_version"] unsignedIntValue] == RDNA4X_V4_ABI_VERSION) {
        return [self rdna4InitV4WithDevice:dev function:fn spv:spv meta:meta fname:fname error:err];
    }
    const uint64_t deadline = rdna4_is_ws()
        ? (rdna4_now() + (uint64_t)RDNA4G_SYNC_WAIT_WS_MS * 1000000ull)
        : UINT64_MAX;
    NSDictionary *preMeta = meta;
    spv = rdna4_gpu_argument_spv(spv, &meta, deadline, err);
    if (!spv) return nil;
    id matrix = meta[@"tensor_matrix"];
    if (matrix) {
        rdna4_tm_type tm;
        const char *tag = [matrix isKindOfClass:[NSString class]] ? [(NSString *)matrix UTF8String] : NULL;
        NSArray *ls = [meta[@"local_size"] isKindOfClass:[NSArray class]] ? meta[@"local_size"] : nil;
        const uint32_t lx = ls.count == 3 ? (uint32_t)[ls[0] unsignedIntValue] : 0u;
        const uint32_t ly = ls.count == 3 ? (uint32_t)[ls[1] unsignedIntValue] : 0u;
        const uint32_t lz = ls.count == 3 ? (uint32_t)[ls[2] unsignedIntValue] : 0u;
        const rdna4dc_matrix_caps *mcaps = rdna4_device_caps().metal3.matrix;
        if (!rdna4_tm_parse(tag, &tm) ||
            !rdna4_tm_caps_ok(&tm, mcaps, RDNA4R.tensorMatrixWave32 ? 1 : 0,
                              RDNA4R.storageBuffer16BitAccess ? 1 : 0,
                              RDNA4R.storageBuffer8BitAccess ? 1 : 0,
                              (mcaps && (mcaps->types & RDNA4DC_MATRIX_BF16)) ? 1 : 0,
                              (mcaps && (mcaps->types & RDNA4DC_MATRIX_FP8)) ? 1 : 0) ||
            ![meta[@"kernel_dispatch"] isEqual:@"Workgroups"] ||
            !rdna4_tm_local_ok(lx, ly, lz, RDNA4R.lim.maxComputeWorkGroupInvocations)) {
            if (err) *err = rdna4_err(62, @"Metal tensor matrix configuration is unavailable on this device");
            return nil;
        }
        _tensorMatrix = YES;
        _wmmaFastPath = [meta[@"wmma"] isKindOfClass:[NSDictionary class]];
    }
    _vftOwnerToken = rdna4_vft_next_owner_token();
    NSDictionary *vftMeta = (meta && meta[@"visible_function_tables"]) ? meta : preMeta;
    if (!rdna4x_parse_vft_from_meta(vftMeta, &_vft, err)) return nil;
    _iftOwnerToken = rdna4_vft_next_owner_token();
    NSDictionary *rtMeta = (meta && (meta[@"acceleration_structures"] || meta[@"intersection_function_tables"])) ? meta : preMeta;
    if (!rdna4_rt_parse_meta(rtMeta, &_rt, err)) return nil;
    if (!meta || !meta[@"kernel_dispatch"] || ![meta[@"local_size"] isKindOfClass:[NSArray class]] || [meta[@"local_size"] count] != 3) {
        if (err) *err = rdna4_err(62, [NSString stringWithFormat:@"compute function '%@': spvcache has no .meta.json with kernel_dispatch/local_size (run add-air.py)", fname]); return nil; }
    id kd = meta[@"kernel_dispatch"];
    if ([kd isEqual:@"Workgroups"]) _mode = 0;
    else if ([kd isKindOfClass:[NSDictionary class]] && kd[@"ThreadsDynamic"]) { _mode = 1; _pcOff = (uint32_t)[kd[@"ThreadsDynamic"][@"offset"] unsignedIntValue]; }
    else { if (err) *err = rdna4_err(63, [NSString stringWithFormat:@"compute function '%@': kernel_dispatch %@ not supported (ThreadsFixed)", fname, kd]); return nil; }
    for (int i = 0; i < 3; i++) _local[i] = (uint32_t)[meta[@"local_size"][i] unsignedIntValue];
    RDNA4sRefl *r = calloc(1, sizeof *r); RDNA4sMod m = {0}; char why[256] = "";
    if (rdna4s_parse(spv.bytes, spv.length / 4, &m, why, sizeof why) || !m.has_ep || m.ep_model != 5 || rdna4s_reflect(&m, 2, r)) {
        if (err) *err = rdna4_err(64, [NSString stringWithFormat:@"kernel SPIR-V reflection: %s", why[0] ? why : r->why[0] ? r->why : "no/wrong entry point"]); rdna4s_free(&m); free(r); return nil; }
    strlcpy(_ep, m.ep_name, sizeof _ep);
    {
        const BOOL isLumaKernel =
            fname && ([fname isEqual:@"compute_average_luma"] || [fname isEqual:@"compute_sum_luma"]);
        uint32_t tgMetal[RDNA4_WG_MAX_SLOTS];
        uint32_t tgParam[RDNA4_WG_MAX_SLOTS];
        uint32_t tgCount = 0;
        NSArray *metaBindings = [meta[@"bindings"] isKindOfClass:[NSArray class]] ? meta[@"bindings"] : nil;
        for (id item in metaBindings) {
            if (![item isKindOfClass:[NSDictionary class]]) continue;
            if (![item[@"kind"] isEqual:@"ThreadgroupBuffer"]) continue;
            if (tgCount >= RDNA4_WG_MAX_SLOTS) { tgCount = 0; break; }
            NSNumber *mi = [item[@"metal_index"] isKindOfClass:[NSNumber class]] ? item[@"metal_index"] : nil;
            if (!mi) { tgCount = 0; break; }
            NSNumber *pi = [item[@"param_index"] isKindOfClass:[NSNumber class]] ? item[@"param_index"] : nil;
            tgMetal[tgCount] = mi.unsignedIntValue;
            tgParam[tgCount] = pi ? pi.unsignedIntValue : (0x80000000u + tgCount);
            tgCount++;
        }
        /* Match stage_input/mod.rs emission order (ascending entry parameter index). */
        for (uint32_t a = 1; a < tgCount; ++a) {
            uint32_t km = tgMetal[a], kp = tgParam[a];
            uint32_t b = a;
            while (b > 0 && tgParam[b - 1] > kp) {
                tgMetal[b] = tgMetal[b - 1];
                tgParam[b] = tgParam[b - 1];
                b--;
            }
            tgMetal[b] = km;
            tgParam[b] = kp;
        }
        if (tgCount == 0 && isLumaKernel) {
            tgMetal[0] = 0;
            tgCount = 1;
        }
        uint32_t *wgWords = NULL;
        size_t wgWordCount = 0;
        if (tgCount && rdna4_wg_specialize(&m, spv.bytes, spv.length / 4, tgMetal, tgCount,
                                           &wgWords, &wgWordCount, &_wgSpec)) {
            spv = [NSData dataWithBytesNoCopy:wgWords length:wgWordCount * sizeof(*wgWords)];
            _lumaWorkgroup = isLumaKernel && _mode != 0;
        }
    }
    rdna4s_free(&m);
    _pcSize = r->pc_size;
    _usesSubgroup = (r->uses_subgroup != 0);
    NSData *trace = nil;
    uint32_t traceProfile = 0u;
    BOOL traceUsesIFT = NO, traceHasProc = NO, traceHasAnyHit = NO;
    NSMutableDictionary<NSNumber *, NSData *> *iftStageSpvs = nil;
    NSMutableDictionary<NSNumber *, NSNumber *> *iftStageKinds = nil;
    NSMutableArray<NSData *> *callableSpvs = nil;
    const rdna4rtr_pipeline_mode_t rtMode = rdna4rtr_parse_pipeline_mode(
        rdna4_is_ws() ? true : false, garnet_getenv("GARNET_RT_PIPELINE", NULL));
    if (RDNA4R.tracePipeline && _rt.as.count == 1 && _rt.as.descriptor_count == 1 &&
        _rt.as.entries[0].count == 1 &&
        !meta[@"argument_resource_tables"] && !_wgSpec.count && _mode == 1 &&
        _pcOff <= _pcSize && _pcSize - _pcOff >= 12 * sizeof(uint32_t)) {
        traceProfile = rdna4_rt_pipeline_profile(fn, preMeta);
        if (rdna4rtr_pipeline_profile_enabled(rtMode, traceProfile)) {
            if ((traceProfile & RDNA4RTR_PROFILE_TRIANGLE_MASK) && !_rt.ift.present && !_vft.present) {
                trace = rdna4_rt_raygen_spv(spv, 0u);
            } else if ((traceProfile & RDNA4RTR_PROFILE_PROCEDURAL_ANY_HIT) &&
                       _rt.ift.present && _rt.ift.table_count == 1 &&
                       _rt.ift.tables[0].has_descriptor && _rt.ift.tables[0].count == 1 &&
                       _rt.ift.tables[0].metal_index < RDNA4RTR_MAX_BUFFER_SLOTS &&
                       _rt.ift.max_handle_id >= 1u && _rt.ift.max_handle_id <= 64u &&
                       rdna4_rt_stage_symbols_available()) {
                RDNA4LinkCtx *lk = rdna4_lk_for(fn);
                if (lk && lk->intersectionFns.count > 0 && !lk->dynlibs.count) {
                    NSMutableDictionary<NSString *, NSData *> *iftByName =
                        [NSMutableDictionary dictionaryWithCapacity:lk->intersectionFns.count];
                    for (NSDictionary *entry in lk->intersectionFns) {
                        NSString *nm = entry[@"name"];
                        NSData *bc = entry[@"bc"];
                        if (nm.length && bc.length) iftByName[nm] = bc;
                    }
                    iftStageSpvs = [NSMutableDictionary dictionaryWithCapacity:_rt.ift.handle_count];
                    iftStageKinds = [NSMutableDictionary dictionaryWithCapacity:_rt.ift.handle_count];
                    BOOL stagesOk = (_rt.ift.handle_count > 0);
                    for (uint32_t i = 0; i < _rt.ift.handle_count && stagesOk; i++) {
                        const rdna4rtr_ift_handle_entry_t *he = &_rt.ift.handles[i];
                        if (!he->symbol || he->handle_id == 0u || he->handle_id > _rt.ift.max_handle_id) {
                            stagesOk = NO;
                            break;
                        }
                        uint32_t stageKind = 0u;
                        if (he->kind == RDNA4RTR_IFT_KIND_BOUNDING_BOX) {
                            stageKind = RDNA4RTR_STAGE_INTERSECTION;
                            traceHasProc = YES;
                        } else if (he->kind == RDNA4RTR_IFT_KIND_TRIANGLE_ANY_HIT) {
                            stageKind = RDNA4RTR_STAGE_ANY_HIT;
                            traceHasAnyHit = YES;
                        } else {
                            stagesOk = NO;
                            break;
                        }
                        NSString *sym = [NSString stringWithUTF8String:he->symbol];
                        NSData *bc = sym ? iftByName[sym] : nil;
                        NSData *stageSpv = bc ? rdna4_rt_stage_spv_bytes(bc, sym, stageKind) : nil;
                        if (!stageSpv.length) {
                            stagesOk = NO;
                            break;
                        }
                        iftStageSpvs[@(he->handle_id)] = stageSpv;
                        iftStageKinds[@(he->handle_id)] = @(stageKind);
                    }
                    if (stagesOk && _vft.present && lk->visibleFns.count > 0) {
                        callableSpvs = [NSMutableArray arrayWithCapacity:lk->visibleFns.count];
                        for (NSDictionary *entry in lk->visibleFns) {
                            NSString *nm = entry[@"name"];
                            NSData *bc = entry[@"bc"];
                            NSData *callSpv = (nm.length && bc.length)
                                ? rdna4_rt_stage_spv_bytes(bc, nm, RDNA4RTR_STAGE_CALLABLE) : nil;
                            if (!callSpv.length) { stagesOk = NO; break; }
                            [callableSpvs addObject:callSpv];
                        }
                    }
                    if (stagesOk) {
                        uint32_t rflags = RDNA4RTR_RAYGEN_PER_GEOM_SBT;
                        if (traceHasProc) rflags |= RDNA4RTR_RAYGEN_ALLOW_PROCEDURAL;
                        if (traceHasAnyHit) rflags |= RDNA4RTR_RAYGEN_ALLOW_ANY_HIT;
                        trace = rdna4_rt_raygen_spv(spv, rflags);
                        if (trace) traceUsesIFT = YES;
                    }
                }
            }
        }
    }
    const BOOL allowPush = !trace && !meta[@"argument_resource_tables"];
    const VkShaderStageFlags stages = VK_SHADER_STAGE_COMPUTE_BIT | (trace ? VK_SHADER_STAGE_RAYGEN_BIT_KHR : 0);
    BOOL ok = rdna4_stage_dsl_ex(r, 0, stages, meta, &_dsl, &_pb, &_npb, _owned, allowPush, &_pushDesc, &e);
    if (ok) {
        _argumentTables.comparisonSamplers = [meta[@"argument_resource_tables"][@"comparison_sampler"] boolValue];
        _argumentTables.samplerCoordinates = [meta[@"normalized_sampler_coordinates"] boolValue];
        ok = rdna4_argument_table_metadata_apply(&_argumentTables, r, 0, meta, &e) &&
            rdna4_argument_table_layouts(&_argumentTables, r, NULL, YES, &e) &&
            rdna4_argument_stage_remap(&_argumentTables, _pb, _npb, &e);
    }
    free(r);
    if (!ok) { if (err) *err = e; return nil; }
    for (uint32_t i = 0; i < _npb; i++)
        if (_pb[i].addressTable && _pb[i].addressTableVersion == RDNA4_BUFFER_REGISTRY_VERSION) _hasAddressRegistry = YES;
    if (!rdna4_argument_scan_plan_build(&_scan, preMeta, meta, "compute", &e)) {
        if (err) *err = e;
        return nil;
    }
    _sm = rdna4_spv_module(spv.bytes, spv.length, "kernel", err); if (!_sm) return nil;
    _spv = spv;
    VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, _pcSize };
    if (_argumentTables.active) {
        VkDescriptorSetLayoutCreateInfo empty = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        VkResult result = vkCreateDescriptorSetLayout(RDNA4R.dev, &empty, NULL, &_emptySet);
        if (result != VK_SUCCESS) { if (err) *err = rdna4_err(49, @"cannot create the empty compute descriptor set"); return nil; }
    }
    VkDescriptorSetLayout layouts[5] = {_dsl, _emptySet, _argumentTables.dsl[0], _argumentTables.dsl[1], _argumentTables.dsl[2]};
    VkPipelineLayoutCreateInfo plc = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = _argumentTables.active ? 5 : 1, .pSetLayouts = layouts,
        .pushConstantRangeCount = _pcSize ? 1 : 0, .pPushConstantRanges = &pcr };
    VkResult vr = vkCreatePipelineLayout(RDNA4R.dev, &plc, NULL, &_pl);
    if (vr != VK_SUCCESS) { if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"vkCreatePipelineLayout(compute) = %d", vr]); return nil; }
    if (trace) {
        if (traceUsesIFT) {
            [self rdna4BuildMultiIftTrace:trace profile:traceProfile allowsProcedural:traceHasProc
                             allowsAnyHit:traceHasAnyHit stageSpvs:iftStageSpvs stageKinds:iftStageKinds
                              maxHandleId:_rt.ift.max_handle_id callableSpvs:callableSpvs];
        } else {
            [self rdna4BuildTriangleTrace:trace profile:traceProfile];
        }
    }
    if (!_tracePipeline && ![self pipelineForLocal:_local]) {
        if (err) *err = rdna4_err(65, @"vkCreateComputePipelines failed");
        return nil;
    }
    RDNA4LOG("RDNA4ComputePipelineState %p '%s': local %u,%u,%u, %s, %u bindings, push constants %u B%s", (__bridge void *)self, fname.UTF8String, _local[0], _local[1], _local[2],
           _mode ? "ThreadsDynamic" : "Workgroups", _npb, _pcSize,
           _tracePipeline ? (_traceUsesIFT ? " [rt-pipeline:multi-ift]" : " [rt-pipeline:triangle]") : "");
    return self;
}
- (void)rdna4BuildTriangleTrace:(NSData *)trace profile:(uint32_t)profile {
    if (_argumentTables.active) return;
    const VkPushConstantRange range = {VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, _pcSize};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    if (vkCreatePipelineLayout(RDNA4R.dev, &layout, NULL, &_traceLayout) != VK_SUCCESS) return;
    VkShaderModule raygen = rdna4_spv_module(trace.bytes, trace.length, "triangle ray generation", NULL);
    VkShaderModule miss = rdna4_spv_module(rdna4_triangle_miss_spv, sizeof(rdna4_triangle_miss_spv), "triangle miss", NULL);
    VkShaderModule hit = rdna4_spv_module(rdna4_triangle_hit_spv, sizeof(rdna4_triangle_hit_spv), "triangle closest hit", NULL);
    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint64_t compileStart = rdna4_now();
    if (raygen && miss && hit)
        result = rdna4rtr_triangle_pipeline(RDNA4R.createTracePipeline, RDNA4R.dev, RDNA4R.pc, _traceLayout, raygen, miss, hit, _ep, &pipeline);
    uint64_t compileNs = rdna4_now() - compileStart;
    if (raygen) vkDestroyShaderModule(RDNA4R.dev, raygen, NULL);
    if (miss) vkDestroyShaderModule(RDNA4R.dev, miss, NULL);
    if (hit) vkDestroyShaderModule(RDNA4R.dev, hit, NULL);
    if (result == VK_SUCCESS) {
        const VkPhysicalDeviceRayTracingPipelinePropertiesKHR properties = RDNA4R.traceProperties;
        const rdna4rtr_sbt_limits limits = {properties.shaderGroupHandleSize, properties.shaderGroupHandleAlignment,
            properties.shaderGroupBaseAlignment, properties.maxShaderGroupStride};
        const VkDeviceSize capacity = rdna4rtr_sbt_capacity(&limits, 1u, 0u);
        _traceSBT = capacity ? [[RDNA4Buffer alloc] initWithDevice:_dev length:capacity options:MTLResourceStorageModeShared error:NULL] : nil;
        result = _traceSBT ? rdna4rtr_triangle_sbt(RDNA4R.traceGroupHandles, RDNA4R.dev, pipeline, &limits,
            [_traceSBT gpuAddress], capacity, [_traceSBT contents], _traceRegions) : VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    if (result == VK_SUCCESS) {
        _tracePipeline = pipeline;
        _traceProfile = profile;
        _traceHitGroupCount = 1u;
        rdna4_pc_maybe_save_after_compile(compileNs, "triangle-trace-compile");
    } else {
        if (pipeline) vkDestroyPipeline(RDNA4R.dev, pipeline, NULL);
        _traceSBT = nil;
        RDNA4LOG("triangle tracing unavailable (%d); using ray query", result);
    }
}
- (void)rdna4BuildMultiIftTrace:(NSData *)trace profile:(uint32_t)profile
               allowsProcedural:(BOOL)allowsProc allowsAnyHit:(BOOL)allowsAnyHit
                      stageSpvs:(NSDictionary<NSNumber *, NSData *> *)stageSpvs
                     stageKinds:(NSDictionary<NSNumber *, NSNumber *> *)stageKinds
                    maxHandleId:(uint32_t)maxHandleId
                   callableSpvs:(NSArray<NSData *> *)callableSpvs {
    if (_argumentTables.active || maxHandleId == 0u || maxHandleId > 64u) return;
    const VkPushConstantRange range = {VK_SHADER_STAGE_RAYGEN_BIT_KHR, 0, _pcSize};
    const VkPipelineLayoutCreateInfo layout = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &_dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &range};
    if (vkCreatePipelineLayout(RDNA4R.dev, &layout, NULL, &_traceLayout) != VK_SUCCESS) return;

    const uint32_t hitGroupCount = 1u + maxHandleId;
    const uint32_t callableCount = (uint32_t)callableSpvs.count;
    VkShaderModule raygen = rdna4_spv_module(trace.bytes, trace.length, "rt multi-ift raygen", NULL);
    VkShaderModule miss = rdna4_spv_module(rdna4_triangle_miss_spv, sizeof(rdna4_triangle_miss_spv), "rt miss", NULL);
    VkShaderModule triHit = rdna4_spv_module(rdna4_triangle_hit_spv, sizeof(rdna4_triangle_hit_spv), "rt triangle chit", NULL);
    VkShaderModule procHit = allowsProc
        ? rdna4_spv_module(rdna4_procedural_hit_spv, sizeof(rdna4_procedural_hit_spv), "rt procedural chit", NULL)
        : VK_NULL_HANDLE;
    VkShaderModule *stageMods = (VkShaderModule *)calloc(hitGroupCount, sizeof(*stageMods));
    VkShaderModule *callMods = callableCount ? (VkShaderModule *)calloc(callableCount, sizeof(*callMods)) : NULL;
    rdna4rtr_rt_hit_group_desc *hitGroups = (rdna4rtr_rt_hit_group_desc *)calloc(hitGroupCount, sizeof(*hitGroups));

    BOOL modsOk = raygen && miss && triHit && (!allowsProc || procHit) && stageMods && hitGroups && (!callableCount || callMods);
    if (modsOk) {
        hitGroups[0] = (rdna4rtr_rt_hit_group_desc){
            .procedural = false, .closest_hit = triHit, .closest_hit_entry = "main",
        };
        for (uint32_t hid = 1u; hid <= maxHandleId && modsOk; ++hid) {
            NSData *sSpv = stageSpvs[@(hid)];
            NSNumber *sKind = stageKinds[@(hid)];
            if (!sSpv || !sKind) {
                hitGroups[hid] = (rdna4rtr_rt_hit_group_desc){
                    .procedural = false, .closest_hit = triHit, .closest_hit_entry = "main",
                };
                continue;
            }
            const uint32_t kind = [sKind unsignedIntValue];
            stageMods[hid] = rdna4_spv_module(sSpv.bytes, sSpv.length,
                kind == RDNA4RTR_STAGE_INTERSECTION ? "rt intersection" : "rt any-hit", NULL);
            if (!stageMods[hid]) { modsOk = NO; break; }
            if (kind == RDNA4RTR_STAGE_INTERSECTION) {
                hitGroups[hid] = (rdna4rtr_rt_hit_group_desc){
                    .procedural = true, .closest_hit = procHit, .closest_hit_entry = "main",
                    .intersection = stageMods[hid], .intersection_entry = "main",
                };
            } else {
                hitGroups[hid] = (rdna4rtr_rt_hit_group_desc){
                    .procedural = false, .closest_hit = triHit, .closest_hit_entry = "main",
                    .any_hit = stageMods[hid], .any_hit_entry = "main",
                };
            }
        }
        for (uint32_t c = 0u; c < callableCount && modsOk; ++c) {
            NSData *cSpv = callableSpvs[c];
            callMods[c] = rdna4_spv_module(cSpv.bytes, cSpv.length, "rt callable", NULL);
            if (!callMods[c]) { modsOk = NO; break; }
        }
    }

    VkResult result = VK_ERROR_INITIALIZATION_FAILED;
    VkPipeline pipeline = VK_NULL_HANDLE;
    uint64_t compileStart = rdna4_now();
    if (modsOk) {
        const rdna4rtr_rt_pipeline_desc desc = {
            .raygen = raygen,
            .raygen_entry = _ep,
            .miss = miss,
            .miss_entry = "main",
            .hit_groups = hitGroups,
            .hit_group_count = hitGroupCount,
            .callables = callMods,
            .callable_count = callableCount,
            .max_recursion_depth = 1u,
        };
        result = rdna4rtr_rt_pipeline_create(RDNA4R.createTracePipeline, RDNA4R.dev, RDNA4R.pc,
                                             _traceLayout, &desc, &pipeline);
    }
    uint64_t compileNs = rdna4_now() - compileStart;

    if (raygen) vkDestroyShaderModule(RDNA4R.dev, raygen, NULL);
    if (miss) vkDestroyShaderModule(RDNA4R.dev, miss, NULL);
    if (triHit) vkDestroyShaderModule(RDNA4R.dev, triHit, NULL);
    if (procHit) vkDestroyShaderModule(RDNA4R.dev, procHit, NULL);
    if (stageMods) {
        for (uint32_t hid = 1u; hid <= maxHandleId; ++hid)
            if (stageMods[hid]) vkDestroyShaderModule(RDNA4R.dev, stageMods[hid], NULL);
        free(stageMods);
    }
    if (callMods) {
        for (uint32_t c = 0u; c < callableCount; ++c)
            if (callMods[c]) vkDestroyShaderModule(RDNA4R.dev, callMods[c], NULL);
        free(callMods);
    }
    free(hitGroups);

    if (result == VK_SUCCESS) {
        const uint32_t totalGroups = 2u + hitGroupCount + callableCount;
        const size_t handleBytes = RDNA4R.traceProperties.shaderGroupHandleSize;
        NSMutableData *handles = (handleBytes && totalGroups <= SIZE_MAX / handleBytes)
            ? [NSMutableData dataWithLength:handleBytes * totalGroups] : nil;
        if (!handles) {
            result = VK_ERROR_OUT_OF_HOST_MEMORY;
        } else {
            result = RDNA4R.traceGroupHandles(RDNA4R.dev, pipeline, 0u, totalGroups,
                                              handles.length, handles.mutableBytes);
        }
        if (result == VK_SUCCESS) {
            _tracePipeline = pipeline;
            _traceProfile = profile;
            _traceUsesIFT = YES;
            _traceAllowsProcedural = allowsProc;
            _traceAllowsAnyHit = allowsAnyHit;
            _traceHitGroupCount = hitGroupCount;
            _traceCallableCount = callableCount;
            _traceGroupHandles = handles;
            _traceSBTCache = [NSMutableDictionary dictionary];
            rdna4_pc_maybe_save_after_compile(compileNs, "rt-multi-ift-compile");
            return;
        }
    }
    if (pipeline) vkDestroyPipeline(RDNA4R.dev, pipeline, NULL);
    RDNA4LOG("multi-IFT RT pipeline unavailable (%d); using ray query", result);
}
- (BOOL)rdna4TraceExtent:(const uint32_t *)grid local:(const uint32_t *)local exact:(BOOL)exact extent:(uint32_t *)extent {
    return _tracePipeline && rdna4rtr_trace_extent(&RDNA4R.traceProperties, &RDNA4R.traceLimits, grid, local, exact, extent);
}
- (BOOL)rdna4TraceUsesIFT { return _traceUsesIFT; }
- (void)rdna4Trace:(VkCommandBuffer)command descriptor:(VkDescriptorSet)set extent:(const uint32_t *)extent local:(const uint32_t *)local {
    const uint32_t dispatch[12] = {extent[0], extent[1], extent[2], 0, 0, 0, 0, 0, 0,
        (extent[0] - 1) / local[0] + 1, (extent[1] - 1) / local[1] + 1, (extent[2] - 1) / local[2] + 1};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _tracePipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _traceLayout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(command, _traceLayout, VK_SHADER_STAGE_RAYGEN_BIT_KHR, _pcOff, sizeof(dispatch), dispatch);
    RDNA4R.cmdTraceRays(command, &_traceRegions[0], &_traceRegions[1], &_traceRegions[2], &_traceRegions[3], extent[0], extent[1], extent[2]);
}
- (BOOL)rdna4TraceWithIFT:(id)ift sceneMeta:(const rdna4rt_accel_meta_t *)sceneMeta
                  command:(VkCommandBuffer)command descriptor:(VkDescriptorSet)set
                   extent:(const uint32_t *)extent local:(const uint32_t *)local commandBuffer:(id)cb {
    if (!_tracePipeline || !_traceUsesIFT || !_traceGroupHandles || !sceneMeta ||
        !sceneMeta->rt_sbt_safe || (sceneMeta->rt_sbt_has_aabb && !_traceAllowsProcedural) ||
        ![ift isKindOfClass:[RDNA4IntersectionFunctionTable class]])
        return NO;
    RDNA4IntersectionFunctionTable *tbl = (RDNA4IntersectionFunctionTable *)ift;
    if ([tbl rdna4OwnerToken] != _iftOwnerToken || [tbl rdna4HasAttachedResources]) return NO;
    const NSUInteger rawSlots = [tbl rdna4FunctionCount];
    if (rawSlots == 0u || rawSlots > 256u || sceneMeta->rt_sbt_max_slot >= rawSlots) return NO;
    const uint32_t slotCount = (uint32_t)rawSlots;
    uint32_t slotGroups[256];
    if (![tbl rdna4CopySbtSlotGroups:slotGroups maxSlots:slotCount maxHitGroup:_traceHitGroupCount - 1u
                          allowEmpty:!sceneMeta->rt_sbt_has_aabb])
        return NO;

    NSData *key = [NSData dataWithBytes:slotGroups length:(size_t)slotCount * sizeof(uint32_t)];
    RDNA4Buffer *sbtBuf = nil;
    VkStridedDeviceAddressRegionKHR regions[4] = {{0}};
    [_lock lock];
    NSArray *cached = _traceSBTCache[key];
    if (cached.count == 2) {
        sbtBuf = cached[0];
        NSData *rData = cached[1];
        if (rData.length == sizeof(regions)) memcpy(regions, rData.bytes, sizeof(regions));
        else sbtBuf = nil;
    }
    if (!sbtBuf) {
        const VkPhysicalDeviceRayTracingPipelinePropertiesKHR props = RDNA4R.traceProperties;
        const rdna4rtr_sbt_limits limits = {props.shaderGroupHandleSize, props.shaderGroupHandleAlignment,
            props.shaderGroupBaseAlignment, props.maxShaderGroupStride};
        const uint64_t cap = rdna4rtr_sbt_capacity(&limits, slotCount, _traceCallableCount);
        RDNA4Buffer *buf = cap ? [[RDNA4Buffer alloc] initWithDevice:_dev length:(NSUInteger)cap
                                                             options:MTLResourceStorageModeShared error:NULL] : nil;
        if (buf && [buf contents] && [buf gpuAddress]) {
            const uint32_t totalGroups = 2u + _traceHitGroupCount + _traceCallableCount;
            if (rdna4rtr_rt_sbt_build_from_handles(&limits, _traceGroupHandles.bytes, totalGroups,
                    _traceHitGroupCount, _traceCallableCount, slotGroups, slotCount,
                    [buf gpuAddress], cap, [buf contents], regions) == VK_SUCCESS) {
                sbtBuf = buf;
                if (_traceSBTCache.count >= 16) [_traceSBTCache removeAllObjects];
                _traceSBTCache[key] = @[sbtBuf, [NSData dataWithBytes:regions length:sizeof(regions)]];
            }
        }
    }
    [_lock unlock];
    if (!sbtBuf) return NO;
    if (cb && [cb respondsToSelector:@selector(rdna4RetainEncoded:)])
        ((void (*)(id, SEL, id))objc_msgSend)(cb, @selector(rdna4RetainEncoded:), sbtBuf);
    rdna4_full_barrier(command);
    const uint32_t dispatch[12] = {extent[0], extent[1], extent[2], 0, 0, 0, 0, 0, 0,
        (extent[0] - 1) / local[0] + 1, (extent[1] - 1) / local[1] + 1, (extent[2] - 1) / local[2] + 1};
    vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _tracePipeline);
    vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, _traceLayout, 0, 1, &set, 0, NULL);
    vkCmdPushConstants(command, _traceLayout, VK_SHADER_STAGE_RAYGEN_BIT_KHR, _pcOff, sizeof(dispatch), dispatch);
    RDNA4R.cmdTraceRays(command, &regions[0], &regions[1], &regions[2], &regions[3], extent[0], extent[1], extent[2]);
    rdna4_full_barrier(command);
    return YES;
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l {
    return [self pipelineForLocal:l indirect:NO];
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect {
    return [self pipelineForLocal:l indirect:indirect threadgroupBytes:0];
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect threadgroupBytes:(NSUInteger)bytes {
    if (!bytes) return [self pipelineForLocal:l indirect:indirect threadgroupElems:NULL elemCount:0];
    uint64_t lengths[1] = { (uint64_t)bytes };
    uint32_t elems[RDNA4_WG_MAX_SLOTS];
    uint32_t active = 0, uncovered = 0;
    const char *why = NULL;
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4_wg_plan_dispatch(&_wgSpec, lengths, 1u, caps.shared_memory, _lumaWorkgroup ? 1 : 0, l,
                                elems, &active, &uncovered, &why) || !active)
        return VK_NULL_HANDLE;
    return [self pipelineForLocal:l indirect:indirect threadgroupElems:elems elemCount:_wgSpec.count];
}
- (VkPipeline)pipelineForLocal:(const uint32_t *)l indirect:(BOOL)indirect threadgroupElems:(const uint32_t *)elems elemCount:(uint32_t)elemCount {
    if (_isV4) return [self rdna4V4PipelineForLocal:l multiRegion:NO tgLengths:elems tgCount:elemCount];
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, l[0], l[1], l[2])) {
        RDNA4LOG("compute pipeline: local size %u,%u,%u exceeds device limits", l[0], l[1], l[2]); return VK_NULL_HANDLE;
    }
    uint64_t key = _mode ? ((uint64_t)l[0] | ((uint64_t)l[1] << 20) | ((uint64_t)l[2] << 40)) : 0;
    if (_mode && indirect) key |= UINT64_C(1) << 63;
    BOOL anyDyn = NO;
    uint32_t cleanElems[RDNA4_WG_MAX_SLOTS] = {0};
    if (elems && elemCount) {
        if (elemCount > _wgSpec.count || elemCount > RDNA4_WG_MAX_SLOTS) return VK_NULL_HANDLE;
        uint64_t totalBytes = 0;
        for (uint32_t s = 0; s < elemCount; ++s) {
            if (!elems[s]) continue;
            uint64_t slotBytes = (uint64_t)elems[s] * (uint64_t)_wgSpec.slots[s].elem_bytes;
            if (slotBytes > caps.shared_memory || totalBytes > caps.shared_memory - slotBytes)
                return VK_NULL_HANDLE;
            if (_lumaWorkgroup && (!rdna4_luma_workgroup_bytes_ok(slotBytes, caps.shared_memory) ||
                                   !rdna4_luma_workgroup_fits(slotBytes, l)))
                return VK_NULL_HANDLE;
            totalBytes += slotBytes;
            cleanElems[s] = elems[s];
            anyDyn = YES;
        }
    }
    id<NSCopying> k = @(key);
    if (anyDyn) {
        if (_wgSpec.count == 1u) {
            k = (id<NSCopying>)@[ @(key), @(cleanElems[0]) ];
        } else {
            NSMutableArray *ka = [NSMutableArray arrayWithCapacity:_wgSpec.count + 1u];
            [ka addObject:@(key)];
            for (uint32_t s = 0; s < _wgSpec.count; ++s) [ka addObject:@(cleanElems[s])];
            k = [ka copy];
        }
    }
    uint64_t compileNs = 0; BOOL compiledOk = NO;
    [_lock lock];
    NSValue *v = _variants[k];
    if (!v) {
        VkShaderModule module = _sm;
        size_t spvBytes = _spv.length;
        if (_mode && indirect) {
            uint32_t *words = NULL; size_t count = 0; char why[256] = "";
            if (rdna4s_indirect_compute(_spv.bytes, _spv.length / 4, _pcOff, l, &words, &count, why, sizeof why)) {
                RDNA4LOG("indirect compute transformation: %s", why); [_lock unlock]; return VK_NULL_HANDLE;
            }
            spvBytes = count * 4u;
            module = rdna4_spv_module(words, spvBytes, "indirect kernel", NULL);
            free(words);
            if (!module) { [_lock unlock]; return VK_NULL_HANDLE; }
        }
        VkSpecializationMapEntry me[3 + RDNA4_WG_MAX_SLOTS];
        uint32_t data[3 + RDNA4_WG_MAX_SLOTS];
        uint32_t nme = 0;
        if (_mode) {
            for (uint32_t d = 0; d < 3u; ++d) {
                me[nme] = (VkSpecializationMapEntry){ d, nme * 4u, 4u };
                data[nme++] = l[d];
            }
        }
        if (anyDyn) {
            for (uint32_t s = 0; s < _wgSpec.count; ++s) {
                if (!cleanElems[s]) continue;
                me[nme] = (VkSpecializationMapEntry){ _wgSpec.slots[s].spec_id, nme * 4u, 4u };
                data[nme++] = cleanElems[s];
            }
        }
        VkSpecializationInfo si = { nme, me, nme * sizeof(*data), data };
        VkPipelineShaderStageRequiredSubgroupSizeCreateInfo waveCi = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, .requiredSubgroupSize = 32};
        VkPipelineShaderStageCreateFlags stageFlags = 0u;
        int chainWave = 0;
        if (_tensorMatrix) {
            chainWave = 1;
            stageFlags = VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT;
        } else if (_usesSubgroup) {
            rdna4x_v4_compute_subgroup_config(
                32u, 1, 0,
                RDNA4R.subgroupSizeControl ? 1 : 0,
                RDNA4R.computeFullSubgroups ? 1 : 0,
                RDNA4R.minSubgroupSize, RDNA4R.maxSubgroupSize,
                l, &waveCi, &stageFlags, &chainWave);
        }
        VkComputePipelineCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = _pl,
            .stage = { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .pNext = chainWave ? &waveCi : NULL,
                .flags = stageFlags,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = _ep, .pSpecializationInfo = nme ? &si : NULL } };
        VkPipelineCache pc = RDNA4R.pc;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        pc = rdna4_ba_vkcache();
#endif
        VkPipeline p = VK_NULL_HANDLE; uint64_t t_ = rdna4_now(); VkResult r = rdna4_create_compute_pipeline_guarded(RDNA4R.dev, pc, &ci, spvBytes, &p); compileNs = rdna4_now() - t_; rdna4t_add(&T1.cmp, compileNs); atomic_fetch_add(&rdna4_pipes_new, 1);
        if (module != _sm) vkDestroyShaderModule(RDNA4R.dev, module, NULL);
        if (r != VK_SUCCESS) RDNA4LOG("vkCreateComputePipelines(local %u,%u,%u) = %d", l[0], l[1], l[2], r);
        else {
            compiledOk = YES;
            v = [NSValue valueWithPointer:(void *)p];
            _variants[k] = v;
            if (_nCompiledLocals < 32u) {
                BOOL seen = NO;
                for (uint32_t ci = 0; ci < _nCompiledLocals; ci++) {
                    if (_compiledLocals[ci][0] == l[0] && _compiledLocals[ci][1] == l[1] && _compiledLocals[ci][2] == l[2]) {
                        seen = YES;
                        break;
                    }
                }
                if (!seen) {
                    _compiledLocals[_nCompiledLocals][0] = l[0];
                    _compiledLocals[_nCompiledLocals][1] = l[1];
                    _compiledLocals[_nCompiledLocals][2] = l[2];
                    _nCompiledLocals++;
                }
            }
        }
    }
    [_lock unlock];
    if (compiledOk) rdna4_pc_maybe_save_after_compile(compileNs, "compute-compile");
    return v ? (VkPipeline)v.pointerValue : VK_NULL_HANDLE;
}
- (void)rdna4DestroyICBGPUState {
    if (RDNA4R.ok) {
        for (NSValue *v in _icbVariants.allValues) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        if (_icbPl) vkDestroyPipelineLayout(RDNA4R.dev, _icbPl, NULL);
        if (_icbDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _icbDsl, NULL);
    }
    [_icbVariants removeAllObjects];
    _icbPl = VK_NULL_HANDLE;
    _icbDsl = VK_NULL_HANDLE;
    free(_icbPb); _icbPb = NULL; _icbNpb = 0;
    _icbSpv = nil;
    _icbGpuReady = NO;
    _icbAllowFallback = NO;
}
- (BOOL)rdna4PrepareICBGPUVariant:(NSError **)err {
    [_lock lock];
    if (_icbGpuReady) { [_lock unlock]; return YES; }
    if (!_icb || _noop || !_spv) {
        [_lock unlock];
        if (err) *err = rdna4_err(49, @"compute pipeline does not support GPU indirect command buffers");
        return NO;
    }
    if (!RDNA4R.bufferAddress) {
        [_lock unlock];
        if (err) *err = rdna4_err(49, @"GPU compute indirect command buffers require Vulkan bufferDeviceAddress");
        return NO;
    }
    const rdna4x_xlib *xl = rdna4x_ensure_xlib(err);
    if (!xl || !xl->lower_icb_stage) {
        if (xl && err && !*err) *err = rdna4_err(42, @"translator library lacks garnetx_lower_icb_stage");
        [_lock unlock];
        return NO;
    }
    uint8_t *cspv = NULL; size_t clen = 0;
    RDNA4sMod mc = {0}; BOOL mcOpen = NO;
    RDNA4sRefl *rcRefl = NULL;
    BOOL ok = NO;
    do {
        uint32_t ctbl = 0, cvsp = 0; char xerr[256] = "";
        int rc = xl->lower_icb_stage((const uint8_t *)_spv.bytes, _spv.length, 3u, 0u,
                                     NULL, 0u, &cspv, &clen, &ctbl, &cvsp, xerr, sizeof xerr);
        if (rc != 0 || !cspv || clen < 20 || (clen & 3)) {
            if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"icb lower compute stage failed (%d): %s", rc, xerr]);
            break;
        }
        if (ctbl != RDNA4_ICB_TABLE_BINDING || cvsp != 0u) {
            if (err) *err = rdna4_err(42, [NSString stringWithFormat:@"icb lower compute stage returned unexpected bindings tbl=%u vsp=%u", ctbl, cvsp]);
            break;
        }
        char why[256] = "";
        rcRefl = calloc(1, sizeof *rcRefl);
        if (!rcRefl) { if (err) *err = rdna4_err(49, @"out of memory reflecting ICB compute stage"); break; }
        if (rdna4s_parse((const uint32_t *)cspv, clen / 4, &mc, why, sizeof why) ||
            !mc.has_ep || mc.ep_model != 5u || rdna4s_reflect(&mc, 2, rcRefl)) {
            if (mc.id) mcOpen = YES;
            if (err) *err = rdna4_err(64, [NSString stringWithFormat:@"ICB lowered compute reflection failed: %s",
                                           why[0] ? why : rcRefl->why[0] ? rcRefl->why : "wrong entry point"]);
            break;
        }
        mcOpen = YES;
        if (!rdna4_icb_build_stage_dsl(_pb, _npb, rcRefl, 0, VK_SHADER_STAGE_COMPUTE_BIT, NO,
                                       &_icbDsl, &_icbPb, &_icbNpb, err))
            break;
        VkPushConstantRange pcr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, _pcSize };
        VkDescriptorSetLayout layouts[5] = { _icbDsl, _emptySet, _argumentTables.dsl[0], _argumentTables.dsl[1], _argumentTables.dsl[2] };
        VkPipelineLayoutCreateInfo plc = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = _argumentTables.active ? 5u : 1u,
            .pSetLayouts = layouts,
            .pushConstantRangeCount = _pcSize ? 1u : 0u,
            .pPushConstantRanges = &pcr,
        };
        VkResult pr = vkCreatePipelineLayout(RDNA4R.dev, &plc, NULL, &_icbPl);
        if (pr != VK_SUCCESS) {
            if (err) *err = rdna4_err(46, [NSString stringWithFormat:@"vkCreatePipelineLayout(icb compute) = %d", pr]);
            break;
        }
        int allowFallback = 0;
        rdna4s_icb_compute_inspect((const uint32_t *)cspv, clen / 4, NULL, &allowFallback);
        _icbAllowFallback = allowFallback ? YES : NO;
        _icbSpv = [NSData dataWithBytes:cspv length:clen];
        if (!_icbSpv) {
            if (err) *err = rdna4_err(49, @"out of memory copying ICB lowered compute SPIR-V");
            break;
        }
        _icbGpuReady = YES;
        ok = YES;
    } while (0);
    if (mcOpen) rdna4s_free(&mc);
    free(rcRefl);
    if (cspv) xl->freep(cspv, clen);
    if (!ok) [self rdna4DestroyICBGPUState];
    [_lock unlock];
    return ok;
}
- (VkPipeline)icbPipelineForLocal:(const uint32_t *)l {
    if (!l) return VK_NULL_HANDLE;
    rdna4dc_caps caps = rdna4_device_caps();
    if (!rdna4dc_workgroup_ok(&caps, l[0], l[1], l[2])) return VK_NULL_HANDLE;
    if (!_mode && (l[0] != _local[0] || l[1] != _local[1] || l[2] != _local[2])) return VK_NULL_HANDLE;
    uint64_t key = _mode ? ((uint64_t)l[0] | ((uint64_t)l[1] << 20) | ((uint64_t)l[2] << 40)) : 0u;
    [_lock lock];
    if (!_icbGpuReady || !_icbSpv) { [_lock unlock]; return VK_NULL_HANDLE; }
    NSValue *v = _icbVariants[@(key)];
    if (!v) {
        uint32_t *words = NULL; size_t count = 0; char why[256] = "";
        if (rdna4s_icb_compute_indirect((const uint32_t *)_icbSpv.bytes, _icbSpv.length / 4,
                                        _pcOff, _mode, l, &words, &count, why, sizeof why)) {
            RDNA4LOG("icb compute indirect transformation: %s", why);
            [_lock unlock];
            return VK_NULL_HANDLE;
        }
        VkShaderModule module = rdna4_spv_module(words, count * 4, "icb-compute", NULL);
        free(words);
        if (!module) { [_lock unlock]; return VK_NULL_HANDLE; }
        VkSpecializationMapEntry me[3] = { { 0, 0, 4 }, { 1, 4, 4 }, { 2, 8, 4 } };
        uint32_t data[3] = { l[0], l[1], l[2] };
        VkSpecializationInfo si = { 3u, me, sizeof data, data };
        VkComputePipelineCreateInfo ci = {
            .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
            .layout = _icbPl,
            .stage = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .module = module,
                .pName = _ep,
                .pSpecializationInfo = _mode ? &si : NULL,
            },
        };
        VkPipelineCache pc = RDNA4R.pc;
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
        pc = rdna4_ba_vkcache();
#endif
        VkPipeline p = VK_NULL_HANDLE;
        uint64_t t_ = rdna4_now();
        VkResult r = rdna4_create_compute_pipeline_guarded(RDNA4R.dev, pc, &ci, count * 4u, &p);
        rdna4t_add(&T1.cmp, rdna4_now() - t_);
        atomic_fetch_add(&rdna4_pipes_new, 1);
        vkDestroyShaderModule(RDNA4R.dev, module, NULL);
        if (r != VK_SUCCESS) RDNA4LOG("vkCreateComputePipelines(icb local %u,%u,%u) = %d", l[0], l[1], l[2], r);
        else { v = [NSValue valueWithPointer:(void *)p]; _icbVariants[@(key)] = v; }
    }
    [_lock unlock];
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
        if (_tracePipeline) vkDestroyPipeline(RDNA4R.dev, _tracePipeline, NULL);
        if (_traceLayout) vkDestroyPipelineLayout(RDNA4R.dev, _traceLayout, NULL);
        if (_traceDsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _traceDsl, NULL);
        for (NSValue *v in _variants.allValues) vkDestroyPipeline(RDNA4R.dev, (VkPipeline)v.pointerValue, NULL);
        if (_pl) vkDestroyPipelineLayout(RDNA4R.dev, _pl, NULL);
        if (_dsl) vkDestroyDescriptorSetLayout(RDNA4R.dev, _dsl, NULL);
        if (_emptySet) vkDestroyDescriptorSetLayout(RDNA4R.dev, _emptySet, NULL);
        rdna4_argument_tables_destroy(&_argumentTables);
        for (NSValue *v in _owned) rdna4_destroy_sampler((VkSampler)v.pointerValue, NULL);
        if (_sm) vkDestroyShaderModule(RDNA4R.dev, _sm, NULL);
    }
    rdna4_argument_scan_reflection_plan_destroy(&_scan);
    rdna4vft_refl_destroy(&_vft);
    rdna4rtr_refl_destroy(&_rt);
    free(_pb);
    uintptr_t rp = rdna4hs_load(&_realp); if (rp) CFRelease((CFTypeRef)rp);
}
RDNA4_DNR(RDNA4ComputePipelineState)
- (VkPipelineLayout)layout { return _pl; } - (VkDescriptorSetLayout)dsl { return _dsl; } - (const RDNA4PB *)pb { return _pb; } - (uint32_t)npb { return _npb; }
- (uint64_t)rdna4ICBToken { return _icbToken; }
- (BOOL)rdna4ICBAllowFallback { return _icbAllowFallback; }
- (VkPipelineLayout)icbLayout { return _icbPl; }
- (VkDescriptorSetLayout)icbDsl { return _icbDsl; }
- (const RDNA4PB *)icbPb { return _icbPb; }
- (uint32_t)icbNpb { return _icbNpb; }
- (uint32_t)rdna4CopyCompiledLocals:(uint32_t (*)[3])outLocals maxCount:(uint32_t)maxCount {
    if (!outLocals || !maxCount) return 0u;
    [_lock lock];
    uint32_t n = _nCompiledLocals < maxCount ? _nCompiledLocals : maxCount;
    for (uint32_t i = 0; i < n; i++) {
        outLocals[i][0] = _compiledLocals[i][0];
        outLocals[i][1] = _compiledLocals[i][1];
        outLocals[i][2] = _compiledLocals[i][2];
    }
    [_lock unlock];
    return n;
}
- (const RDNA4ArgumentTables *)argumentTables { return &_argumentTables; }
- (BOOL)pushDesc { return _pushDesc; }
- (const rdna4_argument_scan_reflection_plan *)scanPlan { return &_scan; }
- (BOOL)rdna4HasAddressRegistry { return _hasAddressRegistry; }
- (BOOL)rdna4IsV4 { return _isV4; }
- (NSString *)rdna4MatmulPath { return _wmmaFastPath ? @"wmma" : (_tensorMatrix ? @"v010" : @"canon"); }
- (const rdna4x_v4_bind_plan_t *)rdna4V4Plan { return &_v4Plan; }
- (const uint32_t *)rdna4V4ConstexprIndices { return _v4ConstexprIdx; }
- (const uint32_t *)nominalLocal { return _local; } - (int)mode { return _mode; } - (uint32_t)pcOffset { return _pcOff; } - (uint32_t)pcSize { return _pcSize; }
- (id)reflection { return _reflection; }
- (void)rdna4SetReflection:(MTLComputePipelineReflection *)reflection { _reflection = reflection; }
- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (NSUInteger)maxTotalThreadsPerThreadgroup { return rdna4_device_caps().invocations; }
- (NSUInteger)threadExecutionWidth {
    if (_isV4) {
        const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&_v4Plan, RDNA4X_V4_STAGE_KERNEL);
        if (sp && sp->required_subgroup_size != 0u && RDNA4R.subgroupSizeControl &&
            RDNA4R.minSubgroupSize != 0u &&
            sp->required_subgroup_size >= RDNA4R.minSubgroupSize &&
            sp->required_subgroup_size <= RDNA4R.maxSubgroupSize) {
            return (NSUInteger)sp->required_subgroup_size;
        }
    }
    if (_tensorMatrix) return 32;
    if (_usesSubgroup && RDNA4R.subgroupSizeControl &&
        RDNA4R.minSubgroupSize != 0u && RDNA4R.minSubgroupSize <= 32u && RDNA4R.maxSubgroupSize >= 32u) {
        return 32;
    }
    rdna4dc_caps caps = rdna4_device_caps();
    return rdna4dc_thread_execution_width(&caps);
}
- (NSUInteger)staticThreadgroupMemoryLength { return 0; }
- (NSUInteger)imageblockMemoryLengthForDimensions:(MTLSize)d { (void)d; return 0; }
- (BOOL)supportIndirectCommandBuffers { return _icb; }
- (const rdna4rtr_as_reflection_t *)rdna4RtAsRefl { return &_rt.as; }
- (const rdna4rtr_ift_reflection_t *)rdna4RtIftRefl { return &_rt.ift; }
- (id<MTLFunctionHandle>)functionHandleWithFunction:(id<MTLFunction>)function {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real functionHandleWithFunction:function];
    if (function && [function respondsToSelector:@selector(functionType)] &&
        [function functionType] == MTLFunctionTypeIntersection)
        return rdna4_rt_pipeline_function_handle(self, _dev, _iftOwnerToken, &_rt.ift, function, 0);
    return rdna4_vft_pipeline_handle(self, _dev, _vftOwnerToken, &_vft, function, 0);
}
- (id<MTLVisibleFunctionTable>)newVisibleFunctionTableWithDescriptor:(MTLVisibleFunctionTableDescriptor *)descriptor {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real newVisibleFunctionTableWithDescriptor:descriptor];
    return rdna4_vft_pipeline_new_table(self, _dev, _vftOwnerToken, &_vft, descriptor, 0);
}
- (id<MTLIntersectionFunctionTable>)newIntersectionFunctionTableWithDescriptor:(MTLIntersectionFunctionTableDescriptor *)descriptor {
    RDNA4ComputePipelineState *real = [self rdna4Real];
    if (real) return [real newIntersectionFunctionTableWithDescriptor:descriptor];
    return rdna4_rt_pipeline_new_ift(self, _dev, _iftOwnerToken, &_rt.ift, descriptor, 0);
}
- (uint64_t)uniqueIdentifier { return rdna4_resource_uid(&_uid); }
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 130000
- (MTLResourceID)gpuResourceID API_AVAILABLE(macos(13.0)) {
    MTLResourceID identifier;
    identifier._impl = _icbToken ? _icbToken : self.uniqueIdentifier;
    return identifier;
}
#endif
@end
#ifdef RDNA4_BINARY_ARCHIVE_IMPL_INC
GARNET_INTERNAL id rdna4_ba_compile_compute_state(id dev, id fn, NSData *spv, NSDictionary *meta, NSString *fname, NSError **err) {
    return [[RDNA4ComputePipelineState alloc] initWithDevice:dev function:fn spv:spv meta:meta fname:fname error:err];
}
#endif

