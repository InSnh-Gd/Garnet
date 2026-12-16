// Host unit and FFI contract test for opt-in ABI v4 translator support (garnet_xlate_v4.h).
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "garnet_xlate.h"
#include "garnet_xlate_v4.h"
#include "garnet_xlate_v4_bind.h"

static void rm_tree(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        (void)unlink(path);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char child[RDNA4X_PATH_MAX + 300];
        if (snprintf(child, sizeof child, "%s/%s", path, e->d_name) < (int)sizeof child) {
            struct stat st;
            if (lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) rm_tree(child);
            else (void)unlink(child);
        }
    }
    closedir(d);
    (void)rmdir(path);
}

static void test_unconditional_v4_and_meta_compat(void) {
    assert(strcmp(RDNA4X_V4_LIB_NAME, "libgarnetxlate.dylib") == 0);
    assert(RDNA4X_V4_FEAT_FRAGMENT_SHADER_PIXEL_INTERLOCK == (UINT64_C(1) << 36));
    assert(RDNA4X_V4_FEAT_SHADER_SPLIT_BARRIER == (UINT64_C(1) << 37));
    assert(RDNA4X_V4_FEAT_INT_DOT_PRODUCT == (UINT64_C(1) << 39));
    assert(RDNA4X_V4_FEAT_NO_STORAGE_IMAGE_MULTISAMPLE == (UINT64_C(1) << 40));
    assert(RDNA4X_V4_FEAT_DYNAMIC_RENDERING_LOCAL_READ == (UINT64_C(1) << 41));
    assert(RDNA4X_V4_FEAT_ATOMIC_FLOAT32 == (UINT64_C(1) << 42));
    assert(RDNA4X_V4_FEAT_ATOMIC_FLOAT32_MINMAX == (UINT64_C(1) << 43));
    assert(RDNA4X_V4_FEAT_COMPUTE_DERIVATIVES == (UINT64_C(1) << 44));
    assert(RDNA4X_V4_FEAT_MAINTENANCE8 == (UINT64_C(1) << 45));
    assert(RDNA4X_V4_FEAT_MAXIMAL_RECONVERGENCE == (UINT64_C(1) << 46));
    assert(RDNA4X_V4_FEAT_SUBGROUP_UNIFORM_CF == (UINT64_C(1) << 47));
    assert(RDNA4X_V4_FEAT_SHADER_FMA == (UINT64_C(1) << 48));
    assert(RDNA4X_V4_FEAT_SUBGROUP_ROTATE == (UINT64_C(1) << 49));
    assert(RDNA4X_V4_FEAT_WORKGROUP_EXPLICIT_LAYOUT == (UINT64_C(1) << 50));
    assert(RDNA4X_V4_FEAT_SHADER_QUAD_CONTROL == (UINT64_C(1) << 51));
    assert(RDNA4X_V4_FEAT_ROAA_COLOR == (UINT64_C(1) << 52));
    assert(RDNA4X_V4_FEAT_ATTACHMENT_FEEDBACK_LOOP == (UINT64_C(1) << 53));
    assert(RDNA4X_V4_FEAT_SHADER_STENCIL_EXPORT == (UINT64_C(1) << 54));
    assert(RDNA4X_V4_FEAT_PROVOKING_VERTEX_LAST == (UINT64_C(1) << 55));
    assert(RDNA4X_V4_FEAT_BORDER_COLOR_SWIZZLE == (UINT64_C(1) << 56));
    assert(RDNA4X_V4_FEAT_DEPTH_CLAMP_CLIP == (UINT64_C(1) << 57));
    assert(RDNA4X_V4_FEAT_SHADER_FLOAT64 == (UINT64_C(1) << 58));
    assert(RDNA4X_V4_FEAT_STORAGE_IO16_PC == (UINT64_C(1) << 59));
    assert(RDNA4X_V4_FEAT_ATOMIC_FLOAT16 == (UINT64_C(1) << 60));
    assert(RDNA4X_V4_FEAT_IMAGE_INT64_ATOMICS == (UINT64_C(1) << 61));
    assert(RDNA4X_V4_OPT_NATIVE_FASTPATH == (1u << 7));
    assert(RDNA4X_V4_OPT_RASTERIZATION_DISABLED == (1u << 8));
    assert(RDNA4X_V4_OPT_PARTIAL_THREADGROUPS == (1u << 9));
    /* Default OFF when unset; explicit "1" opts in; explicit "0" clears opt-in bit. */
    assert(rdna4x_v4_apply_fastpath_env(RDNA4X_V4_OPT_RT_CURVES, NULL) == RDNA4X_V4_OPT_RT_CURVES);
    assert(rdna4x_v4_apply_fastpath_env(RDNA4X_V4_OPT_RT_CURVES, "1") ==
           (RDNA4X_V4_OPT_RT_CURVES | RDNA4X_V4_OPT_NATIVE_FASTPATH));
    assert(rdna4x_v4_apply_fastpath_env(
               RDNA4X_V4_OPT_RT_CURVES | RDNA4X_V4_OPT_NATIVE_FASTPATH, "0") ==
           RDNA4X_V4_OPT_RT_CURVES);
    /* Rasterization flag sets bit 8 only when rasterization is disabled (preserves depth-only passes). */
    assert(rdna4x_v4_apply_rasterization_opt(RDNA4X_V4_OPT_WIDE_BUFFERS, 1) == RDNA4X_V4_OPT_WIDE_BUFFERS);
    assert(rdna4x_v4_apply_rasterization_opt(RDNA4X_V4_OPT_WIDE_BUFFERS, 0) ==
           (RDNA4X_V4_OPT_WIDE_BUFFERS | RDNA4X_V4_OPT_RASTERIZATION_DISABLED));
    assert(rdna4x_v4_apply_rasterization_opt(
               RDNA4X_V4_OPT_WIDE_BUFFERS | RDNA4X_V4_OPT_RASTERIZATION_DISABLED, 1) ==
           RDNA4X_V4_OPT_WIDE_BUFFERS);
    /* WindowServer now translates in-process under ABI v4 unless killed or envDirty. */
    assert(rdna4x_applies(1, 0, 0, 0, 0, 0) == 1);
    assert(rdna4x_applies(1, 0, 0, 0, 1, 0) == 0);
    assert(rdna4x_applies(1, 0, 0, 0, 0, 1) == 0);
    /* Admitted apps translate in-process; rootAllow requires testInproc; unadmitted apps stay off. */
    assert(rdna4x_applies(0, 1, 0, 0, 0, 0) == 1);
    assert(rdna4x_applies(0, 0, 1, 1, 0, 0) == 1);
    assert(rdna4x_applies(0, 0, 1, 0, 0, 0) == 0);
    assert(rdna4x_applies(0, 0, 0, 1, 0, 0) == 0);
    assert(rdna4x_applies(0, 0, 0, 0, 0, 0) == 0);

    /* Legacy ABI v3 metadata is cleanly rejected; ABI v4 and WMMA metadata accepted. */
    const char *v3Meta = "{\"stage\":\"Kernel\",\"kernel_dispatch\":\"Workgroups\",\"local_size\":[8,8,1]}";
    const char *v4Meta = "{\"abi_version\":4,\"bind_plan\":{\"push_window\":256,\"stages\":[{\"stage\":2,\"vk_stage\":32,\"entry\":\"main\"}]}}";
    const char *wmmaMeta = "{\"stage\":\"Kernel\",\"kernel_dispatch\":\"Workgroups\",\"local_size\":[32,1,1],\"tensor_matrix\":\"f16_f16\",\"wmma\":{\"m\":16}}";
    assert(rdna4x_v4_meta_is_compatible(v3Meta, strlen(v3Meta), 0) == 0);
    assert(rdna4x_v4_meta_is_compatible(v3Meta, strlen(v3Meta), 1) == 0);
    assert(rdna4x_v4_meta_is_compatible(v4Meta, strlen(v4Meta), 0) == 1);
    assert(rdna4x_v4_meta_is_compatible(v4Meta, strlen(v4Meta), 1) == 1);
    assert(rdna4x_v4_meta_is_compatible(wmmaMeta, strlen(wmmaMeta), 0) == 0);
    assert(rdna4x_v4_meta_is_compatible(wmmaMeta, strlen(wmmaMeta), 1) == 1);
    assert(rdna4x_v4_meta_is_compatible(NULL, 0, 1) == 0);
}

