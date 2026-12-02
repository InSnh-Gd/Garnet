/*
 * garnet_commands.m - Production RDNA4CommandQueue, RDNA4CommandSegment,
 * RDNA4TimelineWaitEntry, and cross-queue fence/event synchronization helpers
 * over core/gm_command_sched.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include <time.h>

GARNET_INTERNAL void rdna4_dp_prewarm(unsigned depth) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_pool) return;
    if (depth == 0u) depth = 1u;
    if (depth > 4u) depth = 4u;
    static const VkDescriptorPoolSize poolSizes[] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,  64u },
        { VK_DESCRIPTOR_TYPE_SAMPLER,        32u },
    };
    for (unsigned i = 0u; i < depth; ++i) {
        VkDescriptorPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT,
            .maxSets = 32u,
            .poolSizeCount = (uint32_t)(sizeof(poolSizes) / sizeof(poolSizes[0])),
            .pPoolSizes = poolSizes,
        };
        VkDescriptorPool dp = VK_NULL_HANDLE;
        if (RDNA4R.coreDev.vk.create_descriptor_pool(RDNA4R.dev, &pci, NULL, &dp) == VK_SUCCESS &&
            dp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_descriptor_pool) {
            RDNA4R.coreDev.vk.destroy_descriptor_pool(RDNA4R.dev, dp, NULL);
        }
    }
    /* Pre-warm common WindowServer render pass formats. */
    static const VkFormat wsFmts[] = {
        VK_FORMAT_B8G8R8A8_UNORM,
        VK_FORMAT_R16G16B16A16_SFLOAT,
    };
    for (unsigned i = 0u; i < 2u; ++i) {
        VkRenderPass rp = rdna4_mk_rp(&wsFmts[i], 1u, VK_FORMAT_UNDEFINED, 1u);
        if (rp != VK_NULL_HANDLE && RDNA4R.coreDev.vk.destroy_render_pass) {
            RDNA4R.coreDev.vk.destroy_render_pass(RDNA4R.dev, rp, NULL);
        }
    }
}

GARNET_INTERNAL uint64_t rdna4_mtl_fence_take(RDNA4Fence *f) {
    return f ? atomic_load_explicit(&f->_serial, memory_order_acquire) : 0ull;
}

GARNET_INTERNAL VkResult rdna4_fence_take(VkFence *out) {
    if (!out) return VK_ERROR_INITIALIZATION_FAILED;
    *out = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_fence) return VK_ERROR_DEVICE_LOST;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return RDNA4R.coreDev.vk.create_fence(RDNA4R.dev, &fci, NULL, out);
}

GARNET_INTERNAL void rdna4_fence_give(VkFence f) {
    if (f != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_fence) {
        RDNA4R.coreDev.vk.destroy_fence(RDNA4R.dev, f, NULL);
    }
}

GARNET_INTERNAL BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs) {
    if (!serial) return YES;
    uint64_t start = rdna4_now();
    for (;;) {
        if (atomic_load_explicit(&RDNA4P.core.completed_serial, memory_order_acquire) >= serial)
            return YES;
        if (gm_vk_is_quarantined(&RDNA4R.coreDev)) return NO;
        if (timeoutNs == 0ull || (rdna4_now() - start) >= timeoutNs) return NO;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 250000L };
        nanosleep(&ts, NULL);
    }
}

GARNET_INTERNAL void rdna4_fence_close(uint64_t serial) {
    if (serial) gm_memory_pool_complete_serial(&RDNA4P.core, serial);
}

GARNET_INTERNAL BOOL rdna4_event_is_shared(id ev) {
    return ev && [ev conformsToProtocol:@protocol(MTLSharedEvent)];
}

GARNET_INTERNAL uint64_t rdna4_event_value(id ev) {
    if (rdna4_event_is_shared(ev)) return [(id<MTLSharedEvent>)ev signaledValue];
    return 0ull;
}

GARNET_INTERNAL void rdna4_event_set_value(id ev, uint64_t val) {
    if (rdna4_event_is_shared(ev)) [(id<MTLSharedEvent>)ev setSignaledValue:val];
}

GARNET_INTERNAL BOOL rdna4_event_failed(id ev, uint64_t val) {
    (void)val;
    if (!ev) return NO;
    if ([ev respondsToSelector:@selector(rdna4Failed)]) {
        return ((BOOL (*)(id, SEL))objc_msgSend)(ev, @selector(rdna4Failed));
    }
    return NO;
}

GARNET_INTERNAL void rdna4_event_fail_signals(NSArray *unsignaled) {
    if (!unsignaled) return;
    NSError *err = rdna4_err(70, @"event signal producer failed");
    for (id item in unsignaled) {
        id ev = [item isKindOfClass:[NSDictionary class]] ? item[@"event"] : item;
        if (ev && [ev respondsToSelector:@selector(rdna4FailWithError:)]) {
            ((void (*)(id, SEL, id))objc_msgSend)(ev, @selector(rdna4FailWithError:), err);
        }
    }
}

@implementation RDNA4CommandSegment
@end

@implementation RDNA4TimelineWaitEntry
@end

@implementation RDNA4CommandQueue

+ (void)load {
    const char *n[] = { "MTLCommandQueue" };
    rdna4_add_protocols(self, n, 1u, "RDNA4CommandQueue");
}

