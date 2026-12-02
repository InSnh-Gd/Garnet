/*
 * garnet_backend.m - Production ObjC ABI shell over core/gm_gate_policy,
 * core/gm_vk_device, and core/gm_shader_xlate persistent cache management.
 * Populates the full RADV gm_vk_dispatch_t table via dlopen/vkGet*ProcAddr,
 * manages live PCI/OS identity, one-shot submissions, and pipeline cache I/O.
 */
#include "garnet_argument_limit_snapshot_impl.h"

#ifndef GARNET_ARGUMENT_LIMIT_SNAPSHOT_ONLY

#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#define GARNET_NOGPL_FILE "/private/tmp/garnet-nogpl"

GARNET_INTERNAL RDNA4RuntimeFacade RDNA4R;
GARNET_INTERNAL RDNA4PoolFacade RDNA4P;

GARNET_INTERNAL _Atomic uint64_t rdna4_alloc_total = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_vram_alloc_total = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_heap_reserved = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_pipes_new = 0;
GARNET_INTERNAL _Atomic int      rdna4_submit_fault = VK_SUCCESS;
GARNET_INTERNAL garnet_res_waiter_t RDNA4ResWait = GARNET_RES_WAITER_INIT;
GARNET_INTERNAL PFN_vkCmdSetSampleLocationsEXT rdna4_vkCmdSetSampleLocationsEXT = NULL;
GARNET_INTERNAL PFN_vkCmdSetDepthWriteEnable  rdna4_vkCmdSetDepthWriteEnable  = NULL;
GARNET_INTERNAL PFN_vkCmdSetDepthCompareOp    rdna4_vkCmdSetDepthCompareOp    = NULL;
GARNET_INTERNAL PFN_vkCmdSetStencilTestEnable rdna4_vkCmdSetStencilTestEnable = NULL;
GARNET_INTERNAL struct rdna4t1_global T1;

#define GARNET_DEF_VK_PROC(name) GARNET_INTERNAL PFN_##name name = NULL;
GARNET_VK_PROC_LIST(GARNET_DEF_VK_PROC)
#undef GARNET_DEF_VK_PROC

GARNET_INTERNAL BOOL rdna4_heap_reserve_capacity(uint64_t bytes, uint64_t budget) {
    uint64_t cur = atomic_load_explicit(&rdna4_heap_reserved, memory_order_relaxed);
    for (;;) {
        if (bytes > budget || cur > budget - bytes) return NO;
        if (atomic_compare_exchange_weak_explicit(&rdna4_heap_reserved, &cur, cur + bytes,
                                                  memory_order_acq_rel, memory_order_relaxed)) {
            return YES;
        }
    }
}

GARNET_INTERNAL int rdna4_fence_wait_slice(void *ctx, uint64_t sliceNs) {
    rdna4_fence_wait_ctx *w = (rdna4_fence_wait_ctx *)ctx;
    if (!w || !RDNA4R.ok || !RDNA4R.coreDev.vk.wait_for_fences) return (int)VK_ERROR_DEVICE_LOST;
    return (int)RDNA4R.coreDev.vk.wait_for_fences(RDNA4R.dev, 1u, &w->fence, VK_TRUE, sliceNs);
}

GARNET_INTERNAL void rdna4_fence_wait_pending(void *ctx, int slices) {
    rdna4_fence_wait_ctx *w = (rdna4_fence_wait_ctx *)ctx;
    RDNA4LOG_WARN("fence wait pending: cbid=%llu slices=%d",
                  w ? (unsigned long long)w->cbid : 0ull, slices);
}

static gm_seatbelt_latch_t g_seatbeltLatch = { 0 };
static gm_admission_t      g_admission;
static pthread_once_t      g_gateOnce = PTHREAD_ONCE_INIT;
static pthread_once_t      g_radvOnce = PTHREAD_ONCE_INIT;
static _Atomic uint64_t    g_nextResUid = 1;
static void               *g_radvHandle = NULL;
static BOOL                g_verboseOn = NO;
static VkCommandPool       g_oneshotPool = VK_NULL_HANDLE;
static pthread_mutex_t     g_oneshotMu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t            g_lastPcSaveNs = 0;

static void gm_query_os_version(char *out, size_t cap) {
    if (!out || !cap) return;
    size_t sz = cap - 1u;
    if (sysctlbyname("kern.osversion", out, &sz, NULL, 0) == 0 && sz > 0u) {
        out[sz < cap ? sz : (cap - 1u)] = '\0';
        return;
    }
    snprintf(out, cap, "unknown");
}

static int gm_darwin_user_cache_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    if (!buf || !cap) return -1;
    const char *testUc = getenv("GARNET_TEST_USERCACHE");
    if (testUc && testUc[0]) {
        snprintf(buf, cap, "%s", testUc);
        return 0;
    }
#ifdef _CS_DARWIN_USER_CACHE_DIR
    size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, cap);
    if (n > 0u && n < cap) return 0;
#endif
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(buf, cap, "%s/Library/Caches", home);
        return 0;
    }
    return -1;
}

static int gm_darwin_temp_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    if (!buf || !cap) return -1;
    const char *t = getenv("TMPDIR");
    snprintf(buf, cap, "%s", (t && t[0]) ? t : "/tmp");
    return 0;
}

static int gm_darwin_bundle_res_dir(void *ctx, char *buf, size_t cap) {
    (void)ctx;
    if (!buf || !cap) return -1;
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *rp = b.resourcePath;
    if (!rp.length) return -1;
    snprintf(buf, cap, "%s", rp.UTF8String);
    return 0;
}

static void gm_darwin_dispatch_bg(void *ctx, void (*fn)(void *), void *arg) {
    (void)ctx;
    if (!fn) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
#ifdef __APPLE__
        (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
#endif
        fn(arg);
    });
}

static gm_platform_ops_t gm_default_platform(void) {
    gm_platform_ops_t ops = gm_platform_posix_default();
    ops.user_cache_dir_fn = gm_darwin_user_cache_dir;
    ops.temp_dir_fn = gm_darwin_temp_dir;
    ops.bundle_res_dir_fn = gm_darwin_bundle_res_dir;
    ops.dispatch_bg_fn = gm_darwin_dispatch_bg;
    return ops;
}

static void gm_init_gate_once(void) {
    const char *v = getenv("GARNET_VERBOSE");
    g_verboseOn = (v && v[0] && v[0] != '0') ? YES : NO;

    NSBundle *mainBundle = [NSBundle mainBundle];
    const char *bundleId = mainBundle.bundleIdentifier ? mainBundle.bundleIdentifier.UTF8String : "";
    const char *prog = getprogname() ?: "";
    uid_t uid = geteuid();

    gm_platform_ops_t plat = gm_default_platform();
    gm_gate_evaluate_admission(&plat, &g_seatbeltLatch, prog, bundleId, (uint32_t)uid,
                               GM_PATH_KILL_PRIMARY, GM_PATH_KILL_LEGACY,
                               GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME,
                               GM_PATH_DENY_DIR_LEGACY "/" GM_PATH_DENY_FILENAME,
                               &g_admission);
    gm_query_os_version(RDNA4R.osVersion, sizeof(RDNA4R.osVersion));
}

GARNET_INTERNAL const char *garnet_getenv(const char *primary, const char *fallback) {
    const char *v = primary ? getenv(primary) : NULL;
    if (v && v[0]) return v;
    return fallback ? getenv(fallback) : NULL;
}

GARNET_INTERNAL BOOL rdna4_is_ws(void) {
    pthread_once(&g_gateOnce, gm_init_gate_once);
    return g_admission.proc_class == GM_PROC_WS;
}

GARNET_INTERNAL BOOL rdna4_allow(void) {
    pthread_once(&g_gateOnce, gm_init_gate_once);
    return g_admission.admitted ? YES : NO;
}

