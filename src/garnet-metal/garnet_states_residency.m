/*
 * garnet_states_residency.m - Production ObjC ABI shell over core/gm_states_residency
 * for RDNA4SamplerState, RDNA4DepthStencilState, RDNA4Fence, RDNA4FenceCheckpoint,
 * RDNA4ResidencySnapshot, and RDNA4ResidencySet (preserving O(1) buffer-only residency
 * fast path with zero per-dispatch heap allocation or buffer scan).
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"

static NSMapTable<NSNumber *, RDNA4SamplerState *> *g_v4Samplers = nil;
static pthread_mutex_t g_smpRegMu = PTHREAD_MUTEX_INITIALIZER;

GARNET_INTERNAL void rdna4_destroy_sampler(VkSampler smp, const VkAllocationCallbacks *alloc) {
    (void)alloc;
    if (smp != VK_NULL_HANDLE) gm_sampler_release(&RDNA4R.samplerMgr, smp);
}

static uint32_t gm_sampler_v4_word(const gm_sampler_key_t *k) {
    if (!k) return 0u;
    const rdna4x_v4_xlib *xl = rdna4x_v4_ensure_xlib(NULL);
    uint32_t word = 0u;
    if (xl && xl->sampler_word) {
        (void)xl->sampler_word((uint32_t)k->min_filter, (uint32_t)k->mag_filter, (uint32_t)k->mip_filter,
                               (uint32_t)k->s_addr, (uint32_t)k->t_addr, (uint32_t)k->r_addr,
                               gm_sampler_v4_border_color((uint32_t)k->border_color),
                               k->normalized_coords ? 1u : 0u,
                               k->lod_min_clamp, k->lod_max_clamp, k->max_anisotropy ? k->max_anisotropy : 1u,
                               (uint32_t)k->compare_func, 0u, &word);
    }
    return word;
}

static BOOL gm_sampler_acquire_triad(const gm_sampler_key_t *baseKey,
                                     VkSampler *plainOut, VkSampler *cmpOut, VkSampler *intOut) {
    if (!baseKey || !plainOut || !cmpOut || !intOut) return NO;
    *plainOut = VK_NULL_HANDLE;
    *cmpOut = VK_NULL_HANDLE;
    *intOut = VK_NULL_HANDLE;

    /* ABI v4 lowers pixel-coordinate samplers via sampler_word + normalized Vulkan samplers. */
    gm_sampler_key_t kPlain = *baseKey;
    const BOOL pixelCoords = (baseKey->normalized_coords == 0u);
    kPlain.normalized_coords = 1u;
    kPlain.is_compare_variant = 0u;
    kPlain.is_integer_variant = 0u;
    if (pixelCoords) {
        kPlain.mip_filter = 0u;
        kPlain.max_anisotropy = 1u;
        kPlain.lod_min_clamp = 0.0f;
        kPlain.lod_max_clamp = 0.0f;
    }
    if (gm_sampler_acquire(&RDNA4R.samplerMgr, &kPlain, plainOut) != VK_SUCCESS) return NO;

    gm_sampler_key_t kCmp = kPlain;
    kCmp.is_compare_variant = 1u;
    if (gm_sampler_acquire(&RDNA4R.samplerMgr, &kCmp, cmpOut) != VK_SUCCESS) {
        *cmpOut = VK_NULL_HANDLE;
    }

    gm_sampler_key_t kInt = kPlain;
    kInt.is_integer_variant = 1u;
    kInt.max_anisotropy = 1u;
    kInt.is_compare_variant = 0u;
    if (gm_sampler_acquire(&RDNA4R.samplerMgr, &kInt, intOut) != VK_SUCCESS) {
        *intOut = VK_NULL_HANDLE;
    }
    return YES;
}

GARNET_INTERNAL RDNA4SamplerState *rdna4_v4_lookup_sampler(uint64_t resId, id dev) {
    uint32_t slot = (uint32_t)(resId & 0xFFFFFFFFull);
    if (!slot) return nil;
    pthread_mutex_lock(&g_smpRegMu);
    RDNA4SamplerState *s = [g_v4Samplers objectForKey:@((uint64_t)slot)];
    pthread_mutex_unlock(&g_smpRegMu);
    if (s && dev && s->_dev && s->_dev != dev) return nil;
    return s;
}

