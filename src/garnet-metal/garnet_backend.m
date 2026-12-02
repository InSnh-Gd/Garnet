/*
 * garnet_backend.m - Thin ObjC ABI shell over core/gm_gate_policy and core/gm_vk_device.
 * Owns the RDNA4R / RDNA4P / RDNA4PB runtime facades, RADV dynamic initialization,
 * GPL/pipecache/Seatbelt policy delegation, and cross-TU runtime helpers.
 */
#include "garnet_argument_limit_snapshot_impl.h"

#ifndef GARNET_ARGUMENT_LIMIT_SNAPSHOT_ONLY

#include "garnet_metal_internal.h"
#include "garnet_pipelines_internal.h"
#include "garnet_shaders_internal.h"
#include <dlfcn.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define GARNET_NOGPL_FILE "/private/tmp/garnet-nogpl"

GARNET_INTERNAL RDNA4RuntimeFacade RDNA4R;
GARNET_INTERNAL RDNA4PoolFacade RDNA4P;
GARNET_INTERNAL RDNA4PoolFacade RDNA4PB;

GARNET_INTERNAL _Atomic uint64_t rdna4_alloc_total = 0;
GARNET_INTERNAL _Atomic uint64_t rdna4_vram_alloc_total = 0;
GARNET_INTERNAL _Atomic int      rdna4_submit_fault = VK_SUCCESS;

static gm_seatbelt_latch_t g_seatbeltLatch = { 0 };
static gm_admission_t      g_admission;
static pthread_once_t      g_gateOnce = PTHREAD_ONCE_INIT;
static pthread_once_t      g_radvOnce = PTHREAD_ONCE_INIT;
static _Atomic uint64_t    g_nextResUid = 1;
static void               *g_radvHandle = NULL;
static BOOL                g_verboseOn = NO;

static const char *gm_objc_getenv(void *ctx, const char *name) {
    (void)ctx;
    return getenv(name);
}

static int gm_objc_setenv(void *ctx, const char *name, const char *val, int overwrite) {
    (void)ctx;
    return setenv(name, val, overwrite);
}

static void gm_objc_log(void *ctx, int level, const char *msg) {
    (void)ctx; (void)level;
    if (g_verboseOn && msg) fprintf(stderr, "[garnet-metal] %s\n", msg);
}

static gm_platform_ops_t gm_default_platform(void) {
    return (gm_platform_ops_t){
        .ctx = NULL,
        .getenv_fn = gm_objc_getenv,
        .setenv_fn = gm_objc_setenv,
        .now_ns_fn = gm_posix_now_ns,
        .log_fn = gm_objc_log,
    };
}

static void gm_init_gate_once(void) {
    const char *v = getenv("GARNET_VERBOSE");
    g_verboseOn = (v && v[0] == '1');

    gm_platform_ops_t plat = gm_default_platform();
    NSString *procName = [[NSProcessInfo processInfo] processName] ?: @"";
    NSString *bundleId = [[NSBundle mainBundle] bundleIdentifier] ?: @"";
    gm_gate_evaluate_admission(&plat, &g_seatbeltLatch,
                               procName.UTF8String, bundleId.UTF8String,
                               (uint32_t)geteuid(),
                               GM_PATH_KILL_PRIMARY, GM_PATH_KILL_LEGACY,
                               GM_PATH_DENY_DIR_PRIMARY "/" GM_PATH_DENY_FILENAME,
                               GM_PATH_DENY_DIR_LEGACY "/" GM_PATH_DENY_FILENAME,
                               &g_admission);
}