static void test_cache_key_and_isolation(void) {
    uint8_t uuidA[16] = { 1, 2, 3, 4 };
    uint8_t uuidB[16] = { 5, 6, 7, 8 };
    uint8_t fpA[32] = { 0x11 };
    uint8_t fpB[32] = { 0x22 };
    char k1[17], k2[17], k3[17], k4[17];

    rdna4x_v4_cache_key(k1, uuidA, fpA, "24A100");
    rdna4x_v4_cache_key(k2, uuidA, fpA, "24A100");
    rdna4x_v4_cache_key(k3, uuidA, fpB, "24A100");
    rdna4x_v4_cache_key(k4, uuidB, fpA, "24A100");
    assert(rdna4x_key_ok(k1));
    assert(strcmp(k1, k2) == 0);
    assert(strcmp(k1, k3) != 0);
    assert(strcmp(k1, k4) != 0);

    char tmpl[] = "/tmp/garnet-xlate-v4-test.XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != NULL);

    /* Create a v3 cache directory + artifact and prove v4 setup never touches it. */
    char v3Dir[RDNA4X_PATH_MAX], v3File[RDNA4X_PATH_MAX + 32];
    const char *v3Key = "0123456789abcdef";
    assert(rdna4x_select_disk_cache(root, NULL, v3Key, v3Dir, sizeof v3Dir) == 1);
    assert(snprintf(v3File, sizeof v3File, "%s/keep.spv", v3Dir) < (int)sizeof v3File);
    assert(rdna4x_v4_write_atomic(v3File, "SPV3", 4u) == 0);

    char v4Dir[RDNA4X_PATH_MAX];
    assert(rdna4x_v4_select_disk_cache(root, NULL, k1, v4Dir, sizeof v4Dir) == 1);
    assert(strstr(v4Dir, RDNA4X_V4_CACHE_SUB) != NULL);
    assert(strcmp(v4Dir, v3Dir) != 0);

    struct stat st;
    assert(lstat(v3File, &st) == 0 && st.st_size == 4);

    /* Tier-1 TemporaryItems fallback when primary cache dir is not writable. */
    char roDir[RDNA4X_PATH_MAX], tmpDir[RDNA4X_PATH_MAX];
    assert(snprintf(roDir, sizeof roDir, "%s/ro", root) < (int)sizeof roDir);
    assert(snprintf(tmpDir, sizeof tmpDir, "%s/tmp", root) < (int)sizeof tmpDir);
    assert(mkdir(roDir, 0500) == 0);
    assert(mkdir(tmpDir, 0700) == 0);
    char fbDir[RDNA4X_PATH_MAX];
    assert(rdna4x_v4_select_disk_cache(roDir, tmpDir, k1, fbDir, sizeof fbDir) == 2);
    assert(strstr(fbDir, "TemporaryItems/" RDNA4X_V4_CACHE_SUB) != NULL);

    (void)chmod(roDir, 0700);
    rm_tree(root);
}

static void test_resource_and_arena_math(void) {
    assert(rdna4x_v4_encode_resource_id(0u, 0xDEADBEEFu) == 0ull);
    assert(rdna4x_v4_encode_resource_id(42u, 0x12345678u) == UINT64_C(0x123456780000002A));

    uint64_t base = 0;
    assert(rdna4x_v4_slot_guest_base(0ull, &base) == 0);
    assert(rdna4x_v4_slot_guest_base(UINT64_C(0x400000), &base) == 1);
    assert(base == (UINT64_C(0x400000) - RDNA4X_V4_SLOT_GUEST_BIAS));
    assert(rdna4x_v4_slot_guest_base(UINT64_C(0x100000000), &base) == 1);
    assert(base == UINT64_C(0x80000000));

    uint64_t arenaBytes = 0;
    assert(rdna4x_v4_private_arena_bytes(0u, 1024ull, &arenaBytes) == 1 && arenaBytes == 0ull);
    assert(rdna4x_v4_private_arena_bytes(20484u, 64ull, &arenaBytes) == 1);
    assert((arenaBytes & 15ull) == 0ull && arenaBytes == 20484ull * 64ull);
    assert(rdna4x_v4_private_arena_bytes(UINT32_MAX, UINT64_MAX, &arenaBytes) == 0);
}

static void test_dynamic_spec_mapping(void) {
    const rdna4x_v4_spec_entry_t entries[] = {
        { 10u, RDNA4X_V4_SPEC_LOCAL_SIZE_X, 0u },
        { 11u, RDNA4X_V4_SPEC_LOCAL_SIZE_Y, 0u },
        { 12u, RDNA4X_V4_SPEC_LOCAL_SIZE_Z, 0u },
        { 13u, RDNA4X_V4_SPEC_FLAT_LOCAL_SIZE, 0u },
        { 14u, RDNA4X_V4_SPEC_DEEP_THREADGROUP, 0u },
        { 15u, RDNA4X_V4_SPEC_WORKGROUP_SIZE_X, 0u },
        { 16u, RDNA4X_V4_SPEC_WORKGROUP_SIZE_Y, 0u },
        { 17u, RDNA4X_V4_SPEC_WORKGROUP_SIZE_Z, 0u },
        { 18u, RDNA4X_V4_SPEC_MULTI_REGION, 0u },
        { 19u, RDNA4X_V4_SPEC_TG_LENGTH, 0u },
        { 20u, RDNA4X_V4_SPEC_TG_LENGTH, 1u },
    };
    const uint32_t tgLens[2] = { 4096u, 1024u };
    uint32_t ids[16], vals[16];
    size_t count = 0;

    /* 8x8x1 = 64 threads -> shallow (DeepThreadgroup == 0, WorkgroupSize == 8,8,1). */
    rdna4x_v4_dispatch_spec_t shallow = { { 8u, 8u, 1u }, 0u, 0, tgLens, 2u };
    assert(rdna4x_v4_build_spec_values(entries, 11u, &shallow, ids, vals, 16u, &count) == 0);
    assert(count == 11u);
    assert(ids[0] == 10u && vals[0] == 8u);
    assert(vals[3] == 64u);
    assert(vals[4] == 0u);
    assert(vals[5] == 8u && vals[6] == 8u && vals[7] == 1u);
    assert(vals[8] == 0u && vals[9] == 4096u && vals[10] == 1024u);

    /* 16x16x1 = 256 threads with Z=1 <= 64 -> shallow (no unnecessary flattening). */
    rdna4x_v4_dispatch_spec_t shallow2d = { { 16u, 16u, 1u }, 0u, 1, tgLens, 2u };
    assert(rdna4x_v4_build_spec_values(entries, 11u, &shallow2d, ids, vals, 16u, &count) == 0);
    assert(vals[3] == 256u && vals[4] == 0u);
    assert(vals[5] == 16u && vals[6] == 16u && vals[7] == 1u && vals[8] == 1u);

    /* 2x2x128 (Z=128 > 64) -> deep (DeepThreadgroup == 1, WorkgroupSize == 512,1,1). */
    rdna4x_v4_dispatch_spec_t deep = { { 2u, 2u, 128u }, 0u, 1, tgLens, 2u };
    assert(rdna4x_v4_build_spec_values(entries, 11u, &deep, ids, vals, 16u, &count) == 0);
    assert(vals[3] == 512u);
    assert(vals[4] == 1u);
    assert(vals[5] == 512u && vals[6] == 1u && vals[7] == 1u);
    assert(vals[8] == 1u);

    /* Missing TgLength slot fails closed. */
    rdna4x_v4_dispatch_spec_t shortTg = { { 8u, 1u, 1u }, 0u, 0, tgLens, 1u };
    assert(rdna4x_v4_build_spec_values(entries, 11u, &shortTg, ids, vals, 16u, &count) != 0);
}

