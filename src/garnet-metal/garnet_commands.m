/*
 * garnet_commands.m - Production RDNA4CommandQueue, RDNA4CommandSegment,
 * RDNA4TimelineWaitEntry, and cross-queue fence/event synchronization helpers
 * over core/gm_command_sched.
 */
#include "garnet_metal_internal.h"
#include "garnet_commands_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_resources_internal.h"
#include <time.h>

static pthread_mutex_t g_dpPoolMu = PTHREAD_MUTEX_INITIALIZER;
static garnet_vkpool_t g_dpPool = { .cap = 32u };
static pthread_mutex_t g_fencePoolMu = PTHREAD_MUTEX_INITIALIZER;
static garnet_vkpool_t g_fencePool = { .cap = GARNET_VKPOOL_FENCE_CAP };

static VkDescriptorPool gm_dp_create_raw(void) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_pool) return VK_NULL_HANDLE;
    VkDescriptorPoolSize sizes[10] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 512u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 128u },
        { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 512u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 128u },
        { VK_DESCRIPTOR_TYPE_SAMPLER, 128u },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 128u },
        { VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER, 64u },
        { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT, 32u },
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, 32u },
    };
    const uint32_t sizeCount = RDNA4R.accelStruct ? 10u : 9u;
    VkDescriptorPoolCreateInfo ci = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 256u,
        .poolSizeCount = sizeCount,
        .pPoolSizes = sizes,
    };
    VkDescriptorPool p = VK_NULL_HANDLE;
    if (RDNA4R.coreDev.vk.create_descriptor_pool(RDNA4R.dev, &ci, NULL, &p) != VK_SUCCESS)
        return VK_NULL_HANDLE;
    return p;
}

GARNET_INTERNAL VkDescriptorPool rdna4_dp_take(void) {
    if (!RDNA4R.ok) return VK_NULL_HANDLE;
    pthread_mutex_lock(&g_dpPoolMu);
    VkDescriptorPool dp = (VkDescriptorPool)(uintptr_t)garnet_vkpool_pop(&g_dpPool);
    pthread_mutex_unlock(&g_dpPoolMu);
    if (dp != VK_NULL_HANDLE) return dp;
    return gm_dp_create_raw();
}

GARNET_INTERNAL void rdna4_dp_give(VkDescriptorPool dp) {
    if (dp == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!gm_vk_is_quarantined(&RDNA4R.coreDev) && vk->reset_descriptor_pool &&
        vk->reset_descriptor_pool(RDNA4R.dev, dp, 0u) == VK_SUCCESS) {
        pthread_mutex_lock(&g_dpPoolMu);
        int kept = garnet_vkpool_push(&g_dpPool, (uint64_t)(uintptr_t)dp);
        pthread_mutex_unlock(&g_dpPoolMu);
        if (kept) return;
    }
    if (vk->destroy_descriptor_pool) {
        vk->destroy_descriptor_pool(RDNA4R.dev, dp, NULL);
    }
}