GARNET_INTERNAL uint64_t rdna4_v4_register_sampler_state(RDNA4SamplerState *smp, uint64_t token) {
    if (!smp) return 0ull;
    if (token != 0ull) {
        uint32_t slot = (uint32_t)(token & 0xFFFFFFFFull);
        if (!slot) return 0ull;
        if (__atomic_load_n(&smp->_v4ResId, __ATOMIC_ACQUIRE) == token) {
            return token;
        }
        if (smp->_smp != VK_NULL_HANDLE) {
            rdna4_v4_bindless_write_sampler_triad(slot, smp->_smp,
                                                  smp->_smpCmp ?: smp->_smp,
                                                  smp->_smpInt ?: smp->_smp);
        }
        pthread_mutex_lock(&g_smpRegMu);
        if (__atomic_load_n(&smp->_v4ResId, __ATOMIC_RELAXED) != token) {
            if (!g_v4Samplers) g_v4Samplers = [NSMapTable strongToWeakObjectsMapTable];
            [g_v4Samplers setObject:smp forKey:@((uint64_t)slot)];
            __atomic_store_n(&smp->_v4ResId, token, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&g_smpRegMu);
        return token;
    }

    uint64_t fast = __atomic_load_n(&smp->_v4ResId, __ATOMIC_ACQUIRE);
    if (fast) return fast;

    uint32_t slot = rdna4_v4_bindless_alloc_slot(&RDNA4R.samplerBindlessHeap, "sampler");
    if (slot == 0u || slot == UINT32_MAX) return 0ull;

    uint32_t word = gm_sampler_v4_word(&smp->_key);
    uint64_t encoded = rdna4x_v4_encode_resource_id(slot, word);

    /* Populate Set-1 plain/compare/integer descriptors BEFORE publishing _v4ResId. */
    if (smp->_smp != VK_NULL_HANDLE) {
        rdna4_v4_bindless_write_sampler_triad(slot, smp->_smp,
                                              smp->_smpCmp ?: smp->_smp,
                                              smp->_smpInt ?: smp->_smp);
    }

    pthread_mutex_lock(&g_smpRegMu);
    uint64_t winner = __atomic_load_n(&smp->_v4ResId, __ATOMIC_RELAXED);
    if (winner) {
        pthread_mutex_unlock(&g_smpRegMu);
        gm_bindless_heap_retire(&RDNA4R.samplerBindlessHeap, slot,
                                atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire));
        return winner;
    }
    if (!g_v4Samplers) g_v4Samplers = [NSMapTable strongToWeakObjectsMapTable];
    [g_v4Samplers setObject:smp forKey:@((uint64_t)slot)];
    __atomic_store_n(&smp->_v4ResId, encoded, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_smpRegMu);

    return encoded;
}

GARNET_INTERNAL uint64_t rdna4_v4_sampler_storage_resource_id(id st) {
    if (!st) return 0ull;
    if ([st isKindOfClass:RDNA4SamplerState.class]) {
        return rdna4_v4_register_sampler_state((RDNA4SamplerState *)st, 0ull);
    }
    return 0ull;
}

typedef struct {
    VkSampler samps[5];
    uint32_t  count;
} gm_sampler_retire_ctx_t;

static void gm_sampler_retire_cb(void *arg) {
    gm_sampler_retire_ctx_t *ctx = (gm_sampler_retire_ctx_t *)arg;
    if (!ctx) return;
    for (uint32_t i = 0u; i < ctx->count && i < 5u; ++i) {
        if (ctx->samps[i] != VK_NULL_HANDLE) {
            gm_sampler_release(&RDNA4R.samplerMgr, ctx->samps[i]);
        }
    }
    free(ctx);
}

static void gm_sampler_defer_release(const VkSampler *samps, uint32_t count, uint64_t ser) {
    if (!samps || count == 0u) return;
    VkSampler nonNull[5];
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < count && n < 5u; ++i) {
        if (samps[i] != VK_NULL_HANDLE) nonNull[n++] = samps[i];
    }
    if (n == 0u) return;
    uint64_t comp = atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire);
    if (ser <= comp) {
        for (uint32_t i = 0u; i < n; ++i) gm_sampler_release(&RDNA4R.samplerMgr, nonNull[i]);
        return;
    }
    gm_sampler_retire_ctx_t *ctx = (gm_sampler_retire_ctx_t *)malloc(sizeof(*ctx));
    if (!ctx) {
        for (uint32_t i = 0u; i < n; ++i) gm_sampler_release(&RDNA4R.samplerMgr, nonNull[i]);
        return;
    }
    ctx->count = n;
    memcpy(ctx->samps, nonNull, n * sizeof(VkSampler));
    gm_memory_pool_defer_callback(&RDNA4P.core, gm_sampler_retire_cb, ctx, ser);
}

