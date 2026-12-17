// Host unit tests for OpenGL GLCoreIR / GLESIR -> LLVM AIR bridge (garnet_glir_bridge.h).
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "garnet_glir_bridge.h"
#include "garnet_stitch_reflection.h"

/* ---- Mock LLVM-C + OGLCodeGen ops for lifecycle & disposal-order testing ---- */
typedef enum {
    MOCK_MODE_OK_WRAP = 0,
    MOCK_MODE_OK_RAW_BC = 1,
    MOCK_MODE_CTX_NULL = 2,
    MOCK_MODE_GEN_NULL = 3,
    MOCK_MODE_WRITE_NULL = 4,
    MOCK_MODE_BAD_MAGIC = 5,
    MOCK_MODE_EMPTY_OUT = 6,
    MOCK_MODE_OVERSIZED_OUT = 7,
} mock_mode_t;

static struct {
    mock_mode_t mode;
    int ctx_created;
    int ctx_disposed;
    int mod_disposed;
    int buf_disposed;
    int init_called;
    char order[8];
    size_t order_len;
    const void *seen_bc;
    size_t seen_bc_len;
    const void *seen_plug;
    size_t seen_plug_len;
} mock_state;

static const uint8_t mock_air_wrap[] = {
    0xde, 0xc0, 0x17, 0x0b, 0x00, 0x00, 0x00, 0x00,
    0x14, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0x42, 0x43, 0xc0, 0xde,
    0x35, 0x14, 0x00, 0x00
};
static const uint8_t mock_air_raw[] = { 0x42, 0x43, 0xc0, 0xde, 0x35, 0x14, 0x00, 0x00 };
static const uint8_t mock_bad_out[] = { 0x03, 0x00, 0x00, 0x00, 0xaa, 0xbb };

static int mock_ctx_tok = 1;
static int mock_mod_tok = 2;
static int mock_buf_tok = 3;

static void mock_reset(mock_mode_t mode) {
    memset(&mock_state, 0, sizeof mock_state);
    mock_state.mode = mode;
}

static void mock_note(char tag) {
    assert(mock_state.order_len + 1u < sizeof mock_state.order);
    mock_state.order[mock_state.order_len++] = tag;
    mock_state.order[mock_state.order_len] = '\0';
}

static garnet_llvm_ctx_t mock_ctx_create(void) {
    mock_state.ctx_created++;
    if (mock_state.mode == MOCK_MODE_CTX_NULL) return NULL;
    return (garnet_llvm_ctx_t)&mock_ctx_tok;
}

static void mock_ctx_dispose(garnet_llvm_ctx_t ctx) {
    assert(ctx == (garnet_llvm_ctx_t)&mock_ctx_tok);
    mock_state.ctx_disposed++;
    mock_note('C');
}

static garnet_llvm_mod_t mock_gen_with_plugin(
    garnet_llvm_ctx_t ctx, const void *bc, size_t bc_len,
    const void *plugin_data, size_t plugin_len)
{
    assert(ctx == (garnet_llvm_ctx_t)&mock_ctx_tok);
    mock_state.seen_bc = bc;
    mock_state.seen_bc_len = bc_len;
    mock_state.seen_plug = plugin_data;
    mock_state.seen_plug_len = plugin_len;
    if (mock_state.mode == MOCK_MODE_GEN_NULL) return NULL;
    return (garnet_llvm_mod_t)&mock_mod_tok;
}

static garnet_llvm_membuf_t mock_write_bc(garnet_llvm_mod_t mod) {
    assert(mod == (garnet_llvm_mod_t)&mock_mod_tok);
    if (mock_state.mode == MOCK_MODE_WRITE_NULL) return NULL;
    return (garnet_llvm_membuf_t)&mock_buf_tok;
}

static const char *mock_buf_start(garnet_llvm_membuf_t mb) {
    assert(mb == (garnet_llvm_membuf_t)&mock_buf_tok);
    switch (mock_state.mode) {
        case MOCK_MODE_OK_WRAP: return (const char *)mock_air_wrap;
        case MOCK_MODE_OK_RAW_BC: return (const char *)mock_air_raw;
        case MOCK_MODE_BAD_MAGIC: return (const char *)mock_bad_out;
        case MOCK_MODE_EMPTY_OUT: return (const char *)mock_air_wrap;
        case MOCK_MODE_OVERSIZED_OUT: return (const char *)mock_air_wrap;
        default: return NULL;
    }
}