static void test_optional_live_cdylib_roundtrip(void) {
    const char *libPath = getenv("GARNET_XLATE_LIB");
    if (!libPath || !libPath[0]) libPath = getenv("GARNET_XLATE_V4_LIB");
    if (!libPath || !libPath[0]) return;

    rdna4x_v4_xlib xl;
    char err[256] = "";
    assert(rdna4x_v4_xlib_load(&xl, libPath, err, sizeof err) == 0);
    assert(xl.abi_version() == RDNA4X_V4_ABI_VERSION);

    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.struct_size = (uint32_t)sizeof prof;
    prof.version = RDNA4X_V4_ABI_VERSION;
    prof.api_version = (1u << 22) | (3u << 12);
    prof.max_push_constants_size = 256u;
    prof.subgroup_size = 32u;
    prof.min_subgroup_size = 32u;
    prof.max_subgroup_size = 64u;
    prof.max_compute_shared_memory_size = 65536u;
    prof.max_compute_workgroup_invocations = 1024u;
    prof.max_compute_workgroup_size_x = 1024u;
    prof.max_compute_workgroup_size_y = 1024u;
    prof.max_compute_workgroup_size_z = 1024u;
    prof.min_storage_buffer_offset_alignment = 16u;
    prof.max_storage_buffer_range = 0xFFFFFFFFu;
    prof.feature_flags = RDNA4X_V4_FEAT_BUFFER_DEVICE_ADDRESS |
                         RDNA4X_V4_FEAT_SHADER_INT64 |
                         RDNA4X_V4_FEAT_SHADER_FLOAT16 |
                         RDNA4X_V4_FEAT_NULL_DESCRIPTOR |
                         RDNA4X_V4_FEAT_SCALAR_BLOCK_LAYOUT |
                         RDNA4X_V4_FEAT_ZERO_INIT_WORKGROUP_MEM |
                         RDNA4X_V4_FEAT_RAY_QUERY |
                         RDNA4X_V4_FEAT_ACCEL_STRUCT;

    uint8_t fp1[32] = { 0 }, fp2[32] = { 0 };
    assert(xl.profile_fingerprint(&prof, fp1, err, sizeof err) == 0);
    prof.feature_flags |= RDNA4X_V4_FEAT_MULTI_LEVEL_RT;
    assert(xl.profile_fingerprint(&prof, fp2, err, sizeof err) == 0);
    assert(memcmp(fp1, fp2, 32u) != 0);

    uint32_t texWord = 0u, smpWord = 0u;
    /* MTLPixelFormatRGBA8Unorm == 70, identity swizzle (2,3,4,5). */
    assert(xl.texture_word(70u, 2u, 3u, 4u, 5u, &texWord) == 0);
    assert(xl.sampler_word(1u, 1u, 0u, 0u, 0u, 0u, 0u, 1u, 0.0f, 16.0f, 1u, 0u, 0u, &smpWord) == 0);

    const char *airPath = getenv("GARNET_XLATE_V4_TEST_AIR");
    if (airPath && airPath[0]) {
        FILE *fp = fopen(airPath, "rb");
        assert(fp != NULL);
        assert(fseek(fp, 0, SEEK_END) == 0);
        long flen = ftell(fp);
        assert(flen > 4);
        rewind(fp);
        uint8_t *air = (uint8_t *)malloc((size_t)flen);
        assert(air != NULL);
        assert(fread(air, 1u, (size_t)flen, fp) == (size_t)flen);
        fclose(fp);

        uint8_t *inspectJson = NULL;
        size_t inspectLen = 0;
        assert(xl.inspect_air(air, (size_t)flen, &inspectJson, &inspectLen, err, sizeof err) == 0);
        assert(inspectJson != NULL && inspectLen > 2u);
        xl.freep(inspectJson, inspectLen);

        char tmpl[] = "/tmp/garnet-xlate-v4-live.XXXXXX";
        char *dir = mkdtemp(tmpl);
        assert(dir != NULL);
        const char *sha = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
        rdna4x_v4_compile_options_t opts;
        memset(&opts, 0, sizeof opts);
        opts.struct_size = (uint32_t)sizeof opts;
        opts.version = RDNA4X_V4_ABI_VERSION;
        opts.flags = RDNA4X_V4_OPT_STANDALONE_STAGE;

        assert(rdna4x_v4_translate_stage_to_cache(&xl, dir, NULL, sha, air, (size_t)flen, NULL, NULL, 0u, &prof, &opts, err, sizeof err) == 0);
        char spvPath[RDNA4X_PATH_MAX], metaPath[RDNA4X_PATH_MAX];
        assert(snprintf(spvPath, sizeof spvPath, "%s/%s.spv", dir, sha) < (int)sizeof spvPath);
        assert(snprintf(metaPath, sizeof metaPath, "%s/%s.meta.json", dir, sha) < (int)sizeof metaPath);
        FILE *sf = fopen(spvPath, "rb");
        assert(sf != NULL);
        uint32_t magic = 0u;
        assert(fread(&magic, sizeof magic, 1u, sf) == 1u && magic == 0x07230203u);
        fclose(sf);
        struct stat mst;
        assert(lstat(metaPath, &mst) == 0 && mst.st_size > 20);

        /* Also exercise Tier-2 memory cache path end-to-end. */
        rdna4x_memcache_t mc;
        rdna4x_memcache_init(&mc, RDNA4X_MEMCACHE_CAP);
        assert(rdna4x_v4_translate_stage_to_cache(&xl, RDNA4X_MEMCACHE_DIR, &mc, sha, air, (size_t)flen, NULL, NULL, 0u, &prof, &opts, err, sizeof err) == 0);
        uint8_t *mSpv = NULL, *mMeta = NULL;
        size_t mSpvLen = 0, mMetaLen = 0;
        assert(rdna4x_memcache_get(&mc, sha, &mSpv, &mSpvLen, &mMeta, &mMetaLen, NULL, 0u) > 0);
        assert(mSpvLen >= 20u && (mSpvLen & 3u) == 0u && mMetaLen > 20u);
        free(mSpv);
        free(mMeta);
        rdna4x_memcache_destroy(&mc);
        rm_tree(dir);
        free(air);
    }

    /* Keep the Rust cdylib mapped until process exit so static OnceLock tables stay valid roots. */
    (void)xl;
    printf("test-xlate-v4: live ABI v4 cdylib round-trip OK (tex=0x%08x smp=0x%08x)\n", texWord, smpWord);
}