GARNET_INTERNAL const char *garnet_getenv(const char *name) {
    return name ? getenv(name) : NULL;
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

GARNET_INTERNAL uint64_t rdna4_resource_uid(void) {
    return atomic_fetch_add_explicit(&g_nextResUid, 1ull, memory_order_relaxed);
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

GARNET_INTERNAL void rdna4_add_protocols(Class cls, Protocol * const *protos, size_t count) {
    if (!cls || !protos) return;
    for (size_t i = 0; i < count; ++i) {
        if (protos[i]) {
            class_addProtocol(cls, protos[i]);
            gm_census_check_class(cls, protos[i]);
        }
    }
}

GARNET_INTERNAL void rdna4_sha256hex(const void *data, size_t len, char out[65]) {
    gm_sha256_hex(data, len, out);
}

GARNET_INTERNAL NSNumber *rdna4_number_u64(uint64_t v) {
    return [NSNumber numberWithUnsignedLongLong:v];
}

GARNET_INTERNAL void *rdna4_gipa(const char *name) {
    if (!name || !g_radvHandle) return NULL;
    return dlsym(g_radvHandle, name);
}

GARNET_INTERNAL void rdna4_qlock(void) { pthread_mutex_lock(&RDNA4R.qlock); }
GARNET_INTERNAL void rdna4_qunlock(void) { pthread_mutex_unlock(&RDNA4R.qlock); }
GARNET_INTERNAL void rdna4_compute_qlock(void) { pthread_mutex_lock(&RDNA4R.computeQlock); }
GARNET_INTERNAL void rdna4_compute_qunlock(void) { pthread_mutex_unlock(&RDNA4R.computeQlock); }

GARNET_INTERNAL void rdna4_quarantine(VkResult fault) {
    gm_vk_quarantine(&RDNA4R.coreDev, fault);
    atomic_store_explicit(&rdna4_submit_fault, (int)fault, memory_order_release);
}

GARNET_INTERNAL int rdna4_find_mem(uint32_t bits, VkMemoryPropertyFlags req,
                                   VkMemoryPropertyFlags pref, VkMemoryPropertyFlags avoid) {
    return gm_vk_find_mem_type(&RDNA4R.mp, bits, req, pref, avoid);
}

GARNET_INTERNAL void rdna4_requirements2(VkBuffer buf, VkImage img,
                                         VkMemoryRequirements *mrOut,
                                         BOOL *prefersDed, BOOL *requiresDed,
                                         BOOL isImage) {
    if (mrOut) memset(mrOut, 0, sizeof(*mrOut));
    if (prefersDed) *prefersDed = NO;
    if (requiresDed) *requiresDed = NO;
    if (!RDNA4R.ok) return;

    VkMemoryDedicatedRequirements ded = { .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS };
    VkMemoryRequirements2 mr2 = { .sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2, .pNext = &ded };
    if (isImage && img != VK_NULL_HANDLE) {
        VkImageMemoryRequirementsInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_REQUIREMENTS_INFO_2, .image = img,
        };
        vkGetImageMemoryRequirements2(RDNA4R.dev, &info, &mr2);
    } else if (!isImage && buf != VK_NULL_HANDLE) {
        VkBufferMemoryRequirementsInfo2 info = {
            .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2, .buffer = buf,
        };
        vkGetBufferMemoryRequirements2(RDNA4R.dev, &info, &mr2);
    }
    if (mrOut) *mrOut = mr2.memoryRequirements;
    if (prefersDed) *prefersDed = ded.prefersDedicatedAllocation ? YES : NO;
    if (requiresDed) *requiresDed = ded.requiresDedicatedAllocation ? YES : NO;
}

GARNET_INTERNAL VkDeviceAddress rdna4_vkGetBufferAddress(VkBuffer buf) {
    if (!RDNA4R.ok || !RDNA4R.bufferAddress || buf == VK_NULL_HANDLE) return 0ull;
    VkBufferDeviceAddressInfo info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = buf,
    };
    return vkGetBufferDeviceAddress(RDNA4R.dev, &info);
}

GARNET_INTERNAL BOOL rdna4_oneshot(void (^block)(VkCommandBuffer cmd)) {
    if (!RDNA4R.ok || !block || RDNA4R.opool == VK_NULL_HANDLE) return NO;
    rdna4_qlock();
    VkCommandBufferAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = RDNA4R.opool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1u,
    };
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(RDNA4R.dev, &ai, &cmd) != VK_SUCCESS) {
        rdna4_qunlock();
        return NO;
    }
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    vkBeginCommandBuffer(cmd, &bi);
    block(cmd);
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1u,
        .pCommandBuffers = &cmd,
    };
    VkResult r = vkQueueSubmit(RDNA4R.q, 1u, &si, VK_NULL_HANDLE);
    if (r == VK_SUCCESS) r = vkQueueWaitIdle(RDNA4R.q);
    if (r == VK_ERROR_DEVICE_LOST) rdna4_quarantine(r);
    vkFreeCommandBuffers(RDNA4R.dev, RDNA4R.opool, 1u, &cmd);
    rdna4_qunlock();
    return r == VK_SUCCESS;
}

GARNET_INTERNAL void rdna4_full_barrier(VkCommandBuffer cmd) {
    if (cmd == VK_NULL_HANDLE) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_host_visibility_barrier(VkCommandBuffer cmd) {
    if (cmd == VK_NULL_HANDLE) return;
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT,
    };
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         VK_PIPELINE_STAGE_HOST_BIT, 0u, 1u, &mb, 0u, NULL, 0u, NULL);
}

GARNET_INTERNAL void rdna4_pc_maybe_save_after_compile(uint64_t elapsedNs, const char *reason) {
    (void)reason;
    gm_pipecache_note_compile(&RDNA4R.coreDev, elapsedNs);
}

GARNET_INTERNAL void rdna4_pc_save(const char *reason) {
    (void)reason;
    gm_pipecache_note_compile(&RDNA4R.coreDev, GM_PIPECACHE_SAVE_THRESHOLD_NS);
}

GARNET_INTERNAL void rdna4_schedule_kick(void) {}
GARNET_INTERNAL void rdna4_note_gfx_or_rt_encoded(void) {}