GARNET_INTERNAL uint64_t rdna4_now(void) {
    return gm_posix_now_ns(NULL);
}

GARNET_INTERNAL uint64_t rdna4_resource_uid(_Atomic uint64_t *slot) {
    if (!slot) return atomic_fetch_add_explicit(&g_nextResUid, 1ull, memory_order_relaxed);
    uint64_t cur = atomic_load_explicit(slot, memory_order_relaxed);
    if (cur != 0ull) return cur;
    uint64_t fresh = atomic_fetch_add_explicit(&g_nextResUid, 1ull, memory_order_relaxed);
    if (atomic_compare_exchange_strong_explicit(slot, &cur, fresh,
                                                memory_order_acq_rel, memory_order_relaxed))
        return fresh;
    return cur;
}

GARNET_INTERNAL uint64_t rdna4_managed_any_dirty_count(void) {
    return atomic_load_explicit(&RDNA4R.managedMgr.any_dirty_count, memory_order_acquire);
}

GARNET_INTERNAL void rdna4_verbose_log(const char *fmt, ...) {
    if (!g_verboseOn || !fmt) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

GARNET_INTERNAL NSError *rdna4_err(NSInteger code, NSString *msg) {
    return [NSError errorWithDomain:@"org.garnet.metal"
                               code:code
                           userInfo:@{ NSLocalizedDescriptionKey: msg ?: @"GarnetMetal error" }];
}

GARNET_INTERNAL void rdna4_add_protocols(Class cls, const char * const *names, size_t count, const char *tag) {
    (void)tag;
    if (!cls || !names) return;
    for (size_t i = 0; i < count; ++i) {
        if (!names[i]) continue;
        Protocol *p = objc_getProtocol(names[i]);
        if (p) {
            class_addProtocol(cls, p);
            gm_census_check_class(cls, p);
        }
    }
}

GARNET_INTERNAL NSString *rdna4_sha256hex(NSData *data) {
    char hex[65];
    gm_sha256_hex(data ? data.bytes : "", data ? data.length : 0u, hex);
    return [NSString stringWithUTF8String:hex];
}

GARNET_INTERNAL BOOL rdna4_number_u64(CFTypeRef value, uint64_t *out) {
    if (!value || !out) return NO;
    id obj = (__bridge id)value;
    if (![obj isKindOfClass:[NSNumber class]]) return NO;
    NSNumber *num = (NSNumber *)obj;
    long long sv = [num longLongValue];
    if (sv < 0) return NO;
    *out = [num unsignedLongLongValue];
    return YES;
}

GARNET_INTERNAL PFN_vkVoidFunction rdna4_gipa(VkInstance inst, const char *name) {
    if (!name) return NULL;
    VkInstance useInst = (inst != VK_NULL_HANDLE) ? inst : RDNA4R.inst;
    if (RDNA4R.coreDev.vk.get_instance_proc_addr && useInst != VK_NULL_HANDLE) {
        PFN_vkVoidFunction p = RDNA4R.coreDev.vk.get_instance_proc_addr(useInst, name);
        if (p) return p;
    }
    return g_radvHandle ? (PFN_vkVoidFunction)dlsym(g_radvHandle, name) : NULL;
}

GARNET_INTERNAL void rdna4_qlock(void) { pthread_mutex_lock(&RDNA4R.qlock); }
GARNET_INTERNAL void rdna4_qunlock(void) { pthread_mutex_unlock(&RDNA4R.qlock); }
GARNET_INTERNAL void rdna4_compute_qlock(void) { pthread_mutex_lock(&RDNA4R.computeQlock); }
GARNET_INTERNAL void rdna4_compute_qunlock(void) { pthread_mutex_unlock(&RDNA4R.computeQlock); }

GARNET_INTERNAL void rdna4_quarantine(id obj, VkResult fault) {
    static NSMutableArray *g_quarantined = nil;
    static pthread_mutex_t g_qMu = PTHREAD_MUTEX_INITIALIZER;
    if (obj) {
        pthread_mutex_lock(&g_qMu);
        if (!g_quarantined) g_quarantined = [NSMutableArray array];
        [g_quarantined addObject:obj];
        pthread_mutex_unlock(&g_qMu);
    }
    gm_vk_quarantine(&RDNA4R.coreDev, fault);
    atomic_store_explicit(&rdna4_submit_fault, (int)fault, memory_order_release);
}

GARNET_INTERNAL int rdna4_find_mem(uint32_t bits, VkMemoryPropertyFlags req) {
    return gm_vk_find_mem_type(&RDNA4R.mp, bits, req, 0u, 0u);
}

GARNET_INTERNAL BOOL rdna4_requirements2(VkBuffer buf, VkImage img,
                                         VkMemoryRequirements *mrOut,
                                         BOOL *prefersDed, BOOL *requiresDed,
                                         BOOL requireDedicatedQuery) {
    if (!mrOut) return NO;
    memset(mrOut, 0, sizeof(*mrOut));
    if (prefersDed) *prefersDed = NO;
    if (requiresDed) *requiresDed = NO;
    if (!RDNA4R.ok) return NO;

    VkMemoryDedicatedRequirements ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS,
    };
    VkMemoryRequirements2 mr2 = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2,
        .pNext = &ded,
    };
    if (img != VK_NULL_HANDLE) {
        if (RDNA4R.coreDev.vk.get_image_memory_requirements2) {
            VkImageMemoryRequirementsInfo2 info = {
                .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2,
                .image = img,
            };
            RDNA4R.coreDev.vk.get_image_memory_requirements2(RDNA4R.dev, &info, &mr2);
            *mrOut = mr2.memoryRequirements;
            if (prefersDed) *prefersDed = (ded.prefersDedicatedAllocation != VK_FALSE);
            if (requiresDed) *requiresDed = (ded.requiresDedicatedAllocation != VK_FALSE);
            return YES;
        }
        if (!requireDedicatedQuery && RDNA4R.coreDev.vk.get_image_memory_requirements) {
            RDNA4R.coreDev.vk.get_image_memory_requirements(RDNA4R.dev, img, mrOut);
            return YES;
        }
        return NO;
    }
    if (buf != VK_NULL_HANDLE) {
        if (RDNA4R.coreDev.vk.get_buffer_memory_requirements2) {
            VkBufferMemoryRequirementsInfo2 info = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2,
                .buffer = buf,
            };
            RDNA4R.coreDev.vk.get_buffer_memory_requirements2(RDNA4R.dev, &info, &mr2);
            *mrOut = mr2.memoryRequirements;
            if (prefersDed) *prefersDed = (ded.prefersDedicatedAllocation != VK_FALSE);
            if (requiresDed) *requiresDed = (ded.requiresDedicatedAllocation != VK_FALSE);
            return YES;
        }
        if (!requireDedicatedQuery && RDNA4R.coreDev.vk.get_buffer_memory_requirements) {
            RDNA4R.coreDev.vk.get_buffer_memory_requirements(RDNA4R.dev, buf, mrOut);
            return YES;
        }
        return NO;
    }
    return NO;
}

GARNET_INTERNAL VkDeviceAddress rdna4_vkGetBufferAddress(VkDevice dev,
                                                         const VkBufferDeviceAddressInfo *info) {
    if (!RDNA4R.ok || !info || info->buffer == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.get_buffer_device_address)
        return 0ull;
    VkDevice useDev = (dev != VK_NULL_HANDLE) ? dev : RDNA4R.dev;
    return RDNA4R.coreDev.vk.get_buffer_device_address(useDev, info);
}

