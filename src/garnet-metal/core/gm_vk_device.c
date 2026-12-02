/*
 * gm_vk_device.c - Pure C11 Vulkan 1.3/1.4 device setup, FSR 4.1 feature negotiation,
 * Dual-BAR VRAM policy, Seatbelt-safe VkPipelineCache persistence, and quarantine.
 */
#include "gm_vk_device.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

static bool gm_vk_env_eq(const gm_platform_ops_t *p, const char *key, const char *val) {
    const char *v = (p && p->getenv_fn) ? p->getenv_fn(p->ctx, key) : getenv(key);
    return v && strcmp(v, val) == 0;
}

static const char *gm_vk_env_str(const gm_platform_ops_t *p, const char *key) {
    return (p && p->getenv_fn) ? p->getenv_fn(p->ctx, key) : getenv(key);
}

static bool gm_vk_has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0u; i < count; ++i) {
        if (strcmp(exts[i].extensionName, name) == 0) return true;
    }
    return false;
}

gm_bar_policy_t gm_vk_derive_bar_policy(uint64_t bar0_bytes,
                                        uint64_t vram_bytes,
                                        bool shared_vram_env) {
    gm_bar_policy_t pol;
    memset(&pol, 0, sizeof(pol));
    pol.bar0_bytes = bar0_bytes;
    pol.vram_bytes = vram_bytes;

    /* Fail closed to Small-BAR unless BAR0 covers discovered VRAM (>= 1 GiB). */
    if (bar0_bytes == 0ull || vram_bytes == 0ull ||
        bar0_bytes < (1ull << 30) || bar0_bytes < vram_bytes) {
        pol.full_bar = false;
        pol.vram_surf_cap = GM_BAR_SMALL_CAP_BYTES;
        pol.shared_vram_opt_in = false;
        return pol;
    }

    pol.full_bar = true;
    uint64_t scaled = vram_bytes / 8ull;
    if (scaled < GM_BAR_FULL_MIN_BYTES) scaled = GM_BAR_FULL_MIN_BYTES;
    if (scaled > GM_BAR_FULL_MAX_BYTES) scaled = GM_BAR_FULL_MAX_BYTES;
    pol.vram_surf_cap = scaled;
    pol.shared_vram_opt_in = shared_vram_env;
    return pol;
}

uint32_t gm_t1_bucket_for_ns(uint64_t duration_ns) {
    /* Logarithmic buckets: <100us, <500us, <2ms, <10ms, <50ms, <200ms, <1s, >=1s. */
    static const uint64_t edges[GM_T1_BUCKETS - 1u] = {
        UINT64_C(100000),
        UINT64_C(500000),
        UINT64_C(2000000),
        UINT64_C(10000000),
        UINT64_C(50000000),
        UINT64_C(200000000),
        UINT64_C(1000000000),
    };
    for (uint32_t i = 0u; i < GM_T1_BUCKETS - 1u; ++i) {
        if (duration_ns < edges[i]) return i;
    }
    return GM_T1_BUCKETS - 1u;
}