- (instancetype)initWithDevice:(id)dev {
    self = [super init];
    if (!self) return nil;
    _dev = dev;
    _residencySets = [NSMutableArray array];
    pthread_mutex_init(&_resMu, NULL);
    pthread_mutex_init(&_poolMu, NULL);
    bool forceSerial = (access(GM_SERIAL_QUEUE_KILL, F_OK) == 0);
    if (RDNA4R.ok) {
        gm_cmd_sched_init(&_sched, &RDNA4R.coreDev, &RDNA4R.managedMgr, &RDNA4P.core, forceSerial);
        if (RDNA4R.coreDev.vk.create_command_pool) {
            VkCommandPoolCreateInfo gci = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                         VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                .queueFamilyIndex = RDNA4R.qfi,
            };
            (void)RDNA4R.coreDev.vk.create_command_pool(RDNA4R.dev, &gci, NULL, &_gfxPool);
            if (RDNA4R.asyncComputeOn && RDNA4R.computeQfi != RDNA4R.qfi) {
                VkCommandPoolCreateInfo cci = {
                    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT |
                             VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                    .queueFamilyIndex = RDNA4R.computeQfi,
                };
                (void)RDNA4R.coreDev.vk.create_command_pool(RDNA4R.dev, &cci, NULL, &_compPool);
            }
        }
        if (rdna4_is_ws()) rdna4_dp_prewarm(2u);
    }
    return self;
}

- (void)dealloc {
    pthread_mutex_lock(&_poolMu);
    if (RDNA4R.ok && RDNA4R.coreDev.vk.destroy_command_pool) {
        if (_compPool != VK_NULL_HANDLE) {
            RDNA4R.coreDev.vk.destroy_command_pool(RDNA4R.dev, _compPool, NULL);
            _compPool = VK_NULL_HANDLE;
        }
        if (_gfxPool != VK_NULL_HANDLE) {
            RDNA4R.coreDev.vk.destroy_command_pool(RDNA4R.dev, _gfxPool, NULL);
            _gfxPool = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&_poolMu);
    gm_cmd_sched_destroy(&_sched);
    pthread_mutex_destroy(&_poolMu);
    pthread_mutex_destroy(&_resMu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (void)insertDebugCaptureBoundary {}

- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool {
    if (outPool) *outPool = VK_NULL_HANDLE;
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.allocate_command_buffers) return VK_NULL_HANDLE;
    pthread_mutex_lock(&_poolMu);
    VkCommandPool pool = _gfxPool != VK_NULL_HANDLE ? _gfxPool : RDNA4R.opool;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (pool != VK_NULL_HANDLE) {
        VkCommandBufferAllocateInfo ai = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool,
            .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
            .commandBufferCount = 1u,
        };
        if (RDNA4R.coreDev.vk.allocate_command_buffers(RDNA4R.dev, &ai, &cmd) != VK_SUCCESS) {
            cmd = VK_NULL_HANDLE;
        }
    }
    pthread_mutex_unlock(&_poolMu);
    if (cmd != VK_NULL_HANDLE && outPool) *outPool = pool;
    return cmd;
}

- (void)rdna4FreeCmd:(VkCommandBuffer)cmd pool:(VkCommandPool)pool {
    if (cmd == VK_NULL_HANDLE || pool == VK_NULL_HANDLE || !RDNA4R.ok) return;
    if (!RDNA4R.coreDev.vk.free_command_buffers) return;
    pthread_mutex_lock(&_poolMu);
    RDNA4R.coreDev.vk.free_command_buffers(RDNA4R.dev, pool, 1u, &cmd);
    pthread_mutex_unlock(&_poolMu);
}

- (void)addResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    pthread_mutex_lock(&_resMu);
    if (![_residencySets containsObject:(RDNA4ResidencySet *)residencySet])
        [_residencySets addObject:(RDNA4ResidencySet *)residencySet];
    pthread_mutex_unlock(&_resMu);
}

- (void)addResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self addResidencySet:residencySets[i]];
}

- (void)removeResidencySet:(id<MTLResidencySet>)residencySet {
    if (![residencySet isKindOfClass:RDNA4ResidencySet.class]) return;
    pthread_mutex_lock(&_resMu);
    [_residencySets removeObject:(RDNA4ResidencySet *)residencySet];
    pthread_mutex_unlock(&_resMu);
}

- (void)removeResidencySets:(const id<MTLResidencySet> *)residencySets count:(NSUInteger)count {
    for (NSUInteger i = 0; i < count; ++i) [self removeResidencySet:residencySets[i]];
}

- (NSArray<RDNA4ResidencySnapshot *> *)rdna4ResidencySnapshots {
    pthread_mutex_lock(&_resMu);
    NSMutableArray<RDNA4ResidencySnapshot *> *out = [NSMutableArray arrayWithCapacity:_residencySets.count];
    for (RDNA4ResidencySet *rs in _residencySets) {
        RDNA4ResidencySnapshot *snap = [rs rdna4Snapshot];
        if (snap) [out addObject:snap];
    }
    pthread_mutex_unlock(&_resMu);
    return out;
}

- (id<MTLCommandBuffer>)commandBuffer {
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    (void)desc;
    return [self commandBuffer];
}

@end