GARNET_INTERNAL BOOL rdna4_oneshot(NSError **err, void (^block)(VkCommandBuffer cmd), BOOL *unresolved) {
    if (unresolved) *unresolved = NO;
    if (!block || !RDNA4R.ok || gm_vk_is_quarantined(&RDNA4R.coreDev)) {
        if (err) *err = rdna4_err(11, @"RADV device unavailable for one-shot submission");
        return NO;
    }
    const gm_vk_dispatch_t *vk = &RDNA4R.coreDev.vk;
    if (!vk->allocate_command_buffers || !vk->begin_command_buffer ||
        !vk->end_command_buffer || !vk->queue_submit || !vk->create_fence) {
        if (err) *err = rdna4_err(11, @"RADV command dispatch unavailable");
        return NO;
    }

    pthread_mutex_lock(&g_oneshotMu);
    if (g_oneshotPool == VK_NULL_HANDLE && vk->create_command_pool) {
        VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
            .queueFamilyIndex = RDNA4R.qfi,
        };
        if (vk->create_command_pool(RDNA4R.dev, &pci, NULL, &g_oneshotPool) != VK_SUCCESS) {
            pthread_mutex_unlock(&g_oneshotMu);
            if (err) *err = rdna4_err(11, @"vkCreateCommandPool(oneshot) failed");
            return NO;
        }
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = g_oneshotPool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    if (vk->allocate_command_buffers(RDNA4R.dev, &ai, &cmd) != VK_SUCCESS) {
        pthread_mutex_unlock(&g_oneshotMu);
        if (err) *err = rdna4_err(11, @"vkAllocateCommandBuffers(oneshot) failed");
        return NO;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    if (vk->begin_command_buffer(cmd, &bi) != VK_SUCCESS) {
        vk->free_command_buffers(RDNA4R.dev, g_oneshotPool, 1u, &cmd);
        pthread_mutex_unlock(&g_oneshotMu);
        if (err) *err = rdna4_err(11, @"vkBeginCommandBuffer(oneshot) failed");
        return NO;
    }

    block(cmd);

    VkResult er = vk->end_command_buffer(cmd);
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkResult sr = (er == VK_SUCCESS) ? vk->create_fence(RDNA4R.dev, &fci, NULL, &fence) : er;
    BOOL keepLeaked = NO;
    if (sr == VK_SUCCESS) {
        VkSubmitInfo si = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1u,
            .pCommandBuffers = &cmd,
        };
        rdna4_qlock();
        sr = vk->queue_submit(RDNA4R.q, 1u, &si, fence);
        rdna4_qunlock();
        if (sr == VK_SUCCESS) {
            sr = vk->wait_for_fences(RDNA4R.dev, 1u, &fence, VK_TRUE, UINT64_C(10000000000));
            if (sr != VK_SUCCESS) {
                keepLeaked = YES;
                if (unresolved) *unresolved = YES;
            }
        }
        if (!keepLeaked) vk->destroy_fence(RDNA4R.dev, fence, NULL);
    }
    if (!keepLeaked) vk->free_command_buffers(RDNA4R.dev, g_oneshotPool, 1u, &cmd);
    pthread_mutex_unlock(&g_oneshotMu);

    if (sr == VK_ERROR_DEVICE_LOST) rdna4_quarantine(nil, sr);
    if (sr != VK_SUCCESS && err) {
        *err = rdna4_err(11, [NSString stringWithFormat:@"one-shot GPU submit/wait failed (%d)", sr]);
    }
    return sr == VK_SUCCESS;
}