static void fake_v4_free(uint8_t *p, size_t n) {
    (void)n;
    free(p);
}

static int fake_matmul2d_ok(
    const uint8_t *air, size_t airLen, const uint8_t *entry, size_t entryLen,
    const rdna4x_v4_device_profile_t *prof,
    uint8_t **outSpv, size_t *outSpvLen, uint8_t **outMeta, size_t *outMetaLen,
    char *err, size_t errLen)
{
    (void)air; (void)airLen; (void)entry; (void)entryLen; (void)prof; (void)err; (void)errLen;
    static const uint32_t spvWords[5] = { 0x07230203u, 0x00010500u, 0u, 1u, 0u };
    const char *meta = "{\"tensor_matrix\":\"f16\",\"wmma\":{\"version\":1}}";
    *outSpv = (uint8_t *)malloc(sizeof spvWords);
    assert(*outSpv != NULL);
    memcpy(*outSpv, spvWords, sizeof spvWords);
    *outSpvLen = sizeof spvWords;
    *outMetaLen = strlen(meta);
    *outMeta = (uint8_t *)malloc(*outMetaLen);
    assert(*outMeta != NULL);
    memcpy(*outMeta, meta, *outMetaLen);
    return 0;
}

static int fake_matmul2d_refuse(
    const uint8_t *air, size_t airLen, const uint8_t *entry, size_t entryLen,
    const rdna4x_v4_device_profile_t *prof,
    uint8_t **outSpv, size_t *outSpvLen, uint8_t **outMeta, size_t *outMetaLen,
    char *err, size_t errLen)
{
    (void)air; (void)airLen; (void)entry; (void)entryLen; (void)prof;
    (void)outSpv; (void)outSpvLen; (void)outMeta; (void)outMetaLen;
    if (err && errLen) snprintf(err, errLen, "not a pure matmul2d");
    return 1;
}

static void test_matmul2d_prepass_cache(void) {
    rdna4x_v4_xlib xl;
    memset(&xl, 0, sizeof xl);
    xl.freep = fake_v4_free;
    xl.translate_matmul2d = fake_matmul2d_ok;

    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.struct_size = (uint32_t)sizeof prof;
    prof.version = RDNA4X_V4_ABI_VERSION;
    const uint8_t air[8] = { 'M', 'T', 'L', 'B', 1, 2, 3, 4 };
    const char *sha = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    char err[256] = "";

    char tmpl[] = "/tmp/garnet-xlate-v4-mm.XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    /* Missing FEAT_COOPERATIVE_MATRIX refuses cleanly without writing .fail. */
    assert(rdna4x_v4_translate_matmul2d_to_cache(&xl, dir, NULL, sha, air, sizeof air, "mm", &prof, err, sizeof err) != 0);
    char failPath[RDNA4X_PATH_MAX], spvPath[RDNA4X_PATH_MAX], metaPath[RDNA4X_PATH_MAX];
    assert(snprintf(failPath, sizeof failPath, "%s/%s.fail", dir, sha) < (int)sizeof failPath);
    assert(snprintf(spvPath, sizeof spvPath, "%s/%s.spv", dir, sha) < (int)sizeof spvPath);
    assert(snprintf(metaPath, sizeof metaPath, "%s/%s.meta.json", dir, sha) < (int)sizeof metaPath);
    struct stat st;
    assert(lstat(failPath, &st) != 0);

    /* Refusal from translator also does not write .fail so fallback translation runs cleanly. */
    prof.feature_flags = RDNA4X_V4_FEAT_COOPERATIVE_MATRIX |
                         RDNA4X_V4_FEAT_SUBGROUP_SIZE_CONTROL |
                         RDNA4X_V4_FEAT_COMPUTE_FULL_SUBGROUPS;
    xl.translate_matmul2d = fake_matmul2d_refuse;
    assert(rdna4x_v4_translate_matmul2d_to_cache(&xl, dir, NULL, sha, air, sizeof air, "mm", &prof, err, sizeof err) == 1);
    assert(lstat(failPath, &st) != 0);
    assert(lstat(spvPath, &st) != 0);

    /* Success writes atomic meta + spv to disk and to memcache. */
    xl.translate_matmul2d = fake_matmul2d_ok;
    assert(rdna4x_v4_translate_matmul2d_to_cache(&xl, dir, NULL, sha, air, sizeof air, "mm", &prof, err, sizeof err) == 0);
    assert(lstat(metaPath, &st) == 0 && st.st_size > 10);
    assert(lstat(spvPath, &st) == 0 && st.st_size == 20);

    rdna4x_memcache_t mc;
    rdna4x_memcache_init(&mc, RDNA4X_MEMCACHE_CAP);
    assert(rdna4x_v4_translate_matmul2d_to_cache(&xl, RDNA4X_MEMCACHE_DIR, &mc, sha, air, sizeof air, "mm", &prof, err, sizeof err) == 0);
    uint8_t *mSpv = NULL, *mMeta = NULL;
    size_t mSpvLen = 0, mMetaLen = 0;
    assert(rdna4x_memcache_get(&mc, sha, &mSpv, &mSpvLen, &mMeta, &mMetaLen, NULL, 0u) > 0);
    assert(mSpvLen == 20u && mMetaLen > 10u);
    free(mSpv);
    free(mMeta);
    rdna4x_memcache_destroy(&mc);
    rm_tree(dir);
}

