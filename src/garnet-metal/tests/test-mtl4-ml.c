#include "garnet_mtl4_ml_pure.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file_bytes(const char *path, const char *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    assert(fp != NULL);
    if (len) assert(fwrite(data, 1, len, fp) == len);
    assert(fclose(fp) == 0);
}

static void write_file_str(const char *path, const char *s) {
    write_file_bytes(path, s, strlen(s));
}

static void test_manifest_parsing(void) {
    garnet_mtl4_ml_manifest_t m;

    // Standard macOS 26 .mtlpackage manifest.json layout.
    const char *valid =
        "{\n"
        "  \"mtlpackage\" : {\n"
        "    \"version\" : {\n"
        "      \"major\" : 1,\n"
        "      \"minor\" : 0,\n"
        "      \"patch\" : 0\n"
        "    },\n"
        "    \"pkgtype\" : \"MLLibrary\",\n"
        "    \"content\" : {\n"
        "      \"mpspkgname\" : \"library.mpsgraphpackage\"\n"
        "    }\n"
        "  }\n"
        "}\n";
    assert(garnet_mtl4_ml_parse_manifest(valid, strlen(valid), &m) == GARNET_MTL4_ML_OK);
    assert(m.version_major == 1u && m.version_minor == 0u && m.version_patch == 0u);
    assert(strcmp(m.pkgtype, "MLLibrary") == 0);
    assert(strcmp(m.mpspkgname, "library.mpsgraphpackage") == 0);

    // Reordered keys, optional extra fields (including long key > 32 chars), and safe nested subpath.
    const char *extra =
        "{"
        "\"unknown_outer_very_long_metadata_key_for_forward_compat\": [1, true, false, null, -3.5e+2, {\"nested\": \"ok\"}],"
        "\"mtlpackage\": {"
        "  \"content\": {\"extra_flag\": true, \"mpspkgname\": \"models/net_v1.mpsgraphpackage\"},"
        "  \"pkgtype\": \"MLLibrary\","
        "  \"version\": {\"patch\": 7, \"minor\": 2, \"major\": 1, \"build_tag_long_key_name_ignored\": \"alpha\"}"
        "}"
        "}";
    assert(garnet_mtl4_ml_parse_manifest(extra, strlen(extra), &m) == GARNET_MTL4_ML_OK);
    assert(m.version_major == 1u && m.version_minor == 2u && m.version_patch == 7u);
    assert(strcmp(m.mpspkgname, "models/net_v1.mpsgraphpackage") == 0);

    // Unsupported version major.
    const char *bad_ver2 =
        "{\"mtlpackage\":{\"version\":{\"major\":2,\"minor\":0},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a.mpsgraphpackage\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(bad_ver2, strlen(bad_ver2), &m) == GARNET_MTL4_ML_ERR_MANIFEST_VERSION);
    const char *bad_ver0 =
        "{\"mtlpackage\":{\"version\":{\"major\":0},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a.mpsgraphpackage\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(bad_ver0, strlen(bad_ver0), &m) == GARNET_MTL4_ML_ERR_MANIFEST_VERSION);
    const char *no_major =
        "{\"mtlpackage\":{\"version\":{\"minor\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a.mpsgraphpackage\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(no_major, strlen(no_major), &m) == GARNET_MTL4_ML_ERR_MANIFEST_VERSION);

    // Unsupported pkgtype.
    const char *bad_type =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"ShaderLibrary\",\"content\":{\"mpspkgname\":\"a.mpsgraphpackage\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(bad_type, strlen(bad_type), &m) == GARNET_MTL4_ML_ERR_MANIFEST_PKGTYPE);
    const char *no_type =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"content\":{\"mpspkgname\":\"a.mpsgraphpackage\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(no_type, strlen(no_type), &m) == GARNET_MTL4_ML_ERR_MANIFEST_PKGTYPE);

    // Missing / empty mpspkgname.
    const char *empty_pkg =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(empty_pkg, strlen(empty_pkg), &m) == GARNET_MTL4_ML_ERR_MANIFEST_PKGNAME);
    const char *no_content =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\"}}";
    assert(garnet_mtl4_ml_parse_manifest(no_content, strlen(no_content), &m) == GARNET_MTL4_ML_ERR_MANIFEST_PKGNAME);

    // Path traversal & unsafe relative paths in mpspkgname.
    const char *bad_paths[] = {
        "../escape.mpsgraphpackage",
        "sub/../../escape",
        "./library.mpsgraphpackage",
        "sub/./library.mpsgraphpackage",
        "/etc/passwd",
        "library.mpsgraphpackage/",
        "a//b.mpsgraphpackage",
        "a\\\\b.mpsgraphpackage",
        "..",
        ".",
    };
    for (size_t i = 0; i < sizeof(bad_paths) / sizeof(bad_paths[0]); ++i) {
        char buf[512];
        const int n = snprintf(buf, sizeof(buf),
            "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"%s\"}}}",
            bad_paths[i]);
        assert(n > 0 && (size_t)n < sizeof(buf));
        assert(garnet_mtl4_ml_parse_manifest(buf, (size_t)n, &m) == GARNET_MTL4_ML_ERR_PATH_TRAVERSAL);
    }

    // Corrupt JSON, trailing garbage, duplicate keys, embedded NUL, float major, deep nesting.
    assert(garnet_mtl4_ml_parse_manifest("", 0, &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    assert(garnet_mtl4_ml_parse_manifest("{", 1, &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    assert(garnet_mtl4_ml_parse_manifest("[]", 2, &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    const char *trailing =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a\"}}} trailing";
    assert(garnet_mtl4_ml_parse_manifest(trailing, strlen(trailing), &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    const char *dup_key =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(dup_key, strlen(dup_key), &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    const char *float_ver =
        "{\"mtlpackage\":{\"version\":{\"major\":1.0},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(float_ver, strlen(float_ver), &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    const char *nul_esc =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"a\\u0000b\"}}}";
    assert(garnet_mtl4_ml_parse_manifest(nul_esc, strlen(nul_esc), &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    const char embedded_nul[] = "{\"mtlpackage\":\0{}}";
    assert(garnet_mtl4_ml_parse_manifest(embedded_nul, sizeof(embedded_nul) - 1u, &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
    const char *deep = "{\"x\":[[[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]]]}";
    assert(garnet_mtl4_ml_parse_manifest(deep, strlen(deep), &m) == GARNET_MTL4_ML_ERR_MANIFEST_JSON);
}

static void test_open_package_nofollow(void) {
    char tmpl[] = "/tmp/garnet-mtl4-ml-test-XXXXXX";
    char *root = mkdtemp(tmpl);
    assert(root != NULL);

    char p_valid[512], p_valid_mps[512], p_valid_manifest[512], p_valid_plist[512];
    char p_sym_root[512], p_sym_manifest_dir[512], p_sym_manifest[512];
    char p_sym_mps_dir[512], p_sym_mps_manifest[512], p_sym_mps_link[512];
    char p_sym_plist_dir[512], p_sym_plist_manifest[512], p_sym_plist_mps[512], p_sym_plist[512];
    char p_empty_plist_dir[512], p_empty_plist_manifest[512], p_empty_plist_mps[512], p_empty_plist[512];
    char p_raw_mps[512], p_raw_plist[512];
    char p_nested[512], p_nested_sub[512], p_nested_mps[512], p_nested_manifest[512], p_nested_plist[512];
    char p_sym_inter_dir[512], p_sym_inter_manifest[512], p_sym_inter_sub[512];

    const char *good_manifest =
        "{\"mtlpackage\":{\"version\":{\"major\":1,\"minor\":0,\"patch\":0},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"library.mpsgraphpackage\"}}}";
    const char *nested_manifest =
        "{\"mtlpackage\":{\"version\":{\"major\":1},\"pkgtype\":\"MLLibrary\",\"content\":{\"mpspkgname\":\"sub/library.mpsgraphpackage\"}}}";

    // 1. Valid .mtlpackage
    snprintf(p_valid, sizeof(p_valid), "%s/valid.mtlpackage", root);
    snprintf(p_valid_mps, sizeof(p_valid_mps), "%s/library.mpsgraphpackage", p_valid);
    snprintf(p_valid_manifest, sizeof(p_valid_manifest), "%s/manifest.json", p_valid);
    snprintf(p_valid_plist, sizeof(p_valid_plist), "%s/manifest.plist", p_valid_mps);
    assert(mkdir(p_valid, 0700) == 0 && mkdir(p_valid_mps, 0700) == 0);
    write_file_str(p_valid_manifest, good_manifest);
    write_file_str(p_valid_plist, "<plist/>");

    garnet_mtl4_ml_package_t pkg;
    assert(garnet_mtl4_ml_open_package(p_valid, &pkg) == GARNET_MTL4_ML_OK);
    assert(strcmp(pkg.mps_pkg_path, p_valid_mps) == 0);

    // Trailing slash on root path is normalized cleanly.
    char p_valid_slash[520];
    snprintf(p_valid_slash, sizeof(p_valid_slash), "%s///", p_valid);
    assert(garnet_mtl4_ml_open_package(p_valid_slash, &pkg) == GARNET_MTL4_ML_OK);
    assert(strcmp(pkg.mps_pkg_path, p_valid_mps) == 0);

    // 2. Valid nested subpath .mtlpackage
    snprintf(p_nested, sizeof(p_nested), "%s/nested.mtlpackage", root);
    snprintf(p_nested_sub, sizeof(p_nested_sub), "%s/sub", p_nested);
    snprintf(p_nested_mps, sizeof(p_nested_mps), "%s/library.mpsgraphpackage", p_nested_sub);
    snprintf(p_nested_manifest, sizeof(p_nested_manifest), "%s/manifest.json", p_nested);
    snprintf(p_nested_plist, sizeof(p_nested_plist), "%s/manifest.plist", p_nested_mps);
    assert(mkdir(p_nested, 0700) == 0 && mkdir(p_nested_sub, 0700) == 0 && mkdir(p_nested_mps, 0700) == 0);
    write_file_str(p_nested_manifest, nested_manifest);
    write_file_str(p_nested_plist, "<plist/>");
    assert(garnet_mtl4_ml_open_package(p_nested, &pkg) == GARNET_MTL4_ML_OK);
    assert(strcmp(pkg.mps_pkg_path, p_nested_mps) == 0);

    // 3. Symlinked bundle root refused (O_NOFOLLOW).
    snprintf(p_sym_root, sizeof(p_sym_root), "%s/symroot.mtlpackage", root);
    assert(symlink(p_valid, p_sym_root) == 0);
    assert(garnet_mtl4_ml_open_package(p_sym_root, &pkg) == GARNET_MTL4_ML_ERR_SYMLINK);

    // 4. Symlinked manifest.json refused.
    snprintf(p_sym_manifest_dir, sizeof(p_sym_manifest_dir), "%s/symmanifest.mtlpackage", root);
    snprintf(p_sym_manifest, sizeof(p_sym_manifest), "%s/manifest.json", p_sym_manifest_dir);
    assert(mkdir(p_sym_manifest_dir, 0700) == 0);
    assert(symlink(p_valid_manifest, p_sym_manifest) == 0);
    assert(garnet_mtl4_ml_open_package(p_sym_manifest_dir, &pkg) == GARNET_MTL4_ML_ERR_SYMLINK);

    // 5. Symlinked mpsgraphpackage directory refused.
    snprintf(p_sym_mps_dir, sizeof(p_sym_mps_dir), "%s/symmps.mtlpackage", root);
    snprintf(p_sym_mps_manifest, sizeof(p_sym_mps_manifest), "%s/manifest.json", p_sym_mps_dir);
    snprintf(p_sym_mps_link, sizeof(p_sym_mps_link), "%s/library.mpsgraphpackage", p_sym_mps_dir);
    assert(mkdir(p_sym_mps_dir, 0700) == 0);
    write_file_str(p_sym_mps_manifest, good_manifest);
    assert(symlink(p_valid_mps, p_sym_mps_link) == 0);
    assert(garnet_mtl4_ml_open_package(p_sym_mps_dir, &pkg) == GARNET_MTL4_ML_ERR_SYMLINK);

    // 6. Symlinked intermediate subpath component refused.
    snprintf(p_sym_inter_dir, sizeof(p_sym_inter_dir), "%s/syminter.mtlpackage", root);
    snprintf(p_sym_inter_manifest, sizeof(p_sym_inter_manifest), "%s/manifest.json", p_sym_inter_dir);
    snprintf(p_sym_inter_sub, sizeof(p_sym_inter_sub), "%s/sub", p_sym_inter_dir);
    assert(mkdir(p_sym_inter_dir, 0700) == 0);
    write_file_str(p_sym_inter_manifest, nested_manifest);
    assert(symlink(p_nested_sub, p_sym_inter_sub) == 0);
    assert(garnet_mtl4_ml_open_package(p_sym_inter_dir, &pkg) == GARNET_MTL4_ML_ERR_SYMLINK);

    // 7. Symlinked manifest.plist refused.
    snprintf(p_sym_plist_dir, sizeof(p_sym_plist_dir), "%s/symplist.mtlpackage", root);
    snprintf(p_sym_plist_manifest, sizeof(p_sym_plist_manifest), "%s/manifest.json", p_sym_plist_dir);
    snprintf(p_sym_plist_mps, sizeof(p_sym_plist_mps), "%s/library.mpsgraphpackage", p_sym_plist_dir);
    snprintf(p_sym_plist, sizeof(p_sym_plist), "%s/manifest.plist", p_sym_plist_mps);
    assert(mkdir(p_sym_plist_dir, 0700) == 0 && mkdir(p_sym_plist_mps, 0700) == 0);
    write_file_str(p_sym_plist_manifest, good_manifest);
    assert(symlink(p_valid_plist, p_sym_plist) == 0);
    assert(garnet_mtl4_ml_open_package(p_sym_plist_dir, &pkg) == GARNET_MTL4_ML_ERR_SYMLINK);

    // 8. Empty manifest.plist refused.
    snprintf(p_empty_plist_dir, sizeof(p_empty_plist_dir), "%s/emptyplist.mtlpackage", root);
    snprintf(p_empty_plist_manifest, sizeof(p_empty_plist_manifest), "%s/manifest.json", p_empty_plist_dir);
    snprintf(p_empty_plist_mps, sizeof(p_empty_plist_mps), "%s/library.mpsgraphpackage", p_empty_plist_dir);
    snprintf(p_empty_plist, sizeof(p_empty_plist), "%s/manifest.plist", p_empty_plist_mps);
    assert(mkdir(p_empty_plist_dir, 0700) == 0 && mkdir(p_empty_plist_mps, 0700) == 0);
    write_file_str(p_empty_plist_manifest, good_manifest);
    write_file_bytes(p_empty_plist, "", 0u);
    assert(garnet_mtl4_ml_open_package(p_empty_plist_dir, &pkg) == GARNET_MTL4_ML_ERR_MISSING_PAYLOAD);

    // 9. Raw .mpsgraphpackage without manifest.json refused.
    snprintf(p_raw_mps, sizeof(p_raw_mps), "%s/raw.mpsgraphpackage", root);
    snprintf(p_raw_plist, sizeof(p_raw_plist), "%s/manifest.plist", p_raw_mps);
    assert(mkdir(p_raw_mps, 0700) == 0);
    write_file_str(p_raw_plist, "<plist/>");
    assert(garnet_mtl4_ml_open_package(p_raw_mps, &pkg) == GARNET_MTL4_ML_ERR_IO);

    // Cleanup temp tree.
    unlink(p_valid_plist); unlink(p_valid_manifest); rmdir(p_valid_mps); rmdir(p_valid);
    unlink(p_nested_plist); unlink(p_nested_manifest); rmdir(p_nested_mps); rmdir(p_nested_sub); rmdir(p_nested);
    unlink(p_sym_root);
    unlink(p_sym_manifest); rmdir(p_sym_manifest_dir);
    unlink(p_sym_mps_link); unlink(p_sym_mps_manifest); rmdir(p_sym_mps_dir);
    unlink(p_sym_inter_sub); unlink(p_sym_inter_manifest); rmdir(p_sym_inter_dir);
    unlink(p_sym_plist); unlink(p_sym_plist_manifest); rmdir(p_sym_plist_mps); rmdir(p_sym_plist_dir);
    unlink(p_empty_plist); unlink(p_empty_plist_manifest); rmdir(p_empty_plist_mps); rmdir(p_empty_plist_dir);
    unlink(p_raw_plist); rmdir(p_raw_mps);
    assert(rmdir(root) == 0);
}

static void test_dtypes_and_specs(void) {
    const struct { uint32_t mps, mtl; unsigned bytes; } table[] = {
        { GARNET_ML_MPS_DTYPE_FLOAT32,  GARNET_ML_MTL_DTYPE_FLOAT32,  4u },
        { GARNET_ML_MPS_DTYPE_FLOAT16,  GARNET_ML_MTL_DTYPE_FLOAT16,  2u },
        { GARNET_ML_MPS_DTYPE_BFLOAT16, GARNET_ML_MTL_DTYPE_BFLOAT16, 2u },
        { GARNET_ML_MPS_DTYPE_INT8,     GARNET_ML_MTL_DTYPE_INT8,     1u },
        { GARNET_ML_MPS_DTYPE_UINT8,    GARNET_ML_MTL_DTYPE_UINT8,    1u },
        { GARNET_ML_MPS_DTYPE_INT16,    GARNET_ML_MTL_DTYPE_INT16,    2u },
        { GARNET_ML_MPS_DTYPE_UINT16,   GARNET_ML_MTL_DTYPE_UINT16,   2u },
        { GARNET_ML_MPS_DTYPE_INT32,    GARNET_ML_MTL_DTYPE_INT32,    4u },
        { GARNET_ML_MPS_DTYPE_UINT32,   GARNET_ML_MTL_DTYPE_UINT32,   4u },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        uint32_t mtl = 0u, mps = 0u;
        unsigned b1 = 0u, b2 = 0u;
        assert(garnet_mtl4_ml_mps_to_mtl_dtype(table[i].mps, &mtl, &b1));
        assert(mtl == table[i].mtl && b1 == table[i].bytes);
        assert(garnet_mtl4_ml_mtl_to_mps_dtype(table[i].mtl, &mps, &b2));
        assert(mps == table[i].mps && b2 == table[i].bytes);
    }
    assert(!garnet_mtl4_ml_mps_to_mtl_dtype(GARNET_ML_MPS_DTYPE_INVALID, NULL, NULL));
    assert(!garnet_mtl4_ml_mps_to_mtl_dtype(0x10000040u, NULL, NULL)); // float64 unsupported
    assert(!garnet_mtl4_ml_mps_to_mtl_dtype(0x80000008u, NULL, NULL)); // bool unsupported
    assert(!garnet_mtl4_ml_mtl_to_mps_dtype(GARNET_ML_MTL_DTYPE_NONE, NULL, NULL));

    // MPSGraph [1, 4] f32 -> Metal extents {4, 1}, packed_bytes = 16.
    garnet_mtl4_ml_tensor_spec_t spec;
    const int64_t mps_1x4[] = { 1, 4 };
    assert(garnet_mtl4_ml_build_spec(2u, mps_1x4, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     false, 0u, NULL, 0u, false, &spec) == GARNET_MTL4_ML_OK);
    assert(spec.rank == 2u && spec.packed_bytes == 16u);
    assert(spec.mps_shape[0] == 1 && spec.mps_shape[1] == 4);
    assert(spec.mtl_extents[0] == 4 && spec.mtl_extents[1] == 1);

    // 4D NCHW MPSGraph [2, 3, 4, 5] f16 -> Metal extents {5, 4, 3, 2}, packed_bytes = 240.
    const int64_t mps_4d[] = { 2, 3, 4, 5 };
    assert(garnet_mtl4_ml_build_spec(4u, mps_4d, GARNET_ML_MPS_DTYPE_FLOAT16,
                                     false, 0u, NULL, 1u, true, &spec) == GARNET_MTL4_ML_OK);
    assert(spec.packed_bytes == 240u && spec.is_output);
    assert(spec.mtl_extents[0] == 5 && spec.mtl_extents[1] == 4 &&
           spec.mtl_extents[2] == 3 && spec.mtl_extents[3] == 2);

    // Rank-0 scalar tensor.
    assert(garnet_mtl4_ml_build_spec(0u, NULL, GARNET_ML_MPS_DTYPE_INT32,
                                     false, 0u, NULL, 0u, false, &spec) == GARNET_MTL4_ML_OK);
    assert(spec.rank == 0u && spec.packed_bytes == 4u);

    // Dynamic dimension requires override extents.
    const int64_t dyn_shape[] = { -1, 4 };
    assert(garnet_mtl4_ml_build_spec(2u, dyn_shape, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     false, 0u, NULL, 0u, false, &spec) == GARNET_MTL4_ML_ERR_DYNAMIC_DIM);
    const int64_t dyn_ov[] = { 4, 3 }; // innermost=4, batch=3
    assert(garnet_mtl4_ml_build_spec(2u, dyn_shape, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     true, 2u, dyn_ov, 0u, false, &spec) == GARNET_MTL4_ML_OK);
    assert(spec.mps_shape[0] == 3 && spec.mps_shape[1] == 4 && spec.packed_bytes == 48u);

    // Static dim mismatch & rank mismatch & overflow fail closed.
    const int64_t bad_ov[] = { 8, 1 };
    assert(garnet_mtl4_ml_build_spec(2u, mps_1x4, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     true, 2u, bad_ov, 0u, false, &spec) == GARNET_MTL4_ML_ERR_EXTENT_MISMATCH);
    const int64_t bad_rank_ov[] = { 4, 1, 1 };
    assert(garnet_mtl4_ml_build_spec(2u, mps_1x4, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     true, 3u, bad_rank_ov, 0u, false, &spec) == GARNET_MTL4_ML_ERR_RANK_MISMATCH);
    const int64_t huge[] = { (int64_t)1 << 31, (int64_t)1 << 31, 4 };
    assert(garnet_mtl4_ml_build_spec(3u, huge, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     false, 0u, NULL, 0u, false, &spec) == GARNET_MTL4_ML_ERR_OVERFLOW);
}

static garnet_mtl4_ml_bound_tensor_t make_bound(
    uint64_t backing_id, uint64_t backing_len, uint64_t offset,
    uint32_t mtl_dtype, unsigned elem_bytes, uint32_t rank,
    const int64_t *mtl_extents, const int64_t *strides) {
    garnet_mtl4_ml_bound_tensor_t b;
    memset(&b, 0, sizeof(b));
    b.backing_id = backing_id;
    b.backing_length = backing_len;
    b.info.rank = rank;
    b.info.mtl_data_type = mtl_dtype;
    b.info.buffer_offset = offset;
    for (uint32_t d = 0u; d < rank; ++d) b.info.extents[d] = mtl_extents[d];
    assert(rdna4_tensor_plan(rank, mtl_extents, strides, elem_bytes, &b.info.layout));
    return b;
}

static void test_dispatch_validation(void) {
    const int64_t mps_2x4[] = { 2, 4 };
    const int64_t mtl_4x2[] = { 4, 2 };
    garnet_mtl4_ml_tensor_spec_t specs[2];
    assert(garnet_mtl4_ml_build_spec(2u, mps_2x4, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     false, 0u, NULL, 0u, false, &specs[0]) == GARNET_MTL4_ML_OK);
    assert(garnet_mtl4_ml_build_spec(2u, mps_2x4, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     false, 0u, NULL, 1u, true, &specs[1]) == GARNET_MTL4_ML_OK);

    rdna4mtl4_arguments args;
    assert(rdna4mtl4_arguments_init(&args, 4u, 0u, 0u, false, false));
    assert(rdna4mtl4_argument_write(&args, 0u, (rdna4mtl4_binding){ RDNA4MTL4_BUFFER_RESOURCE, 0x1000u, 0u }));
    assert(rdna4mtl4_argument_write(&args, 1u, (rdna4mtl4_binding){ RDNA4MTL4_BUFFER_RESOURCE, 0x2000u, 0u }));

    garnet_mtl4_ml_bound_tensor_t bound[2];
    bound[0] = make_bound(0xA000u, 32u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    bound[1] = make_bound(0xB000u, 32u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_OK);

    // Same backing buffer with non-overlapping aligned offsets succeeds.
    bound[0] = make_bound(0xC000u, 128u, 0u,  GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    bound[1] = make_bound(0xC000u, 128u, 64u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_OK);

    // Output overlapping input on same backing buffer fails closed.
    bound[1] = make_bound(0xC000u, 128u, 16u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_OUTPUT_ALIAS);

    // Non-contiguous (padded) strided tensor fails closed.
    const int64_t padded_strides[] = { 1, 8 };
    bound[1] = make_bound(0xB000u, 256u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, padded_strides);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_NON_CONTIGUOUS);

    // Misaligned offset and undersized buffer fail closed.
    bound[1] = make_bound(0xB000u, 64u, 2u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_BUFFER_BOUNDS);
    bound[1] = make_bound(0xB000u, 28u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_BUFFER_BOUNDS);

    // Wrong dtype fails closed.
    bound[1] = make_bound(0xB000u, 64u, 0u, GARNET_ML_MTL_DTYPE_FLOAT16, 2u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_UNSUPPORTED_DTYPE);

    // Wrong extent order (passing MPS [2, 4] instead of Metal {4, 2}) fails closed.
    bound[1] = make_bound(0xB000u, 64u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mps_2x4, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_EXTENT_MISMATCH);

    // Unbound slot or raw GPU address (not MTLResourceID tensor) fails closed.
    bound[1] = make_bound(0xB000u, 32u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(rdna4mtl4_argument_write(&args, 1u, (rdna4mtl4_binding){ RDNA4MTL4_ADDRESS, 0x2000u, 0u }));
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_UNBOUND_SLOT);
    assert(rdna4mtl4_argument_write(&args, 1u, (rdna4mtl4_binding){ RDNA4MTL4_BUFFER_RESOURCE, 0u, 0u }));
    assert(garnet_mtl4_ml_validate_dispatch(specs, 2u, &args, bound) == GARNET_MTL4_ML_ERR_UNBOUND_SLOT);

    // Two outputs overlapping on same backing buffer fail closed.
    garnet_mtl4_ml_tensor_spec_t specs3[3];
    specs3[0] = specs[0];
    specs3[1] = specs[1];
    assert(garnet_mtl4_ml_build_spec(2u, mps_2x4, GARNET_ML_MPS_DTYPE_FLOAT32,
                                     false, 0u, NULL, 2u, true, &specs3[2]) == GARNET_MTL4_ML_OK);
    assert(rdna4mtl4_argument_write(&args, 1u, (rdna4mtl4_binding){ RDNA4MTL4_BUFFER_RESOURCE, 0x2000u, 0u }));
    assert(rdna4mtl4_argument_write(&args, 2u, (rdna4mtl4_binding){ RDNA4MTL4_BUFFER_RESOURCE, 0x3000u, 0u }));
    garnet_mtl4_ml_bound_tensor_t bound3[3];
    bound3[0] = make_bound(0xA000u, 32u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    bound3[1] = make_bound(0xB000u, 64u, 0u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    bound3[2] = make_bound(0xB000u, 64u, 16u, GARNET_ML_MTL_DTYPE_FLOAT32, 4u, 2u, mtl_4x2, NULL);
    assert(garnet_mtl4_ml_validate_dispatch(specs3, 3u, &args, bound3) == GARNET_MTL4_ML_ERR_OUTPUT_ALIAS);
}

int main(void) {
    test_manifest_parsing();
    test_open_package_nofollow();
    test_dtypes_and_specs();
    test_dispatch_validation();
    puts("test-mtl4-ml: PASS");
    return 0;
}