void gm_t1_record(gm_t1_telemetry_t *t1, uint64_t duration_ns,
                  const VkPipelineCreationFeedback *fb) {
    if (!t1) return;
    uint32_t b = gm_t1_bucket_for_ns(duration_ns);
    atomic_fetch_add_explicit(&t1->bucket_count[b], 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&t1->total_count, 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&t1->total_ns, duration_ns, memory_order_relaxed);
    if (fb && (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) {
        atomic_fetch_add_explicit(&t1->fb_valid, 1ull, memory_order_relaxed);
        if (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT)
            atomic_fetch_add_explicit(&t1->fb_cache_hit, 1ull, memory_order_relaxed);
        if (fb->flags & VK_PIPELINE_CREATION_FEEDBACK_BASE_PIPELINE_ACCELERATION_BIT)
            atomic_fetch_add_explicit(&t1->fb_base_accel, 1ull, memory_order_relaxed);
        atomic_fetch_add_explicit(&t1->fb_stage_ns, fb->duration, memory_order_relaxed);
    }
}

void gm_vk_quarantine(gm_vk_device_t *d, VkResult fault) {
    if (!d || fault == VK_SUCCESS) return;
    int expected = (int)VK_SUCCESS;
    atomic_compare_exchange_strong_explicit(&d->submit_fault, &expected, (int)fault,
                                            memory_order_acq_rel, memory_order_acquire);
}

bool gm_vk_is_quarantined(const gm_vk_device_t *d) {
    if (!d) return true;
    return atomic_load_explicit(&d->submit_fault, memory_order_acquire) != (int)VK_SUCCESS;
}

VkResult gm_vk_fault_code(const gm_vk_device_t *d) {
    if (!d) return VK_ERROR_DEVICE_LOST;
    return (VkResult)atomic_load_explicit(&d->submit_fault, memory_order_acquire);
}

int gm_vk_find_mem_type(const VkPhysicalDeviceMemoryProperties *mp,
                        uint32_t type_bits,
                        VkMemoryPropertyFlags required,
                        VkMemoryPropertyFlags preferred,
                        VkMemoryPropertyFlags avoid) {
    if (!mp) return -1;
    int best = -1;
    int best_score = -1000;
    for (uint32_t i = 0u; i < mp->memoryTypeCount && i < VK_MAX_MEMORY_TYPES; ++i) {
        if ((type_bits & (1u << i)) == 0u) continue;
        VkMemoryPropertyFlags f = mp->memoryTypes[i].propertyFlags;
        if ((f & required) != required) continue;
        int score = 0;
        if (preferred && (f & preferred) == preferred) score += 10;
        if (avoid && (f & avoid) != 0u) score -= 20;
        if (score > best_score) {
            best_score = score;
            best = (int)i;
        }
    }
    return best;
}

int gm_pipecache_load_blob(const gm_vk_device_t *d,
                           const char *path,
                           uint8_t **out_data,
                           size_t *out_len) {
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0u;
    if (!d || !path || !path[0] || !out_data || !out_len) return -EINVAL;

    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return -EINVAL;
    }
    if ((uint64_t)st.st_size < sizeof(gm_pipecache_hdr_t)) {
        close(fd);
        return -EINVAL;
    }
    gm_pipecache_hdr_t hdr;
    if (read(fd, &hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) {
        close(fd);
        return -EIO;
    }
    if (hdr.magic != GM_PIPECACHE_MAGIC || hdr.version != GM_PIPECACHE_VERSION ||
        hdr.payload_len == 0u || hdr.payload_len > d->cache_max_bytes ||
        hdr.vendor_id != d->props.vendorID || hdr.device_id != d->props.deviceID ||
        memcmp(hdr.cache_uuid, d->props.pipelineCacheUUID, VK_UUID_SIZE) != 0 ||
        (uint64_t)st.st_size != sizeof(gm_pipecache_hdr_t) + (uint64_t)hdr.payload_len) {
        close(fd);
        return -EINVAL;
    }

    uint8_t *buf = (uint8_t *)malloc(hdr.payload_len);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t got = 0u;
    while (got < hdr.payload_len) {
        ssize_t n = read(fd, buf + got, hdr.payload_len - got);
        if (n <= 0) {
            free(buf);
            close(fd);
            return -EIO;
        }
        got += (size_t)n;
    }
    close(fd);

    if (gm_fnv1a64(buf, hdr.payload_len) != hdr.fnv1a64) {
        free(buf);
        return -EINVAL;
    }
    *out_data = buf;
    *out_len = hdr.payload_len;
    return 0;
}

int gm_pipecache_save_blob(const gm_vk_device_t *d,
                           const char *path,
                           const uint8_t *data,
                           size_t len) {
    if (!d || !path || !path[0] || !data || len == 0u) return -EINVAL;
    if (len > d->cache_max_bytes) return -EFBIG;

    char tmp_path[640];
    int wn = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%u", path, (unsigned)getpid());
    if (wn <= 0 || (size_t)wn >= sizeof(tmp_path)) return -ENAMETOOLONG;

    (void)unlink(tmp_path);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return -errno;

    gm_pipecache_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic       = GM_PIPECACHE_MAGIC;
    hdr.version     = GM_PIPECACHE_VERSION;
    hdr.vendor_id   = d->props.vendorID;
    hdr.device_id   = d->props.deviceID;
    memcpy(hdr.cache_uuid, d->props.pipelineCacheUUID, VK_UUID_SIZE);
    hdr.payload_len = (uint32_t)len;
    hdr.fnv1a64     = gm_fnv1a64(data, len);

    ssize_t hw = write(fd, &hdr, sizeof(hdr));
    if (hw != (ssize_t)sizeof(hdr)) {
        int e = errno ? errno : EIO;
        close(fd);
        (void)unlink(tmp_path);
        return -e;
    }
    size_t sent = 0u;
    while (sent < len) {
        ssize_t n = write(fd, data + sent, len - sent);
        if (n <= 0) {
            int e = errno ? errno : EIO;
            close(fd);
            (void)unlink(tmp_path);
            return -e;
        }
        sent += (size_t)n;
    }

    /* Best-effort fsync: Seatbelt EPERM/EACCES/ENOTSUP is non-fatal (Safari WebKit.GPU). */
    int fs_rc = d->plat.fsync_fn ? d->plat.fsync_fn(d->plat.ctx, fd) : fsync(fd);
    if (fs_rc != 0) {
        int e = errno;
        if (e != EPERM && e != EACCES && e != ENOTSUP && e != EOPNOTSUPP && e != EINVAL) {
            close(fd);
            (void)unlink(tmp_path);
            return -e;
        }
    }
    close(fd);

    if (rename(tmp_path, path) != 0) {
        int e = errno ? errno : EIO;
        (void)unlink(tmp_path);
        return -e;
    }
    return 0;
}

int gm_pipecache_flush_sync(gm_vk_device_t *d) {
    if (!d || !d->ok || !d->disk_cache_enabled || d->pc == VK_NULL_HANDLE || !d->cache_path[0])
        return 0;
    if (!d->vk.get_pipeline_cache_data) return 0;

    size_t sz = 0u;
    if (d->vk.get_pipeline_cache_data(d->dev, d->pc, &sz, NULL) != VK_SUCCESS || sz == 0u)
        return 0;
    if (sz > d->cache_max_bytes) return -EFBIG;

    uint8_t *buf = (uint8_t *)malloc(sz);
    if (!buf) return -ENOMEM;
    if (d->vk.get_pipeline_cache_data(d->dev, d->pc, &sz, buf) != VK_SUCCESS || sz == 0u) {
        free(buf);
        return -EIO;
    }
    int rc = gm_pipecache_save_blob(d, d->cache_path, buf, sz);
    free(buf);
    if (rc == 0) {
        uint64_t now = d->plat.now_ns_fn ? d->plat.now_ns_fn(d->plat.ctx) : gm_posix_now_ns(NULL);
        atomic_store_explicit(&d->last_save_ns, now, memory_order_release);
        atomic_store_explicit(&d->compiles_since_save, 0u, memory_order_release);
    }
    return rc;
}

static void gm_pipecache_bg_save(void *arg) {
    gm_vk_device_t *d = (gm_vk_device_t *)arg;
    (void)gm_pipecache_flush_sync(d);
    atomic_store_explicit(&d->save_pending, 0, memory_order_release);
}

void gm_pipecache_note_compile(gm_vk_device_t *d, uint64_t elapsed_ns) {
    if (!d || !d->disk_cache_enabled || !d->cache_path[0]) return;
    uint32_t n = atomic_fetch_add_explicit(&d->compiles_since_save, 1u, memory_order_acq_rel) + 1u;
    if (n < GM_PIPECACHE_BATCH_TRIG && elapsed_ns < GM_PIPECACHE_SLOW_NS) return;

    uint64_t now = d->plat.now_ns_fn ? d->plat.now_ns_fn(d->plat.ctx) : gm_posix_now_ns(NULL);
    uint64_t last = atomic_load_explicit(&d->last_save_ns, memory_order_acquire);
    if (last != 0ull && now > last && (now - last) < GM_PIPECACHE_DEBOUNCE_NS) return;

    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&d->save_pending, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        return;
    }
    if (d->plat.dispatch_bg_fn) {
        d->plat.dispatch_bg_fn(d->plat.ctx, gm_pipecache_bg_save, d);
    } else {
        gm_pipecache_bg_save(d);
    }
}