static void test_v4_store_self_heal_and_memcache_fallback(void) {
    char rootTmpl[] = "/tmp/garnet-v4-heal-XXXXXX";
    char *root = mkdtemp(rootTmpl);
    assert(root != NULL);

    const char *sha = "dddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd";
    static const uint32_t spvWords[5] = { 0x07230203u, 0x00010500u, 0u, 1u, 0u };
    const char *meta = "{\"entry\":\"heal\"}";
    char err[256] = "";

    /* 1. Missing cache directory (e.g. externally pruned mid-run) is recreated on demand. */
    char vanishedDir[RDNA4X_PATH_MAX];
    assert(snprintf(vanishedDir, sizeof vanishedDir, "%s/sub/497cd9b139076db1", root) < (int)sizeof vanishedDir);
    rdna4x_memcache_t mc;
    rdna4x_memcache_init(&mc, RDNA4X_MEMCACHE_CAP);
    assert(rdna4x_v4_store_cache_entry(vanishedDir, &mc, sha,
                                       (const uint8_t *)spvWords, sizeof spvWords,
                                       (const uint8_t *)meta, strlen(meta),
                                       "ABI v4", err, sizeof err) == 0);
    char spvPath[RDNA4X_PATH_MAX], metaPath[RDNA4X_PATH_MAX];
    assert(snprintf(spvPath, sizeof spvPath, "%s/%s.spv", vanishedDir, sha) < (int)sizeof spvPath);
    assert(snprintf(metaPath, sizeof metaPath, "%s/%s.meta.json", vanishedDir, sha) < (int)sizeof metaPath);
    struct stat st;
    assert(lstat(spvPath, &st) == 0 && st.st_size == (off_t)sizeof spvWords);
    assert(lstat(metaPath, &st) == 0 && st.st_size == (off_t)strlen(meta));

    /* Write-through: successful disk store ALSO populates Tier-2 memcache immediately. */
    uint8_t *wtSpv = NULL, *wtMeta = NULL;
    size_t wtSpvLen = 0, wtMetaLen = 0;
    assert(rdna4x_memcache_get(&mc, sha, &wtSpv, &wtSpvLen, &wtMeta, &wtMetaLen, NULL, 0u) > 0);
    assert(wtSpvLen == sizeof spvWords && memcmp(wtSpv, spvWords, sizeof spvWords) == 0);
    assert(wtMetaLen == strlen(meta) && memcmp(wtMeta, meta, strlen(meta)) == 0);
    free(wtSpv);
    free(wtMeta);

    /* 2. Uncreatable disk path (regular file blocking dir) falls back to memcache instead of failing. */
    const char *sha2 = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
    char blocker[RDNA4X_PATH_MAX], blockedDir[RDNA4X_PATH_MAX];
    assert(snprintf(blocker, sizeof blocker, "%s/blocker", root) < (int)sizeof blocker);
    assert(snprintf(blockedDir, sizeof blockedDir, "%s/leaf", blocker) < (int)sizeof blockedDir);
    FILE *bf = fopen(blocker, "wb");
    assert(bf != NULL);
    fclose(bf);
    assert(rdna4x_v4_store_cache_entry(blockedDir, &mc, sha2,
                                       (const uint8_t *)spvWords, sizeof spvWords,
                                       (const uint8_t *)meta, strlen(meta),
                                       "ABI v4", err, sizeof err) == 0);
    uint8_t *gotSpv = NULL, *gotMeta = NULL;
    size_t gotSpvLen = 0, gotMetaLen = 0;
    assert(rdna4x_memcache_get(&mc, sha2, &gotSpv, &gotSpvLen, &gotMeta, &gotMetaLen, NULL, 0u) > 0);
    assert(gotSpvLen == sizeof spvWords && memcmp(gotSpv, spvWords, sizeof spvWords) == 0);
    assert(gotMetaLen == strlen(meta) && memcmp(gotMeta, meta, strlen(meta)) == 0);
    free(gotSpv);
    free(gotMeta);

    /* Without memcache fallback, uncreatable disk path still fails cleanly. */
    assert(rdna4x_v4_store_cache_entry(blockedDir, NULL, sha2,
                                       (const uint8_t *)spvWords, sizeof spvWords,
                                       (const uint8_t *)meta, strlen(meta),
                                       "ABI v4", err, sizeof err) == -1);

    /* 3. Direct-output translation succeeds even when BOTH disk and memcache store are unavailable. */
    rdna4x_v4_xlib xl;
    memset(&xl, 0, sizeof xl);
    xl.translate_matmul2d = fake_matmul2d_ok;
    xl.freep = fake_v4_free;
    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.feature_flags = RDNA4X_V4_FEAT_COOPERATIVE_MATRIX;
    static const uint8_t air[8] = { 'B', 'C', 0xc0, 0xde, 1, 2, 3, 4 };
    uint8_t *dirSpv = NULL, *dirMeta = NULL;
    size_t dirSpvLen = 0, dirMetaLen = 0;
    assert(rdna4x_v4_translate_matmul2d_to_cache_out(&xl, blockedDir, NULL, sha2,
                                                     air, sizeof air, "mm", &prof,
                                                     &dirSpv, &dirSpvLen, &dirMeta, &dirMetaLen,
                                                     err, sizeof err) == 0);
    assert(dirSpv != NULL && dirSpvLen == 20u && dirMeta != NULL && dirMetaLen > 10u);
    free(dirSpv);
    free(dirMeta);

    /* Corrupt SPIR-V magic fails closed in direct-output copy helper. */
    static const uint32_t badSpv[5] = { 0xdeadbeefu, 0x00010500u, 0u, 1u, 0u };
    uint8_t *badOut = NULL;
    size_t badOutLen = 0;
    assert(rdna4x_v4_copy_translated_output((const uint8_t *)badSpv, sizeof badSpv,
                                            NULL, 0u, &badOut, &badOutLen, NULL, NULL,
                                            err, sizeof err) != 0);
    assert(badOut == NULL && badOutLen == 0u);

    rdna4x_memcache_destroy(&mc);
    rm_tree(root);
}

typedef struct {
    int call_count;
    int saw_vdesc;
    uint32_t layout_count;
    uint32_t attribute_count;
    uint32_t reserved;
    uint32_t first_stride;
    uint32_t first_step;
    uint32_t first_attr_fmt;
} fake_stage_vdesc_capture_t;

static fake_stage_vdesc_capture_t g_stage_vdesc_cap;

static int fake_translate_stage_capture_vdesc(
    const uint8_t *air, size_t airLen, const uint8_t *entry, size_t entryLen,
    const rdna4x_v4_linked_t *linked, size_t nlinked,
    const rdna4x_v4_device_profile_t *prof, const rdna4x_v4_compile_options_t *opts,
    uint8_t **outSpv, size_t *outSpvLen, uint8_t **outMeta, size_t *outMetaLen,
    char *err, size_t errLen)
{
    (void)air; (void)airLen; (void)entry; (void)entryLen;
    (void)linked; (void)nlinked; (void)prof; (void)err; (void)errLen;
    g_stage_vdesc_cap.call_count++;
    uint32_t tagWord = 0u;
    if (opts && opts->vertex_descriptor) {
        const rdna4x_v4_vertex_descriptor_t *vd = opts->vertex_descriptor;
        g_stage_vdesc_cap.saw_vdesc = 1;
        g_stage_vdesc_cap.layout_count = vd->layout_count;
        g_stage_vdesc_cap.attribute_count = vd->attribute_count;
        g_stage_vdesc_cap.reserved = vd->reserved;
        g_stage_vdesc_cap.first_stride = (vd->layout_count && vd->layouts) ? vd->layouts[0].stride : 0u;
        g_stage_vdesc_cap.first_step = (vd->layout_count && vd->layouts) ? vd->layouts[0].step_function : 0u;
        g_stage_vdesc_cap.first_attr_fmt = (vd->attribute_count && vd->attributes) ? vd->attributes[0].format : 0u;
        tagWord = (g_stage_vdesc_cap.first_stride << 16) ^
                  (g_stage_vdesc_cap.first_attr_fmt << 8) ^
                  g_stage_vdesc_cap.reserved ^ 1u;
    } else {
        g_stage_vdesc_cap.saw_vdesc = 0;
        g_stage_vdesc_cap.layout_count = 0u;
        g_stage_vdesc_cap.attribute_count = 0u;
        g_stage_vdesc_cap.reserved = 0u;
        g_stage_vdesc_cap.first_stride = 0u;
        g_stage_vdesc_cap.first_step = 0u;
        g_stage_vdesc_cap.first_attr_fmt = 0u;
    }

    uint32_t spvWords[6] = { 0x07230203u, 0x00010500u, 0u, 2u, 0u, tagWord };
    *outSpv = (uint8_t *)malloc(sizeof spvWords);
    assert(*outSpv != NULL);
    memcpy(*outSpv, spvWords, sizeof spvWords);
    *outSpvLen = sizeof spvWords;

    char metaBuf[128];
    int mlen = snprintf(metaBuf, sizeof metaBuf, "{\"abi_version\":4,\"stage_in_tag\":%u}", tagWord);
    assert(mlen > 0 && (size_t)mlen < sizeof metaBuf);
    *outMeta = (uint8_t *)malloc((size_t)mlen);
    assert(*outMeta != NULL);
    memcpy(*outMeta, metaBuf, (size_t)mlen);
    *outMetaLen = (size_t)mlen;
    return 0;
}

