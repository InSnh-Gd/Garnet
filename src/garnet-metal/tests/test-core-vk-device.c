/*
 * test-core-vk-device.c - Linux ASan+UBSan Mock-VkDevice suite for core/gm_vk_device.c:
 * Vulkan 1.3/1.4 & FSR 4.1 feature negotiation, Dual-BAR Small-BAR vs Full-BAR policy,
 * DEVICE_LOST quarantine latch, Seatbelt non-fatal fsync on VkPipelineCache save,
 * async coalesced save, T1 feedback telemetry, and WindowServer M4EX06 lock-out.
 */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mock_vk_device.h"
#include "core/gm_vk_device.h"

static void test_feature_negotiation_and_ws_isolation(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Ordinary app: Vulkan 1.4 + all 4 mandatory FSR 4.1 parity features enabled. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.ok);
    assert(dev.vulkan14_paths != 0u);
    assert(dev.feats.vulkan_memory_model && dev.feats.vulkan_memory_model_device_scope);
    assert(dev.feats.shader_integer_dot_product);
    assert(dev.feats.synchronization2);
    assert(dev.feats.compute_derivatives_quads && dev.feats.compute_derivatives_linear);
    assert(dev.feats.pipeline_cache_control);
    assert(dev.feats.cooperative_matrix && dev.feats.garnet_swmmac);
    assert(dev.async_compute_on && dev.compute_qfi != dev.gfx_qfi);
    assert(dev.bar.full_bar && dev.bar.vram_surf_cap == (2048ull << 20));
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));

    /* WindowServer M4EX06: vulkan14_paths == 0, cooperative_matrix & swmmac disabled. */
    gm_vk_device_t ws;
    assert(gm_vk_device_open(&ws, &vk, &plat, true) == VK_SUCCESS);
    assert(ws.vulkan14_paths == 0u);
    assert(!ws.feats.cooperative_matrix && !ws.feats.garnet_swmmac);
    assert(!ws.feats.mesh_shader && !ws.feats.accel_struct);
    gm_vk_device_close(&ws);
    assert(mock_vk_assert_no_leaks(&mv));

    /* Small-BAR fails closed to 512 MiB cap and refuses shared_vram_opt_in. */
    gm_bar_policy_t sb = gm_vk_derive_bar_policy(256ull << 20, 16ull << 30, true);
    assert(!sb.full_bar && sb.vram_surf_cap == (512ull << 20) && !sb.shared_vram_opt_in);
    gm_bar_policy_t fb8 = gm_vk_derive_bar_policy(8ull << 30, 8ull << 30, true);
    assert(fb8.full_bar && fb8.vram_surf_cap == (1024ull << 20) && fb8.shared_vram_opt_in);

    mock_vk_destroy(&mv);
}