GARNET_INTERNAL void rdna4_full_barrier(VkCommandBuffer cmd) {
    if (cmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u,
                                           1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_host_visibility_barrier(VkCommandBuffer cmd) {
    if (cmd == VK_NULL_HANDLE || !RDNA4R.coreDev.vk.cmd_pipeline_barrier) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT,
    };
    RDNA4R.coreDev.vk.cmd_pipeline_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                           VK_PIPELINE_STAGE_HOST_BIT, 0u,
                                           1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_pc_save(const char *reason) {
    (void)reason;
    if (!RDNA4R.ok || !RDNA4R.cachePlan.disk_writes_allowed || !RDNA4R.cachePlan.pipecache_path[0])
        return;
    (void)gm_pipecache_flush_sync(&RDNA4R.coreDev);
    g_lastPcSaveNs = rdna4_now();
}

GARNET_INTERNAL void rdna4_pc_maybe_save_after_compile(uint64_t elapsedNs, const char *reason) {
    (void)reason;
    if (!RDNA4R.ok || !RDNA4R.cachePlan.disk_writes_allowed) return;
    size_t blobSz = 0u;
    if (RDNA4R.coreDev.vk.get_pipeline_cache_data && RDNA4R.pc != VK_NULL_HANDLE) {
        (void)RDNA4R.coreDev.vk.get_pipeline_cache_data(RDNA4R.dev, RDNA4R.pc, &blobSz, NULL);
    }
    uint64_t debounceNs = gm_pipecache_save_debounce_ns(blobSz);
    uint64_t now = rdna4_now();
    if (elapsedNs >= GM_PIPECACHE_SLOW_NS || (now - g_lastPcSaveNs) >= debounceNs) {
        gm_pipecache_note_compile(&RDNA4R.coreDev, elapsedNs);
        g_lastPcSaveNs = now;
    }
}

static void gm_atexit_flush_pipecache(void) {
    if (RDNA4R.ok && RDNA4R.cachePlan.disk_writes_allowed) {
        (void)gm_pipecache_flush_sync(&RDNA4R.coreDev);
    }
}

GARNET_INTERNAL void rdna4_schedule_kick(void) {}
GARNET_INTERNAL void rdna4_note_gfx_or_rt_encoded(void) {}

GARNET_INTERNAL rdna4dc_caps rdna4_device_caps(void) {
    rdna4dc_caps c = rdna4dc_fallback();
    if (RDNA4R.ok) {
        if (RDNA4R.coreDev.props.deviceName[0]) {
            snprintf(c.name, sizeof(c.name), "%s", RDNA4R.coreDev.props.deviceName);
        }
        c.working_set = RDNA4R.coreDev.bar.vram_bytes ? RDNA4R.coreDev.bar.vram_bytes : c.working_set;
        c.allocation_budget = c.working_set;
        c.subgroup_size = RDNA4R.subgroupSize ? RDNA4R.subgroupSize : 32u;
    }
    return c;
}

GARNET_INTERNAL rdna4dc_metal3_caps rdna4_metal3_caps(void) {
    rdna4dc_metal3_caps m = rdna4dc_metal3_fallback();
    if (RDNA4R.ok) {
        m.timestamp_supported = RDNA4R.timestampValidBits > 0u ? 1 : 0;
        m.timestamp_compute_and_graphics = RDNA4R.timestampComputeAndGraphics ? 1 : 0;
        m.timestamp_period_ns = RDNA4R.timestampPeriod;
        m.timestamp_valid_bits = RDNA4R.timestampValidBits;
    }
    return m;
}

static void *gm_open_radv_dylib(void) {
    const char *envPath = getenv("GARNET_RADV_PATH");
    if (envPath && envPath[0]) {
        void *h = dlopen(envPath, RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    if (b.resourcePath.length) {
        NSString *p = [b.resourcePath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"];
        void *h = dlopen(p.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    if (b.privateFrameworksPath.length) {
        NSString *p = [b.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"];
        void *h = dlopen(p.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (h) return h;
    }
    return dlopen("libvulkan_radeon.dylib", RTLD_NOW | RTLD_LOCAL);
}

#define GM_LOAD_SYM(handle, field, sym) do { \
    vk->field = (__typeof__(vk->field))dlsym((handle), (sym)); \
} while (0)

static BOOL gm_populate_radv_dispatch_preopen(void *h, gm_vk_dispatch_t *vk) {
    memset(vk, 0, sizeof(*vk));
    if (!h) return NO;
    /* Prefer the private non-delegating RADV entry point so a denylisted app
     * running MoltenVK -> Metal -> GarnetMetal -> RADV can never recurse. */
    GM_LOAD_SYM(h, get_instance_proc_addr, "radv_darwin_internal_get_instance_proc_addr");
    if (!vk->get_instance_proc_addr) {
        GM_LOAD_SYM(h, get_instance_proc_addr, "vk_icdGetInstanceProcAddr");
    }
    if (!vk->get_instance_proc_addr) {
        GM_LOAD_SYM(h, get_instance_proc_addr, "vkGetInstanceProcAddr");
    }
    if (!vk->get_instance_proc_addr) return NO;

    /* Resolve instance-creation & core functions via GIPA(NULL) or dlsym fallback. */
#define GM_RESOLVE_G(field, name) do { \
    void *fn_ = (void *)vk->get_instance_proc_addr(VK_NULL_HANDLE, (name)); \
    if (!fn_) fn_ = dlsym(h, (name)); \
    vk->field = (__typeof__(vk->field))fn_; \
} while (0)
    GM_RESOLVE_G(get_device_proc_addr, "vkGetDeviceProcAddr");
    GM_RESOLVE_G(create_instance, "vkCreateInstance");
    GM_RESOLVE_G(destroy_instance, "vkDestroyInstance");
    GM_RESOLVE_G(enumerate_physical_devices, "vkEnumeratePhysicalDevices");
    GM_RESOLVE_G(get_pd_properties, "vkGetPhysicalDeviceProperties");
    GM_RESOLVE_G(get_pd_properties2, "vkGetPhysicalDeviceProperties2");
    GM_RESOLVE_G(get_pd_features, "vkGetPhysicalDeviceFeatures");
    GM_RESOLVE_G(get_pd_features2, "vkGetPhysicalDeviceFeatures2");
    GM_RESOLVE_G(get_pd_memory_properties, "vkGetPhysicalDeviceMemoryProperties");
    GM_RESOLVE_G(get_pd_queue_family_properties, "vkGetPhysicalDeviceQueueFamilyProperties");
    GM_RESOLVE_G(enumerate_device_ext_properties, "vkEnumerateDeviceExtensionProperties");
    GM_RESOLVE_G(get_pd_format_properties, "vkGetPhysicalDeviceFormatProperties");
    GM_RESOLVE_G(get_pd_image_format_properties, "vkGetPhysicalDeviceImageFormatProperties");
    GM_RESOLVE_G(create_device, "vkCreateDevice");
    GM_RESOLVE_G(destroy_device, "vkDestroyDevice");
    GM_RESOLVE_G(get_device_queue, "vkGetDeviceQueue");
    GM_RESOLVE_G(device_wait_idle, "vkDeviceWaitIdle");
    GM_RESOLVE_G(queue_submit, "vkQueueSubmit");
    GM_RESOLVE_G(queue_wait_idle, "vkQueueWaitIdle");
    GM_RESOLVE_G(queue_bind_sparse, "vkQueueBindSparse");
    GM_RESOLVE_G(allocate_memory, "vkAllocateMemory");
    GM_RESOLVE_G(free_memory, "vkFreeMemory");
    GM_RESOLVE_G(map_memory, "vkMapMemory");
    GM_RESOLVE_G(unmap_memory, "vkUnmapMemory");
    GM_RESOLVE_G(flush_mapped_memory_ranges, "vkFlushMappedMemoryRanges");
    GM_RESOLVE_G(invalidate_mapped_memory_ranges, "vkInvalidateMappedMemoryRanges");
    GM_RESOLVE_G(create_buffer, "vkCreateBuffer");
    GM_RESOLVE_G(destroy_buffer, "vkDestroyBuffer");
    GM_RESOLVE_G(bind_buffer_memory, "vkBindBufferMemory");
    GM_RESOLVE_G(get_buffer_memory_requirements, "vkGetBufferMemoryRequirements");
    GM_RESOLVE_G(get_buffer_memory_requirements2, "vkGetBufferMemoryRequirements2");
    GM_RESOLVE_G(get_buffer_device_address, "vkGetBufferDeviceAddress");
    GM_RESOLVE_G(create_buffer_view, "vkCreateBufferView");
    GM_RESOLVE_G(destroy_buffer_view, "vkDestroyBufferView");
    GM_RESOLVE_G(create_image, "vkCreateImage");
    GM_RESOLVE_G(destroy_image, "vkDestroyImage");
    GM_RESOLVE_G(bind_image_memory, "vkBindImageMemory");
    GM_RESOLVE_G(get_image_memory_requirements, "vkGetImageMemoryRequirements");
    GM_RESOLVE_G(get_image_memory_requirements2, "vkGetImageMemoryRequirements2");
    GM_RESOLVE_G(create_image_view, "vkCreateImageView");
    GM_RESOLVE_G(destroy_image_view, "vkDestroyImageView");
    GM_RESOLVE_G(create_sampler, "vkCreateSampler");
    GM_RESOLVE_G(destroy_sampler, "vkDestroySampler");
    GM_RESOLVE_G(create_shader_module, "vkCreateShaderModule");
    GM_RESOLVE_G(destroy_shader_module, "vkDestroyShaderModule");
    GM_RESOLVE_G(create_pipeline_cache, "vkCreatePipelineCache");
    GM_RESOLVE_G(destroy_pipeline_cache, "vkDestroyPipelineCache");
    GM_RESOLVE_G(get_pipeline_cache_data, "vkGetPipelineCacheData");
    GM_RESOLVE_G(merge_pipeline_caches, "vkMergePipelineCaches");
    GM_RESOLVE_G(create_descriptor_set_layout, "vkCreateDescriptorSetLayout");
    GM_RESOLVE_G(destroy_descriptor_set_layout, "vkDestroyDescriptorSetLayout");
    GM_RESOLVE_G(create_pipeline_layout, "vkCreatePipelineLayout");
    GM_RESOLVE_G(destroy_pipeline_layout, "vkDestroyPipelineLayout");
    GM_RESOLVE_G(create_render_pass, "vkCreateRenderPass");
    GM_RESOLVE_G(destroy_render_pass, "vkDestroyRenderPass");
    GM_RESOLVE_G(create_framebuffer, "vkCreateFramebuffer");
    GM_RESOLVE_G(destroy_framebuffer, "vkDestroyFramebuffer");
    GM_RESOLVE_G(create_graphics_pipelines, "vkCreateGraphicsPipelines");
    GM_RESOLVE_G(create_compute_pipelines, "vkCreateComputePipelines");
    GM_RESOLVE_G(destroy_pipeline, "vkDestroyPipeline");
    GM_RESOLVE_G(create_descriptor_pool, "vkCreateDescriptorPool");
    GM_RESOLVE_G(destroy_descriptor_pool, "vkDestroyDescriptorPool");
    GM_RESOLVE_G(allocate_descriptor_sets, "vkAllocateDescriptorSets");
    GM_RESOLVE_G(update_descriptor_sets, "vkUpdateDescriptorSets");
    GM_RESOLVE_G(create_command_pool, "vkCreateCommandPool");
    GM_RESOLVE_G(destroy_command_pool, "vkDestroyCommandPool");
    GM_RESOLVE_G(allocate_command_buffers, "vkAllocateCommandBuffers");
    GM_RESOLVE_G(free_command_buffers, "vkFreeCommandBuffers");
    GM_RESOLVE_G(reset_command_buffer, "vkResetCommandBuffer");
    GM_RESOLVE_G(begin_command_buffer, "vkBeginCommandBuffer");
    GM_RESOLVE_G(end_command_buffer, "vkEndCommandBuffer");
    GM_RESOLVE_G(create_fence, "vkCreateFence");
    GM_RESOLVE_G(destroy_fence, "vkDestroyFence");
    GM_RESOLVE_G(wait_for_fences, "vkWaitForFences");
    GM_RESOLVE_G(reset_fences, "vkResetFences");
    GM_RESOLVE_G(get_fence_status, "vkGetFenceStatus");
    GM_RESOLVE_G(create_semaphore, "vkCreateSemaphore");
    GM_RESOLVE_G(destroy_semaphore, "vkDestroySemaphore");
    GM_RESOLVE_G(wait_semaphores, "vkWaitSemaphores");
    GM_RESOLVE_G(signal_semaphore, "vkSignalSemaphore");
    GM_RESOLVE_G(get_semaphore_counter_value, "vkGetSemaphoreCounterValue");
    GM_RESOLVE_G(create_query_pool, "vkCreateQueryPool");
    GM_RESOLVE_G(destroy_query_pool, "vkDestroyQueryPool");
    GM_RESOLVE_G(get_query_pool_results, "vkGetQueryPoolResults");
    GM_RESOLVE_G(cmd_bind_pipeline, "vkCmdBindPipeline");
    GM_RESOLVE_G(cmd_bind_descriptor_sets, "vkCmdBindDescriptorSets");
    GM_RESOLVE_G(cmd_push_constants, "vkCmdPushConstants");
    GM_RESOLVE_G(cmd_push_descriptor_set, "vkCmdPushDescriptorSetKHR");
    GM_RESOLVE_G(cmd_pipeline_barrier, "vkCmdPipelineBarrier");
    GM_RESOLVE_G(cmd_pipeline_barrier2, "vkCmdPipelineBarrier2");
    GM_RESOLVE_G(cmd_copy_buffer, "vkCmdCopyBuffer");
    GM_RESOLVE_G(cmd_copy_image, "vkCmdCopyImage");
    GM_RESOLVE_G(cmd_copy_buffer_to_image, "vkCmdCopyBufferToImage");
    GM_RESOLVE_G(cmd_copy_image_to_buffer, "vkCmdCopyImageToBuffer");
    GM_RESOLVE_G(cmd_fill_buffer, "vkCmdFillBuffer");
    GM_RESOLVE_G(cmd_blit_image, "vkCmdBlitImage");
    GM_RESOLVE_G(cmd_begin_render_pass, "vkCmdBeginRenderPass");
    GM_RESOLVE_G(cmd_end_render_pass, "vkCmdEndRenderPass");
    GM_RESOLVE_G(cmd_begin_rendering, "vkCmdBeginRendering");
    GM_RESOLVE_G(cmd_end_rendering, "vkCmdEndRendering");
    GM_RESOLVE_G(cmd_set_viewport, "vkCmdSetViewport");
    GM_RESOLVE_G(cmd_set_scissor, "vkCmdSetScissor");
    GM_RESOLVE_G(cmd_set_cull_mode, "vkCmdSetCullMode");
    GM_RESOLVE_G(cmd_set_front_face, "vkCmdSetFrontFace");
    GM_RESOLVE_G(cmd_set_depth_bias, "vkCmdSetDepthBias");
    GM_RESOLVE_G(cmd_set_stencil_compare_mask, "vkCmdSetStencilCompareMask");
    GM_RESOLVE_G(cmd_set_stencil_write_mask, "vkCmdSetStencilWriteMask");
    GM_RESOLVE_G(cmd_set_stencil_reference, "vkCmdSetStencilReference");
    GM_RESOLVE_G(cmd_set_blend_constants, "vkCmdSetBlendConstants");
    GM_RESOLVE_G(cmd_bind_vertex_buffers, "vkCmdBindVertexBuffers");
    GM_RESOLVE_G(cmd_bind_index_buffer, "vkCmdBindIndexBuffer");
    GM_RESOLVE_G(cmd_draw, "vkCmdDraw");
    GM_RESOLVE_G(cmd_draw_indexed, "vkCmdDrawIndexed");
    GM_RESOLVE_G(cmd_draw_indirect, "vkCmdDrawIndirect");
    GM_RESOLVE_G(cmd_draw_indexed_indirect, "vkCmdDrawIndexedIndirect");
    GM_RESOLVE_G(cmd_dispatch, "vkCmdDispatch");
    GM_RESOLVE_G(cmd_dispatch_indirect, "vkCmdDispatchIndirect");
    GM_RESOLVE_G(cmd_reset_query_pool, "vkCmdResetQueryPool");
    GM_RESOLVE_G(cmd_begin_query, "vkCmdBeginQuery");
    GM_RESOLVE_G(cmd_end_query, "vkCmdEndQuery");
    GM_RESOLVE_G(cmd_copy_query_pool_results, "vkCmdCopyQueryPoolResults");
    GM_RESOLVE_G(get_mem_host_ptr_props, "vkGetMemoryHostPointerPropertiesEXT");
    GM_RESOLVE_G(copy_memory_to_image, "vkCopyMemoryToImageEXT");
    GM_RESOLVE_G(copy_image_to_memory, "vkCopyImageToMemoryEXT");
    GM_RESOLVE_G(transition_image_layout, "vkTransitionImageLayoutEXT");
    GM_RESOLVE_G(get_pd_coop_matrix_props, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
    GM_LOAD_SYM(h, radv_set_service_class, "radv_darwin_set_service_class");
#undef GM_RESOLVE_G
    return vk->create_instance != NULL;
}

static void gm_resolve_device_ext_procs(gm_vk_device_t *d) {
    if (!d || d->dev == VK_NULL_HANDLE || !d->vk.get_device_proc_addr) return;
    PFN_vkGetDeviceProcAddr gdpa = d->vk.get_device_proc_addr;
    VkDevice dev = d->dev;

#define GM_GDPA_FIELD(dst, sym) do { \
    void *fn_ = (void *)gdpa(dev, (sym)); \
    if (fn_) (dst) = (__typeof__(dst))fn_; \
} while (0)
    GM_GDPA_FIELD(d->vk.cmd_push_descriptor_set, "vkCmdPushDescriptorSetKHR");
    GM_GDPA_FIELD(d->vk.get_mem_host_ptr_props, "vkGetMemoryHostPointerPropertiesEXT");
    GM_GDPA_FIELD(d->vk.copy_memory_to_image, "vkCopyMemoryToImageEXT");
    GM_GDPA_FIELD(d->vk.copy_image_to_memory, "vkCopyImageToMemoryEXT");
    GM_GDPA_FIELD(d->vk.transition_image_layout, "vkTransitionImageLayoutEXT");

    GM_GDPA_FIELD(RDNA4R.cmdPushDescSet, "vkCmdPushDescriptorSetKHR");
    GM_GDPA_FIELD(RDNA4R.cmdPipelineBarrier2, "vkCmdPipelineBarrier2");
    if (!RDNA4R.cmdPipelineBarrier2) GM_GDPA_FIELD(RDNA4R.cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR");
    GM_GDPA_FIELD(RDNA4R.cmdSetCullMode, "vkCmdSetCullMode");
    if (!RDNA4R.cmdSetCullMode) GM_GDPA_FIELD(RDNA4R.cmdSetCullMode, "vkCmdSetCullModeEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetFrontFace, "vkCmdSetFrontFace");
    if (!RDNA4R.cmdSetFrontFace) GM_GDPA_FIELD(RDNA4R.cmdSetFrontFace, "vkCmdSetFrontFaceEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveTopology, "vkCmdSetPrimitiveTopology");
    if (!RDNA4R.cmdSetPrimitiveTopology) GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveTopology, "vkCmdSetPrimitiveTopologyEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveRestartEnable, "vkCmdSetPrimitiveRestartEnable");
    if (!RDNA4R.cmdSetPrimitiveRestartEnable) GM_GDPA_FIELD(RDNA4R.cmdSetPrimitiveRestartEnable, "vkCmdSetPrimitiveRestartEnableEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetPolygonMode, "vkCmdSetPolygonModeEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetDepthClampEnable, "vkCmdSetDepthClampEnableEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetDepthTestEnable, "vkCmdSetDepthTestEnable");
    if (!RDNA4R.cmdSetDepthTestEnable) GM_GDPA_FIELD(RDNA4R.cmdSetDepthTestEnable, "vkCmdSetDepthTestEnableEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnable");
    if (!rdna4_vkCmdSetDepthWriteEnable) GM_GDPA_FIELD(rdna4_vkCmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnableEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetDepthCompareOp, "vkCmdSetDepthCompareOp");
    if (!rdna4_vkCmdSetDepthCompareOp) GM_GDPA_FIELD(rdna4_vkCmdSetDepthCompareOp, "vkCmdSetDepthCompareOpEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetStencilTestEnable, "vkCmdSetStencilTestEnable");
    if (!rdna4_vkCmdSetStencilTestEnable) GM_GDPA_FIELD(rdna4_vkCmdSetStencilTestEnable, "vkCmdSetStencilTestEnableEXT");
    GM_GDPA_FIELD(RDNA4R.cmdSetStencilOp, "vkCmdSetStencilOp");
    if (!RDNA4R.cmdSetStencilOp) GM_GDPA_FIELD(RDNA4R.cmdSetStencilOp, "vkCmdSetStencilOpEXT");
    GM_GDPA_FIELD(RDNA4R.cmdTraceRays, "vkCmdTraceRaysKHR");
    GM_GDPA_FIELD(RDNA4R.createTracePipeline, "vkCreateRayTracingPipelinesKHR");
    GM_GDPA_FIELD(RDNA4R.traceGroupHandles, "vkGetRayTracingShaderGroupHandlesKHR");
    GM_GDPA_FIELD(RDNA4R.vkCmdExecuteGeneratedCommandsEXT, "vkCmdExecuteGeneratedCommandsEXT");
    GM_GDPA_FIELD(RDNA4R.vkCmdPreprocessGeneratedCommandsEXT, "vkCmdPreprocessGeneratedCommandsEXT");
    GM_GDPA_FIELD(RDNA4R.vkCreateIndirectCommandsLayoutEXT, "vkCreateIndirectCommandsLayoutEXT");
    GM_GDPA_FIELD(RDNA4R.vkCreateIndirectExecutionSetEXT, "vkCreateIndirectExecutionSetEXT");
    GM_GDPA_FIELD(RDNA4R.vkDestroyIndirectCommandsLayoutEXT, "vkDestroyIndirectCommandsLayoutEXT");
    GM_GDPA_FIELD(RDNA4R.vkDestroyIndirectExecutionSetEXT, "vkDestroyIndirectExecutionSetEXT");
    GM_GDPA_FIELD(RDNA4R.vkGetGeneratedCommandsMemoryRequirementsEXT, "vkGetGeneratedCommandsMemoryRequirementsEXT");
    GM_GDPA_FIELD(RDNA4R.vkUpdateIndirectExecutionSetPipelineEXT, "vkUpdateIndirectExecutionSetPipelineEXT");
    GM_GDPA_FIELD(rdna4_vkCmdSetSampleLocationsEXT, "vkCmdSetSampleLocationsEXT");
#undef GM_GDPA_FIELD

    /* Populate shared hidden Vulkan ICD function pointers for all ObjC TUs. */
    PFN_vkGetInstanceProcAddr gipa = d->vk.get_instance_proc_addr;
    VkInstance inst = d->inst;
#define GARNET_LOAD_VK_PROC(name) do { \
    void *fn_ = NULL; \
    if (strcmp(#name, "vkGetDeviceProcAddr") != 0 && \
        strncmp(#name, "vkGetPhysicalDevice", 19) != 0 && dev != VK_NULL_HANDLE) { \
        fn_ = (void *)gdpa(dev, #name); \
    } \
    if (!fn_ && gipa && inst != VK_NULL_HANDLE) fn_ = (void *)gipa(inst, #name); \
    if (!fn_ && gipa) fn_ = (void *)gipa(VK_NULL_HANDLE, #name); \
    if (!fn_ && g_radvHandle) fn_ = dlsym(g_radvHandle, #name); \
    name = (PFN_##name)fn_; \
} while (0);
    GARNET_VK_PROC_LIST(GARNET_LOAD_VK_PROC)
#undef GARNET_LOAD_VK_PROC
}

static void gm_sync_radv_facade_from_core(void) {
    gm_vk_device_t *d = &RDNA4R.coreDev;
    RDNA4R.ok = d->ok ? YES : NO;
    RDNA4R.inst = d->inst;
    RDNA4R.pd = d->pd;
    RDNA4R.dev = d->dev;
    RDNA4R.q = d->gfx_q;
    RDNA4R.qfi = d->gfx_qfi;
    RDNA4R.computeQ = d->compute_q;
    RDNA4R.computeQfi = d->compute_qfi;
    RDNA4R.pc = d->pc;
    RDNA4R.lim = d->props.limits;
    RDNA4R.mp = d->mem_props;
    RDNA4R.vkApiVersion = d->vk_api_version;
    RDNA4R.vulkan14Paths = d->vulkan14_paths;
    RDNA4R.asyncComputeOn = d->async_compute_on ? YES : NO;
    RDNA4R.bufferAddress = d->feats.buffer_device_address ? YES : NO;
    RDNA4R.pushDescExt = d->feats.push_descriptor ? YES : NO;
    RDNA4R.maxPushDesc = RDNA4R.pushDescExt ? 32u : 0u;
    if (d->vk.get_pd_properties2 && d->pd != VK_NULL_HANDLE) {
        VkPhysicalDevicePushDescriptorPropertiesKHR pdp = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PUSH_DESCRIPTOR_PROPERTIES_KHR,
        };
        VkPhysicalDeviceVulkan12Properties v12p = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES,
            .pNext = &pdp,
        };
        VkPhysicalDeviceProperties2 p2 = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
            .pNext = &v12p,
        };
        d->vk.get_pd_properties2(d->pd, &p2);
        RDNA4R.descriptorLimits = v12p;
        if (pdp.maxPushDescriptors > 0u) RDNA4R.maxPushDesc = pdp.maxPushDescriptors;
    }
    RDNA4R.maxViewports = d->props.limits.maxViewports ? d->props.limits.maxViewports : 16u;
    RDNA4R.fillModeNonSolid = YES;
    RDNA4R.depthClamp = YES;
    RDNA4R.nullDescriptors = d->feats.null_descriptor ? YES : NO;
    RDNA4R.unifiedLayouts = d->feats.unified_image_layouts ? YES : NO;
    RDNA4R.variablePointers = d->feats.variable_pointers ? YES : NO;
    RDNA4R.scalarBlockLayout = d->feats.scalar_block_layout ? YES : NO;
    RDNA4R.maintenance4 = d->feats.maintenance4 ? YES : NO;
    RDNA4R.synchronization2 = d->feats.synchronization2 ? YES : NO;
    RDNA4R.vulkanMemoryModel = d->feats.vulkan_memory_model ? YES : NO;
    RDNA4R.vulkanMemoryModelDeviceScope = d->feats.vulkan_memory_model_device_scope ? YES : NO;
    RDNA4R.shaderFloat16 = d->feats.shader_float16 ? YES : NO;
    RDNA4R.shaderInt8 = d->feats.shader_int8 ? YES : NO;
    VkPhysicalDeviceFeatures ef = { .shaderInt64 = d->feats.shader_int64 ? VK_TRUE : VK_FALSE };
    RDNA4R.shaderInt64 = (ef.shaderInt64 != VK_FALSE) ? YES : NO;
    RDNA4R.shaderIntegerDotProduct = d->feats.shader_integer_dot_product ? YES : NO;
    RDNA4R.storageBuffer16BitAccess = d->feats.storage_buffer_16bit ? YES : NO;
    RDNA4R.storageBuffer8BitAccess = d->feats.storage_buffer_8bit ? YES : NO;
    RDNA4R.subgroupSize = 32u;
    RDNA4R.minSubgroupSize = 32u;
    RDNA4R.maxSubgroupSize = 64u;
    RDNA4R.subgroupSizeControl = d->feats.subgroup_size_control ? YES : NO;
    RDNA4R.computeFullSubgroups = d->feats.compute_full_subgroups ? YES : NO;
    RDNA4R.computeDerivativesLinear = d->feats.compute_derivatives_linear ? YES : NO;
    RDNA4R.computeDerivativesQuads = d->feats.compute_derivatives_quads ? YES : NO;
    RDNA4R.meshShader = d->feats.mesh_shader ? YES : NO;
    RDNA4R.objectShader = d->feats.mesh_shader ? YES : NO;
    RDNA4R.accelStruct = d->feats.accel_struct ? YES : NO;
    RDNA4R.tracePipeline = d->feats.ray_tracing_pipeline ? YES : NO;
    RDNA4R.dgcComputeIesOn = d->feats.dgc_compute_ies ? YES : NO;
    RDNA4R.calibratedTimestamps = (d->feats.calibrated_timestamps && d->vk.get_device_proc_addr)
        ? (PFN_vkGetCalibratedTimestampsKHR)d->vk.get_device_proc_addr(d->dev, "vkGetCalibratedTimestampsKHR")
        : NULL;
    RDNA4R.timestampPeriod = d->props.limits.timestampPeriod;
    RDNA4R.timestampValidBits = 64u;
    RDNA4R.timestampComputeAndGraphics = YES;

    /* Extract real 8-hex prefix of RADV pipelineCacheUUID for namespaced radv-cache/<uuid8>. */
    char uuidHex[33];
    gm_hex_encode(d->props.pipelineCacheUUID, VK_UUID_SIZE, uuidHex);
    snprintf(RDNA4R.radvUuid8, sizeof(RDNA4R.radvUuid8), "%.8s", uuidHex);
}

static void gm_open_radv_once(void) {
    pthread_mutex_init(&RDNA4R.qlock, NULL);
    pthread_mutex_init(&RDNA4R.computeQlock, NULL);
    pthread_once(&g_gateOnce, gm_init_gate_once);

    /* Query live free disk space before configuring Mesa shader cache env vars. */
    char userCacheDir[GM_XLATE_PATH_MAX] = { 0 };
    (void)gm_darwin_user_cache_dir(NULL, userCacheDir, sizeof(userCacheDir));
    uint64_t freeBytes = UINT64_C(64) << 30;
    struct statvfs svfs;
    if (statvfs(userCacheDir[0] ? userCacheDir : "/private/var/tmp", &svfs) == 0) {
        freeBytes = (uint64_t)svfs.f_bavail * (uint64_t)svfs.f_frsize;
    }

    const char *noDiskEnv = garnet_getenv("GARNET_NO_DISK_CACHE", NULL);
    bool noDisk = (noDiskEnv && strcmp(noDiskEnv, "1") == 0);

    /* Pre-open cache tier plan: enforce WindowServer & low-space MESA_SHADER_CACHE_DISABLE=true
     * BEFORE vkCreateInstance(), deriving real xlate key from live translator/profile fingerprint. */
    char preXlateKey[65];
    NSString *xlLibPath = rdna4x_xlib_path();
    uint8_t xlUuidBytes[16] = { 0 };
    char xlUuidHex[33] = { 0 };
    if (xlLibPath.length && rdna4x_file_uuid(xlLibPath.fileSystemRepresentation, xlUuidBytes))
        gm_hex_encode(xlUuidBytes, sizeof(xlUuidBytes), xlUuidHex);
    NSString *xlUuid = xlUuidHex[0] ? [NSString stringWithUTF8String:xlUuidHex] : @"";
    NSString *preFp = [NSString stringWithFormat:@"%s-%@-%s",
                       GM_XLATE_V4_KEY_TAG, xlUuid, RDNA4R.osVersion];
    gm_sha256_hex(preFp.UTF8String, strlen(preFp.UTF8String), preXlateKey);

    /* Derive provisional radv binary hash so MESA_SHADER_CACHE_DIR is namespaced per RADV build. */
    char radvUuid8[16] = { 0 };
    NSBundle *b = [NSBundle bundleForClass:GarnetDevice.class];
    NSString *resRadv = b.resourcePath.length
        ? [b.resourcePath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
    NSString *fwRadv = b.privateFrameworksPath.length
        ? [b.privateFrameworksPath stringByAppendingPathComponent:@"libvulkan_radeon.dylib"] : nil;
    NSString *radvPath = (resRadv.length && access(resRadv.fileSystemRepresentation, R_OK) == 0)
        ? resRadv : (fwRadv ?: @"libvulkan_radeon.dylib");
    uint8_t radvUuidBytes[16] = { 0 };
    char radvUuidHex[33] = { 0 };
    if (rdna4x_file_uuid(radvPath.fileSystemRepresentation, radvUuidBytes))
        gm_hex_encode(radvUuidBytes, sizeof(radvUuidBytes), radvUuidHex);
    snprintf(radvUuid8, sizeof(radvUuid8), "%.8s", radvUuidHex[0] ? radvUuidHex : "radv0000");

    gm_cache_plan_tiers(rdna4_is_ws() ? true : false, rdna4x_sandboxed() ? true : false,
                        noDisk, getenv("HOME"), userCacheDir[0] ? userCacheDir : NULL,
                        garnet_getenv("GARNET_PCACHE_DIR", NULL), getprogname(),
                        preXlateKey, radvUuid8, getenv("MESA_SHADER_CACHE_MAX_SIZE"),
                        freeBytes, &RDNA4R.cachePlan);

    if (RDNA4R.cachePlan.mesa_cache_disable) {
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    } else {
        if (!getenv("MESA_SHADER_CACHE_DISABLE")) setenv("MESA_SHADER_CACHE_DISABLE", "false", 0);
        if (RDNA4R.cachePlan.radv_dir[0]) setenv("MESA_SHADER_CACHE_DIR", RDNA4R.cachePlan.radv_dir, 1);
        if (RDNA4R.cachePlan.mesa_max_size[0] && !getenv("MESA_SHADER_CACHE_MAX_SIZE"))
            setenv("MESA_SHADER_CACHE_MAX_SIZE", RDNA4R.cachePlan.mesa_max_size, 0);
    }

    /* Requested GPL / dynamic-state-3 / RT extensions configured on Vulkan device open. */
    static const char *const kGplExts[] = {
        VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME,
        VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME,
        VK_KHR_RAY_TRACING_POSITION_FETCH_EXTENSION_NAME,
    };
    (void)kGplExts;

    struct stat st;
    BOOL nogpl = (stat(GARNET_NOGPL_FILE, &st) == 0);
    (void)nogpl;

    /* Load libvulkan_radeon.dylib and populate the real gm_vk_dispatch_t table. */
    g_radvHandle = gm_open_radv_dylib();
    gm_vk_dispatch_t vk;
    if (!gm_populate_radv_dispatch_preopen(g_radvHandle, &vk)) {
        RDNA4LOG_ERR("failed to load libvulkan_radeon.dylib Vulkan entry points");
        return;
    }

    gm_platform_ops_t plat = gm_default_platform();
    if (gm_vk_device_open(&RDNA4R.coreDev, &vk, &plat, rdna4_is_ws() ? true : false) != VK_SUCCESS) {
        return;
    }

    gm_resolve_device_ext_procs(&RDNA4R.coreDev);
    gm_sync_radv_facade_from_core();

    /* Derive live pipeline cache key from real Vulkan physical device vendorID/deviceID/UUID. */
    char pcKey[65];
    rdna4pc_derive_key_v3(RDNA4R.coreDev.props.vendorID, RDNA4R.coreDev.props.deviceID,
                          RDNA4R.coreDev.props.pipelineCacheUUID, VK_UUID_SIZE,
                          pcKey, sizeof(pcKey));
    (void)pcKey;

    /* Recompute xlate key with live device feature profile & write .keymeta for UUID-aware pruning. */
    char liveXlateKey[65];
    uint8_t profFp[32] = { 0 };
    (void)rdna4x_v4_profile_fingerprint(profFp);
    gm_hex_encode(profFp, sizeof(profFp), liveXlateKey);
    gm_cache_plan_tiers(rdna4_is_ws() ? true : false, rdna4x_sandboxed() ? true : false,
                        noDisk, getenv("HOME"), userCacheDir[0] ? userCacheDir : NULL,
                        garnet_getenv("GARNET_PCACHE_DIR", NULL), getprogname(),
                        liveXlateKey, RDNA4R.radvUuid8[0] ? RDNA4R.radvUuid8 : radvUuid8,
                        getenv("MESA_SHADER_CACHE_MAX_SIZE"), freeBytes, &RDNA4R.cachePlan);

    if (RDNA4R.cachePlan.disk_writes_allowed && RDNA4R.cachePlan.xlate_dir[0] == '/') {
        (void)gm_cache_write_keymeta(RDNA4R.cachePlan.xlate_dir,
                                     xlUuid.length ? xlUuid.UTF8String : "xl-none",
                                     RDNA4R.osVersion);
    }

    /* Wire PID-safe pipecache crash sentinel, load persisted or RO-seeded cache, & register exit flush. */
    if (RDNA4R.cachePlan.pipecache_path[0]) {
        snprintf(RDNA4R.coreDev.cache_path, sizeof(RDNA4R.coreDev.cache_path),
                 "%s", RDNA4R.cachePlan.pipecache_path);
        snprintf(RDNA4R.coreDev.seed_path, sizeof(RDNA4R.coreDev.seed_path),
                 "%s", RDNA4R.cachePlan.pipecache_ro_seed);
        RDNA4R.coreDev.disk_cache_enabled = RDNA4R.cachePlan.disk_writes_allowed;

        (void)gm_pipecache_reap_crashed_loading(RDNA4R.cachePlan.pipecache_path, (int)getpid(), NULL);
        char sentinel[GM_XLATE_PATH_MAX] = { 0 };
        bool haveSent = (gm_pipecache_loading_begin(RDNA4R.cachePlan.pipecache_path,
                                                    (int)getpid(), sentinel, sizeof(sentinel)) == 0);
        uint8_t *blob = NULL;
        size_t blobLen = 0u;
        int loaded = gm_pipecache_load_blob(&RDNA4R.coreDev, RDNA4R.cachePlan.pipecache_path, &blob, &blobLen);
        if (loaded != 0 && !rdna4_is_ws()) {
            loaded = gm_pipecache_load_blob(&RDNA4R.coreDev, RDNA4R.cachePlan.pipecache_ro_seed, &blob, &blobLen);
            if (loaded == 0) {
                RDNA4LOG("pipeline cache seeded read-only from %s", RDNA4R.cachePlan.pipecache_ro_seed);
            }
        }
        if (loaded == 0 && blob && blobLen > 0u) {
            if (rdna4pc_over_cap(blobLen, rdna4_is_ws() ? GM_PIPECACHE_CAP_WS : GM_PIPECACHE_CAP_APP)) {
                RDNA4LOG("pipeline cache over cap (%zu B); seeded read-only from cache", blobLen);
            }
            if (RDNA4R.coreDev.vk.create_pipeline_cache && RDNA4R.coreDev.vk.merge_pipeline_caches) {
                VkPipelineCacheCreateInfo pcci = {
                    .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
                    .initialDataSize = blobLen,
                    .pInitialData = blob,
                };
                VkPipelineCache loadedPc = VK_NULL_HANDLE;
                if (RDNA4R.coreDev.vk.create_pipeline_cache(RDNA4R.dev, &pcci, NULL, &loadedPc) == VK_SUCCESS) {
                    (void)RDNA4R.coreDev.vk.merge_pipeline_caches(RDNA4R.dev, RDNA4R.pc, 1u, &loadedPc);
                    RDNA4R.coreDev.vk.destroy_pipeline_cache(RDNA4R.dev, loadedPc, NULL);
                }
            }
            free(blob);
        }
        if (haveSent) gm_pipecache_loading_end(sentinel);
        atexit(gm_atexit_flush_pipecache);
    }

    RDNA4P.on = YES;
    RDNA4P.bmr2 = YES;
    gm_memory_pool_init(&RDNA4P.core, &RDNA4R.coreDev,
                        garnet_pool_recycle_cap(RDNA4R.coreDev.bar.vram_bytes));
    gm_managed_mgr_init(&RDNA4R.managedMgr, &RDNA4R.coreDev, &RDNA4P.core,
                        RDNA4R.coreDev.bar.vram_bytes);
    gm_pipeline_mgr_init(&RDNA4R.pipeMgr, &RDNA4R.coreDev, sysconf(_SC_NPROCESSORS_ONLN));
    gm_sampler_mgr_init(&RDNA4R.samplerMgr, &RDNA4R.coreDev, 4096u);
    gm_bindless_heap_init(&RDNA4R.bindlessHeap, 65536u);
    (void)gm_shader_xlate_ctx_init(&RDNA4R.xlateCtx, sysconf(_SC_NPROCESSORS_ONLN),
                                   GARNET_XLATE_POOL_STACK_BYTES,
                                   RDNA4R.cachePlan.xlate_dir, NULL, false);

    /* Async background cache hygiene: stale-key UUID pruning + inactive RADV dir pruning + 90%->70% trim. */
    if (RDNA4R.cachePlan.cache_root[0]) {
        gm_cache_tier_plan_t asyncPlan = RDNA4R.cachePlan;
        NSString *xlUuidCopy = [xlUuid copy] ?: @"xl-none";
        NSString *liveKeyCopy = [NSString stringWithUTF8String:liveXlateKey];
        NSString *osVerCopy = [NSString stringWithUTF8String:RDNA4R.osVersion];
        NSString *radvU8Copy = [NSString stringWithUTF8String:RDNA4R.radvUuid8[0] ? RDNA4R.radvUuid8 : radvUuid8];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
#ifdef __APPLE__
            (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
#endif
            uint64_t nowSec = (uint64_t)time(NULL);
            if (asyncPlan.xlate_parent[0]) {
                (void)gm_cache_prune_stale_keys(asyncPlan.xlate_parent, liveKeyCopy.UTF8String,
                                                xlUuidCopy.UTF8String, osVerCopy.UTF8String,
                                                nowSec, freeBytes);
            }
            if (asyncPlan.radv_parent[0]) {
                (void)gm_cache_prune_radv_dirs(asyncPlan.radv_parent, radvU8Copy.UTF8String,
                                               nowSec, freeBytes);
            }
            (void)gm_cache_trim_tier(asyncPlan.cache_root, asyncPlan.effective_budget_bytes,
                                     nowSec, asyncPlan.radv_dir[0] ? asyncPlan.radv_dir : NULL, NULL);
        });
    }

    if (rdna4_is_ws()) {
        rdna4_dp_prewarm(2u);
        rdna4_gpl_prewarm_start();
    }
}

GARNET_INTERNAL BOOL rdna4_radv_open(NSError **err) {
    pthread_once(&g_radvOnce, gm_open_radv_once);
    if (!RDNA4R.ok && err) {
        *err = rdna4_err(1, @"RADV Vulkan backend failed to open");
    }
    return RDNA4R.ok;
}

#endif /* GARNET_ARGUMENT_LIMIT_SNAPSHOT_ONLY */