static size_t mock_buf_size(garnet_llvm_membuf_t mb) {
    assert(mb == (garnet_llvm_membuf_t)&mock_buf_tok);
    switch (mock_state.mode) {
        case MOCK_MODE_OK_WRAP: return sizeof mock_air_wrap;
        case MOCK_MODE_OK_RAW_BC: return sizeof mock_air_raw;
        case MOCK_MODE_BAD_MAGIC: return sizeof mock_bad_out;
        case MOCK_MODE_EMPTY_OUT: return 0u;
        case MOCK_MODE_OVERSIZED_OUT: return GARNET_GLIR_MAX_OUTPUT_BYTES + 1u;
        default: return 0u;
    }
}

static void mock_buf_dispose(garnet_llvm_membuf_t mb) {
    assert(mb == (garnet_llvm_membuf_t)&mock_buf_tok);
    mock_state.buf_disposed++;
    mock_note('B');
}

static void mock_mod_dispose(garnet_llvm_mod_t mod) {
    assert(mod == (garnet_llvm_mod_t)&mock_mod_tok);
    mock_state.mod_disposed++;
    mock_note('M');
}

static void mock_ogl_init(void) {
    mock_state.init_called++;
}

static garnet_glir_ops_t make_mock_ops(void) {
    garnet_glir_ops_t ops;
    memset(&ops, 0, sizeof ops);
    ops.ctx_create = mock_ctx_create;
    ops.ctx_dispose = mock_ctx_dispose;
    ops.write_bc = mock_write_bc;
    ops.buf_start = mock_buf_start;
    ops.buf_size = mock_buf_size;
    ops.buf_dispose = mock_buf_dispose;
    ops.mod_dispose = mock_mod_dispose;
    ops.ogl_init = mock_ogl_init;
    ops.ogl_gen_with_plugin = mock_gen_with_plugin;
    return ops;
}

static void test_magic_and_output_validation(void) {
    const uint8_t bc_raw[4] = { 0x42, 0x43, 0xc0, 0xde };
    const uint8_t bc_wrap[4] = { 0xde, 0xc0, 0x17, 0x0b };
    const uint8_t mtlb[4] = { 0x4d, 0x54, 0x4c, 0x42 };
    const uint8_t glcore_v3[8] = { 0x03, 0x00, 0x00, 0x00, 0xb9, 0x00, 0x00, 0x00 };
    const uint8_t glcore_v1[8] = { 0x01, 0x00, 0x00, 0x00, 0x04, 0x91, 0x00, 0x00 };

    assert(garnet_glir_has_standard_air_magic(bc_raw, sizeof bc_raw) == 1);
    assert(garnet_glir_has_standard_air_magic(bc_wrap, sizeof bc_wrap) == 1);
    assert(garnet_glir_has_standard_air_magic(mtlb, sizeof mtlb) == 1);
    assert(garnet_glir_has_standard_air_magic(glcore_v3, sizeof glcore_v3) == 0);
    assert(garnet_glir_has_standard_air_magic(glcore_v1, sizeof glcore_v1) == 0);
    assert(garnet_glir_has_standard_air_magic(bc_raw, 3u) == 0);
    assert(garnet_glir_has_standard_air_magic(NULL, 4u) == 0);

    /* Unaligned buffer checks (UBSan alignment safety). */
    uint8_t unaligned[16];
    memset(unaligned, 0xAA, sizeof unaligned);
    memcpy(unaligned + 1, bc_wrap, 4u);
    assert(garnet_glir_has_standard_air_magic(unaligned + 1, 4u) == 1);
    memcpy(unaligned + 3, bc_raw, 4u);
    assert(garnet_glir_has_llvm_bc_magic(unaligned + 3, 4u) == 1);

    /* Output validation requires LLVM BC or wrapper (not MTLB, not GLIR, not oversized). */
    assert(garnet_glir_validate_output_air(bc_raw, sizeof bc_raw) == 1);
    assert(garnet_glir_validate_output_air(bc_wrap, sizeof bc_wrap) == 1);
    assert(garnet_glir_validate_output_air(mtlb, sizeof mtlb) == 0);
    assert(garnet_glir_validate_output_air(glcore_v3, sizeof glcore_v3) == 0);
    assert(garnet_glir_validate_output_air(bc_wrap, 3u) == 0);
    assert(garnet_glir_validate_output_air(bc_wrap, GARNET_GLIR_MAX_OUTPUT_BYTES + 1u) == 0);
}