GARNET_INTERNAL void rdna4_v4_release_constexpr_sampler(uint32_t idx, VkSampler samp) {
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    if (idx != 0u) {
        gm_bindless_heap_retire(&RDNA4R.samplerBindlessHeap, idx, ser);
    }
    if (samp != VK_NULL_HANDLE) {
        gm_sampler_defer_release(&samp, 1u, ser);
    }
}

@protocol GMPrivateSamplerDescriptorSPI <NSObject>
@optional
- (NSUInteger)borderColorSPI;
- (uint32_t)customBorderColorValue_0;
- (uint32_t)customBorderColorValue_1;
- (uint32_t)customBorderColorValue_2;
- (uint32_t)customBorderColorValue_3;
- (BOOL)forceSeamsOnCubemapFiltering;
- (float)lodBias;
@end

@implementation RDNA4SamplerState {
    VkSampler _smpAlt;
    VkSampler _smpAltCmp;
}

+ (void)load {
    const char *n[] = { "MTLSamplerState", "MTLSamplerStateSPI" };
    rdna4_add_protocols(self, n, sizeof(n) / sizeof(n[0]), "RDNA4SamplerState");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLSamplerDescriptor *)d {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    _supportArgumentBuffers = [d respondsToSelector:@selector(supportArgumentBuffers)] ? d.supportArgumentBuffers : NO;
    NSUInteger bColor = (NSUInteger)d.borderColor;
    NSUInteger bColorSPI = [d respondsToSelector:@selector(borderColorSPI)]
        ? ((NSUInteger (*)(id, SEL))objc_msgSend)(d, @selector(borderColorSPI))
        : bColor;
    BOOL useCustomBorder = (bColor == 3u || bColorSPI == 3u);
    uint8_t resolvedBorder = useCustomBorder ? 3u : (uint8_t)(bColor != 0u ? bColor : bColorSPI);
    BOOL forceSeams = [d respondsToSelector:@selector(forceSeamsOnCubemapFiltering)]
        ? ((BOOL (*)(id, SEL))objc_msgSend)(d, @selector(forceSeamsOnCubemapFiltering))
        : NO;
    float mipBias = [d respondsToSelector:@selector(lodBias)]
        ? ((float (*)(id, SEL))objc_msgSend)(d, @selector(lodBias))
        : 0.0f;
    uint32_t cbc[4] = { 0u, 0u, 0u, 0u };
    if (useCustomBorder) {
        if ([d respondsToSelector:@selector(customBorderColorValue_0)])
            cbc[0] = ((uint32_t (*)(id, SEL))objc_msgSend)(d, @selector(customBorderColorValue_0));
        if ([d respondsToSelector:@selector(customBorderColorValue_1)])
            cbc[1] = ((uint32_t (*)(id, SEL))objc_msgSend)(d, @selector(customBorderColorValue_1));
        if ([d respondsToSelector:@selector(customBorderColorValue_2)])
            cbc[2] = ((uint32_t (*)(id, SEL))objc_msgSend)(d, @selector(customBorderColorValue_2));
        if ([d respondsToSelector:@selector(customBorderColorValue_3)])
            cbc[3] = ((uint32_t (*)(id, SEL))objc_msgSend)(d, @selector(customBorderColorValue_3));
    }
    _key = (gm_sampler_key_t){
        .min_filter = (uint8_t)d.minFilter,
        .mag_filter = (uint8_t)d.magFilter,
        .mip_filter = (uint8_t)d.mipFilter,
        .s_addr = (uint8_t)d.sAddressMode,
        .t_addr = (uint8_t)d.tAddressMode,
        .r_addr = (uint8_t)d.rAddressMode,
        .border_color = resolvedBorder,
        .normalized_coords = d.normalizedCoordinates ? 1u : 0u,
        .compare_func = (uint8_t)d.compareFunction,
        .max_anisotropy = (uint8_t)(d.maxAnisotropy ? d.maxAnisotropy : 1u),
        .custom_border = useCustomBorder ? 1u : 0u,
        .force_seams_cubemap = forceSeams ? 1u : 0u,
        .lod_min_clamp = d.lodMinClamp,
        .lod_max_clamp = d.lodMaxClamp,
        .mip_lod_bias = mipBias,
        .custom_border_color = { cbc[0], cbc[1], cbc[2], cbc[3] },
    };
    if (RDNA4R.ok) {
        if (!gm_sampler_acquire_triad(&_key, &_smp, &_smpCmp, &_smpInt)) return nil;
    }
    return self;
}