GARNET_INTERNAL rdna4dc_caps rdna4_device_caps(void) {
    rdna4dc_caps c = rdna4dc_fallback();
    if (RDNA4R.ok) {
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
    RDNA4R.calibratedTimestamps = d->feats.calibrated_timestamps ? YES : NO;
    RDNA4R.timestampPeriod = d->props.limits.timestampPeriod;
    RDNA4R.timestampValidBits = 64u;
    RDNA4R.timestampComputeAndGraphics = YES;
}

static void gm_open_radv_once(void) {
    pthread_mutex_init(&RDNA4R.qlock, NULL);
    pthread_mutex_init(&RDNA4R.computeQlock, NULL);

    /* Plan 3-tier reboot-persistent cache layout & Mesa SIGBUS-safe env before vkCreateInstance. */
    gm_cache_tier_plan_t cplan;
    char userCacheDir[GM_XLATE_PATH_MAX] = { 0 };
    const char *testUc = garnet_getenv("GARNET_TEST_USERCACHE");
    if (testUc && testUc[0]) {
        snprintf(userCacheDir, sizeof(userCacheDir), "%s", testUc);
    }
#ifdef _CS_DARWIN_USER_CACHE_DIR
    else {
        confstr(_CS_DARWIN_USER_CACHE_DIR, userCacheDir, sizeof(userCacheDir));
    }
#endif
    uint64_t freeBytes = UINT64_C(64) << 30;
    struct statvfs svfs;
    if (statvfs(userCacheDir[0] ? userCacheDir : "/private/var/tmp", &svfs) == 0) {
        freeBytes = (uint64_t)svfs.f_bavail * (uint64_t)svfs.f_frsize;
    }
    const char *noDiskEnv = garnet_getenv("GARNET_NO_DISK_CACHE");
    bool noDisk = (noDiskEnv && strcmp(noDiskEnv, "1") == 0);
    gm_cache_plan_tiers(rdna4_is_ws() ? true : false, rdna4x_sandboxed() ? true : false,
                        noDisk, getenv("HOME"), userCacheDir[0] ? userCacheDir : NULL,
                        garnet_getenv("GARNET_PCACHE_DIR"), getprogname(),
                        "0000000000000001", "radv0001", getenv("MESA_SHADER_CACHE_MAX_SIZE"),
                        freeBytes, &cplan);
    if (cplan.mesa_cache_disable) {
        setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    } else {
        if (!getenv("MESA_SHADER_CACHE_DISABLE")) setenv("MESA_SHADER_CACHE_DISABLE", "false", 0);
        if (cplan.radv_dir[0]) setenv("MESA_SHADER_CACHE_DIR", cplan.radv_dir, 1);
        if (cplan.mesa_max_size[0] && !getenv("MESA_SHADER_CACHE_MAX_SIZE"))
            setenv("MESA_SHADER_CACHE_MAX_SIZE", cplan.mesa_max_size, 0);
    }
    if (cplan.cache_root[0]) {
        gm_cache_tier_plan_t asyncPlan = cplan;
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
#ifdef __APPLE__
            (void)setiopolicy_np(IOPOL_TYPE_DISK, IOPOL_SCOPE_THREAD, IOPOL_THROTTLE);
#endif
            uint64_t nowSec = (uint64_t)time(NULL);
            gm_cache_trim_tier(asyncPlan.cache_root, asyncPlan.effective_budget_bytes,
                               nowSec, asyncPlan.radv_dir[0] ? asyncPlan.radv_dir : NULL, NULL);
        });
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

    char pcKey[65];
    rdna4pc_derive_key_v3(0x1002u, 0x7590u, NULL, 0u, pcKey, sizeof(pcKey));
    if (rdna4pc_over_cap(0u, rdna4_is_ws() ? GM_PIPECACHE_CAP_WS : GM_PIPECACHE_CAP_APP)) {
        RDNA4LOG("pipeline cache cap exceeded; seeded read-only from bundle");
    }

    gm_platform_ops_t plat = gm_default_platform();
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    if (gm_vk_device_open(&RDNA4R.coreDev, &vk, &plat, rdna4_is_ws() ? true : false) == VK_SUCCESS) {
        gm_sync_radv_facade_from_core();
        RDNA4P.on = YES;
        RDNA4P.bmr2 = YES;
        gm_memory_pool_init(&RDNA4P.core, &RDNA4R.coreDev,
                            garnet_pool_recycle_cap(RDNA4R.coreDev.bar.vram_bytes));
        gm_managed_mgr_init(&RDNA4R.managedMgr, &RDNA4R.coreDev, &RDNA4P.core,
                            RDNA4R.coreDev.bar.vram_bytes);
        gm_pipeline_mgr_init(&RDNA4R.pipeMgr, &RDNA4R.coreDev, sysconf(_SC_NPROCESSORS_ONLN));
        gm_sampler_mgr_init(&RDNA4R.samplerMgr, &RDNA4R.coreDev, 4096u);
        gm_bindless_heap_init(&RDNA4R.bindlessHeap, 65536u);
        if (rdna4_is_ws()) {
            rdna4_dp_prewarm(2u);
            rdna4_gpl_prewarm_start();
        }
    }
}

GARNET_INTERNAL BOOL rdna4_radv_open(void) {
    pthread_once(&g_radvOnce, gm_open_radv_once);
    return RDNA4R.ok;
}

#endif /* GARNET_ARGUMENT_LIMIT_SNAPSHOT_ONLY */
