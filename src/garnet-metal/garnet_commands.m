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

static const void *const kRDNA4EventTimelineKey = &kRDNA4EventTimelineKey;

@interface RDNA4EventTimelineBox : NSObject {
@public
    uint32_t _handle;
}
@end

@implementation RDNA4EventTimelineBox
- (void)dealloc {
    if (_handle != 0u && RDNA4R.timelineSync.capable) {
        (void)gm_timeline_destroy(&RDNA4R.timelineSync, _handle);
    }
}
@end

static uint32_t rdna4_event_ensure_timeline_handle(id ev) {
    if (!ev || !RDNA4R.timelineSync.capable) return 0u;
    @synchronized (ev) {
        RDNA4EventTimelineBox *box = objc_getAssociatedObject(ev, kRDNA4EventTimelineKey);
        if (box) return box->_handle;
        uint64_t cur = rdna4_event_is_shared(ev) ? [(id<MTLSharedEvent>)ev signaledValue] : 0ull;
        uint32_t h = 0u;
        if (!gm_timeline_create(&RDNA4R.timelineSync, cur, true, &h) || h == 0u) return 0u;
        box = [RDNA4EventTimelineBox new];
        box->_handle = h;
        objc_setAssociatedObject(ev, kRDNA4EventTimelineKey, box, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        return h;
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
    _eventExecQueue = dispatch_queue_create("org.garnet.metal.event-exec", DISPATCH_QUEUE_SERIAL);
    pthread_mutex_init(&_resMu, NULL);
    pthread_mutex_init(&_poolMu, NULL);
    (void)[self rdna4EnsureQueueReady];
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
    }
}

- (VkCommandBuffer)rdna4AllocCmdFromPool:(VkCommandPool *)outPool {
    if (outPool) *outPool = VK_NULL_HANDLE;
    if (![self rdna4EnsureQueueReady] || !RDNA4R.coreDev.vk.allocate_command_buffers)
        return VK_NULL_HANDLE;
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
    (void)[self rdna4EnsureQueueReady];
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:YES];
}

- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences {
    (void)[self rdna4EnsureQueueReady];
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:NO];
}

- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    (void)[self rdna4EnsureQueueReady];
    BOOL retained = (desc && [desc respondsToSelector:@selector(retainedReferences)]) ? desc.retainedReferences : YES;
    return (id<MTLCommandBuffer>)[[RDNA4CommandBuffer alloc] initWithQueue:self retainedReferences:retained];
}

@end