static void test_classification_and_killswitch(void) {
    const uint8_t bc_wrap[8] = { 0xde, 0xc0, 0x17, 0x0b, 0, 0, 0, 0 };
    const uint8_t glcore[8] = { 0x03, 0x00, 0x00, 0x00, 0x5a, 0x00, 0x00, 0x00 };
    const uint8_t mock_ascii[6] = { 'k', 'e', 'r', 'n', 'e', 'l' };
    const uint8_t plugin[128] = { 1, 2, 3, 4 };

    /* Kill-switch parsing. */
    assert(garnet_glir_is_disabled(NULL) == 0);
    assert(garnet_glir_is_disabled("") == 0);
    assert(garnet_glir_is_disabled("0") == 0);
    assert(garnet_glir_is_disabled("false") == 0);
    assert(garnet_glir_is_disabled("FALSE") == 0);
    assert(garnet_glir_is_disabled("no") == 0);
    assert(garnet_glir_is_disabled("NO") == 0);
    assert(garnet_glir_is_disabled("off") == 0);
    assert(garnet_glir_is_disabled("OFF") == 0);
    assert(garnet_glir_is_disabled("1") == 1);
    assert(garnet_glir_is_disabled("true") == 1);
    assert(garnet_glir_is_disabled("yes") == 1);

    /* Fast path: standard AIR/MTLB passes through regardless of type/plugin/disabled. */
    assert(garnet_glir_classify(bc_wrap, sizeof bc_wrap, GARNET_BITCODE_TYPE_AIR, NULL, 0u, 0)
           == GARNET_GLIR_ACTION_PASSTHROUGH);
    assert(garnet_glir_classify(bc_wrap, sizeof bc_wrap, GARNET_BITCODE_TYPE_GLCOREIR, NULL, 0u, 1)
           == GARNET_GLIR_ACTION_PASSTHROUGH);

    /* Empty or bitcodeType == 0 non-AIR (e.g. unit test mocks) passes through. */
    assert(garnet_glir_classify(NULL, 0u, GARNET_BITCODE_TYPE_GLCOREIR, plugin, sizeof plugin, 0)
           == GARNET_GLIR_ACTION_PASSTHROUGH);
    assert(garnet_glir_classify(mock_ascii, sizeof mock_ascii, GARNET_BITCODE_TYPE_AIR, NULL, 0u, 0)
           == GARNET_GLIR_ACTION_PASSTHROUGH);

    /* Valid GLCoreIR (1) and GLESIR (2) with non-empty pluginData bridge cleanly. */
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLCOREIR, plugin, sizeof plugin, 0)
           == GARNET_GLIR_ACTION_BRIDGE_GLCORE);
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLESIR, plugin, sizeof plugin, 0)
           == GARNET_GLIR_ACTION_BRIDGE_GLES);

    /* Kill-switch disables GLIR bridging. */
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLCOREIR, plugin, sizeof plugin, 1)
           == GARNET_GLIR_ACTION_DISABLED);
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLESIR, plugin, sizeof plugin, 1)
           == GARNET_GLIR_ACTION_DISABLED);

    /* Missing/empty pluginData fails closed (prevents GLDVertexShader NULL-deref crash). */
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLCOREIR, NULL, 0u, 0)
           == GARNET_GLIR_ACTION_REJECT_NO_PLUGIN);
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLCOREIR, plugin, 0u, 0)
           == GARNET_GLIR_ACTION_REJECT_NO_PLUGIN);
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLESIR, NULL, 128u, 0)
           == GARNET_GLIR_ACTION_REJECT_NO_PLUGIN);

    /* Oversized inputs and unknown bitcodeType fail closed. */
    assert(garnet_glir_classify(glcore, GARNET_GLIR_MAX_INPUT_BYTES + 1u, GARNET_BITCODE_TYPE_GLCOREIR,
                                plugin, sizeof plugin, 0) == GARNET_GLIR_ACTION_REJECT_OVERSIZED);
    assert(garnet_glir_classify(glcore, sizeof glcore, GARNET_BITCODE_TYPE_GLCOREIR,
                                plugin, GARNET_GLIR_MAX_PLUGIN_BYTES + 1u, 0) == GARNET_GLIR_ACTION_REJECT_OVERSIZED);
    assert(garnet_glir_classify(glcore, sizeof glcore, 3u, plugin, sizeof plugin, 0)
           == GARNET_GLIR_ACTION_REJECT_UNKNOWN_TYPE);
    assert(garnet_glir_classify(glcore, sizeof glcore, UINT32_MAX, plugin, sizeof plugin, 0)
           == GARNET_GLIR_ACTION_REJECT_UNKNOWN_TYPE);
}