- (void)dealloc {
    pthread_mutex_lock(&g_smpRegMu);
    uint64_t rid = __atomic_exchange_n(&_v4ResId, 0ull, __ATOMIC_ACQ_REL);
    uint32_t slot = (uint32_t)(rid & 0xFFFFFFFFull);
    if (slot) [g_v4Samplers removeObjectForKey:@((uint64_t)slot)];
    VkSampler alt = _smpAlt;
    VkSampler altCmp = _smpAltCmp;
    _smpAlt = VK_NULL_HANDLE;
    _smpAltCmp = VK_NULL_HANDLE;
    pthread_mutex_unlock(&g_smpRegMu);
    uint64_t ser = atomic_load_explicit(&RDNA4P.core.submitted_serial, memory_order_acquire);
    if (slot) gm_bindless_heap_retire(&RDNA4R.samplerBindlessHeap, slot, ser);
    const VkSampler toRelease[5] = { _smp, _smpCmp, _smpInt, alt, altCmp };
    _smp = VK_NULL_HANDLE;
    _smpCmp = VK_NULL_HANDLE;
    _smpInt = VK_NULL_HANDLE;
    gm_sampler_defer_release(toRelease, 5u, ser);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (BOOL)supportArgumentBuffers { return _supportArgumentBuffers; }
- (VkSampler)vkSampler { return _smp; }
- (uint64_t)rdna4ResourceId { return _storage ? rdna4_v4_sampler_storage_resource_id(_storage) : rdna4_v4_register_sampler_state(self, 0ull); }
- (MTLResourceID)gpuResourceID { return (MTLResourceID){ ._impl = [self rdna4ResourceId] }; }
- (id)rdna4ArgumentIdentity { return _storage ?: (id)self; }
- (BOOL)rdna4PixelCoordinates { return _key.normalized_coords == 0u; }

- (VkSampler)rdna4SamplerComparison:(BOOL)cmp normalizedCoordinates:(BOOL)norm error:(NSError **)err {
    (void)err;
    const BOOL sameNorm = ((norm ? 1u : 0u) == (_key.normalized_coords ? 1u : 0u));
    if (sameNorm) {
        if (cmp && _smpCmp != VK_NULL_HANDLE) return _smpCmp;
        if (!cmp && _smp != VK_NULL_HANDLE) return _smp;
    }
    VkSampler *slotPtr = cmp ? &_smpAltCmp : &_smpAlt;
    pthread_mutex_lock(&g_smpRegMu);
    VkSampler cached = *slotPtr;
    pthread_mutex_unlock(&g_smpRegMu);
    if (cached != VK_NULL_HANDLE) return cached;

    gm_sampler_key_t k = _key;
    k.normalized_coords = norm ? 1u : 0u;
    k.is_compare_variant = cmp ? 1u : 0u;
    if (cmp && k.compare_func == 0u) k.compare_func = 1u; /* MTLCompareFunctionLess */
    VkSampler out = VK_NULL_HANDLE;
    if (RDNA4R.ok && gm_sampler_acquire(&RDNA4R.samplerMgr, &k, &out) == VK_SUCCESS && out != VK_NULL_HANDLE) {
        VkSampler drop = VK_NULL_HANDLE;
        pthread_mutex_lock(&g_smpRegMu);
        if (*slotPtr != VK_NULL_HANDLE) {
            drop = out;
            out = *slotPtr;
        } else {
            *slotPtr = out;
        }
        pthread_mutex_unlock(&g_smpRegMu);
        if (drop != VK_NULL_HANDLE) gm_sampler_release(&RDNA4R.samplerMgr, drop);
        return out;
    }
    return cmp ? (_smpCmp ?: _smp) : _smp;
}

- (VkSampler)rdna4SamplerComparison:(BOOL)cmp error:(NSError **)err {
    return [self rdna4SamplerComparison:cmp normalizedCoordinates:(_key.normalized_coords != 0u) error:err];
}

- (RDNA4SamplerState *)rdna4Binding:(NSError **)err {
    (void)err;
    return self;
}

- (RDNA4SamplerState *)rdna4BindingWithLODMinClamp:(float)a lodMaxClamp:(float)b lodBias:(float)bias error:(NSError **)err {
    if (gm_sampler_lod_clamp_bias_is_noop(&_key, a, b, bias)) return self;
    RDNA4SamplerState *v = [[RDNA4SamplerState alloc] init];
    if (!v) {
        if (err) *err = rdna4_err(70, @"out of memory allocating sampler LOD variant");
        return nil;
    }
    v->_dev = _dev;
    v->_lbl = _lbl;
    v->_supportArgumentBuffers = _supportArgumentBuffers;
    v->_key = _key;
    v->_key.lod_min_clamp = a;
    v->_key.lod_max_clamp = b;
    v->_key.mip_lod_bias = bias;
    if (RDNA4R.ok) {
        if (!gm_sampler_acquire_triad(&v->_key, &v->_smp, &v->_smpCmp, &v->_smpInt)) {
            if (err) *err = rdna4_err(70, @"failed to create LOD-clamped Vulkan sampler");
            return nil;
        }
    }
    return v;
}

- (RDNA4SamplerState *)rdna4BindingWithLODMinClamp:(float)a lodMaxClamp:(float)b error:(NSError **)err {
    return [self rdna4BindingWithLODMinClamp:a lodMaxClamp:b lodBias:_key.mip_lod_bias error:err];
}

@end

@implementation RDNA4DepthStencilState

+ (void)load {
    const char *n[] = { "MTLDepthStencilState" };
    rdna4_add_protocols(self, n, 1u, "RDNA4DepthStencilState");
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLDepthStencilDescriptor *)d {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [d.label copy];
    memset(&_info, 0, sizeof(_info));
    _info.write = d.isDepthWriteEnabled;
    _info.cmp = (uint32_t)d.depthCompareFunction;

    gm_stencil_desc_t front, back;
    gm_stencil_desc_t *fp = NULL, *bp = NULL;
    if (d.frontFaceStencil) {
        front = (gm_stencil_desc_t){
            .compare_fn = (uint32_t)d.frontFaceStencil.stencilCompareFunction,
            .stencil_fail_op = (uint32_t)d.frontFaceStencil.stencilFailureOperation,
            .depth_fail_op = (uint32_t)d.frontFaceStencil.depthFailureOperation,
            .depth_stencil_pass_op = (uint32_t)d.frontFaceStencil.depthStencilPassOperation,
            .read_mask = d.frontFaceStencil.readMask,
            .write_mask = d.frontFaceStencil.writeMask,
        };
        fp = &front;
        _info.fRead = front.read_mask;
        _info.fWrite = front.write_mask;
        _info.f = (RDNA4StencilFace){
            .fail = front.stencil_fail_op,
            .dfail = front.depth_fail_op,
            .pass = front.depth_stencil_pass_op,
            .cmp = front.compare_fn,
        };
    }
    if (d.backFaceStencil) {
        back = (gm_stencil_desc_t){
            .compare_fn = (uint32_t)d.backFaceStencil.stencilCompareFunction,
            .stencil_fail_op = (uint32_t)d.backFaceStencil.stencilFailureOperation,
            .depth_fail_op = (uint32_t)d.backFaceStencil.depthFailureOperation,
            .depth_stencil_pass_op = (uint32_t)d.backFaceStencil.depthStencilPassOperation,
            .read_mask = d.backFaceStencil.readMask,
            .write_mask = d.backFaceStencil.writeMask,
        };
        bp = &back;
        _info.bRead = back.read_mask;
        _info.bWrite = back.write_mask;
        _info.b = (RDNA4StencilFace){
            .fail = back.stencil_fail_op,
            .dfail = back.depth_fail_op,
            .pass = back.depth_stencil_pass_op,
            .cmp = back.compare_fn,
        };
    }
    gm_depth_stencil_build((uint32_t)d.depthCompareFunction,
                           d.isDepthWriteEnabled ? true : false, fp, bp, &_state);
    return self;
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (BOOL)readsDepth { return gm_depth_stencil_reads_depth(&_state) ? YES : NO; }
- (BOOL)writesDepth { return gm_depth_stencil_writes_depth(&_state) ? YES : NO; }
- (BOOL)readsStencil { return gm_depth_stencil_reads_stencil(&_state) ? YES : NO; }
- (BOOL)writesStencil { return gm_depth_stencil_writes_stencil(&_state) ? YES : NO; }
- (const gm_depth_stencil_state_t *)rdna4State { return &_state; }
- (const RDNA4DSInfo *)rdna4Info { return &_info; }

@end

@implementation RDNA4Fence

+ (void)load {
    const char *n[] = { "MTLFence" };
    rdna4_add_protocols(self, n, 1u, "RDNA4Fence");
}

- (instancetype)initWithDevice:(id)dev {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    atomic_init(&_serial, 0ull);
    pthread_mutex_init(&_mu, NULL);
    /* Start with a pre-signaled checkpoint so waiting on an un-updated fence never deadlocks. */
    RDNA4FenceCheckpoint *initCp = [RDNA4FenceCheckpoint new];
    if (initCp) {
        initCp->_serial = 0ull;
        initCp->_producerCBId = 0ull;
        atomic_init(&initCp->state, RDNA4FenceCheckpointReady);
        atomic_init(&initCp->fault, 0);
        _latestCheckpoint = initCp;
    }
    return self;
}

- (void)dealloc {
    pthread_mutex_destroy(&_mu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }

- (RDNA4FenceCheckpoint *)rdna4UpdateCheckpointForCB:(uint64_t)cbId {
    pthread_mutex_lock(&_mu);
    uint64_t ser = atomic_fetch_add_explicit(&_serial, 1ull, memory_order_acq_rel) + 1ull;
    RDNA4FenceCheckpoint *cp = [RDNA4FenceCheckpoint new];
    if (cp) {
        cp->_serial = ser;
        cp->_producerCBId = cbId;
        atomic_init(&cp->state, RDNA4FenceCheckpointPending);
        atomic_init(&cp->fault, 0);
        _latestCheckpoint = cp;
    }
    pthread_mutex_unlock(&_mu);
    return cp;
}

- (RDNA4FenceCheckpoint *)rdna4WaitCheckpoint {
    pthread_mutex_lock(&_mu);
    RDNA4FenceCheckpoint *cp = _latestCheckpoint;
    pthread_mutex_unlock(&_mu);
    return cp;
}

@end

@implementation RDNA4FenceCheckpoint

- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    pthread_mutex_init(&_waitMu, NULL);
    pthread_cond_init(&_waitCond, NULL);
    _gpuSem = VK_NULL_HANDLE;
    _gpuVal = 0ull;
    _gpuSubmitted = NO;
    return self;
}

- (void)dealloc {
    _gpuQueueOwner = nil;
    pthread_cond_destroy(&_waitCond);
    pthread_mutex_destroy(&_waitMu);
}

- (void)rdna4PublishGpuSignalSem:(VkSemaphore)sem val:(uint64_t)val queue:(id)queue {
    if (sem == VK_NULL_HANDLE || val == 0ull) return;
    pthread_mutex_lock(&_waitMu);
    if (atomic_load_explicit(&state, memory_order_acquire) == RDNA4FenceCheckpointPending) {
        _gpuSem = sem;
        _gpuVal = val;
        _gpuQueueOwner = queue;
        _gpuSubmitted = YES;
        pthread_cond_broadcast(&_waitCond);
    }
    pthread_mutex_unlock(&_waitMu);
}

- (void)rdna4CompleteWithOk:(BOOL)ok fault:(int)faultCode {
    pthread_mutex_lock(&_waitMu);
    int exp = RDNA4FenceCheckpointPending;
    if (ok) {
        if (atomic_compare_exchange_strong_explicit(&state, &exp, RDNA4FenceCheckpointSignaled,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            _ready = YES;
        }
    } else {
        atomic_store_explicit(&fault, faultCode ? faultCode : (int)VK_ERROR_UNKNOWN, memory_order_release);
        if (atomic_compare_exchange_strong_explicit(&state, &exp, RDNA4FenceCheckpointFailed,
                                                    memory_order_acq_rel, memory_order_acquire)) {
            _failed = YES;
        }
    }
    _gpuQueueOwner = nil;
    pthread_cond_broadcast(&_waitCond);
    pthread_mutex_unlock(&_waitMu);
}

- (BOOL)rdna4IsSubmittedOrComplete {
    if (atomic_load_explicit(&state, memory_order_acquire) != RDNA4FenceCheckpointPending) return YES;
    pthread_mutex_lock(&_waitMu);
    BOOL done = (_gpuSubmitted || atomic_load_explicit(&state, memory_order_acquire) != RDNA4FenceCheckpointPending) ? YES : NO;
    pthread_mutex_unlock(&_waitMu);
    return done;
}

- (int)rdna4AwaitSubmittedOrCompleteSem:(VkSemaphore *)semOut val:(uint64_t *)valOut timeoutNs:(uint64_t)timeoutNs {
    if (semOut) *semOut = VK_NULL_HANDLE;
    if (valOut) *valOut = 0ull;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    uint64_t nsec = (uint64_t)deadline.tv_nsec + (timeoutNs ? timeoutNs : UINT64_C(5000000000));
    deadline.tv_sec += (time_t)(nsec / UINT64_C(1000000000));
    deadline.tv_nsec = (long)(nsec % UINT64_C(1000000000));

    pthread_mutex_lock(&_waitMu);
    for (;;) {
        int st = atomic_load_explicit(&state, memory_order_acquire);
        if (st == RDNA4FenceCheckpointFailed) {
            pthread_mutex_unlock(&_waitMu);
            return -1;
        }
        if (st == RDNA4FenceCheckpointSignaled) {
            pthread_mutex_unlock(&_waitMu);
            return 0;
        }
        if (_gpuSubmitted && _gpuSem != VK_NULL_HANDLE && _gpuVal != 0ull) {
            if (semOut) *semOut = _gpuSem;
            if (valOut) *valOut = _gpuVal;
            pthread_mutex_unlock(&_waitMu);
            return 1;
        }
        int r = pthread_cond_timedwait(&_waitCond, &_waitMu, &deadline);
        if (r == ETIMEDOUT) {
            int st2 = atomic_load_explicit(&state, memory_order_acquire);
            if (st2 == RDNA4FenceCheckpointFailed) {
                pthread_mutex_unlock(&_waitMu);
                return -1;
            }
            if (st2 == RDNA4FenceCheckpointSignaled) {
                pthread_mutex_unlock(&_waitMu);
                return 0;
            }
            if (_gpuSubmitted && _gpuSem != VK_NULL_HANDLE && _gpuVal != 0ull) {
                if (semOut) *semOut = _gpuSem;
                if (valOut) *valOut = _gpuVal;
                pthread_mutex_unlock(&_waitMu);
                return 1;
            }
            pthread_mutex_unlock(&_waitMu);
            return -2;
        }
    }
}

@end

@implementation RDNA4ResidencySnapshot

- (void)dealloc {
    gm_residency_destroy(&_core);
}

- (BOOL)rdna4NeedsPerDispatchScan {
    BOOL anyHeapTex = NO;
    if (_core.has_heaps && _heaps.count) {
        for (RDNA4Heap *h in _heaps) {
            if ([h rdna4HasLiveTextures]) { anyHeapTex = YES; break; }
        }
    }
    return gm_residency_needs_per_dispatch_scan_ex(&_core, anyHeapTex) ? YES : NO;
}

- (uint64_t)rdna4Generation {
    return _core.generation;
}

@end

@implementation RDNA4ResidencySet

+ (void)load {
    if (@available(macOS 15.0, *)) {
        const char *n[] = { "MTLResidencySet" };
        rdna4_add_protocols(self, n, 1u, "RDNA4ResidencySet");
    }
}

- (instancetype)initWithDevice:(id)dev descriptor:(MTLResidencySetDescriptor *)desc error:(NSError **)err {
    (void)err;
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _lbl = [desc.label copy];
    pthread_mutex_init(&_mu, NULL);
    rdna4rs_init(&_set, (uint32_t)(desc.initialCapacity ?: 16));
    _stagedObjs = [NSMutableDictionary dictionary];
    _committedObjs = [NSMutableDictionary dictionary];
    _snapshot = [RDNA4ResidencySnapshot new];
    gm_residency_init(&_snapshot->_core);
    return self;
}

- (void)dealloc {
    rdna4rs_destroy(&_set);
    pthread_mutex_destroy(&_mu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }

static uint64_t gm_alloc_key(id obj) {
    return (uint64_t)(uintptr_t)(__bridge void *)obj;
}

static gm_res_alloc_kind_t gm_classify_alloc(id obj) {
    if ([obj isKindOfClass:RDNA4Buffer.class]) return GM_RES_KIND_BUFFER;
    if ([obj isKindOfClass:RDNA4Heap.class]) return GM_RES_KIND_HEAP;
    if ([obj isKindOfClass:RDNA4Texture.class]) return GM_RES_KIND_TEXTURE_NON_ASYNC;
    return GM_RES_KIND_BUFFER;
}

- (void)addAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return;
    uint64_t k = gm_alloc_key(alloc);
    uint64_t sz = [alloc respondsToSelector:@selector(allocatedSize)] ? [alloc allocatedSize] : 0ull;
    pthread_mutex_lock(&_mu);
    (void)rdna4rs_add(&_set, (uintptr_t)k, sz);
    _stagedObjs[@(k)] = alloc;
    pthread_mutex_unlock(&_mu);
}

- (void)addAllocations:(const id<MTLAllocation> *)allocs count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self addAllocation:allocs[i]];
}

- (void)removeAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return;
    uint64_t k = gm_alloc_key(alloc);
    pthread_mutex_lock(&_mu);
    (void)rdna4rs_remove(&_set, (uintptr_t)k, NULL);
    [_stagedObjs removeObjectForKey:@(k)];
    pthread_mutex_unlock(&_mu);
}