GARNET_INTERNAL void rdna4_dp_prewarm(unsigned depth) {
    if (!RDNA4R.ok || !RDNA4R.coreDev.vk.create_descriptor_pool) return;
    if (depth == 0u) depth = 1u;
    if (depth > 8u) depth = 8u;
    for (unsigned i = 0u; i < depth; ++i) {
        VkDescriptorPool dp = gm_dp_create_raw();
        if (dp != VK_NULL_HANDLE) {
            rdna4_dp_give(dp);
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
    pthread_mutex_lock(&g_fencePoolMu);
    VkFence cached = (VkFence)(uintptr_t)garnet_vkpool_pop(&g_fencePool);
    pthread_mutex_unlock(&g_fencePoolMu);
    if (cached != VK_NULL_HANDLE) {
        *out = cached;
        return VK_SUCCESS;
    }
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    return RDNA4R.coreDev.vk.create_fence(RDNA4R.dev, &fci, NULL, out);
}

GARNET_INTERNAL void rdna4_fence_give(VkFence f) {
    if (f == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!gm_vk_is_quarantined(&RDNA4R.coreDev) && vk->reset_fences &&
        vk->reset_fences(RDNA4R.dev, 1u, &f) == VK_SUCCESS) {
        pthread_mutex_lock(&g_fencePoolMu);
        int kept = garnet_vkpool_push(&g_fencePool, (uint64_t)(uintptr_t)f);
        pthread_mutex_unlock(&g_fencePoolMu);
        if (kept) return;
    }
    if (vk->destroy_fence) {
        vk->destroy_fence(RDNA4R.dev, f, NULL);
    }
}

GARNET_INTERNAL BOOL rdna4_fence_wait_serial(uint64_t serial, uint64_t timeoutNs) {
    if (!serial) return YES;
    uint64_t start = rdna4_now();
    for (;;) {
        rdna4_mem_zero_poll();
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

static const void *const kRDNA4EventTimelineKey = &kRDNA4EventTimelineKey;

@interface RDNA4EventTimelineBox : NSObject {
@public
    uint32_t _handle;
    VkSemaphore _vkSem;
}
@end

@implementation RDNA4EventTimelineBox
- (void)dealloc {
    if (_handle != 0u && RDNA4R.timelineSync.capable) {
        (void)gm_timeline_destroy(&RDNA4R.timelineSync, _handle);
    }
    if (_vkSem != VK_NULL_HANDLE && RDNA4R.ok && RDNA4R.coreDev.vk.destroy_semaphore) {
        RDNA4R.coreDev.vk.destroy_semaphore(RDNA4R.dev, _vkSem, NULL);
        _vkSem = VK_NULL_HANDLE;
    }
}
@end

static uint32_t rdna4_event_ensure_timeline_handle(id ev) {
    if (!ev || !RDNA4R.timelineSync.capable) return 0u;
    @synchronized (ev) {
        RDNA4EventTimelineBox *box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
        if (box && box->_handle != 0u) return box->_handle;
        uint64_t cur = rdna4_event_is_shared(ev) ? [(id<MTLSharedEvent>)ev signaledValue] : 0ull;
        uint32_t h = 0u;
        if (!gm_timeline_create(&RDNA4R.timelineSync, cur, true, &h) || h == 0u) return 0u;
        if (!box) {
            box = [RDNA4EventTimelineBox new];
            objc_setAssociatedObject(ev, kRDNA4EventTimelineKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        box->_handle = h;
        return h;
    }
}

/* Returns a GPU-only Vulkan timeline semaphore backing a plain MTLEvent so
 * intra-CB and cross-queue MTLEvent chains execute purely on the GPU timeline. */
GARNET_INTERNAL VkSemaphore rdna4_event_vk_timeline(id ev) {
    if (!ev || rdna4_event_is_shared(ev)) return VK_NULL_HANDLE;
    if (!RDNA4R.ok || !RDNA4R.timelineSync.capable ||
        !RDNA4R.coreDev.feats.timeline_semaphore || !RDNA4R.coreDev.vk.create_semaphore) {
        return VK_NULL_HANDLE;
    }
    @synchronized (ev) {
        RDNA4EventTimelineBox *box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
        if (box && box->_vkSem != VK_NULL_HANDLE) return box->_vkSem;
        uint64_t cur = rdna4_event_value(ev);
        VkSemaphoreTypeCreateInfo tci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
            .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE,
            .initialValue = cur,
        };
        VkSemaphoreCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &tci,
        };
        VkSemaphore sem = VK_NULL_HANDLE;
        if (RDNA4R.coreDev.vk.create_semaphore(RDNA4R.dev, &sci, NULL, &sem) != VK_SUCCESS ||
            sem == VK_NULL_HANDLE) {
            return VK_NULL_HANDLE;
        }
        if (!box) {
            box = [RDNA4EventTimelineBox new];
            objc_setAssociatedObject(ev, kRDNA4EventTimelineKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        }
        box->_vkSem = sem;
        return sem;
    }
}

typedef struct {
    void            *sem_ref;
    _Atomic int      result_kr;
    _Atomic uint32_t refs;
} rdna4_tl_async_waiter_t;

static void rdna4_tl_async_waiter_release(rdna4_tl_async_waiter_t *w) {
    if (!w) return;
    if (atomic_fetch_sub_explicit(&w->refs, 1u, memory_order_acq_rel) == 1u) {
        if (w->sem_ref) {
            (void)CFBridgingRelease(w->sem_ref);
            w->sem_ref = NULL;
        }
        free(w);
    }
}

static void rdna4_tl_async_wake_cb(void *refcon, int kr, uint64_t val) {
    (void)val;
    rdna4_tl_async_waiter_t *w = (rdna4_tl_async_waiter_t *)refcon;
    if (!w) return;
    atomic_store_explicit(&w->result_kr, kr, memory_order_release);
    dispatch_semaphore_t sem = (__bridge dispatch_semaphore_t)w->sem_ref;
    if (sem) dispatch_semaphore_signal(sem);
    rdna4_tl_async_waiter_release(w);
}

static pthread_mutex_t rdna4_event_state_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  rdna4_event_state_cond = PTHREAD_COND_INITIALIZER;
static NSMapTable     *rdna4_plain_event_values = nil;
static NSMapTable     *rdna4_event_failures = nil;

static NSMapTable *rdna4_plain_event_map(void) {
    if (!rdna4_plain_event_values) {
        rdna4_plain_event_values = [NSMapTable
            mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                      valueOptions:NSPointerFunctionsStrongMemory];
    }
    return rdna4_plain_event_values;
}

static NSMapTable *rdna4_event_failure_map(void) {
    if (!rdna4_event_failures) {
        rdna4_event_failures = [NSMapTable
            mapTableWithKeyOptions:NSPointerFunctionsWeakMemory | NSPointerFunctionsObjectPointerPersonality
                      valueOptions:NSPointerFunctionsStrongMemory];
    }
    return rdna4_event_failures;
}

GARNET_INTERNAL void rdna4_schedule_kick(void) {
    pthread_mutex_lock(&rdna4_event_state_mu);
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);
}

GARNET_INTERNAL BOOL rdna4_event_is_shared(id ev) {
    return ev && ([ev conformsToProtocol:@protocol(MTLSharedEvent)] ||
                  ([ev respondsToSelector:@selector(signaledValue)] &&
                   [ev respondsToSelector:@selector(setSignaledValue:)]));
}

GARNET_INTERNAL uint64_t rdna4_event_value(id ev) {
    if (!ev) return 0ull;
    if (rdna4_event_is_shared(ev)) return [(id<MTLSharedEvent>)ev signaledValue];
    pthread_mutex_lock(&rdna4_event_state_mu);
    NSNumber *v = [rdna4_plain_event_map() objectForKey:ev];
    uint64_t out = v ? [v unsignedLongLongValue] : 0ull;
    pthread_mutex_unlock(&rdna4_event_state_mu);
    return out;
}

GARNET_INTERNAL void rdna4_event_set_value(id ev, uint64_t val) {
    if (!ev) return;
    if (rdna4_event_is_shared(ev)) {
        uint32_t h = rdna4_event_ensure_timeline_handle(ev);
        if (h != 0u) {
            (void)gm_timeline_signal(&RDNA4R.timelineSync, h, val, NULL);
        }
        [(id<MTLSharedEvent>)ev setSignaledValue:val];
    } else {
        pthread_mutex_lock(&rdna4_event_state_mu);
        NSMapTable *values = rdna4_plain_event_map();
        NSNumber *old = [values objectForKey:ev];
        if (!old || [old unsignedLongLongValue] < val) {
            [values setObject:@(val) forKey:ev];
        }
        pthread_cond_broadcast(&rdna4_event_state_cond);
        pthread_mutex_unlock(&rdna4_event_state_mu);
        if (RDNA4R.ok && RDNA4R.coreDev.vk.signal_semaphore && RDNA4R.coreDev.vk.get_semaphore_counter_value) {
            RDNA4EventTimelineBox *box = nil;
            @synchronized (ev) {
                box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
            }
            if (box && box->_vkSem != VK_NULL_HANDLE) {
                uint64_t curVk = 0ull;
                if (RDNA4R.coreDev.vk.get_semaphore_counter_value(RDNA4R.dev, box->_vkSem, &curVk) == VK_SUCCESS &&
                    curVk < val) {
                    VkSemaphoreSignalInfo ssi = {
                        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                        .semaphore = box->_vkSem,
                        .value = val,
                    };
                    (void)RDNA4R.coreDev.vk.signal_semaphore(RDNA4R.dev, &ssi);
                }
            }
        }
        return;
    }
    rdna4_schedule_kick();
}

GARNET_INTERNAL int rdna4_event_wait_plain(id ev, uint64_t target, uint64_t timeoutNs) {
    if (!ev) return 1;
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    uint64_t addNs = timeoutNs ? timeoutNs : UINT64_C(5000000000);
    uint64_t totalNs = (uint64_t)deadline.tv_nsec + (addNs % UINT64_C(1000000000));
    deadline.tv_sec += (time_t)(addNs / UINT64_C(1000000000) + totalNs / UINT64_C(1000000000));
    deadline.tv_nsec = (long)(totalNs % UINT64_C(1000000000));

    pthread_mutex_lock(&rdna4_event_state_mu);
    for (;;) {
        NSNumber *cur = [rdna4_plain_event_map() objectForKey:ev];
        if (cur && [cur unsignedLongLongValue] >= target) {
            pthread_mutex_unlock(&rdna4_event_state_mu);
            return 1;
        }
        NSNumber *failed = rdna4_event_failures ? [rdna4_event_failures objectForKey:ev] : nil;
        if ((failed && [failed unsignedLongLongValue] >= target) ||
            gm_vk_is_quarantined(&RDNA4R.coreDev)) {
            pthread_mutex_unlock(&rdna4_event_state_mu);
            return -1;
        }
        int rc = pthread_cond_timedwait(&rdna4_event_state_cond, &rdna4_event_state_mu, &deadline);
        if (rc == ETIMEDOUT) {
            cur = [rdna4_plain_event_map() objectForKey:ev];
            int ok = (cur && [cur unsignedLongLongValue] >= target) ? 1 : 0;
            pthread_mutex_unlock(&rdna4_event_state_mu);
            return ok;
        }
    }
}

GARNET_INTERNAL gm_timeline_wait_rc_t rdna4_event_await_timeline(id ev, uint64_t target, uint64_t timeoutNs) {
    if (!rdna4_event_is_shared(ev)) return GM_TL_WAIT_FALLBACK;
    if ([(id<MTLSharedEvent>)ev signaledValue] >= target) return GM_TL_WAIT_SATISFIED;
    if (!RDNA4R.timelineSync.capable) return GM_TL_WAIT_FALLBACK;

    uint32_t h = rdna4_event_ensure_timeline_handle(ev);
    if (h == 0u) return GM_TL_WAIT_FALLBACK;

    /* Forward direct CPU-side MTLSharedEvent.signaledValue updates into the kernel timeline
     * so IRQ async waiters wake immediately without polling. */
    static dispatch_queue_t g_evBridgeQ = nil;
    static MTLSharedEventListener *g_evBridgeListener = nil;
    static dispatch_once_t evOnce;
    dispatch_once(&evOnce, ^{
        g_evBridgeQ = dispatch_queue_create("org.garnet.metal.event-bridge", DISPATCH_QUEUE_CONCURRENT);
        g_evBridgeListener = [[MTLSharedEventListener alloc] initWithDispatchQueue:g_evBridgeQ];
    });
    if (g_evBridgeListener) {
        [(id<MTLSharedEvent>)ev notifyListener:g_evBridgeListener atValue:target
                                         block:^(id<MTLSharedEvent> e, uint64_t v) {
            (void)e;
            (void)gm_timeline_signal(&RDNA4R.timelineSync, h, v >= target ? v : target, NULL);
            rdna4_schedule_kick();
        }];
    }

    if ([(id<MTLSharedEvent>)ev signaledValue] >= target) {
        (void)gm_timeline_signal(&RDNA4R.timelineSync, h, target, NULL);
        return GM_TL_WAIT_SATISFIED;
    }

    if (RDNA4R.timelineSync.async_capable) {
        dispatch_semaphore_t sem = dispatch_semaphore_create(0);
        rdna4_tl_async_waiter_t *w = sem ? (rdna4_tl_async_waiter_t *)calloc(1u, sizeof(*w)) : NULL;
        if (w) {
            w->sem_ref = (void *)CFBridgingRetain(sem);
            atomic_init(&w->result_kr, 0);
            atomic_init(&w->refs, 2u); /* 1 for caller, 1 for Mach wake callback */
            gm_timeline_wait_rc_t arm = gm_timeline_wait_async(&RDNA4R.timelineSync, h, target,
                                                               rdna4_tl_async_wake_cb, w);
            if (arm == GM_TL_WAIT_SATISFIED) {
                rdna4_tl_async_waiter_release(w); /* callback will not fire */
                rdna4_tl_async_waiter_release(w);
                return GM_TL_WAIT_SATISFIED;
            }
            if (arm == GM_TL_WAIT_ARMED) {
                dispatch_time_t dt = (timeoutNs == UINT64_MAX)
                                         ? DISPATCH_TIME_FOREVER
                                         : dispatch_time(DISPATCH_TIME_NOW, (int64_t)timeoutNs);
                long timedOut = dispatch_semaphore_wait(sem, dt);
                int kr = atomic_load_explicit(&w->result_kr, memory_order_acquire);
                rdna4_tl_async_waiter_release(w);
                if (timedOut == 0) {
                    return ((uint32_t)kr == 0xe00002ebu) ? GM_TL_WAIT_POISONED : GM_TL_WAIT_SATISFIED;
                }
                return ([(id<MTLSharedEvent>)ev signaledValue] >= target)
                           ? GM_TL_WAIT_SATISFIED
                           : GM_TL_WAIT_TIMEOUT;
            }
            rdna4_tl_async_waiter_release(w); /* callback was not armed */
            rdna4_tl_async_waiter_release(w);
            if (arm == GM_TL_WAIT_POISONED) return GM_TL_WAIT_POISONED;
        }
    }

    return gm_timeline_wait_sync(&RDNA4R.timelineSync, h, target, timeoutNs, NULL);
}

GARNET_INTERNAL BOOL rdna4_event_failed(id ev, uint64_t val) {
    if (!ev) return NO;
    pthread_mutex_lock(&rdna4_event_state_mu);
    NSNumber *failed = rdna4_event_failures ? [rdna4_event_failures objectForKey:ev] : nil;
    BOOL mapFailed = (failed && [failed unsignedLongLongValue] >= val);
    pthread_mutex_unlock(&rdna4_event_state_mu);
    if (mapFailed) return YES;
    if ([ev respondsToSelector:@selector(rdna4Failed)]) {
        return ((BOOL (*)(id, SEL))objc_msgSend)(ev, @selector(rdna4Failed));
    }
    return NO;
}

GARNET_INTERNAL void rdna4_event_fail_signals(NSArray *unsignaled) {
    if (!unsignaled.count) return;
    NSError *err = rdna4_err(70, @"event signal producer failed");
    pthread_mutex_lock(&rdna4_event_state_mu);
    NSMapTable *failures = rdna4_event_failure_map();
    for (id item in unsignaled) {
        id ev = nil;
        uint64_t val = UINT64_MAX;
        if ([item isKindOfClass:[NSArray class]] && [(NSArray *)item count] >= 2) {
            ev = ((NSArray *)item)[0];
            val = [((NSArray *)item)[1] unsignedLongLongValue];
        } else if ([item isKindOfClass:[NSDictionary class]]) {
            ev = item[@"event"];
            if (item[@"value"]) val = [item[@"value"] unsignedLongLongValue];
        } else {
            ev = item;
        }
        if (!ev) continue;
        NSNumber *old = [failures objectForKey:ev];
        if (!old || [old unsignedLongLongValue] < val) {
            [failures setObject:@(val) forKey:ev];
        }
    }
    pthread_cond_broadcast(&rdna4_event_state_cond);
    pthread_mutex_unlock(&rdna4_event_state_mu);

    for (id item in unsignaled) {
        id ev = [item isKindOfClass:[NSDictionary class]] ? item[@"event"] :
                ([item isKindOfClass:[NSArray class]] && [(NSArray *)item count] > 0) ? ((NSArray *)item)[0] : item;
        if (ev && [ev respondsToSelector:@selector(rdna4FailWithError:)]) {
            ((void (*)(id, SEL, id))objc_msgSend)(ev, @selector(rdna4FailWithError:), err);
        }
    }
}

@implementation RDNA4CommandSegment
- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    waits = [NSMutableArray array];
    signals = [NSMutableArray array];
    return self;
}
@end

@implementation RDNA4TimelineWaitEntry
@end

@implementation RDNA4CommandQueue

+ (void)load {
    const char *n[] = { "MTLCommandQueue", "MTLCommandQueueSPI" };
    rdna4_add_protocols(self, n, 2u, "RDNA4CommandQueue");
}

- (instancetype)initWithDevice:(id)dev {
    return [self initWithDevice:dev descriptor:nil error:NULL];
}

- (instancetype)initWithDevice:(id)dev descriptor:(id)desc error:(NSError **)err {
    Class qdCls = NSClassFromString(@"MTLCommandQueueDescriptor");
    id qd = desc ? [desc copy] : (qdCls ? [qdCls new] : nil);
    if (qd) {
        if ([[qd valueForKey:@"maxCommandBufferCount"] unsignedIntegerValue] == 0u) {
            [qd setValue:@64 forKey:@"maxCommandBufferCount"];
        }
        if (!desc && [qd respondsToSelector:NSSelectorFromString(@"setCommitSynchronously:")] &&
            access("/private/tmp/garnet-async-commit", F_OK) != 0) {
            [qd setValue:@YES forKey:@"commitSynchronously"];
        }
        self = [super initWithDevice:dev descriptor:qd];
    } else {
        self = [super initWithDevice:dev];
    }
    if (!self) {
        if (err) *err = rdna4_err(50, @"_MTLCommandQueue designated init returned nil");
        return nil;
    }
    _dev = dev;
    _gpuPriority = 2u; /* MTLGPUPriorityNormal */
    _bgPriority = 4u;  /* MTLGPUPriorityLow */
    _residencySets = [NSMutableArray array];
    _tlWaiters = [NSMutableArray array];
    garnet_vkpool_init(&_cmdPool, GARNET_VKPOOL_CMD_CAP);
    garnet_vkpool_init(&_computeCmdPool, GARNET_VKPOOL_CMD_CAP);
    atomic_init(&_orderLastWasCompute, 0);
    atomic_init(&_gfxSticky, 0);
    pthread_mutex_init(&_resMu, NULL);
    pthread_mutex_init(&_poolMu, NULL);
    pthread_mutex_init(&_commitMu, NULL);
    pthread_mutex_init(&_tlWaitMu, NULL);
    if (![self rdna4EnsureQueueReady]) {
        if (err) *err = rdna4_err(50, @"RADV Vulkan backend unavailable for command queue");
        return nil;
    }
    if (desc && [desc respondsToSelector:@selector(label)]) {
        id lbl = ((id (*)(id, SEL))objc_msgSend)(desc, @selector(label));
        if ([lbl isKindOfClass:NSString.class]) _lbl = [(NSString *)lbl copy];
    }
    return self;
}

- (BOOL)rdna4EnsureQueueReady {
    if (!RDNA4R.ok) (void)rdna4_radv_open(NULL);
    if (!RDNA4R.ok) return NO;
    BOOL doPrewarm = NO;
    pthread_mutex_lock(&_poolMu);
    if (!_schedReady) {
        bool forceSerial = (access(GM_SERIAL_QUEUE_KILL, F_OK) == 0);
        gm_cmd_sched_init(&_sched, &RDNA4R.coreDev, &RDNA4R.managedMgr, &RDNA4P.core, forceSerial);
        if (_sched.gfx_tl_khandle != 0u && _sched.gfx_timeline != VK_NULL_HANDLE) {
            rdna4_pm4_register_timeline_sem(_sched.gfx_tl_khandle, _sched.gfx_timeline);
        }
        if (_sched.compute_tl_khandle != 0u && _sched.compute_timeline != VK_NULL_HANDLE) {
            rdna4_pm4_register_timeline_sem(_sched.compute_tl_khandle, _sched.compute_timeline);
        }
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
        _schedReady = YES;
        doPrewarm = rdna4_is_ws();
    }
    pthread_mutex_unlock(&_poolMu);
    if (doPrewarm) rdna4_dp_prewarm(2u);
    return YES;
}

- (instancetype)initWithDevice:(id)dev descriptor:(id)desc {
    return [self initWithDevice:dev descriptor:desc error:NULL];
}

- (void)dealloc {
    BOOL destroySched = NO;
    pthread_mutex_lock(&_poolMu);
    garnet_vkpool_drain(&_cmdPool, NULL, GARNET_VKPOOL_CMD_CAP);
    garnet_vkpool_drain(&_computeCmdPool, NULL, GARNET_VKPOOL_CMD_CAP);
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
    destroySched = _schedReady;
    _schedReady = NO;
    pthread_mutex_unlock(&_poolMu);
    if (destroySched) {
        (void)rdna4_pm4_reclaim_ib_ring_timelines();
        if (_sched.gfx_tl_khandle != 0u) rdna4_pm4_unregister_timeline_sem(_sched.gfx_tl_khandle);
        if (_sched.compute_tl_khandle != 0u) rdna4_pm4_unregister_timeline_sem(_sched.compute_tl_khandle);
        gm_cmd_sched_destroy(&_sched);
    }
    pthread_mutex_destroy(&_tlWaitMu);
    pthread_mutex_destroy(&_commitMu);
    pthread_mutex_destroy(&_poolMu);
    pthread_mutex_destroy(&_resMu);
}

- (id)device { return _dev; }
- (NSString *)label { return _lbl; }
- (void)setLabel:(NSString *)l { _lbl = [l copy]; }
- (void)insertDebugCaptureBoundary {}

/* ---- MTLCommandQueueSPI priority, queue, and lifecycle selectors ---- */
- (BOOL)setGPUPriority:(NSUInteger)priority {
    return [self setGPUPriority:priority offset:0];
}

- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    _gpuPriority = priority;
    _gpuPriorityOffset = offset;
    return YES;
}

- (NSUInteger)getGPUPriority { return _gpuPriority; }

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority {
    return [self setBackgroundGPUPriority:priority offset:0];
}

- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset {
    _bgPriority = priority;
    _bgPriorityOffset = offset;
    return YES;
}

- (NSUInteger)getBackgroundGPUPriority { return _bgPriority; }

- (BOOL)_setGPUPriority:(NSUInteger)priority backgroundPriority:(NSUInteger)bgPriority {
    _gpuPriority = priority;
    _bgPriority = bgPriority;
    return YES;
}

- (void)setCompletionQueue:(dispatch_queue_t)queue { _completionQueue = queue; }
- (void)setSubmissionQueue:(dispatch_queue_t)queue { _submissionQueue = queue; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)e { _profilingEnabled = e; }

- (void)submitCommandBuffers:(const id<MTLCommandBuffer> *)cbs count:(NSUInteger)count {
    if (!cbs) return;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([cbs[i] isKindOfClass:RDNA4CommandBuffer.class]) {
            [(RDNA4CommandBuffer *)cbs[i] commit];
        }
    }
}

- (void)completeCommandBuffers:(const id<MTLCommandBuffer> *)cbs count:(NSUInteger)count {
    if (!cbs) return;
    for (NSUInteger i = 0; i < count; ++i) {
        if ([cbs[i] isKindOfClass:RDNA4CommandBuffer.class]) {
            [(RDNA4CommandBuffer *)cbs[i] waitUntilCompleted];
        }
    }
}

- (void)finish {
    if (RDNA4R.ok && RDNA4R.coreDev.vk.queue_wait_idle) {
        rdna4_qlock();
        RDNA4R.coreDev.vk.queue_wait_idle(RDNA4R.q);
        rdna4_qunlock();
        if (RDNA4R.asyncComputeOn && RDNA4R.coreDev.compute_q != VK_NULL_HANDLE) {
            rdna4_compute_qlock();
            RDNA4R.coreDev.vk.queue_wait_idle(RDNA4R.coreDev.compute_q);
            rdna4_compute_qunlock();
        }
    }
}

- (BOOL)rdna4QueuePrefersGfx {
    return atomic_load_explicit(&_gfxSticky, memory_order_acquire) != 0;
}

- (void)rdna4MarkQueueUsedGfx {
    atomic_store_explicit(&_gfxSticky, 1, memory_order_release);
}

- (BOOL)rdna4OrderLastWasCompute {
    return atomic_load_explicit(&_orderLastWasCompute, memory_order_acquire) != 0;
}

- (void)rdna4NoteQueueSubmittedCompute:(BOOL)isCompute {
    atomic_store_explicit(&_orderLastWasCompute, isCompute ? 1 : 0, memory_order_release);
}

- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool compute:(BOOL)isCompute {
    if (outPool) *outPool = VK_NULL_HANDLE;
    if (![self rdna4EnsureQueueReady] || !RDNA4R.coreDev.vk.allocate_command_buffers)
        return VK_NULL_HANDLE;
    pthread_mutex_lock(&_poolMu);
    VkCommandPool pool = VK_NULL_HANDLE;
    garnet_vkpool_t *cache = NULL;
    if (isCompute && _compPool != VK_NULL_HANDLE) {
        pool = _compPool;
        cache = &_computeCmdPool;
    } else {
        pool = (_gfxPool != VK_NULL_HANDLE) ? _gfxPool : RDNA4R.opool;
        cache = (_gfxPool != VK_NULL_HANDLE) ? &_cmdPool : NULL;
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (cache) {
        cmd = (VkCommandBuffer)(uintptr_t)garnet_vkpool_pop(cache);
    }
    if (cmd == VK_NULL_HANDLE && pool != VK_NULL_HANDLE) {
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

- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool {
    return [self rdna4AllocCmdFromPool:outPool compute:NO];
}

- (void)rdna4FreeCmd:(VkCommandBuffer)cmd pool:(VkCommandPool)pool {
    if (cmd == VK_NULL_HANDLE || pool == VK_NULL_HANDLE || !RDNA4R.ok) return;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    pthread_mutex_lock(&_poolMu);
    garnet_vkpool_t *cache = (pool == _compPool && _compPool != VK_NULL_HANDLE)
        ? &_computeCmdPool
        : ((pool == _gfxPool && _gfxPool != VK_NULL_HANDLE) ? &_cmdPool : NULL);
    if (cache && !gm_vk_is_quarantined(&RDNA4R.coreDev) && vk->reset_command_buffer &&
        vk->reset_command_buffer(cmd, 0u) == VK_SUCCESS) {
        if (garnet_vkpool_push(cache, (uint64_t)(uintptr_t)cmd)) {
            pthread_mutex_unlock(&_poolMu);
            return;
        }
    }
    if (vk->free_command_buffers) {
        vk->free_command_buffers(RDNA4R.dev, pool, 1u, &cmd);
    }
    pthread_mutex_unlock(&_poolMu);
}

static dispatch_queue_t gm_tl_waiter_dispatch_queue(void) {
    static dispatch_queue_t g_tlWaitQ = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = rdna4_is_ws()
            ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INTERACTIVE, 0)
            : DISPATCH_QUEUE_CONCURRENT;
        g_tlWaitQ = dispatch_queue_create("org.garnet.metal.tl-waiter", attr);
    });
    return g_tlWaitQ;
}

GARNET_INTERNAL dispatch_queue_t gm_cb_retire_dispatch_queue(void) {
    static dispatch_queue_t g_tlRetireQ = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_queue_attr_t attr = rdna4_is_ws()
            ? dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0)
            : DISPATCH_QUEUE_SERIAL;
        g_tlRetireQ = dispatch_queue_create("org.garnet.metal.cb-retire", attr);
    });
    return g_tlRetireQ;
}