static void test_versions_and_paths(void) {
    uint32_t vers[2] = { 0u, 0u };
    assert(garnet_glir_candidate_versions(32023, vers) == 1u);
    assert(vers[0] == 32023u);

    assert(garnet_glir_candidate_versions(32099, vers) == 2u);
    assert(vers[0] == 32099u && vers[1] == 32023u);

    assert(garnet_glir_candidate_versions(0, vers) == 1u && vers[0] == 32023u);
    assert(garnet_glir_candidate_versions(-5, vers) == 1u && vers[0] == 32023u);
    assert(garnet_glir_candidate_versions(999, vers) == 1u && vers[0] == 32023u);
    assert(garnet_glir_candidate_versions(1000000, vers) == 1u && vers[0] == 32023u);

    char llvm_path[GARNET_GLIR_PATH_MAX];
    char plug_path[GARNET_GLIR_PATH_MAX];
    assert(garnet_glir_format_paths(32023u, GARNET_BITCODE_TYPE_GLCOREIR,
                                    llvm_path, sizeof llvm_path,
                                    plug_path, sizeof plug_path) == 0);
    assert(strcmp(llvm_path,
                  "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib") == 0);
    assert(strcmp(plug_path,
                  "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32023.dylib") == 0);

    assert(garnet_glir_format_paths(32023u, GARNET_BITCODE_TYPE_GLESIR,
                                    llvm_path, sizeof llvm_path,
                                    plug_path, sizeof plug_path) == 0);
    assert(strcmp(plug_path,
                  "/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/Libraries/libGLVMPlugin32023.dylib") == 0);

    /* Reject bad bitcodeType, bad version, and short buffers. */
    assert(garnet_glir_format_paths(32023u, GARNET_BITCODE_TYPE_AIR,
                                    llvm_path, sizeof llvm_path, plug_path, sizeof plug_path) == -1);
    assert(garnet_glir_format_paths(32023u, 9u,
                                    llvm_path, sizeof llvm_path, plug_path, sizeof plug_path) == -1);
    assert(garnet_glir_format_paths(42u, GARNET_BITCODE_TYPE_GLCOREIR,
                                    llvm_path, sizeof llvm_path, plug_path, sizeof plug_path) == -1);
    char tiny[16];
    assert(garnet_glir_format_paths(32023u, GARNET_BITCODE_TYPE_GLCOREIR,
                                    tiny, sizeof tiny, plug_path, sizeof plug_path) == -1);
    assert(tiny[0] == '\0' && plug_path[0] == '\0');

    /* Path-based LLVM version extraction and ordered deduplicated probe list. */
    uint32_t parsed = 0u;
    assert(garnet_glir_parse_version_from_path(
               "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32025/Libraries/libLLVM.dylib",
               &parsed) == 1 && parsed == 32025u);
    assert(garnet_glir_parse_version_from_path(
               "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin32024.dylib",
               &parsed) == 1 && parsed == 32024u);
    assert(garnet_glir_parse_version_from_path(
               "/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/Libraries/libGLVMPlugin32026.dylib",
               &parsed) == 1 && parsed == 32026u);
    assert(garnet_glir_parse_version_from_path("32027", &parsed) == 1 && parsed == 32027u);
    assert(garnet_glir_parse_version_from_path("Current", &parsed) == 0);
    assert(garnet_glir_parse_version_from_path("42", &parsed) == 0);
    assert(garnet_glir_parse_version_from_path(NULL, &parsed) == 0);

    const uint32_t disc[3] = { 32025u, 32023u, 32025u };
    uint32_t probed[GARNET_GLIR_MAX_PROBE_VERSIONS] = { 0u };
    size_t np = garnet_glir_probe_versions(32024, disc, 3u, probed, GARNET_GLIR_MAX_PROBE_VERSIONS);
    assert(np >= 4u && np <= GARNET_GLIR_MAX_PROBE_VERSIONS);
    assert(probed[0] == 32025u && probed[1] == 32023u && probed[2] == 32024u);
    for (size_t i = 0u; i < np; ++i) {
        for (size_t j = i + 1u; j < np; ++j) {
            assert(probed[i] != probed[j]);
        }
    }
    uint32_t small_cap[2] = { 0u, 0u };
    assert(garnet_glir_probe_versions(32024, disc, 3u, small_cap, 2u) == 2u);
    assert(small_cap[0] == 32025u && small_cap[1] == 32023u);
}

