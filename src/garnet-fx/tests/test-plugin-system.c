#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include "garnet_fx_config_pure.h"
#include "garnet_plugin_host.h"

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef GARNET_PLUGIN_WRAP_MALLOC
/* Linker --wrap counters proving zero heap allocations on the hot encode() path. */
extern void *__real_malloc(size_t size);
extern void *__real_calloc(size_t nmemb, size_t size);
extern void *__real_realloc(void *ptr, size_t size);

static _Atomic int g_track_allocs = 0;
static _Atomic uint64_t g_hotpath_alloc_count = 0u;

void *__wrap_malloc(size_t size) {
    if (atomic_load_explicit(&g_track_allocs, memory_order_relaxed))
        atomic_fetch_add_explicit(&g_hotpath_alloc_count, 1u, memory_order_relaxed);
    return __real_malloc(size);
}
void *__wrap_calloc(size_t nmemb, size_t size) {
    if (atomic_load_explicit(&g_track_allocs, memory_order_relaxed))
        atomic_fetch_add_explicit(&g_hotpath_alloc_count, 1u, memory_order_relaxed);
    return __real_calloc(nmemb, size);
}
void *__wrap_realloc(void *ptr, size_t size) {
    if (atomic_load_explicit(&g_track_allocs, memory_order_relaxed))
        atomic_fetch_add_explicit(&g_hotpath_alloc_count, 1u, memory_order_relaxed);
    return __real_realloc(ptr, size);
}
#endif

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static void write_file_str(const char *path, const char *content) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    size_t n = strlen(content);
    assert(fwrite(content, 1u, n, f) == n);
    assert(fclose(f) == 0);
}

static void copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    assert(in != NULL);
    FILE *out = fopen(dst, "wb");
    assert(out != NULL);
    uint8_t buf[8192];
    size_t n;
    while ((n = fread(buf, 1u, sizeof(buf), in)) > 0u) {
        assert(fwrite(buf, 1u, n, out) == n);
    }
    fclose(in);
    fclose(out);
}

typedef struct {
    bool allow_read;
    bool allow_map;
    bool quarantine;
    int read_calls;
} test_hooks_t;

static bool hook_sb_read(void *ctx, const char *path) {
    (void)path;
    test_hooks_t *h = (test_hooks_t *)ctx;
    h->read_calls++;
    return h->allow_read;
}

static bool hook_sb_map(void *ctx, const char *path) {
    (void)path;
    test_hooks_t *h = (test_hooks_t *)ctx;
    return h->allow_map;
}

static bool hook_quarantine(void *ctx, const char *path) {
    (void)path;
    test_hooks_t *h = (test_hooks_t *)ctx;
    return h->quarantine;
}