static char *read_text_file_alloc(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    size_t nr = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[nr] = '\0';
    return buf;
}

static void test_compute_stage_input_options_and_cache_isolation(void) {
    /* 1. Compute stage-input index metadata pack/unpack and validation. */
    assert(rdna4x_v4_stage_input_is_indexed_step(RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X) == 0);
    assert(rdna4x_v4_stage_input_is_indexed_step(RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y) == 0);
    assert(rdna4x_v4_stage_input_is_indexed_step(RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX) == 1);
    assert(rdna4x_v4_stage_input_is_indexed_step(RDNA4X_V4_STEP_THREAD_POS_IN_GRID_Y_IDX) == 1);

    uint32_t packed = 0xFFFFFFFFu;
    /* Non-indexed layouts always canonicalize reserved to 0 regardless of index fields. */
    assert(rdna4x_v4_stage_input_pack_index(1u, 9u, 0, &packed) == 0 && packed == 0u);
    /* Indexed layouts pack (index_type, index_buffer_index) cleanly and reject out-of-range values. */
    assert(rdna4x_v4_stage_input_pack_index(0u, 0u, 1, &packed) == 0 && packed == 0u);
    assert(rdna4x_v4_stage_input_pack_index(1u, 4u, 1, &packed) == 0 && packed == 0x104u);
    uint32_t uType = 99u, uBuf = 99u;
    assert(rdna4x_v4_stage_input_unpack_index(packed, &uType, &uBuf) == 0 && uType == 1u && uBuf == 4u);
    assert(rdna4x_v4_stage_input_pack_index(0u, 30u, 1, &packed) == 0 && packed == 30u);
    assert(rdna4x_v4_stage_input_unpack_index(packed, &uType, &uBuf) == 0 && uType == 0u && uBuf == 30u);
    assert(rdna4x_v4_stage_input_pack_index(2u, 0u, 1, &packed) != 0);
    assert(rdna4x_v4_stage_input_pack_index(0u, 31u, 1, &packed) != 0);
    assert(rdna4x_v4_stage_input_unpack_index(0x200u, &uType, &uBuf) != 0);
    assert(rdna4x_v4_stage_input_unpack_index(31u, &uType, &uBuf) != 0);

    /* 2. Compile option plumbing & fail-closed validation. */
    const rdna4x_v4_vertex_buffer_layout_t layA = {
        .buffer_index = 0u, .stride = 16u,
        .step_function = RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X, .step_rate = 1u,
    };
    const rdna4x_v4_vertex_attribute_t attrA = {
        .attribute_index = 0u, .format = 31u /* Float4 */, .offset = 0u, .buffer_index = 0u,
    };
    const rdna4x_v4_vertex_descriptor_t vdA = {
        .struct_size = (uint32_t)sizeof(rdna4x_v4_vertex_descriptor_t),
        .layout_count = 1u, .attribute_count = 1u, .reserved = 0u,
        .layouts = &layA, .attributes = &attrA,
    };

    const rdna4x_v4_vertex_buffer_layout_t layB = {
        .buffer_index = 0u, .stride = 32u,
        .step_function = RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX, .step_rate = 1u,
    };
    const rdna4x_v4_vertex_attribute_t attrB = {
        .attribute_index = 0u, .format = 26u /* Half4 */, .offset = 8u, .buffer_index = 0u,
    };
    uint32_t idxResB = 0u;
    assert(rdna4x_v4_stage_input_pack_index(1u /* UInt32 */, 3u, 1, &idxResB) == 0);
    const rdna4x_v4_vertex_descriptor_t vdB = {
        .struct_size = (uint32_t)sizeof(rdna4x_v4_vertex_descriptor_t),
        .layout_count = 1u, .attribute_count = 1u, .reserved = idxResB,
        .layouts = &layB, .attributes = &attrB,
    };

    /* Render validation rejects non-zero reserved; compute validation accepts valid packed index. */
    assert(rdna4x_v4_vertex_descriptor_validate(&vdA, 0) == 0);
    assert(rdna4x_v4_vertex_descriptor_validate(&vdB, 0) != 0);
    assert(rdna4x_v4_vertex_descriptor_validate(&vdB, 1) == 0);

    rdna4x_v4_vertex_descriptor_t vdBad = vdA;
    vdBad.struct_size = 4u;
    assert(rdna4x_v4_vertex_descriptor_validate(&vdBad, 1) != 0);
    vdBad = vdA; vdBad.layout_count = RDNA4X_V4_MAX_VERTEX_LAYOUTS + 1u;
    assert(rdna4x_v4_vertex_descriptor_validate(&vdBad, 1) != 0);
    vdBad = vdA; vdBad.layouts = NULL;
    assert(rdna4x_v4_vertex_descriptor_validate(&vdBad, 1) != 0);

    const rdna4x_v4_vertex_attribute_t attrBadBuf = {
        .attribute_index = 0u, .format = 31u, .offset = 0u,
        .buffer_index = RDNA4X_V4_MAX_VERTEX_LAYOUTS,
    };
    const rdna4x_v4_vertex_attribute_t attrBadIdx = {
        .attribute_index = RDNA4X_V4_MAX_VERTEX_ATTRIBUTES, .format = 31u, .offset = 0u,
        .buffer_index = 0u,
    };
    const rdna4x_v4_vertex_buffer_layout_t layBadBuf = {
        .buffer_index = RDNA4X_V4_MAX_VERTEX_LAYOUTS, .stride = 16u,
        .step_function = RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X, .step_rate = 1u,
    };
    rdna4x_v4_vertex_descriptor_t vdBadAttrBuf = vdA;
    vdBadAttrBuf.attributes = &attrBadBuf;
    assert(rdna4x_v4_vertex_descriptor_validate(&vdBadAttrBuf, 1) != 0);
    rdna4x_v4_vertex_descriptor_t vdBadAttrIdx = vdA;
    vdBadAttrIdx.attributes = &attrBadIdx;
    assert(rdna4x_v4_vertex_descriptor_validate(&vdBadAttrIdx, 1) != 0);
    rdna4x_v4_vertex_descriptor_t vdBadLayBuf = vdA;
    vdBadLayBuf.layouts = &layBadBuf;
    assert(rdna4x_v4_vertex_descriptor_validate(&vdBadLayBuf, 1) != 0);

    rdna4x_v4_compile_options_t coptsNull, coptsEmpty, coptsA, coptsB;
    rdna4x_v4_vertex_descriptor_t vdEmpty;
    memset(&vdEmpty, 0, sizeof vdEmpty);
    vdEmpty.struct_size = (uint32_t)sizeof vdEmpty;
    rdna4x_v4_vertex_descriptor_t vdEmptyCorrupt = vdEmpty;
    vdEmptyCorrupt.reserved = 0x200u;
    assert(rdna4x_v4_init_stage_compile_options(&coptsNull, RDNA4X_V4_OPT_WIDE_BUFFERS, NULL) == 0);
    assert(coptsNull.vertex_descriptor == NULL && coptsNull.flags == RDNA4X_V4_OPT_WIDE_BUFFERS);
    assert(rdna4x_v4_init_stage_compile_options(&coptsEmpty, 0u, &vdEmpty) == 0);
    assert(coptsEmpty.vertex_descriptor == NULL);
    assert(rdna4x_v4_init_stage_compile_options(&coptsEmpty, 0u, &vdEmptyCorrupt) != 0);
    assert(rdna4x_v4_init_stage_compile_options(&coptsA, 0u, &vdA) == 0 && coptsA.vertex_descriptor == &vdA);
    assert(rdna4x_v4_init_stage_compile_options(&coptsB, 0u, &vdB) == 0 && coptsB.vertex_descriptor == &vdB);
    assert(rdna4x_v4_init_stage_compile_options(&coptsB, 0u, &vdBad) != 0);
    assert(rdna4x_v4_init_stage_compile_options(&coptsB, 0u, &vdBadAttrBuf) != 0);

    /* 3. Stage cache-key separation: NULL vs empty vs descriptor A vs descriptor B vs index metadata. */
    const char *baseSha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    char shaNull[65], shaEmpty[65], shaA[65], shaA2[65], shaB[65], shaBIdxAlt[65], shaBad[65];
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaNull, baseSha, NULL) == 0);
    assert(strcmp(shaNull, baseSha) == 0);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaEmpty, baseSha, &vdEmpty) == 0);
    assert(strcmp(shaEmpty, baseSha) == 0);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaA, baseSha, &vdA) == 0);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaA2, baseSha, &vdA) == 0);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaB, baseSha, &vdB) == 0);
    assert(strcmp(shaA, shaA2) == 0);
    assert(strcmp(shaNull, shaA) != 0);
    assert(strcmp(shaNull, shaB) != 0);
    assert(strcmp(shaA, shaB) != 0);

    rdna4x_v4_vertex_descriptor_t vdBIdxAlt = vdB;
    assert(rdna4x_v4_stage_input_pack_index(0u /* UInt16 */, 3u, 1, &vdBIdxAlt.reserved) == 0);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaBIdxAlt, baseSha, &vdBIdxAlt) == 0);
    assert(strcmp(shaB, shaBIdxAlt) != 0);
    memcpy(shaBad, baseSha, 65u);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaBad, "short", &vdA) != 0 && shaBad[0] == '\0');
    memcpy(shaBad, baseSha, 65u);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaBad, baseSha, &vdBad) != 0 && shaBad[0] == '\0');
    memcpy(shaBad, baseSha, 65u);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaBad, baseSha, &vdBadAttrBuf) != 0 && shaBad[0] == '\0');
    memcpy(shaBad, baseSha, 65u);
    assert(rdna4x_v4_stage_cache_sha_with_vdesc(shaBad, baseSha, &vdEmptyCorrupt) != 0 && shaBad[0] == '\0');

    /* 4. End-to-end translate_stage_to_cache_out plumbing + zero memcache/disk collision. */
    char tmpl[] = "/tmp/garnet-v4-stagein-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);

    rdna4x_v4_xlib xl;
    memset(&xl, 0, sizeof xl);
    xl.translate_stage = fake_translate_stage_capture_vdesc;
    xl.freep = fake_v4_free;
    rdna4x_v4_device_profile_t prof;
    memset(&prof, 0, sizeof prof);
    prof.struct_size = (uint32_t)sizeof prof;
    prof.version = RDNA4X_V4_ABI_VERSION;
    const uint8_t air[8] = { 'M', 'T', 'L', 'B', 0x01, 0x02, 0x03, 0x04 };
    char err[256] = "";

    rdna4x_memcache_t mc;
    rdna4x_memcache_init(&mc, RDNA4X_MEMCACHE_CAP);
    memset(&g_stage_vdesc_cap, 0, sizeof g_stage_vdesc_cap);

    uint8_t *spvNull = NULL, *metaNull = NULL;
    size_t spvNullLen = 0u, metaNullLen = 0u;
    assert(rdna4x_v4_translate_stage_to_cache_out(
        &xl, dir, &mc, shaNull, air, sizeof air, "copy_generic", NULL, 0u, &prof, &coptsNull,
        &spvNull, &spvNullLen, &metaNull, &metaNullLen, err, sizeof err) == 0);
    assert(g_stage_vdesc_cap.saw_vdesc == 0);

    uint8_t *spvA = NULL, *metaA = NULL;
    size_t spvALen = 0u, metaALen = 0u;
    assert(rdna4x_v4_translate_stage_to_cache_out(
        &xl, dir, &mc, shaA, air, sizeof air, "copy_generic", NULL, 0u, &prof, &coptsA,
        &spvA, &spvALen, &metaA, &metaALen, err, sizeof err) == 0);
    assert(g_stage_vdesc_cap.saw_vdesc == 1 && g_stage_vdesc_cap.layout_count == 1u &&
           g_stage_vdesc_cap.attribute_count == 1u && g_stage_vdesc_cap.reserved == 0u &&
           g_stage_vdesc_cap.first_stride == 16u &&
           g_stage_vdesc_cap.first_step == RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X &&
           g_stage_vdesc_cap.first_attr_fmt == 31u);

    uint8_t *spvB = NULL, *metaB = NULL;
    size_t spvBLen = 0u, metaBLen = 0u;
    assert(rdna4x_v4_translate_stage_to_cache_out(
        &xl, dir, &mc, shaB, air, sizeof air, "copy_generic", NULL, 0u, &prof, &coptsB,
        &spvB, &spvBLen, &metaB, &metaBLen, err, sizeof err) == 0);
    assert(g_stage_vdesc_cap.saw_vdesc == 1 && g_stage_vdesc_cap.reserved == idxResB &&
           g_stage_vdesc_cap.first_stride == 32u &&
           g_stage_vdesc_cap.first_step == RDNA4X_V4_STEP_THREAD_POS_IN_GRID_X_IDX &&
           g_stage_vdesc_cap.first_attr_fmt == 26u);
    assert(g_stage_vdesc_cap.call_count == 3);

    /* Verify all 3 entries coexist in memcache with distinct SPIR-V payloads (zero collision). */
    const char *keys[3] = { shaNull, shaA, shaB };
    const uint8_t *expectSpv[3] = { spvNull, spvA, spvB };
    const size_t expectLen[3] = { spvNullLen, spvALen, spvBLen };
    assert(memcmp(spvNull, spvA, spvNullLen) != 0);
    assert(memcmp(spvA, spvB, spvALen) != 0);
    assert(memcmp(spvNull, spvB, spvNullLen) != 0);
    for (int i = 0; i < 3; ++i) {
        uint8_t *cSpv = NULL, *cMeta = NULL;
        size_t cSpvLen = 0u, cMetaLen = 0u;
        assert(rdna4x_memcache_get(&mc, keys[i], &cSpv, &cSpvLen, &cMeta, &cMetaLen, NULL, 0u) > 0);
        assert(cSpvLen == expectLen[i] && memcmp(cSpv, expectSpv[i], cSpvLen) == 0);
        free(cSpv);
        free(cMeta);
    }

    /* 5. Invalid stageInputDescriptor fails closed without colliding with or poisoning baseSha. */
    {
        garnet_xlate_inflight_t infl;
        garnet_xlate_inflight_init(&infl);
        char failSha[65];
        memcpy(failSha, baseSha, 65u);
        rdna4x_v4_compile_options_t failOpts;
        assert(rdna4x_v4_stage_cache_sha_with_vdesc(failSha, baseSha, &vdBadAttrBuf) != 0);
        assert(failSha[0] == '\0');
        assert(rdna4x_v4_init_stage_compile_options(&failOpts, 0u, &vdBadAttrBuf) != 0);
        assert(g_stage_vdesc_cap.call_count == 3);

        /* Base SHA entry in memcache and inflight table remain unpoisoned and usable. */
        uint8_t *cSpv = NULL, *cMeta = NULL;
        size_t cSpvLen = 0u, cMetaLen = 0u;
        assert(rdna4x_memcache_get(&mc, shaNull, &cSpv, &cSpvLen, &cMeta, &cMetaLen, NULL, 0u) > 0);
        assert(cSpvLen == spvNullLen && memcmp(cSpv, spvNull, cSpvLen) == 0);
        free(cSpv);
        free(cMeta);

        uint32_t slot = UINT32_MAX;
        assert(garnet_xlate_inflight_begin(&infl, 'S', shaNull, NULL, 0u, &slot) == GARNET_XLATE_LEADER);
        garnet_xlate_inflight_finish(&infl, slot, 1, NULL);
        garnet_xlate_inflight_destroy(&infl);
    }

    /* 6. Source-contract check: ObjC callers fail closed on linkageError before base-SHA lookup/inflight. */
    {
        char *shadersM = read_text_file_alloc("src/garnet-metal/garnet_shaders.m");
        assert(shadersM != NULL);
        const char *coalFn = strstr(shadersM, "static BOOL rdna4x_v4_translate_stage_coalesced(");
        assert(coalFn != NULL);
        const char *coalErr = strstr(coalFn, "if (lctx && lctx->linkageError)");
        const char *coalInfl = strstr(coalFn, "garnet_xlate_inflight_begin(");
        assert(coalErr != NULL && coalInfl != NULL && coalErr < coalInfl);
        const char *extFn = strstr(shadersM, "static BOOL gm_extract_stage_input_descriptor(");
        assert(extFn != NULL && strstr(extFn, "ad.bufferIndex >= RDNA4X_V4_MAX_VERTEX_LAYOUTS") != NULL);
        free(shadersM);

        char *spvCacheM = read_text_file_alloc("src/garnet-metal/garnet_spvcache.m");
        assert(spvCacheM != NULL);
        const char *lookupFn = strstr(spvCacheM, "rdna4_spv_lookup_raw(");
        assert(lookupFn != NULL);
        const char *lkErr = strstr(lookupFn, "if (lk && lk->linkageError)");
        const char *fnSha = strstr(lookupFn, "rdna4_fn_sha(fn)");
        assert(lkErr != NULL && fnSha != NULL && lkErr < fnSha);
        free(spvCacheM);

        char *baM = read_text_file_alloc("src/garnet-metal/garnet_binary_archive.m");
        assert(baM != NULL);
        const char *addComp = strstr(baM, "addComputePipelineFunctionsWithDescriptor:");
        assert(addComp != NULL);
        const char *baLkErr = strstr(addComp, "rdna4_lk_error(descriptor.computeFunction)");
        const char *baRes = strstr(addComp, "rdna4_ba_resolve_stage(");
        assert(baLkErr != NULL && baRes != NULL && baLkErr < baRes);
        free(baM);
    }

    free(spvNull); free(metaNull);
    free(spvA);    free(metaA);
    free(spvB);    free(metaB);
    rdna4x_memcache_destroy(&mc);
    rm_tree(dir);
}