static void test_lowering_lifecycle_and_disposal_order(void) {
    const uint8_t glcore[12] = { 0x03, 0x00, 0x00, 0x00, 0xb9, 0, 0, 0, 0x53, 0, 0, 0 };
    const uint8_t plugin[16] = { 0x10, 0x20, 0x30, 0x40 };
    garnet_glir_ops_t ops = make_mock_ops();
    assert(garnet_glir_ops_ready(&ops) == 1);

    /* Happy path: wrapped LLVM bitcode (de c0 17 0b), strict B -> M -> C disposal order. */
    uint8_t *out = NULL;
    size_t out_len = 0u;
    mock_reset(MOCK_MODE_OK_WRAP);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_OK);
    assert(out != NULL && out_len == sizeof mock_air_wrap);
    assert(memcmp(out, mock_air_wrap, sizeof mock_air_wrap) == 0);
    assert(mock_state.seen_bc == glcore && mock_state.seen_bc_len == sizeof glcore);
    assert(mock_state.seen_plug == plugin && mock_state.seen_plug_len == sizeof plugin);
    assert(strcmp(mock_state.order, "BMC") == 0);
    free(out);

    /* Happy path: raw LLVM bitcode (42 43 c0 de). */
    mock_reset(MOCK_MODE_OK_RAW_BC);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_OK);
    assert(out != NULL && out_len == sizeof mock_air_raw);
    assert(memcmp(out, mock_air_raw, sizeof mock_air_raw) == 0);
    assert(strcmp(mock_state.order, "BMC") == 0);
    free(out);

    /* Failure path 1: LLVMContextCreate fails -> 0 disposes. */
    mock_reset(MOCK_MODE_CTX_NULL);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_CTX_FAIL);
    assert(out == NULL && out_len == 0u && strcmp(mock_state.order, "") == 0);

    /* Failure path 2: oglCodeGenServiceGenerateIRWithPluginData fails -> C only. */
    mock_reset(MOCK_MODE_GEN_NULL);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_GEN_FAIL);
    assert(out == NULL && out_len == 0u && strcmp(mock_state.order, "C") == 0);

    /* Failure path 3: LLVMWriteBitcodeToMemoryBuffer fails -> M then C. */
    mock_reset(MOCK_MODE_WRITE_NULL);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_SERIALIZE_FAIL);
    assert(out == NULL && out_len == 0u && strcmp(mock_state.order, "MC") == 0);

    /* Failure path 4: invalid output magic / empty / oversized -> B then M then C. */
    mock_reset(MOCK_MODE_BAD_MAGIC);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_BAD_AIR);
    assert(out == NULL && out_len == 0u && strcmp(mock_state.order, "BMC") == 0);

    mock_reset(MOCK_MODE_EMPTY_OUT);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_BAD_AIR);
    assert(out == NULL && out_len == 0u && strcmp(mock_state.order, "BMC") == 0);

    mock_reset(MOCK_MODE_OVERSIZED_OUT);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_BAD_AIR);
    assert(out == NULL && out_len == 0u && strcmp(mock_state.order, "BMC") == 0);

    /* Bad arguments and incomplete ops table fail closed before calling ctx_create. */
    mock_reset(MOCK_MODE_OK_WRAP);
    assert(garnet_glir_lower_with_ops(&ops, glcore, sizeof glcore, NULL, 0u, &out, &out_len)
           == GARNET_GLIR_LOWER_BAD_ARGS);
    assert(mock_state.ctx_created == 0);

    garnet_glir_ops_t broken = ops;
    broken.ogl_gen_with_plugin = NULL;
    assert(garnet_glir_ops_ready(&broken) == 0);
    assert(garnet_glir_lower_with_ops(&broken, glcore, sizeof glcore, plugin, sizeof plugin, &out, &out_len)
           == GARNET_GLIR_LOWER_BAD_ARGS);
    assert(mock_state.ctx_created == 0);

    /* Non-empty rc name strings. */
    assert(strlen(garnet_glir_lower_rc_name(GARNET_GLIR_LOWER_OK)) > 0u);
    assert(strlen(garnet_glir_lower_rc_name(GARNET_GLIR_LOWER_BAD_AIR)) > 0u);
}