static pthread_once_t g_noTlBatchOnce = PTHREAD_ONCE_INIT;
static BOOL           g_noTlBatchCached = NO;
static void gm_init_no_tl_batch(void) {
    const char *noBatch = getenv("GARNET_NO_TIMELINE_BATCH");
    g_noTlBatchCached = (noBatch && noBatch[0] == '1' && noBatch[1] == '\0') ? YES : NO;
}

- (void)rdna4EnqueueTimelineRetire:(RDNA4CommandBuffer *)cb signalVal:(uint64_t)sigVal isCompute:(BOOL)isCompute {
    if (!cb) return;
    pthread_once(&g_noTlBatchOnce, gm_init_no_tl_batch);
    const BOOL batchDisabled = g_noTlBatchCached;
    VkSemaphore sem = isCompute ? _sched.compute_timeline : _sched.gfx_timeline;
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (batchDisabled || !RDNA4R.ok || sigVal == 0ull || sem == VK_NULL_HANDLE ||
        !vk->wait_semaphores || !vk->get_semaphore_counter_value) {
        dispatch_queue_t retireQ = gm_cb_retire_dispatch_queue();
        dispatch_async(retireQ, ^{
            [cb rdna4RetireCompletedOnQueue:retireQ];
        });
        return;
    }

    RDNA4TimelineWaitEntry *entry = [RDNA4TimelineWaitEntry new];
    entry->_sem = sem;
    entry->_val = sigVal;
    entry->_cb = cb;
    entry->_isCompute = isCompute;

    BOOL startWaiter = NO;
    dispatch_queue_t compQ = gm_cb_retire_dispatch_queue();
    pthread_mutex_lock(&_tlWaitMu);
    /* Append in strict Metal commit order across GFX + async compute so completion
     * handlers and FIFO retirement never overtake an earlier CB on the other queue. */
    [_tlWaiters addObject:entry];
    if (!_tlWaiterActive) {
        _tlWaiterActive = YES;
        startWaiter = YES;
    }
    pthread_mutex_unlock(&_tlWaitMu);
    if (!startWaiter) return;

    dispatch_async(gm_tl_waiter_dispatch_queue(), ^{
        for (;;) {
            @autoreleasepool {
                VkSemaphore headSem = VK_NULL_HANDLE;
                uint64_t headVal = 0ull;
                pthread_mutex_lock(&self->_tlWaitMu);
                if (self->_tlWaiters.count == 0u) {
                    self->_tlWaiterActive = NO;
                    pthread_mutex_unlock(&self->_tlWaitMu);
                    break;
                }
                RDNA4TimelineWaitEntry *head = self->_tlWaiters[0];
                headSem = head->_sem;
                headVal = head->_val;
                pthread_mutex_unlock(&self->_tlWaitMu);

                VkResult r = VK_SUCCESS;
                uint64_t curVal = 0ull;
                if (gm_vk_is_quarantined(&RDNA4R.coreDev)) {
                    r = VK_ERROR_DEVICE_LOST;
                } else {
                    VkResult cr = vk->get_semaphore_counter_value(RDNA4R.dev, headSem, &curVal);
                    if (cr == VK_ERROR_DEVICE_LOST) {
                        rdna4_quarantine(self, cr);
                        r = cr;
                    } else if (cr != VK_SUCCESS || curVal < headVal) {
                        VkSemaphoreWaitInfo wi = {
                            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                            .semaphoreCount = 1u,
                            .pSemaphores = &headSem,
                            .pValues = &headVal,
                        };
                        r = vk->wait_semaphores(RDNA4R.dev, &wi, UINT64_C(10000000000));
                        if (r == VK_ERROR_DEVICE_LOST) {
                            rdna4_quarantine(self, r);
                        } else if (r == VK_SUCCESS || r == VK_TIMEOUT) {
                            uint64_t afterVal = 0ull;
                            if (vk->get_semaphore_counter_value(RDNA4R.dev, headSem, &afterVal) == VK_SUCCESS &&
                                afterVal > curVal) {
                                curVal = afterVal;
                            }
                            if (r == VK_SUCCESS && headVal > curVal) curVal = headVal;
                        }
                    }
                }

                NSMutableArray<RDNA4TimelineWaitEntry *> *ready = [NSMutableArray array];
                const int waitInt = (r == VK_SUCCESS) ? 0 : (int)r;
                const int isTimeout = (r == VK_TIMEOUT) ? 1 : 0;
                pthread_mutex_lock(&self->_tlWaitMu);
                while (self->_tlWaiters.count > 0u) {
                    RDNA4TimelineWaitEntry *e = self->_tlWaiters[0];
                    if (e->_sem != headSem) {
                        if (waitInt != 0 && !isTimeout) {
                            /* Hard error / device lost: drain queued waiters so callers never hang. */
                            [ready addObject:e];
                            [self->_tlWaiters removeObjectAtIndex:0u];
                            continue;
                        }
                        break;
                    }
                    int act = garnet_qp_tl_entry_action(waitInt, isTimeout, headVal, curVal, e->_val);
                    if (act == 1 || act == 2) {
                        [ready addObject:e];
                        [self->_tlWaiters removeObjectAtIndex:0u];
                    } else {
                        break;
                    }
                }
                pthread_mutex_unlock(&self->_tlWaitMu);

                if (ready.count > 0u) {
                    dispatch_async(compQ, ^{
                        for (RDNA4TimelineWaitEntry *e in ready) {
                            [e->_cb rdna4RetireCompletedOnQueue:compQ];
                        }
                    });
                }
            }
        }
    });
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
    if (![self rdna4EnsureQueueReady]) return nil;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:YES];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    if (![self rdna4EnsureQueueReady]) return nil;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:NO];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    if (![self rdna4EnsureQueueReady]) return nil;
    BOOL retained = (desc && [desc respondsToSelector:@selector(retainedReferences)]) ? desc.retainedReferences : YES;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:retained];
}

@end