- (void)removeAllocations:(const id<MTLAllocation> *)allocs count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self removeAllocation:allocs[i]];
}

- (void)removeAllAllocations {
    pthread_mutex_lock(&_mu);
    rdna4rs_remove_all(&_set);
    [_stagedObjs removeAllObjects];
    pthread_mutex_unlock(&_mu);
}

- (void)commit {
    pthread_mutex_lock(&_mu);
    (void)rdna4rs_commit(&_set, NULL);
    [_committedObjs removeAllObjects];
    [_committedObjs addEntriesFromDictionary:_stagedObjs];

    RDNA4ResidencySnapshot *snap = [RDNA4ResidencySnapshot new];
    gm_residency_init(&snap->_core);
    (void)gm_residency_reserve(&snap->_core, (uint32_t)_committedObjs.count);
    snap->_core.generation = _set.generation;

    NSMutableArray *nonAsyncTex = nil;
    NSMutableArray *heaps = nil;
    for (NSNumber *k in _committedObjs) {
        id obj = _committedObjs[k];
        gm_res_alloc_kind_t kind = gm_classify_alloc(obj);
        gm_residency_add_typed_unique(&snap->_core, (uintptr_t)k.unsignedLongLongValue, kind);
        if (kind == GM_RES_KIND_TEXTURE_NON_ASYNC) {
            if (!nonAsyncTex) nonAsyncTex = [NSMutableArray array];
            [nonAsyncTex addObject:obj];
        } else if (kind == GM_RES_KIND_HEAP) {
            if (!heaps) heaps = [NSMutableArray array];
            [heaps addObject:obj];
        }
    }
    snap->_retainedAllocs = _committedObjs.allValues;
    snap->_nonAsyncTextures = nonAsyncTex;
    snap->_heaps = heaps;
    _snapshot = snap;
    pthread_mutex_unlock(&_mu);
}