static void test_loader_fail_closed(void) {
    void *lh = (void *)0x1, *ph = (void *)0x2;
    garnet_glir_ops_t ops;
    char err[256] = "";

    assert(garnet_glir_load_pair("/nonexistent/libLLVM.dylib", "/nonexistent/libGLDPlugin.dylib",
                                 &lh, &ph, &ops, err, sizeof err) == -1);
    assert(lh == NULL && ph == NULL && garnet_glir_ops_ready(&ops) == 0);
    assert(err[0] != '\0');

    assert(garnet_glir_load_pair(NULL, "/nonexistent/libGLDPlugin.dylib",
                                 &lh, &ph, &ops, err, sizeof err) == -1);
    assert(err[0] != '\0');
}

static void test_reflection_classifiers(void) {
    assert(garnet_glir_parse_arg_kind("buffer") == GARNET_GLIR_ARG_BUFFER);
    assert(garnet_glir_parse_arg_kind("texture") == GARNET_GLIR_ARG_TEXTURE);
    assert(garnet_glir_parse_arg_kind("sampler") == GARNET_GLIR_ARG_SAMPLER);
    assert(garnet_glir_parse_arg_kind("threadgroup") == GARNET_GLIR_ARG_THREADGROUP);
    assert(garnet_glir_parse_arg_kind("unknown") == GARNET_GLIR_ARG_UNKNOWN);
    assert(garnet_glir_parse_arg_kind(NULL) == GARNET_GLIR_ARG_UNKNOWN);

    assert(garnet_glir_parse_access("read") == GARNET_GLIR_ACCESS_READ);
    assert(garnet_glir_parse_access("write") == GARNET_GLIR_ACCESS_WRITE);
    assert(garnet_glir_parse_access("read_write") == GARNET_GLIR_ACCESS_READ_WRITE);
    assert(garnet_glir_parse_access(NULL) == GARNET_GLIR_ACCESS_READ);

    assert(garnet_glir_parse_data_type("uchar") == GARNET_GLIR_DTYPE_UCHAR);
    assert(garnet_glir_parse_data_type("float") == GARNET_GLIR_DTYPE_FLOAT);
    assert(garnet_glir_parse_data_type("float4") == GARNET_GLIR_DTYPE_FLOAT4);
    assert(garnet_glir_parse_data_type("int") == GARNET_GLIR_DTYPE_INT);
    assert(garnet_glir_parse_data_type("uint") == GARNET_GLIR_DTYPE_UINT);
    assert(garnet_glir_parse_data_type("struct") == GARNET_GLIR_DTYPE_STRUCT);
    assert(garnet_glir_parse_data_type("bogus") == GARNET_GLIR_DTYPE_NONE);
    assert(garnet_glir_parse_data_type(NULL) == GARNET_GLIR_DTYPE_NONE);

    assert(garnet_glir_parse_tex_type("2d") == GARNET_GLIR_TEX_2D);
    assert(garnet_glir_parse_tex_type("2d_array") == GARNET_GLIR_TEX_2D_ARRAY);
    assert(garnet_glir_parse_tex_type("cube") == GARNET_GLIR_TEX_CUBE);
    assert(garnet_glir_parse_tex_type("texture_buffer") == GARNET_GLIR_TEX_BUFFER);
    assert(garnet_glir_parse_tex_type("3d") == GARNET_GLIR_TEX_3D);
    assert(garnet_glir_parse_tex_type(NULL) == GARNET_GLIR_TEX_2D);
}