static void test_partial_tg_plan_and_grid_tile(void) {
    /* Verify default 0 and parsed 1 values for uses_partial_threadgroups / uses_grid_tiles. */
    const char *plainJson =
        "{\"abi_version\":4,\"bind_plan\":{\"push_window\":256,"
        "\"stages\":[{\"stage\":2,\"vk_stage\":32,\"entry\":\"main\"}]}}";
    rdna4x_v4_bind_plan_t plan;
    char err[128] = "";
    assert(rdna4x_v4_bind_plan_parse(plainJson, strlen(plainJson), &plan, err, sizeof err) == 0);
    assert(plan.uses_partial_threadgroups == 0u && plan.uses_grid_tiles == 0u);

    const char *ptgJson =
        "{\"abi_version\":4,\"bind_plan\":{\"push_window\":256,"
        "\"uses_partial_threadgroups\":1,\"uses_grid_tiles\":1,"
        "\"stages\":[{\"stage\":2,\"vk_stage\":32,\"entry\":\"main\"}]}}";
    assert(rdna4x_v4_bind_plan_parse(ptgJson, strlen(ptgJson), &plan, err, sizeof err) == 0);
    assert(plan.uses_partial_threadgroups == 1u && plan.uses_grid_tiles == 1u);

    /* 1D ragged Cycles wavefront counts choose [256, 1, 1]. */
    uint32_t tile[3] = { 0u, 0u, 0u };
    const uint32_t g1d[3] = { 226u, 1u, 1u };
    gm_grid_tile(g1d, tile);
    assert(tile[0] == 256u && tile[1] == 1u && tile[2] == 1u);

    const uint32_t g518k[3] = { 518400u, 1u, 1u };
    gm_grid_tile(g518k, tile);
    assert(tile[0] == 256u && tile[1] == 1u && tile[2] == 1u);

    /* 2D exact-power-of-two factor grid (1920x1080x1) picks [128, 2, 1]. */
    const uint32_t g1080p[3] = { 1920u, 1080u, 1u };
    gm_grid_tile(g1080p, tile);
    assert(tile[0] * tile[1] * tile[2] == 256u);
    assert(tile[0] == 128u && tile[1] == 2u && tile[2] == 1u);

    /* Small 2D grid (7x13x1) picks [16, 16, 1] covering the grid cleanly. */
    const uint32_t gSmall[3] = { 7u, 13u, 1u };
    gm_grid_tile(gSmall, tile);
    assert(tile[0] == 16u && tile[1] == 16u && tile[2] == 1u);

    /* Ragged 2D/3D general grid produces valid power-of-2 256-thread tile without UB. */
    const uint32_t g3d[3] = { 313u, 248u, 3u };
    gm_grid_tile(g3d, tile);
    assert(tile[0] >= 1u && tile[1] >= 1u && tile[2] >= 1u);
    assert(tile[0] * tile[1] * tile[2] == 256u);
}

int main(void) {
    test_unconditional_v4_and_meta_compat();
    test_cache_key_and_isolation();
    test_resource_and_arena_math();
    test_dynamic_spec_mapping();
    test_matmul2d_prepass_cache();
    test_v4_store_self_heal_and_memcache_fallback();
    test_compute_stage_input_options_and_cache_isolation();
    test_partial_tg_plan_and_grid_tile();
    test_optional_live_cdylib_roundtrip();
    printf("test-xlate-v4: all checks passed\n");
    return 0;
}