- (void)requestResidency {}
- (void)endResidency {}

- (NSUInteger)allocationCount {
    pthread_mutex_lock(&_mu);
    NSUInteger c = _committedObjs.count;
    pthread_mutex_unlock(&_mu);
    return c;
}

- (uint64_t)allocatedSize {
    pthread_mutex_lock(&_mu);
    uint64_t sz = _set.committed_size;
    pthread_mutex_unlock(&_mu);
    return sz;
}

- (NSArray<id<MTLAllocation>> *)allAllocations {
    pthread_mutex_lock(&_mu);
    NSArray *arr = _committedObjs.allValues ?: @[];
    pthread_mutex_unlock(&_mu);
    return arr;
}

- (BOOL)containsAllocation:(id<MTLAllocation>)alloc {
    if (!alloc) return NO;
    uint64_t k = gm_alloc_key(alloc);
    pthread_mutex_lock(&_mu);
    BOOL has = (_committedObjs[@(k)] != nil);
    pthread_mutex_unlock(&_mu);
    return has;
}

- (RDNA4ResidencySnapshot *)rdna4Snapshot {
    pthread_mutex_lock(&_mu);
    RDNA4ResidencySnapshot *s = _snapshot;
    pthread_mutex_unlock(&_mu);
    return s;
}

- (RDNA4ResidencySnapshot *)rdna4CommittedSnapshot {
    return [self rdna4Snapshot];
}

@end