static void test_reflection_stitch_policy_and_opencl_layout(void) {
    /* 1. RDNA4ReflectionCompiler stitching gate: ONLY stitching bit or visible functions want MTLPSBIN. */
    assert(rdna4_reflection_wants_stitch(0u, 0) == 0);
    assert(rdna4_reflection_wants_stitch(0x3u, 0) == 0);
    assert(rdna4_reflection_wants_stitch(RDNA4_REFLECTION_OPT_STITCHING, 0) == 1);
    assert(rdna4_reflection_wants_stitch(0u, 1) == 1);
    assert(rdna4_reflection_wants_stitch(RDNA4_REFLECTION_OPT_STITCHING | 0x3u, 1) == 1);

    /* Malformed AIRR fails closed without leaking output. */
    const uint8_t bogus[8] = { '{', '"', 'a', 'b', 'i', '"', ':', '4' };
    uint8_t *out = NULL;
    size_t out_len = 0u;
    assert(rdna4_stitch_reflection(bogus, sizeof(bogus), NULL, &out, &out_len) == 0);
    assert(out == NULL && out_len == 0u);

    /* 2. OpenCL hidden buffer table matches libgarnet_m2vrt OPENCL_MODE ABI exactly. */
    size_t n = 0u;
    const garnet_opencl_hidden_buf_t *bufs = garnet_opencl_hidden_bufs(&n);
    assert(bufs != NULL && n == 3u);
    assert(strcmp(bufs[0].name, "__global_offset_and_num_dims") == 0 &&
           bufs[0].index == 0u && bufs[0].access == GARNET_GLIR_ACCESS_READ &&
           bufs[0].data_type == GARNET_GLIR_DTYPE_UINT && bufs[0].align == 4u && bufs[0].data_size == 4u);
    assert(strcmp(bufs[1].name, "__printf_buffer") == 0 &&
           bufs[1].index == 1u && bufs[1].access == GARNET_GLIR_ACCESS_READ_WRITE &&
           bufs[1].data_type == GARNET_GLIR_DTYPE_CHAR && bufs[1].align == 1u && bufs[1].data_size == 1u);
    assert(strcmp(bufs[2].name, "__image_order_data_type_table") == 0 &&
           bufs[2].index == 2u && bufs[2].access == GARNET_GLIR_ACCESS_READ &&
           bufs[2].data_type == GARNET_GLIR_DTYPE_UINT && bufs[2].align == 4u && bufs[2].data_size == 4u);

    /* 3. Only MTLArgumentTypeBuffer indices shift by +3 in OpenCL mode; other kinds stay unshifted. */
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_BUFFER, 0u, 1) == 3u);
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_BUFFER, 5u, 1) == 8u);
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_BUFFER, 0u, 0) == 0u);
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_TEXTURE, 0u, 1) == 0u);
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_SAMPLER, 2u, 1) == 2u);
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_THREADGROUP, 1u, 1) == 1u);
    assert(garnet_opencl_map_arg_index(GARNET_GLIR_ARG_BUFFER, UINT32_MAX, 1) == UINT32_MAX);
}

int main(void) {
    test_magic_and_output_validation();
    test_classification_and_killswitch();
    test_versions_and_paths();
    test_lowering_lifecycle_and_disposal_order();
    test_loader_fail_closed();
    test_reflection_classifiers();
    test_reflection_stitch_policy_and_opencl_layout();
    puts("test-glir-bridge: PASS");
    return 0;
}