static void test_pipecache_seatbelt_fsync_and_quarantine(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    char tmpl[] = "/tmp/gm-pipecache-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    snprintf(dev.cache_path, sizeof(dev.cache_path), "%s/cache.bin", dir);

    /* Simulate Seatbelt EPERM / EACCES / ENOTSUP on fsync: MUST be non-fatal! */
    const int sb_errs[3] = { EPERM, EACCES, ENOTSUP };
    const uint8_t payload[64] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    for (int i = 0; i < 3; ++i) {
        mv.inject_fsync_errno = sb_errs[i];
        assert(gm_pipecache_save_blob(&dev, dev.cache_path, payload, sizeof(payload)) == 0);
        uint8_t *loaded = NULL;
        size_t len = 0u;
        assert(gm_pipecache_load_blob(&dev, dev.cache_path, &loaded, &len) == 0);
        assert(len == sizeof(payload) && memcmp(loaded, payload, sizeof(payload)) == 0);
        free(loaded);
    }
    mv.inject_fsync_errno = 0;

    /* Async save coalescing after 8 compiles or >= 500ms slow compile. */
    dev.disk_cache_enabled = true;
    for (int i = 0; i < 7; ++i) gm_pipecache_note_compile(&dev, 1000000ull);
    assert(atomic_load(&dev.compiles_since_save) == 7u);
    gm_pipecache_note_compile(&dev, 1000000ull); /* 8th triggers flush */
    assert(atomic_load(&dev.compiles_since_save) == 0u);

    /* T1 histogram & Vulkan 1.3 pipeline creation feedback counters. */
    VkPipelineCreationFeedback fb = {
        .flags = VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT |
                 VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT,
        .duration = 42000ull,
    };
    gm_t1_record(&dev.t1, 42000ull, &fb);
    assert(atomic_load(&dev.t1.total_count) == 1ull);
    assert(atomic_load(&dev.t1.fb_cache_hit) == 1ull);
    assert(atomic_load(&dev.t1.bucket_count[0]) == 1ull);

    /* Quarantine latch on VK_ERROR_DEVICE_LOST. */
    assert(!gm_vk_is_quarantined(&dev));
    gm_vk_quarantine(&dev, VK_ERROR_DEVICE_LOST);
    assert(gm_vk_is_quarantined(&dev));
    assert(gm_vk_fault_code(&dev) == VK_ERROR_DEVICE_LOST);

    (void)unlink(dev.cache_path);
    (void)rmdir(dir);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static gm_vk_dispatch_t g_icd_backing;

static PFN_vkVoidFunction VKAPI_CALL strict_icd_gdpa(VkDevice dev, const char *name) {
    if (dev == VK_NULL_HANDLE || !name) return NULL;
#define RET_IF(sym, field) if (strcmp(name, (sym)) == 0) return (PFN_vkVoidFunction)g_icd_backing.field
    RET_IF("vkDestroyDevice", destroy_device);
    RET_IF("vkGetDeviceQueue", get_device_queue);
    RET_IF("vkDeviceWaitIdle", device_wait_idle);
    RET_IF("vkQueueSubmit", queue_submit);
    RET_IF("vkQueueWaitIdle", queue_wait_idle);
    RET_IF("vkCreatePipelineCache", create_pipeline_cache);
    RET_IF("vkDestroyPipelineCache", destroy_pipeline_cache);
    RET_IF("vkGetPipelineCacheData", get_pipeline_cache_data);
    RET_IF("vkCreateBuffer", create_buffer);
    RET_IF("vkDestroyBuffer", destroy_buffer);
    RET_IF("vkGetBufferDeviceAddress", get_buffer_device_address);
    RET_IF("vkCmdPushDescriptorSetKHR", cmd_push_descriptor_set);
    RET_IF("vkCmdPipelineBarrier2", cmd_pipeline_barrier2);
    RET_IF("vkCmdDispatch", cmd_dispatch);
    RET_IF("vkCmdDraw", cmd_draw);
#undef RET_IF
    return NULL;
}

static PFN_vkVoidFunction VKAPI_CALL strict_icd_gipa(VkInstance inst, const char *name) {
    if (!name) return NULL;
    /* Stage 1 (pre-instance): Vulkan ICD spec ONLY exposes global entry points. */
    if (inst == VK_NULL_HANDLE) {
        if (strcmp(name, "vkCreateInstance") == 0)
            return (PFN_vkVoidFunction)g_icd_backing.create_instance;
        return NULL;
    }
    /* Stage 2 (post-vkCreateInstance): instance + physical-device procs + vkGetDeviceProcAddr. */
#define RET_IF(sym, field) if (strcmp(name, (sym)) == 0) return (PFN_vkVoidFunction)g_icd_backing.field
    RET_IF("vkDestroyInstance", destroy_instance);
    RET_IF("vkEnumeratePhysicalDevices", enumerate_physical_devices);
    RET_IF("vkGetPhysicalDeviceProperties", get_pd_properties);
    RET_IF("vkGetPhysicalDeviceProperties2", get_pd_properties2);
    RET_IF("vkGetPhysicalDeviceFeatures", get_pd_features);
    RET_IF("vkGetPhysicalDeviceFeatures2", get_pd_features2);
    RET_IF("vkGetPhysicalDeviceMemoryProperties", get_pd_memory_properties);
    RET_IF("vkGetPhysicalDeviceQueueFamilyProperties", get_pd_queue_family_properties);
    RET_IF("vkEnumerateDeviceExtensionProperties", enumerate_device_ext_properties);
    RET_IF("vkGetPhysicalDeviceFormatProperties", get_pd_format_properties);
    RET_IF("vkGetPhysicalDeviceImageFormatProperties", get_pd_image_format_properties);
    RET_IF("vkCreateDevice", create_device);
    RET_IF("vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR", get_pd_coop_matrix_props);
#undef RET_IF
    if (strcmp(name, "vkGetDeviceProcAddr") == 0)
        return (PFN_vkVoidFunction)strict_icd_gdpa;
    return NULL;
}

static void test_three_stage_icd_proc_resolution(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_fill_dispatch(&g_icd_backing);
    gm_platform_ops_t plat;
    mock_vk_fill_platform(&mv, &plat);

    /* Supply ONLY get_instance_proc_addr — every other slot starts NULL. */
    gm_vk_dispatch_t vk;
    memset(&vk, 0, sizeof(vk));
    vk.get_instance_proc_addr = strict_icd_gipa;

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.ok);
    assert(dev.inst != VK_NULL_HANDLE);
    assert(dev.pd != VK_NULL_HANDLE);
    assert(dev.dev != VK_NULL_HANDLE);
    assert(dev.gfx_q != VK_NULL_HANDLE);
    assert(dev.pc != VK_NULL_HANDLE);
    assert(dev.vk.get_device_proc_addr == strict_icd_gdpa);
    assert(dev.vk.cmd_dispatch == g_icd_backing.cmd_dispatch);
    assert(dev.vk.cmd_draw == g_icd_backing.cmd_draw);
    assert(dev.vk.cmd_push_descriptor_set == g_icd_backing.cmd_push_descriptor_set);
    assert(dev.vk.get_buffer_device_address == g_icd_backing.get_buffer_device_address);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_feature_negotiation_and_ws_isolation();
    test_pipecache_seatbelt_fsync_and_quarantine();
    test_three_stage_icd_proc_resolution();
    puts("PASS test-core-vk-device");
    return 0;
}