static void test_sha256_vectors(void) {
    char hex[65];
    garnet_plugin_sha256_hex("", 0u, hex);
    assert(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    garnet_plugin_sha256_hex("abc", 3u, hex);
    assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
}

static void test_config_precedence_and_guards(const char *tmp_root) {
    const char *fx_json =
        "{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"upscaler\": \"fsr3\",\n"
        "  \"framegen\": \"mlfg\",\n"
        "  \"pluginId\": \"org.garnet.example.global\",\n"
        "  \"appOverrides\": {\n"
        "    \"com.example.game\": {\n"
        "      \"upscaler\": \"apple\",\n"
        "      \"framegen\": \"plugin\",\n"
        "      \"pluginId\": \"org.garnet.example.template-fg\"\n"
        "    }\n"
        "  }\n"
        "}\n";

    const char *prof_json =
        "{\n"
        "  \"schemaVersion\": 1,\n"
        "  \"profiles\": [\n"
        "    {\n"
        "      \"id\": \"com.other.game\",\n"
        "      \"bundleIdentifier\": \"com.other.game\",\n"
        "      \"fxUpscaler\": \"fsr3\",\n"
        "      \"fxFramegen\": \"off\"\n"
        "    }\n"
        "  ]\n"
        "}\n";

    /* 1. Global default from fx-config.json */
    garnet_fx_resolved_config_t r = garnet_fx_config_resolve_pure(
        false, "com.unmatched.app", "unmatched", NULL,
        fx_json, strlen(fx_json), prof_json, strlen(prof_json));
    assert(r.upscaler == GARNET_FX_UPSCALER_FSR3);
    assert(r.framegen == GARNET_FX_FRAMEGEN_MLFG);
    assert(r.upscaler_source == GARNET_FX_SRC_GLOBAL_JSON);
    assert(strcmp(r.plugin_id, "org.garnet.example.global") == 0);
    assert(!r.matched_app_override);

    /* 2. Per-app override in fx-config.json beats global */
    r = garnet_fx_config_resolve_pure(
        false, "COM.EXAMPLE.GAME", "gamebin", NULL,
        fx_json, strlen(fx_json), prof_json, strlen(prof_json));
    assert(r.matched_app_override);
    assert(r.upscaler == GARNET_FX_UPSCALER_APPLE);
    assert(r.framegen == GARNET_FX_FRAMEGEN_PLUGIN);
    assert(r.upscaler_source == GARNET_FX_SRC_APP_OVERRIDE);
    assert(r.framegen_source == GARNET_FX_SRC_APP_OVERRIDE);
    assert(strcmp(r.plugin_id, "org.garnet.example.template-fg") == 0);

    /* 3. Per-app fallback in app-profiles.json */
    r = garnet_fx_config_resolve_pure(
        false, "com.other.game", "other", NULL,
        fx_json, strlen(fx_json), prof_json, strlen(prof_json));
    assert(r.matched_app_override);
    assert(r.upscaler == GARNET_FX_UPSCALER_FSR3);
    assert(r.framegen == GARNET_FX_FRAMEGEN_OFF);

    /* 4. Environment variables beat per-app override and global JSON */
    garnet_fx_env_inputs_t env = {
        .metalfx_upscaler = "fsr3",
        .metalfx_framegen = "fsr3",
    };
    r = garnet_fx_config_resolve_pure(
        false, "com.example.game", "gamebin", &env,
        fx_json, strlen(fx_json), prof_json, strlen(prof_json));
    assert(r.upscaler == GARNET_FX_UPSCALER_FSR3);
    assert(r.framegen == GARNET_FX_FRAMEGEN_FSR3);
    assert(r.upscaler_source == GARNET_FX_SRC_ENV);
    assert(r.framegen_source == GARNET_FX_SRC_ENV);

    /* 5. WindowServer permanently skipped without reading disk */
    char fx_path[1024];
    snprintf(fx_path, sizeof(fx_path), "%s/fx-config.json", tmp_root);
    write_file_str(fx_path, fx_json);

    test_hooks_t hooks = { .allow_read = true, .allow_map = true, .quarantine = false, .read_calls = 0 };
    r = garnet_fx_config_load_from_paths(
        false, "com.apple.WindowServer", "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer",
        &env, fx_path, NULL, hook_sb_read, &hooks);
    assert(r.upscaler == GARNET_FX_UPSCALER_OFF);
    assert(r.framegen == GARNET_FX_FRAMEGEN_OFF);
    assert(r.disk_skipped_ws);
    assert(hooks.read_calls == 0);

    /* 6. Sandbox denial skips disk cleanly */
    hooks.allow_read = false;
    hooks.read_calls = 0;
    r = garnet_fx_config_load_from_paths(
        false, "com.example.game", "gamebin", NULL, fx_path, NULL, hook_sb_read, &hooks);
    assert(r.disk_skipped_sandbox);
    assert(r.upscaler == GARNET_FX_UPSCALER_AUTO);
    assert(r.framegen == GARNET_FX_FRAMEGEN_AUTO);
    assert(hooks.read_calls == 1);

    /* 7. Symlink fx-config.json rejected via O_NOFOLLOW */
    char sym_path[1024];
    snprintf(sym_path, sizeof(sym_path), "%s/fx-config-sym.json", tmp_root);
    unlink(sym_path);
    assert(symlink(fx_path, sym_path) == 0);
    hooks.allow_read = true;
    r = garnet_fx_config_load_from_paths(
        false, "com.example.game", "gamebin", NULL, sym_path, NULL, hook_sb_read, &hooks);
    assert(r.upscaler == GARNET_FX_UPSCALER_AUTO);
    assert(r.framegen == GARNET_FX_FRAMEGEN_AUTO);
    assert(!r.matched_app_override);
}

typedef struct {
    garnet_fg_owner_kind_t kind;
    _Atomic int *active_mask;
    _Atomic int *conflict_detected;
} mutex_worker_t;

static void *mutex_race_worker(void *arg) {
    mutex_worker_t *w = (mutex_worker_t *)arg;
    const int bit = (w->kind == GARNET_FG_OWNER_METALFX) ? 1 : 2;
    const int other_bit = (w->kind == GARNET_FG_OWNER_METALFX) ? 2 : 1;
    for (int i = 0; i < 20000; ++i) {
        if (garnet_fg_owner_acquire(w->kind)) {
            int prev = atomic_fetch_or_explicit(w->active_mask, bit, memory_order_acq_rel);
            if (prev & other_bit) {
                atomic_store_explicit(w->conflict_detected, 1, memory_order_release);
            }
            atomic_fetch_and_explicit(w->active_mask, ~bit, memory_order_acq_rel);
            garnet_fg_owner_release(w->kind);
        }
    }
    return NULL;
}

static void test_fg_process_mutex(void) {
    garnet_fg_owner_reset_for_test();
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);

    /* MetalFX acquires (re-entrant) and blocks AFMF */
    assert(garnet_fg_owner_acquire(GARNET_FG_OWNER_METALFX));
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_METALFX);
    assert(!garnet_fg_owner_acquire(GARNET_FG_OWNER_AFMF));
    assert(garnet_fg_owner_acquire(GARNET_FG_OWNER_METALFX)); /* refcount = 2 */
    garnet_fg_owner_release(GARNET_FG_OWNER_METALFX);        /* refcount = 1 */
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_METALFX);
    assert(!garnet_fg_owner_acquire(GARNET_FG_OWNER_AFMF));
    garnet_fg_owner_release(GARNET_FG_OWNER_METALFX);        /* refcount = 0 */
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);

    /* AFMF acquires and blocks MetalFX */
    assert(garnet_fg_owner_acquire(GARNET_FG_OWNER_AFMF));
    assert(!garnet_fg_owner_acquire(GARNET_FG_OWNER_METALFX));
    garnet_fg_owner_release(GARNET_FG_OWNER_AFMF);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);

    /* Multithreaded race test */
    _Atomic int active_mask = 0;
    _Atomic int conflict = 0;
    mutex_worker_t w0 = { GARNET_FG_OWNER_METALFX, &active_mask, &conflict };
    mutex_worker_t w1 = { GARNET_FG_OWNER_AFMF,    &active_mask, &conflict };
    pthread_t t0, t1;
    assert(pthread_create(&t0, NULL, mutex_race_worker, &w0) == 0);
    assert(pthread_create(&t1, NULL, mutex_race_worker, &w1) == 0);
    pthread_join(t0, NULL);
    pthread_join(t1, NULL);
    assert(atomic_load(&conflict) == 0);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);
}