VkResult gm_vk_device_open(gm_vk_device_t *d,
                           const gm_vk_dispatch_t *vk_in,
                           const gm_platform_ops_t *plat_in,
                           bool is_ws) {
    if (!d || !vk_in) return VK_ERROR_INITIALIZATION_FAILED;
    memset(d, 0, sizeof(*d));
    d->vk = *vk_in;
    d->plat = plat_in ? *plat_in : gm_platform_posix_default();
    d->is_ws = is_ws;
    d->cache_max_bytes = is_ws ? GM_PIPECACHE_CAP_WS : GM_PIPECACHE_CAP_APP;
    atomic_init(&d->submit_fault, (int)VK_SUCCESS);
    atomic_init(&d->save_pending, 0);
    atomic_init(&d->compiles_since_save, 0u);
    atomic_init(&d->last_save_ns, 0ull);
    gm_mutex_init(&d->init_mu, GM_LOCK_RANK_DEV_INIT, "dev_init_mu");
    gm_mutex_init(&d->queue_mu, GM_LOCK_RANK_QUEUE, "queue_mu");
    gm_mutex_init(&d->compute_q_mu, GM_LOCK_RANK_QUEUE, "compute_q_mu");

    /* Configure Darwin RADV disk cache before opening instance. */
    const bool no_disk = gm_vk_env_eq(&d->plat, "GARNET_NO_DISK_CACHE", "1") ||
                         gm_vk_env_eq(&d->plat, "GARNET_NOPCACHE", "1");
    d->disk_cache_enabled = !no_disk;
    if (no_disk) {
        if (d->plat.setenv_fn) d->plat.setenv_fn(d->plat.ctx, "MESA_SHADER_CACHE_DISABLE", "true", 1);
    } else if (d->plat.user_cache_dir_fn) {
        char udir[384];
        if (d->plat.user_cache_dir_fn(d->plat.ctx, udir, sizeof(udir)) == 0 && udir[0]) {
            char radv_dir[512];
            snprintf(radv_dir, sizeof(radv_dir), "%s/org.garnet.radv-cache", udir);
            if (d->plat.setenv_fn) d->plat.setenv_fn(d->plat.ctx, "MESA_SHADER_CACHE_DIR", radv_dir, 0);
            snprintf(d->cache_path, sizeof(d->cache_path), "%s/garnet-pipecache.%s.bin",
                     udir, is_ws ? "WindowServer" : "app");
        }
    }
    snprintf(d->seed_path, sizeof(d->seed_path), "/private/var/tmp/garnet-pipecache.bin");

    if (d->vk.radv_set_service_class)
        d->vk.radv_set_service_class("GarnetAccelerator");

    /* Compute Vulkan 1.4 request mask (WindowServer strictly 0 per M4EX06). */
    d->vulkan14_paths = gm_gate_vulkan14_requests(
        is_ws,
        gm_vk_env_str(&d->plat, "GARNET_METALFX_BACKEND"),
        gm_vk_env_str(&d->plat, "GARNET_METALFX_FRAMEGEN"),
        gm_vk_env_str(&d->plat, "GARNET_METAL4"));

    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "GarnetMetal",
        .apiVersion = d->vulkan14_paths ? VK_API_VERSION_1_4 : VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    if (!d->vk.create_instance || !d->vk.enumerate_physical_devices || !d->vk.create_device)
        return VK_ERROR_INITIALIZATION_FAILED;

    VkResult r = d->vk.create_instance(&ici, NULL, &d->inst);
    if (r != VK_SUCCESS) return r;

    uint32_t pd_cnt = 1u;
    r = d->vk.enumerate_physical_devices(d->inst, &pd_cnt, &d->pd);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || pd_cnt == 0u || d->pd == VK_NULL_HANDLE) {
        if (d->vk.destroy_instance) d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    if (d->vk.get_pd_properties) d->vk.get_pd_properties(d->pd, &d->props);
    if (d->vk.get_pd_memory_properties) d->vk.get_pd_memory_properties(d->pd, &d->mem_props);
    d->vk_api_version = d->props.apiVersion ? d->props.apiVersion : app.apiVersion;

    /* Discover graphics and optional dedicated async compute queues. */
    uint32_t qf_cnt = 0u;
    if (d->vk.get_pd_queue_family_properties)
        d->vk.get_pd_queue_family_properties(d->pd, &qf_cnt, NULL);
    VkQueueFamilyProperties qfs[16];
    if (qf_cnt > 16u) qf_cnt = 16u;
    if (qf_cnt > 0u && d->vk.get_pd_queue_family_properties)
        d->vk.get_pd_queue_family_properties(d->pd, &qf_cnt, qfs);

    uint32_t gfx_qfi = UINT32_MAX, comp_qfi = UINT32_MAX;
    for (uint32_t i = 0u; i < qf_cnt; ++i) {
        if (gfx_qfi == UINT32_MAX && (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            gfx_qfi = i;
        else if (comp_qfi == UINT32_MAX &&
                 (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) &&
                 !(qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
            comp_qfi = i;
    }
    if (gfx_qfi == UINT32_MAX) gfx_qfi = 0u;
    d->gfx_qfi = gfx_qfi;
    d->compute_qfi = (comp_qfi != UINT32_MAX) ? comp_qfi : gfx_qfi;
    d->async_compute_on = (comp_qfi != UINT32_MAX && !gm_vk_env_eq(&d->plat, "GARNET_NO_ASYNC_COMPUTE", "1"));

    /* Enumerate supported device extensions. */
    uint32_t ext_cnt = 0u;
    if (d->vk.enumerate_device_ext_properties)
        d->vk.enumerate_device_ext_properties(d->pd, NULL, &ext_cnt, NULL);
    VkExtensionProperties *avail = ext_cnt ? (VkExtensionProperties *)calloc(ext_cnt, sizeof(*avail)) : NULL;
    if (avail && d->vk.enumerate_device_ext_properties)
        d->vk.enumerate_device_ext_properties(d->pd, NULL, &ext_cnt, avail);

    /* Query core + Vulkan 1.2 + Vulkan 1.3 + compute derivatives features. */
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
    };
    VkPhysicalDeviceVulkan13Features vk13_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = &deriv_avail,
    };
    VkPhysicalDeviceVulkan12Features vk12_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &vk13_avail,
    };
    VkPhysicalDeviceVulkan11Features vk11_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &vk12_avail,
    };
    VkPhysicalDeviceFeatures2 f2_avail = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &vk11_avail,
    };
    if (d->vk.get_pd_features2) d->vk.get_pd_features2(d->pd, &f2_avail);
    d->feats.shader_int64 = (f2_avail.features.shaderInt64 != VK_FALSE);

    const bool gpl_killed = gm_vk_env_eq(&d->plat, "GARNET_GPL", "0") ||
                            (access("/private/tmp/garnet-nogpl", F_OK) == 0);
    const char *en_exts[32];
    uint32_t n_exts = 0u;
    #define GM_TRY_EXT(NAME, FIELD, COND) do { \
        if ((COND) && avail && gm_vk_has_ext(avail, ext_cnt, (NAME)) && n_exts < 32u) { \
            en_exts[n_exts++] = (NAME); \
            d->feats.FIELD = true; \
        } \
    } while (0)

    GM_TRY_EXT(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME, push_descriptor, true);
    GM_TRY_EXT(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME, external_memory_host, true);
    GM_TRY_EXT(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME, gpl, !gpl_killed);
    GM_TRY_EXT(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME, host_image_copy,
               !gm_vk_env_eq(&d->plat, "GARNET_NO_HIC", "1"));
    GM_TRY_EXT(VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME, unified_image_layouts,
               !gm_vk_env_eq(&d->plat, "GARNET_NO_UNIFIED_LAYOUT", "1"));
    GM_TRY_EXT(VK_EXT_MESH_SHADER_EXTENSION_NAME, mesh_shader, !is_ws);
    GM_TRY_EXT(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME, accel_struct, !is_ws);
    GM_TRY_EXT(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME, ray_tracing_pipeline, !is_ws);
    GM_TRY_EXT(VK_KHR_RAY_QUERY_EXTENSION_NAME, ray_query, !is_ws);
    GM_TRY_EXT(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME, dgc_compute_ies,
               !is_ws && !gm_vk_env_eq(&d->plat, "GARNET_NO_DGC", "1"));
    GM_TRY_EXT(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME, calibrated_timestamps, true);
    GM_TRY_EXT(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME, cooperative_matrix, !is_ws);
    GM_TRY_EXT(VK_KHR_SHADER_BFLOAT16_EXTENSION_NAME, shader_bfloat16, !is_ws);
    GM_TRY_EXT(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME, shader_float8, !is_ws);
    GM_TRY_EXT(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME, compute_derivatives_linear,
               deriv_avail.computeDerivativeGroupLinear != VK_FALSE);
    #undef GM_TRY_EXT

    /* Enable mandatory Vulkan 1.2/1.3 & FSR 4.1 parity features whenever hardware supports them. */
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR deriv_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR,
        .computeDerivativeGroupQuads  = deriv_avail.computeDerivativeGroupQuads,
        .computeDerivativeGroupLinear = deriv_avail.computeDerivativeGroupLinear,
    };
    VkPhysicalDeviceVulkan13Features vk13_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .pNext = (deriv_en.computeDerivativeGroupQuads || deriv_en.computeDerivativeGroupLinear) ? &deriv_en : NULL,
        .pipelineCreationCacheControl = vk13_avail.pipelineCreationCacheControl,
        .synchronization2             = vk13_avail.synchronization2,
        .shaderIntegerDotProduct      = vk13_avail.shaderIntegerDotProduct,
        .maintenance4                 = vk13_avail.maintenance4,
        .subgroupSizeControl          = vk13_avail.subgroupSizeControl,
        .computeFullSubgroups         = vk13_avail.computeFullSubgroups,
    };
    VkPhysicalDeviceVulkan12Features vk12_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &vk13_en,
        .bufferDeviceAddress          = vk12_avail.bufferDeviceAddress,
        .descriptorIndexing           = vk12_avail.descriptorIndexing,
        .timelineSemaphore            = vk12_avail.timelineSemaphore,
        .scalarBlockLayout            = vk12_avail.scalarBlockLayout,
        .shaderFloat16                = vk12_avail.shaderFloat16,
        .shaderInt8                   = vk12_avail.shaderInt8,
        .vulkanMemoryModel            = vk12_avail.vulkanMemoryModel,
        .vulkanMemoryModelDeviceScope = (vk12_avail.vulkanMemoryModel && vk12_avail.vulkanMemoryModelDeviceScope)
                                            ? VK_TRUE : VK_FALSE,
    };
    VkPhysicalDeviceVulkan11Features vk11_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
        .pNext = &vk12_en,
        .storageBuffer16BitAccess     = vk11_avail.storageBuffer16BitAccess,
        .variablePointers             = vk11_avail.variablePointers,
        .variablePointersStorageBuffer = vk11_avail.variablePointersStorageBuffer,
    };

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qcis[2];
    uint32_t n_qcis = 1u;
    qcis[0] = (VkDeviceQueueCreateInfo){
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = d->gfx_qfi,
        .queueCount = 1u,
        .pQueuePriorities = &prio,
    };
    if (d->async_compute_on) {
        qcis[1] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = d->compute_qfi,
            .queueCount = 1u,
            .pQueuePriorities = &prio,
        };
        n_qcis = 2u;
    }

    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &vk11_en,
        .queueCreateInfoCount = n_qcis,
        .pQueueCreateInfos = qcis,
        .enabledExtensionCount = n_exts,
        .ppEnabledExtensionNames = n_exts ? en_exts : NULL,
    };
    r = d->vk.create_device(d->pd, &dci, NULL, &d->dev);
    free(avail);
    if (r != VK_SUCCESS) {
        if (d->vk.destroy_instance) d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
        return r;
    }

    /* Record negotiated feature state. */
    d->feats.buffer_device_address            = vk12_en.bufferDeviceAddress != VK_FALSE;
    d->feats.descriptor_indexing              = vk12_en.descriptorIndexing != VK_FALSE;
    d->feats.timeline_semaphore               = vk12_en.timelineSemaphore != VK_FALSE;
    d->feats.scalar_block_layout              = vk12_en.scalarBlockLayout != VK_FALSE;
    d->feats.shader_float16                   = vk12_en.shaderFloat16 != VK_FALSE;
    d->feats.shader_int8                      = vk12_en.shaderInt8 != VK_FALSE;
    d->feats.storage_buffer_16bit             = vk11_en.storageBuffer16BitAccess != VK_FALSE;
    d->feats.storage_buffer_8bit              = vk12_avail.storageBuffer8BitAccess != VK_FALSE;
    d->feats.variable_pointers                = vk11_en.variablePointers != VK_FALSE;
    d->feats.maintenance4                     = vk13_en.maintenance4 != VK_FALSE;
    d->feats.subgroup_size_control            = vk13_en.subgroupSizeControl != VK_FALSE;
    d->feats.compute_full_subgroups           = vk13_en.computeFullSubgroups != VK_FALSE;
    d->feats.pipeline_cache_control           = vk13_en.pipelineCreationCacheControl != VK_FALSE;
    d->feats.vulkan_memory_model              = vk12_en.vulkanMemoryModel != VK_FALSE;
    d->feats.vulkan_memory_model_device_scope = vk12_en.vulkanMemoryModelDeviceScope != VK_FALSE;
    d->feats.shader_integer_dot_product       = vk13_en.shaderIntegerDotProduct != VK_FALSE;
    d->feats.synchronization2                 = vk13_en.synchronization2 != VK_FALSE;
    d->feats.compute_derivatives_linear       = deriv_en.computeDerivativeGroupLinear != VK_FALSE;
    d->feats.compute_derivatives_quads        = deriv_en.computeDerivativeGroupQuads != VK_FALSE;
    d->feats.garnet_swmmac                    = d->feats.cooperative_matrix && !is_ws;

    if (d->vk.get_device_queue) {
        d->vk.get_device_queue(d->dev, d->gfx_qfi, 0u, &d->gfx_q);
        d->vk.get_device_queue(d->dev, d->compute_qfi, 0u, &d->compute_q);
    }

    /* Derive Dual-BAR policy via IORegistry callback (or memory heap totals). */
    uint64_t bar0_bytes = 0ull, vram_bytes = 0ull;
    if (d->plat.query_bar0_bytes_fn) {
        (void)d->plat.query_bar0_bytes_fn(d->plat.ctx, &bar0_bytes, &vram_bytes);
    }
    if (vram_bytes == 0ull) {
        for (uint32_t i = 0u; i < d->mem_props.memoryHeapCount && i < VK_MAX_MEMORY_HEAPS; ++i) {
            if (d->mem_props.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
                if (d->mem_props.memoryHeaps[i].size > vram_bytes)
                    vram_bytes = d->mem_props.memoryHeaps[i].size;
            }
        }
    }
    d->bar = gm_vk_derive_bar_policy(bar0_bytes, vram_bytes,
                                     gm_vk_env_eq(&d->plat, "GARNET_SHARED_VRAM", "1"));

    /* Create VkPipelineCache seeded from per-process cache (or read-only WS cold seed). */
    if (d->vk.create_pipeline_cache) {
        uint8_t *seed_blob = NULL;
        size_t seed_len = 0u;
        if (d->disk_cache_enabled) {
            if (d->cache_path[0])
                (void)gm_pipecache_load_blob(d, d->cache_path, &seed_blob, &seed_len);
            if (!seed_blob && !is_ws && d->seed_path[0])
                (void)gm_pipecache_load_blob(d, d->seed_path, &seed_blob, &seed_len);
        }
        VkPipelineCacheCreateInfo pcci = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO,
            .initialDataSize = seed_len,
            .pInitialData = seed_blob,
        };
        (void)d->vk.create_pipeline_cache(d->dev, &pcci, NULL, &d->pc);
        free(seed_blob);
    }

    d->ok = true;
    return VK_SUCCESS;
}

void gm_vk_device_close(gm_vk_device_t *d) {
    if (!d) return;
    if (d->ok && d->disk_cache_enabled && !gm_vk_is_quarantined(d))
        (void)gm_pipecache_flush_sync(d);
    if (d->pc != VK_NULL_HANDLE && d->vk.destroy_pipeline_cache) {
        d->vk.destroy_pipeline_cache(d->dev, d->pc, NULL);
        d->pc = VK_NULL_HANDLE;
    }
    if (d->dev != VK_NULL_HANDLE && d->vk.destroy_device) {
        d->vk.destroy_device(d->dev, NULL);
        d->dev = VK_NULL_HANDLE;
    }
    if (d->inst != VK_NULL_HANDLE && d->vk.destroy_instance) {
        d->vk.destroy_instance(d->inst, NULL);
        d->inst = VK_NULL_HANDLE;
    }
    d->ok = false;
    gm_mutex_destroy(&d->compute_q_mu);
    gm_mutex_destroy(&d->queue_mu);
    gm_mutex_destroy(&d->init_mu);
}