static void test_plugin_host_and_e2e(const char *plugins_dir, const char *tmp_root, bool run_bench) {
    const char *plugin_id = "org.garnet.example.template-fg";
    test_hooks_t hooks = { .allow_read = true, .allow_map = true, .quarantine = false };

    garnet_plugin_load_opts_t opts = {
        .plugins_dir = plugins_dir,
        .host_features = GARNET_FG_HOST_FEAT_SHADER_FLOAT16, /* No FP8 required! */
        .required_capabilities = GARNET_FG_CAP_ENGINE_ASSISTED | GARNET_FG_CAP_COLOR_ONLY,
        .sb_can_read = hook_sb_read,
        .sb_can_map_exec = hook_sb_map,
        .has_quarantine = hook_quarantine,
        .hook_ctx = &hooks,
    };

    garnet_loaded_fg_plugin_t loaded;

    /* 1. Quarantine hard-rejection */
    hooks.quarantine = true;
    assert(garnet_plugin_fg_load(plugin_id, &opts, &loaded) == GARNET_PLUGIN_LOAD_ERR_QUARANTINE);
    hooks.quarantine = false;

    /* 2. Sandbox map-exec denial */
    hooks.allow_map = false;
    assert(garnet_plugin_fg_load(plugin_id, &opts, &loaded) == GARNET_PLUGIN_LOAD_ERR_SANDBOX);
    hooks.allow_map = true;

    /* 3. Dynamic required_host_features gating rejects when SHADER_FLOAT16 is missing */
    opts.host_features = 0ull;
    assert(garnet_plugin_fg_load(plugin_id, &opts, &loaded) == GARNET_PLUGIN_LOAD_ERR_HOST_FEATURES);
    opts.host_features = GARNET_FG_HOST_FEAT_SHADER_FLOAT16;

    /* 4. Capability gating rejects unadvertised capability */
    opts.required_capabilities = GARNET_FG_CAP_BGR10A2_HDR10;
    assert(garnet_plugin_fg_load(plugin_id, &opts, &loaded) == GARNET_PLUGIN_LOAD_ERR_CAPABILITIES);
    opts.required_capabilities = GARNET_FG_CAP_ENGINE_ASSISTED | GARNET_FG_CAP_COLOR_ONLY;

    /* 5. Symlink bundle rejection */
    char sym_plugins[1024];
    snprintf(sym_plugins, sizeof(sym_plugins), "%s/sym-plugins", tmp_root);
    mkdir(sym_plugins, 0755);
    char src_bundle[1024], sym_bundle[1024];
    snprintf(src_bundle, sizeof(src_bundle), "%s/%s.garnetfx", plugins_dir, plugin_id);
    snprintf(sym_bundle, sizeof(sym_bundle), "%s/%s.garnetfx", sym_plugins, plugin_id);
    unlink(sym_bundle);
    assert(symlink(src_bundle, sym_bundle) == 0);
    garnet_plugin_load_opts_t sym_opts = opts;
    sym_opts.plugins_dir = sym_plugins;
    assert(garnet_plugin_fg_load(plugin_id, &sym_opts, &loaded) == GARNET_PLUGIN_LOAD_ERR_SYMLINK);

    /* 6. Tampered binary SHA-256 mismatch rejection */
    char bad_plugins[1024], bad_bundle[1024], bad_contents[1024], bad_macos[1024];
    snprintf(bad_plugins, sizeof(bad_plugins), "%s/bad-sha-plugins", tmp_root);
    snprintf(bad_bundle, sizeof(bad_bundle), "%s/%s.garnetfx", bad_plugins, plugin_id);
    snprintf(bad_contents, sizeof(bad_contents), "%s/Contents", bad_bundle);
    snprintf(bad_macos, sizeof(bad_macos), "%s/MacOS", bad_contents);
    mkdir(bad_plugins, 0755);
    mkdir(bad_bundle, 0755);
    mkdir(bad_contents, 0755);
    mkdir(bad_macos, 0755);
    char src_manifest[1024], dst_manifest[1024], dst_lib[1024];
    snprintf(src_manifest, sizeof(src_manifest), "%s/Contents/manifest.json", src_bundle);
    snprintf(dst_manifest, sizeof(dst_manifest), "%s/manifest.json", bad_contents);
    copy_file(src_manifest, dst_manifest);
#ifdef __APPLE__
    snprintf(dst_lib, sizeof(dst_lib), "%s/libgarnet_template_fg.dylib", bad_macos);
#else
    snprintf(dst_lib, sizeof(dst_lib), "%s/libgarnet_template_fg.so", bad_macos);
#endif
    write_file_str(dst_lib, "tampered-plugin-binary-bytes");
    garnet_plugin_load_opts_t bad_opts = opts;
    bad_opts.plugins_dir = bad_plugins;
    assert(garnet_plugin_fg_load(plugin_id, &bad_opts, &loaded) == GARNET_PLUGIN_LOAD_ERR_SHA256);

    /* 7. End-to-end valid load of real built template plugin (non-FP8 host!) */
    assert(garnet_plugin_fg_load(plugin_id, &opts, &loaded) == GARNET_PLUGIN_LOAD_OK);
    assert(strcmp(loaded.descriptor.plugin_id, plugin_id) == 0);
    assert(loaded.descriptor.interface_count == 1u);
    assert(strcmp(loaded.descriptor.interface_ids[0], GARNET_FRAMEGEN_INTERFACE_ID) == 0);
    assert((loaded.vtable->capabilities & GARNET_FG_CAP_ENGINE_ASSISTED) != 0u);
    assert((loaded.vtable->capabilities & GARNET_FG_CAP_COLOR_ONLY) != 0u);
    assert(loaded.vtable->required_host_features == GARNET_FG_HOST_FEAT_SHADER_FLOAT16);

    /* 8. Direct create -> configure -> encode -> async release -> destroy */
    int dummy_dev = 1, dummy_cmd = 2, dummy_upscaler = 3;
    garnet_vk_device_borrow_v1_t vk_borrow = {
        .struct_size = (uint32_t)sizeof(vk_borrow),
        .vk_api_version = (1u << 22) | (4u << 12),
        .instance = &dummy_dev,
        .physical_device = &dummy_dev,
        .device = &dummy_dev,
        .queue = &dummy_dev,
        .host_features = opts.host_features,
    };
    garnet_fg_host_v1_t fg_host = {
        .struct_size = (uint32_t)sizeof(fg_host),
        .backend_kind = GARNET_GPU_BACKEND_VULKAN_1_4,
        .vk = &vk_borrow,
        .bundle_resource_dir = loaded.resource_dir,
    };
    garnet_fg_create_desc_v1_t cdesc = {
        .struct_size = (uint32_t)sizeof(cdesc),
        .flags = GARNET_FG_CREATE_HDR | GARNET_FG_CREATE_PAIRED_UPSCALER,
        .input_width = 1920u,
        .input_height = 1080u,
        .output_width = 3840u,
        .output_height = 2160u,
        .max_generated_frames = 1u,
        .paired_upscaler_handle = &dummy_upscaler,
        .paired_upscaler_plugin_id = plugin_id,
    };
    void *inst = loaded.vtable->create(&fg_host, &cdesc);
    assert(inst != NULL);

    float phase = 0.5f;
    assert(loaded.vtable->configure(inst, GARNET_FG_CFG_INTERP_T_F32, 0u, &phase) == GARNET_PLUGIN_OK);
    float bad_phase = 1.5f;
    assert(loaded.vtable->configure(inst, GARNET_FG_CFG_INTERP_T_F32, 0u, &bad_phase) != GARNET_PLUGIN_OK);

    garnet_fg_frame_v1_t frame;
    memset(&frame, 0, sizeof(frame));
    frame.struct_size = (uint32_t)sizeof(frame);
    frame.frame_id = 42u;
    frame.curr_color.native_image = 0x1001ull;
    frame.prev_color.native_image = 0x1002ull;
    frame.output.native_image = 0x1003ull;
    frame.interp_t = 0.5f;
    frame.generated_frame_index = 0u;
    frame.generated_frame_count = 1u;
    frame.delta_time_seconds = 1.0f / 120.0f;

    garnet_fg_submission_v1_t sub = { NULL, NULL };
    assert(garnet_plugin_fg_encode_direct(loaded.vtable, inst, &dummy_cmd, &frame, &sub) == GARNET_PLUGIN_OK);
    assert(sub.release != NULL);
    sub.release(sub.context);

#if GARNET_PLUGIN_HOST_HAS_VULKAN
    /* 9. MetalFX adapter + AFMF adapter + process-wide mutex interaction */
    garnet_fg_owner_reset_for_test();
    garnet_fx_provider_t metal_prov;
    assert(garnet_plugin_fg_init_provider(&loaded, &metal_prov));
    garnet_afmf_ml_backend_t afmf_be;
    assert(garnet_plugin_fg_init_afmf_backend(&loaded, &afmf_be));

    garnet_fx_vk_host_t fx_host = {
        .abi_version = GARNET_FX_PROVIDER_ABI_VERSION_2,
        .struct_size = (uint32_t)sizeof(fx_host),
        .instance = (VkInstance)&dummy_dev,
        .physical_device = (VkPhysicalDevice)&dummy_dev,
        .device = (VkDevice)&dummy_dev,
        .queue = (VkQueue)&dummy_dev,
        .host_features = opts.host_features,
    };
    garnet_fx_effect_desc_t fx_desc = {
        .input_extent = {1920u, 1080u},
        .output_extent = {3840u, 2160u},
        .color_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .output_format = VK_FORMAT_R16G16B16A16_SFLOAT,
        .hdr = VK_TRUE,
        .struct_size = (uint32_t)sizeof(fx_desc),
    };
    void *metal_inst = metal_prov.create_frame_interpolator(&fx_host, &fx_desc);
    assert(metal_inst != NULL);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_METALFX);

    /* While MetalFX adapter owns FG, AFMF adapter create must be refused (no double interpolation) */
    assert(afmf_be.create(&fx_host, 1920u, 1080u, VK_FORMAT_B8G8R8A8_UNORM, 2u) == NULL);

    garnet_fx_frame_t fx_frame;
    memset(&fx_frame, 0, sizeof(fx_frame));
    fx_frame.struct_size = (uint32_t)sizeof(fx_frame);
    fx_frame.color.image = (VkImage)(uintptr_t)0x2001ull;
    fx_frame.previous_color.image = (VkImage)(uintptr_t)0x2002ull;
    fx_frame.output.image = (VkImage)(uintptr_t)0x2003ull;
    fx_frame.delta_time_seconds = 1.0f / 120.0f;

    garnet_fx_submission_t fx_sub = { NULL, NULL };
    assert(metal_prov.encode_frame_interpolator(metal_inst, (VkCommandBuffer)&dummy_cmd, &fx_frame, &fx_sub) == VK_SUCCESS);
    assert(fx_sub.release != NULL);
    fx_sub.release(fx_sub.context);

    if (run_bench) {
        const uint64_t iters = 200000u;
#ifdef GARNET_PLUGIN_WRAP_MALLOC
        atomic_store_explicit(&g_hotpath_alloc_count, 0u, memory_order_release);
        atomic_store_explicit(&g_track_allocs, 1, memory_order_release);
#endif
        const uint64_t t0 = now_ns();
        for (uint64_t i = 0u; i < iters; ++i) {
            fx_frame.frame_id = i;
            garnet_fx_submission_t bsub = { NULL, NULL };
            VkResult br = metal_prov.encode_frame_interpolator(
                metal_inst, (VkCommandBuffer)&dummy_cmd, &fx_frame, &bsub);
            assert(br == VK_SUCCESS);
            if (bsub.release) bsub.release(bsub.context);
        }
        const uint64_t t1 = now_ns();
#ifdef GARNET_PLUGIN_WRAP_MALLOC
        atomic_store_explicit(&g_track_allocs, 0, memory_order_release);
        const uint64_t allocs = atomic_load_explicit(&g_hotpath_alloc_count, memory_order_acquire);
        assert(allocs == 0u);
#endif
        const double ns_per_frame = (double)(t1 - t0) / (double)iters;
        printf("BENCH: MetalFX plugin adapter hot path = %.2f ns/frame over %llu iters (0 allocs)\n",
               ns_per_frame, (unsigned long long)iters);
        assert(ns_per_frame < 100.0);
    }

    metal_prov.destroy(metal_inst);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);

    /* Now AFMF adapter acquires cleanly and dispatches COLOR_ONLY framegen */
    void *afmf_inst = afmf_be.create(&fx_host, 1920u, 1080u, VK_FORMAT_B8G8R8A8_UNORM, 3u);
    assert(afmf_inst != NULL);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_AFMF);
    garnet_fx_image_t pimg = { .image = (VkImage)(uintptr_t)0x3001ull, .extent = {1920u, 1080u} };
    garnet_fx_image_t cimg = { .image = (VkImage)(uintptr_t)0x3002ull, .extent = {1920u, 1080u} };
    garnet_fx_image_t oimg = { .image = (VkImage)(uintptr_t)0x3003ull, .extent = {1920u, 1080u} };
    garnet_afmf_ml_confidence_t conf = {0};
    assert(afmf_be.dispatch(afmf_inst, (VkCommandBuffer)&dummy_cmd, &pimg, &cimg, &oimg,
                            1920u, 1080u, 0.333f, 0.0083f, &conf) == VK_SUCCESS);
    assert(conf.confidence == 1.0f);
    afmf_be.destroy(afmf_inst);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);

    /* Multi-swapchain resize lifecycle via refcounted garnet_plugin_afmf_acquire_backend */
    garnet_afmf_ml_backend_t sc1_be = {0}, sc2_be = {0};
    garnet_afmf_plugin_slot_t *sc1_slot = NULL, *sc2_slot = NULL;
    assert(garnet_plugin_afmf_acquire_backend(plugin_id, &opts, &sc1_be, &sc1_slot) == GARNET_PLUGIN_LOAD_OK);
    void *sc1_inst = sc1_be.create(&fx_host, 1920u, 1080u, VK_FORMAT_B8G8R8A8_UNORM, 2u);
    assert(sc1_inst != NULL);
    /* Concurrent new swapchain created before old swapchain is destroyed */
    assert(garnet_plugin_afmf_acquire_backend(plugin_id, &opts, &sc2_be, &sc2_slot) == GARNET_PLUGIN_LOAD_OK);
    assert(sc1_slot == sc2_slot);
    void *sc2_inst = sc2_be.create(&fx_host, 2560u, 1440u, VK_FORMAT_B8G8R8A8_UNORM, 2u);
    assert(sc2_inst != NULL);
    /* Destroy old swapchain and release its slot; new swapchain must remain valid and dispatch cleanly */
    sc1_be.destroy(sc1_inst);
    garnet_plugin_afmf_release_slot(sc1_slot);
    memset(&conf, 0, sizeof(conf));
    assert(sc2_be.dispatch(sc2_inst, (VkCommandBuffer)&dummy_cmd, &pimg, &cimg, &oimg,
                           2560u, 1440u, 0.5f, 0.0083f, &conf) == VK_SUCCESS);
    assert(conf.confidence == 1.0f);
    sc2_be.destroy(sc2_inst);
    garnet_plugin_afmf_release_slot(sc2_slot);
    assert(garnet_fg_owner_current() == GARNET_FG_OWNER_NONE);
#else
    if (run_bench) {
        const uint64_t iters = 200000u;
#ifdef GARNET_PLUGIN_WRAP_MALLOC
        atomic_store_explicit(&g_hotpath_alloc_count, 0u, memory_order_release);
        atomic_store_explicit(&g_track_allocs, 1, memory_order_release);
#endif
        const uint64_t t0 = now_ns();
        for (uint64_t i = 0u; i < iters; ++i) {
            frame.frame_id = i;
            garnet_fg_submission_v1_t bsub = { NULL, NULL };
            int32_t br = garnet_plugin_fg_encode_direct(loaded.vtable, inst, &dummy_cmd, &frame, &bsub);
            assert(br == GARNET_PLUGIN_OK);
            if (bsub.release) bsub.release(bsub.context);
        }
        const uint64_t t1 = now_ns();
#ifdef GARNET_PLUGIN_WRAP_MALLOC
        atomic_store_explicit(&g_track_allocs, 0, memory_order_release);
        assert(atomic_load_explicit(&g_hotpath_alloc_count, memory_order_acquire) == 0u);
#endif
        const double ns_per_frame = (double)(t1 - t0) / (double)iters;
        printf("BENCH: plugin direct hot path = %.2f ns/frame over %llu iters (0 allocs)\n",
               ns_per_frame, (unsigned long long)iters);
        assert(ns_per_frame < 100.0);
    }
#endif

    loaded.vtable->destroy(inst);
    garnet_plugin_fg_unload(&loaded);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <plugins-dir> <tmp-dir> [--bench]\n", argv[0]);
        return 2;
    }
    const bool run_bench = (argc >= 4 && strcmp(argv[3], "--bench") == 0);

    test_sha256_vectors();
    test_config_precedence_and_guards(argv[2]);
    test_fg_process_mutex();
    test_plugin_host_and_e2e(argv[1], argv[2], run_bench);

    printf("PASS: garnet plugin system tests (config precedence, O_NOFOLLOW/quarantine/SHA-256, dynamic features, e2e dlopen, FG mutex%s)\n",
           run_bench ? ", zero-alloc <100ns/frame bench" : "");
    return 0;
}
