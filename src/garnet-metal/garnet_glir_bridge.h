// garnet_glir_bridge.h - OpenGL GLCoreIR / GLESIR -> LLVM AIR bridge helpers.
// Shared by GarnetMetal (garnet_shaders.m) and host Linux/macOS unit tests (test-glir-bridge.c).
// Zero macOS-only headers so Linux ASan/UBSan tests exercise the exact production classification,
// path formatting, matched-pair dylib loading, and LLVM-C lowering lifecycle directly.
#ifndef GARNET_GLIR_BRIDGE_H
#define GARNET_GLIR_BRIDGE_H

#include <dlfcn.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard AIR / LLVM bitcode / MetalLib magic bytes (first 4 bytes, little-endian). */
#define GARNET_AIR_MAGIC_LLVM_BC     0xDEC04342u  /* bytes: 42 43 c0 de ('B','C',0xc0,0xde) */
#define GARNET_AIR_MAGIC_LLVM_WRAP   0x0B17C0DEu  /* bytes: de c0 17 0b (LLVM bitcode wrapper) */
#define GARNET_AIR_MAGIC_MTLB        0x424C544Du  /* bytes: 4d 54 4c 42 ('M','T','L','B') */

/* Apple _MTLFunctionInternal bitcodeType values (Metal.framework). */
#define GARNET_BITCODE_TYPE_AIR      0u  /* Standard Metal AIR / LLVM bitcode */
#define GARNET_BITCODE_TYPE_GLCOREIR 1u  /* OpenGL 4.1 Core (AppleMetalOpenGLRenderer / libGLDPlugin) */
#define GARNET_BITCODE_TYPE_GLESIR   2u  /* OpenGL ES (iOSSupport / libGLVMPlugin) */

/* Default macOS 26 GPUCompiler / Metal LLVM version (0x7d17 == 32023). */
#define GARNET_GLIR_DEFAULT_LLVM_VER  32023u
#define GARNET_GLIR_MIN_LLVM_VER      1000u
#define GARNET_GLIR_MAX_LLVM_VER      999999u
#define GARNET_GLIR_MAX_PROBE_VERSIONS 16u

/* Sanity caps matching ABI v4 translator caps. */
#define GARNET_GLIR_MAX_INPUT_BYTES  (16u * 1024u * 1024u)
#define GARNET_GLIR_MAX_PLUGIN_BYTES (1024u * 1024u)
#define GARNET_GLIR_MAX_OUTPUT_BYTES (16u * 1024u * 1024u)
#define GARNET_GLIR_PATH_MAX         256u

typedef enum {
    GARNET_GLIR_ACTION_PASSTHROUGH = 0,
    GARNET_GLIR_ACTION_BRIDGE_GLCORE = 1,
    GARNET_GLIR_ACTION_BRIDGE_GLES = 2,
    GARNET_GLIR_ACTION_DISABLED = 3,
    GARNET_GLIR_ACTION_REJECT_NO_PLUGIN = 4,
    GARNET_GLIR_ACTION_REJECT_OVERSIZED = 5,
    GARNET_GLIR_ACTION_REJECT_UNKNOWN_TYPE = 6,
} garnet_glir_action_t;

typedef enum {
    GARNET_GLIR_LOWER_OK = 0,
    GARNET_GLIR_LOWER_BAD_ARGS = -1,
    GARNET_GLIR_LOWER_CTX_FAIL = -2,
    GARNET_GLIR_LOWER_GEN_FAIL = -3,
    GARNET_GLIR_LOWER_SERIALIZE_FAIL = -4,
    GARNET_GLIR_LOWER_BAD_AIR = -5,
    GARNET_GLIR_LOWER_OOM = -6,
} garnet_glir_lower_rc_t;

typedef struct garnet_llvm_ctx_opaque *garnet_llvm_ctx_t;
typedef struct garnet_llvm_mod_opaque *garnet_llvm_mod_t;
typedef struct garnet_llvm_membuf_opaque *garnet_llvm_membuf_t;

typedef struct {
    garnet_llvm_ctx_t (*ctx_create)(void);
    void (*ctx_dispose)(garnet_llvm_ctx_t);
    garnet_llvm_membuf_t (*write_bc)(garnet_llvm_mod_t);
    const char *(*buf_start)(garnet_llvm_membuf_t);
    size_t (*buf_size)(garnet_llvm_membuf_t);
    void (*buf_dispose)(garnet_llvm_membuf_t);
    void (*mod_dispose)(garnet_llvm_mod_t);
    void (*ogl_init)(void);
    void (*ogl_term)(void);
    garnet_llvm_mod_t (*ogl_gen_with_plugin)(
        garnet_llvm_ctx_t ctx, const void *bc, size_t bc_len,
        const void *plugin_data, size_t plugin_len);
} garnet_glir_ops_t;

static inline uint32_t garnet_glir_read_le32(const void *bytes) {
    const uint8_t *p = (const uint8_t *)bytes;
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static inline int garnet_glir_has_llvm_bc_magic(const void *bytes, size_t len) {
    if (!bytes || len < 4u) return 0;
    const uint32_t m = garnet_glir_read_le32(bytes);
    return (m == GARNET_AIR_MAGIC_LLVM_BC || m == GARNET_AIR_MAGIC_LLVM_WRAP) ? 1 : 0;
}

static inline int garnet_glir_has_standard_air_magic(const void *bytes, size_t len) {
    if (!bytes || len < 4u) return 0;
    const uint32_t m = garnet_glir_read_le32(bytes);
    return (m == GARNET_AIR_MAGIC_LLVM_BC ||
            m == GARNET_AIR_MAGIC_LLVM_WRAP ||
            m == GARNET_AIR_MAGIC_MTLB) ? 1 : 0;
}

static inline int garnet_glir_validate_output_air(const void *bytes, size_t len) {
    if (!bytes || len < 4u || len > GARNET_GLIR_MAX_OUTPUT_BYTES) return 0;
    return garnet_glir_has_llvm_bc_magic(bytes, len);
}

static inline int garnet_glir_is_disabled(const char *env_val) {
    if (!env_val || !env_val[0]) return 0;
    if (strcmp(env_val, "0") == 0 ||
        strcmp(env_val, "false") == 0 || strcmp(env_val, "FALSE") == 0 ||
        strcmp(env_val, "no") == 0 || strcmp(env_val, "NO") == 0 ||
        strcmp(env_val, "off") == 0 || strcmp(env_val, "OFF") == 0) {
        return 0;
    }
    return 1;
}

static inline garnet_glir_action_t garnet_glir_classify(
    const void *bc_bytes, size_t bc_len,
    uint32_t bitcode_type,
    const void *plugin_bytes, size_t plugin_len,
    int disabled)
{
    if (!bc_bytes || bc_len == 0u) return GARNET_GLIR_ACTION_PASSTHROUGH;
    /* Fast path: standard LLVM BC / wrapper / MTLB needs zero bridging. */
    if (garnet_glir_has_standard_air_magic(bc_bytes, bc_len))
        return GARNET_GLIR_ACTION_PASSTHROUGH;
    /* bitcodeType == 0 is standard Metal AIR (or synthetic test payload). */
    if (bitcode_type == GARNET_BITCODE_TYPE_AIR)
        return GARNET_GLIR_ACTION_PASSTHROUGH;
    if (bitcode_type != GARNET_BITCODE_TYPE_GLCOREIR &&
        bitcode_type != GARNET_BITCODE_TYPE_GLESIR)
        return GARNET_GLIR_ACTION_REJECT_UNKNOWN_TYPE;
    if (disabled)
        return GARNET_GLIR_ACTION_DISABLED;
    if (bc_len > GARNET_GLIR_MAX_INPUT_BYTES || plugin_len > GARNET_GLIR_MAX_PLUGIN_BYTES)
        return GARNET_GLIR_ACTION_REJECT_OVERSIZED;
    /* GLDVertexShader dereferences pluginData and crashes when NULL/empty: fail closed. */
    if (!plugin_bytes || plugin_len == 0u)
        return GARNET_GLIR_ACTION_REJECT_NO_PLUGIN;
    return (bitcode_type == GARNET_BITCODE_TYPE_GLCOREIR)
        ? GARNET_GLIR_ACTION_BRIDGE_GLCORE
        : GARNET_GLIR_ACTION_BRIDGE_GLES;
}

static inline size_t garnet_glir_candidate_versions(int device_llvm_ver, uint32_t out[2]) {
    if (!out) return 0u;
    size_t n = 0u;
    if (device_llvm_ver >= (int)GARNET_GLIR_MIN_LLVM_VER &&
        device_llvm_ver <= (int)GARNET_GLIR_MAX_LLVM_VER) {
        out[n++] = (uint32_t)device_llvm_ver;
    }
    if (n == 0u || out[0] != GARNET_GLIR_DEFAULT_LLVM_VER) {
        out[n++] = GARNET_GLIR_DEFAULT_LLVM_VER;
    }
    return n;
}

static inline int garnet_glir_parse_uint_prefix(const char *s, char term, uint32_t *out_ver) {
    if (!s || !out_ver || s[0] < '0' || s[0] > '9') return 0;
    uint64_t val = 0ull;
    const char *p = s;
    while (*p >= '0' && *p <= '9') {
        val = val * 10ull + (uint64_t)(*p - '0');
        if (val > (uint64_t)GARNET_GLIR_MAX_LLVM_VER) return 0;
        ++p;
    }
    if (term != '\0') {
        if (*p != term && *p != '\0') return 0;
    } else if (*p != '\0') {
        return 0;
    }
    if (val < (uint64_t)GARNET_GLIR_MIN_LLVM_VER) return 0;
    *out_ver = (uint32_t)val;
    return 1;
}

static inline int garnet_glir_parse_version_from_path(const char *path, uint32_t *out_ver) {
    if (!path || !path[0] || !out_ver) return 0;
    const char *m = strstr(path, "GPUCompiler.framework/Versions/");
    if (m) {
        return garnet_glir_parse_uint_prefix(m + strlen("GPUCompiler.framework/Versions/"), '/', out_ver);
    }
    m = strstr(path, "libGLDPlugin");
    if (m) {
        return garnet_glir_parse_uint_prefix(m + strlen("libGLDPlugin"), '.', out_ver);
    }
    m = strstr(path, "libGLVMPlugin");
    if (m) {
        return garnet_glir_parse_uint_prefix(m + strlen("libGLVMPlugin"), '.', out_ver);
    }
    /* Bare numeric symlink target from GPUCompiler.framework/Versions/Current. */
    return garnet_glir_parse_uint_prefix(path, '/', out_ver);
}

static inline void garnet_glir_push_unique_ver(uint32_t ver, uint32_t *out, size_t cap, size_t *n) {
    if (!out || !n || *n >= cap) return;
    if (ver < GARNET_GLIR_MIN_LLVM_VER || ver > GARNET_GLIR_MAX_LLVM_VER) return;
    for (size_t i = 0u; i < *n; ++i) {
        if (out[i] == ver) return;
    }
    out[(*n)++] = ver;
}

static inline size_t garnet_glir_probe_versions(
    int device_llvm_ver,
    const uint32_t *discovered, size_t ndiscovered,
    uint32_t *out, size_t cap)
{
    if (!out || cap == 0u) return 0u;
    size_t n = 0u;
    for (size_t i = 0u; i < ndiscovered; ++i) {
        garnet_glir_push_unique_ver(discovered[i], out, cap, &n);
    }
    if (device_llvm_ver >= (int)GARNET_GLIR_MIN_LLVM_VER &&
        device_llvm_ver <= (int)GARNET_GLIR_MAX_LLVM_VER) {
        garnet_glir_push_unique_ver((uint32_t)device_llvm_ver, out, cap, &n);
    }
    garnet_glir_push_unique_ver(GARNET_GLIR_DEFAULT_LLVM_VER, out, cap, &n);
    /* Cover minor macOS point-update bumps around the baseline LLVM version. */
    for (uint32_t delta = 1u; delta <= 7u; ++delta) {
        garnet_glir_push_unique_ver(GARNET_GLIR_DEFAULT_LLVM_VER + delta, out, cap, &n);
    }
    garnet_glir_push_unique_ver(GARNET_GLIR_DEFAULT_LLVM_VER - 1u, out, cap, &n);
    return n;
}

static inline int garnet_glir_format_paths(
    uint32_t llvm_ver, uint32_t bitcode_type,
    char *llvm_path, size_t llvm_cap,
    char *plugin_path, size_t plugin_cap)
{
    if (!llvm_path || !plugin_path || llvm_cap == 0u || plugin_cap == 0u) return -1;
    llvm_path[0] = '\0';
    plugin_path[0] = '\0';
    if (llvm_ver < GARNET_GLIR_MIN_LLVM_VER || llvm_ver > GARNET_GLIR_MAX_LLVM_VER) return -1;

    const char *plugin_fmt = NULL;
    if (bitcode_type == GARNET_BITCODE_TYPE_GLCOREIR) {
        plugin_fmt = "/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/PlugIns/libGLDPlugin%u.dylib";
    } else if (bitcode_type == GARNET_BITCODE_TYPE_GLESIR) {
        plugin_fmt = "/System/iOSSupport/System/Library/Frameworks/OpenGLES.framework/Libraries/libGLVMPlugin%u.dylib";
    } else {
        return -1;
    }

    const int r1 = snprintf(
        llvm_path, llvm_cap,
        "/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/%u/Libraries/libLLVM.dylib",
        llvm_ver);
    const int r2 = snprintf(plugin_path, plugin_cap, plugin_fmt, llvm_ver);
    if (r1 <= 0 || (size_t)r1 >= llvm_cap || r2 <= 0 || (size_t)r2 >= plugin_cap) {
        llvm_path[0] = '\0';
        plugin_path[0] = '\0';
        return -1;
    }
    return 0;
}

static inline int garnet_glir_ops_ready(const garnet_glir_ops_t *ops) {
    if (!ops) return 0;
    return (ops->ctx_create && ops->ctx_dispose &&
            ops->write_bc && ops->buf_start && ops->buf_size &&
            ops->buf_dispose && ops->mod_dispose &&
            ops->ogl_init && ops->ogl_gen_with_plugin) ? 1 : 0;
}

static inline const char *garnet_glir_lower_rc_name(garnet_glir_lower_rc_t rc) {
    switch (rc) {
        case GARNET_GLIR_LOWER_OK: return "ok";
        case GARNET_GLIR_LOWER_BAD_ARGS: return "invalid arguments";
        case GARNET_GLIR_LOWER_CTX_FAIL: return "LLVMContextCreate returned NULL";
        case GARNET_GLIR_LOWER_GEN_FAIL: return "oglCodeGenServiceGenerateIRWithPluginData returned NULL";
        case GARNET_GLIR_LOWER_SERIALIZE_FAIL: return "LLVMWriteBitcodeToMemoryBuffer returned NULL";
        case GARNET_GLIR_LOWER_BAD_AIR: return "serialized output lacks LLVM bitcode magic or exceeds size limit";
        case GARNET_GLIR_LOWER_OOM: return "out of memory copying serialized AIR";
    }
    return "unknown";
}

/* Load a matched (libLLVM, libGLDPlugin/libGLVMPlugin) pair via dlopen(RTLD_LAZY|RTLD_LOCAL).
 * Never stat()/access()-gates the paths because macOS stores both in the dyld shared cache.
 * On success (return 0), caller owns *out_llvm_h and *out_plugin_h and must call ops->ogl_init() once. */
static inline int garnet_glir_load_pair(
    const char *llvm_path, const char *plugin_path,
    void **out_llvm_h, void **out_plugin_h,
    garnet_glir_ops_t *out_ops,
    char *err, size_t err_cap)
{
    if (out_llvm_h) *out_llvm_h = NULL;
    if (out_plugin_h) *out_plugin_h = NULL;
    if (out_ops) memset(out_ops, 0, sizeof *out_ops);
    if (err && err_cap) err[0] = '\0';
    if (!llvm_path || !llvm_path[0] || !plugin_path || !plugin_path[0] ||
        !out_llvm_h || !out_plugin_h || !out_ops) {
        if (err && err_cap) snprintf(err, err_cap, "invalid loader arguments");
        return -1;
    }

    void *lh = dlopen(llvm_path, RTLD_LAZY | RTLD_LOCAL);
    if (!lh) {
        const char *de = dlerror();
        if (err && err_cap) snprintf(err, err_cap, "dlopen(%s): %s", llvm_path, de ? de : "failed");
        return -1;
    }
    void *ph = dlopen(plugin_path, RTLD_LAZY | RTLD_LOCAL);
    if (!ph) {
        const char *de = dlerror();
        if (err && err_cap) snprintf(err, err_cap, "dlopen(%s): %s", plugin_path, de ? de : "failed");
        dlclose(lh);
        return -1;
    }

    garnet_glir_ops_t ops;
    memset(&ops, 0, sizeof ops);
    *(void **)&ops.ctx_create = dlsym(lh, "LLVMContextCreate");
    *(void **)&ops.ctx_dispose = dlsym(lh, "LLVMContextDispose");
    *(void **)&ops.write_bc = dlsym(lh, "LLVMWriteBitcodeToMemoryBuffer");
    *(void **)&ops.buf_start = dlsym(lh, "LLVMGetBufferStart");
    *(void **)&ops.buf_size = dlsym(lh, "LLVMGetBufferSize");
    *(void **)&ops.buf_dispose = dlsym(lh, "LLVMDisposeMemoryBuffer");
    *(void **)&ops.mod_dispose = dlsym(lh, "LLVMDisposeModule");
    *(void **)&ops.ogl_init = dlsym(ph, "oglCodeGenServiceInitialize");
    *(void **)&ops.ogl_term = dlsym(ph, "oglCodeGenServiceTerminate");
    *(void **)&ops.ogl_gen_with_plugin = dlsym(ph, "oglCodeGenServiceGenerateIRWithPluginData");

    if (!garnet_glir_ops_ready(&ops)) {
        if (err && err_cap) {
            snprintf(err, err_cap, "missing required LLVM/OGLCodeGen symbols in %s / %s",
                     llvm_path, plugin_path);
        }
        dlclose(ph);
        dlclose(lh);
        return -1;
    }

    *out_llvm_h = lh;
    *out_plugin_h = ph;
    *out_ops = ops;
    return 0;
}

/* Lower one GLCoreIR/GLESIR payload to standard LLVM AIR bitcode.
 * Caller MUST serialize calls under a dedicated mutex (libGLDPlugin uses global state)
 * and MUST have called ops->ogl_init() once prior to lowering.
 * On GARNET_GLIR_LOWER_OK, *out_buf is malloc()'d and owned by caller. */
static inline garnet_glir_lower_rc_t garnet_glir_lower_with_ops(
    const garnet_glir_ops_t *ops,
    const void *bc, size_t bc_len,
    const void *plugin_data, size_t plugin_len,
    uint8_t **out_buf, size_t *out_len)
{
    if (out_buf) *out_buf = NULL;
    if (out_len) *out_len = 0u;
    if (!garnet_glir_ops_ready(ops) || !bc || !bc_len || !plugin_data || !plugin_len ||
        !out_buf || !out_len) {
        return GARNET_GLIR_LOWER_BAD_ARGS;
    }
    if (bc_len > GARNET_GLIR_MAX_INPUT_BYTES || plugin_len > GARNET_GLIR_MAX_PLUGIN_BYTES) {
        return GARNET_GLIR_LOWER_BAD_ARGS;
    }

    garnet_llvm_ctx_t ctx = ops->ctx_create();
    if (!ctx) return GARNET_GLIR_LOWER_CTX_FAIL;

    garnet_llvm_mod_t mod = ops->ogl_gen_with_plugin(ctx, bc, bc_len, plugin_data, plugin_len);
    if (!mod) {
        ops->ctx_dispose(ctx);
        return GARNET_GLIR_LOWER_GEN_FAIL;
    }

    garnet_llvm_membuf_t mb = ops->write_bc(mod);
    if (!mb) {
        ops->mod_dispose(mod);
        ops->ctx_dispose(ctx);
        return GARNET_GLIR_LOWER_SERIALIZE_FAIL;
    }

    const char *start = ops->buf_start(mb);
    const size_t len = ops->buf_size(mb);
    garnet_glir_lower_rc_t rc = GARNET_GLIR_LOWER_OK;
    uint8_t *copy = NULL;
    if (!garnet_glir_validate_output_air(start, len)) {
        rc = GARNET_GLIR_LOWER_BAD_AIR;
    } else {
        copy = (uint8_t *)malloc(len);
        if (!copy) {
            rc = GARNET_GLIR_LOWER_OOM;
        } else {
            memcpy(copy, start, len);
        }
    }

    /* Strict reverse ownership order: memory buffer, then module, then context. */
    ops->buf_dispose(mb);
    ops->mod_dispose(mod);
    ops->ctx_dispose(ctx);

    if (rc == GARNET_GLIR_LOWER_OK) {
        *out_buf = copy;
        *out_len = len;
    }
    return rc;
}

/* Pure-C classifiers for gm2vrt_shader_inspect_air reflection argument JSON strings. */
typedef enum {
    GARNET_GLIR_ARG_UNKNOWN = 0,
    GARNET_GLIR_ARG_BUFFER = 1,
    GARNET_GLIR_ARG_TEXTURE = 2,
    GARNET_GLIR_ARG_SAMPLER = 3,
    GARNET_GLIR_ARG_THREADGROUP = 4,
} garnet_glir_arg_kind_t;

typedef enum {
    GARNET_GLIR_ACCESS_READ = 0,
    GARNET_GLIR_ACCESS_READ_WRITE = 1,
    GARNET_GLIR_ACCESS_WRITE = 2,
} garnet_glir_access_t;

typedef enum {
    GARNET_GLIR_DTYPE_NONE = 0,
    GARNET_GLIR_DTYPE_STRUCT = 1,
    GARNET_GLIR_DTYPE_FLOAT = 2,
    GARNET_GLIR_DTYPE_FLOAT2 = 3,
    GARNET_GLIR_DTYPE_FLOAT3 = 4,
    GARNET_GLIR_DTYPE_FLOAT4 = 5,
    GARNET_GLIR_DTYPE_HALF = 6,
    GARNET_GLIR_DTYPE_HALF2 = 7,
    GARNET_GLIR_DTYPE_HALF3 = 8,
    GARNET_GLIR_DTYPE_HALF4 = 9,
    GARNET_GLIR_DTYPE_INT = 10,
    GARNET_GLIR_DTYPE_INT2 = 11,
    GARNET_GLIR_DTYPE_INT3 = 12,
    GARNET_GLIR_DTYPE_INT4 = 13,
    GARNET_GLIR_DTYPE_UINT = 14,
    GARNET_GLIR_DTYPE_UINT2 = 15,
    GARNET_GLIR_DTYPE_UINT3 = 16,
    GARNET_GLIR_DTYPE_UINT4 = 17,
    GARNET_GLIR_DTYPE_SHORT = 18,
    GARNET_GLIR_DTYPE_USHORT = 19,
    GARNET_GLIR_DTYPE_CHAR = 20,
    GARNET_GLIR_DTYPE_UCHAR = 21,
} garnet_glir_data_type_t;

typedef enum {
    GARNET_GLIR_TEX_1D = 0,
    GARNET_GLIR_TEX_1D_ARRAY = 1,
    GARNET_GLIR_TEX_2D = 2,
    GARNET_GLIR_TEX_2D_ARRAY = 3,
    GARNET_GLIR_TEX_2D_MS = 4,
    GARNET_GLIR_TEX_CUBE = 5,
    GARNET_GLIR_TEX_CUBE_ARRAY = 6,
    GARNET_GLIR_TEX_3D = 7,
    GARNET_GLIR_TEX_2D_MS_ARRAY = 8,
    GARNET_GLIR_TEX_BUFFER = 9,
} garnet_glir_tex_type_t;

static inline garnet_glir_arg_kind_t garnet_glir_parse_arg_kind(const char *s) {
    if (!s) return GARNET_GLIR_ARG_UNKNOWN;
    if (strcmp(s, "buffer") == 0) return GARNET_GLIR_ARG_BUFFER;
    if (strcmp(s, "texture") == 0) return GARNET_GLIR_ARG_TEXTURE;
    if (strcmp(s, "sampler") == 0) return GARNET_GLIR_ARG_SAMPLER;
    if (strcmp(s, "threadgroup") == 0) return GARNET_GLIR_ARG_THREADGROUP;
    return GARNET_GLIR_ARG_UNKNOWN;
}

static inline garnet_glir_access_t garnet_glir_parse_access(const char *s) {
    if (!s) return GARNET_GLIR_ACCESS_READ;
    if (strcmp(s, "read_write") == 0) return GARNET_GLIR_ACCESS_READ_WRITE;
    if (strcmp(s, "write") == 0) return GARNET_GLIR_ACCESS_WRITE;
    return GARNET_GLIR_ACCESS_READ;
}

static inline garnet_glir_data_type_t garnet_glir_parse_data_type(const char *s) {
    if (!s || !s[0]) return GARNET_GLIR_DTYPE_NONE;
    if (strcmp(s, "struct") == 0) return GARNET_GLIR_DTYPE_STRUCT;
    if (strcmp(s, "float") == 0) return GARNET_GLIR_DTYPE_FLOAT;
    if (strcmp(s, "float2") == 0) return GARNET_GLIR_DTYPE_FLOAT2;
    if (strcmp(s, "float3") == 0) return GARNET_GLIR_DTYPE_FLOAT3;
    if (strcmp(s, "float4") == 0) return GARNET_GLIR_DTYPE_FLOAT4;
    if (strcmp(s, "half") == 0) return GARNET_GLIR_DTYPE_HALF;
    if (strcmp(s, "half2") == 0) return GARNET_GLIR_DTYPE_HALF2;
    if (strcmp(s, "half3") == 0) return GARNET_GLIR_DTYPE_HALF3;
    if (strcmp(s, "half4") == 0) return GARNET_GLIR_DTYPE_HALF4;
    if (strcmp(s, "int") == 0) return GARNET_GLIR_DTYPE_INT;
    if (strcmp(s, "int2") == 0) return GARNET_GLIR_DTYPE_INT2;
    if (strcmp(s, "int3") == 0) return GARNET_GLIR_DTYPE_INT3;
    if (strcmp(s, "int4") == 0) return GARNET_GLIR_DTYPE_INT4;
    if (strcmp(s, "uint") == 0) return GARNET_GLIR_DTYPE_UINT;
    if (strcmp(s, "uint2") == 0) return GARNET_GLIR_DTYPE_UINT2;
    if (strcmp(s, "uint3") == 0) return GARNET_GLIR_DTYPE_UINT3;
    if (strcmp(s, "uint4") == 0) return GARNET_GLIR_DTYPE_UINT4;
    if (strcmp(s, "short") == 0) return GARNET_GLIR_DTYPE_SHORT;
    if (strcmp(s, "ushort") == 0) return GARNET_GLIR_DTYPE_USHORT;
    if (strcmp(s, "char") == 0) return GARNET_GLIR_DTYPE_CHAR;
    if (strcmp(s, "uchar") == 0) return GARNET_GLIR_DTYPE_UCHAR;
    return GARNET_GLIR_DTYPE_NONE;
}

static inline garnet_glir_tex_type_t garnet_glir_parse_tex_type(const char *s) {
    if (!s) return GARNET_GLIR_TEX_2D;
    if (strcmp(s, "1d") == 0) return GARNET_GLIR_TEX_1D;
    if (strcmp(s, "1d_array") == 0) return GARNET_GLIR_TEX_1D_ARRAY;
    if (strcmp(s, "2d_array") == 0) return GARNET_GLIR_TEX_2D_ARRAY;
    if (strcmp(s, "2d_ms") == 0) return GARNET_GLIR_TEX_2D_MS;
    if (strcmp(s, "cube") == 0) return GARNET_GLIR_TEX_CUBE;
    if (strcmp(s, "cube_array") == 0) return GARNET_GLIR_TEX_CUBE_ARRAY;
    if (strcmp(s, "3d") == 0) return GARNET_GLIR_TEX_3D;
    if (strcmp(s, "2d_ms_array") == 0) return GARNET_GLIR_TEX_2D_MS_ARRAY;
    if (strcmp(s, "texture_buffer") == 0) return GARNET_GLIR_TEX_BUFFER;
    return GARNET_GLIR_TEX_2D;
}

/* OpenCL-on-Metal (openCLModeEnabled) hidden buffer layout matching libgarnet_m2vrt OPENCL_MODE. */
#define GARNET_OPENCL_HIDDEN_BUF_COUNT 3u

typedef struct {
    const char             *name;
    garnet_glir_access_t    access;
    uint32_t                index;
    garnet_glir_data_type_t data_type;
    uint32_t                align;
    uint32_t                data_size;
} garnet_opencl_hidden_buf_t;

static inline const garnet_opencl_hidden_buf_t *garnet_opencl_hidden_bufs(size_t *count_out) {
    static const garnet_opencl_hidden_buf_t k_bufs[GARNET_OPENCL_HIDDEN_BUF_COUNT] = {
        { "__global_offset_and_num_dims",  GARNET_GLIR_ACCESS_READ,       0u, GARNET_GLIR_DTYPE_UINT, 4u, 4u },
        { "__printf_buffer",               GARNET_GLIR_ACCESS_READ_WRITE, 1u, GARNET_GLIR_DTYPE_CHAR, 1u, 1u },
        { "__image_order_data_type_table", GARNET_GLIR_ACCESS_READ,       2u, GARNET_GLIR_DTYPE_UINT, 4u, 4u },
    };
    if (count_out) *count_out = GARNET_OPENCL_HIDDEN_BUF_COUNT;
    return k_bufs;
}

/* Shifts only user buffer argument indices by +3 in OpenCL mode; threadgroup memory,
 * textures, and samplers keep their unshifted binding indices. */
static inline uint32_t garnet_opencl_map_arg_index(garnet_glir_arg_kind_t kind,
                                                   uint32_t raw_index,
                                                   int opencl_mode) {
    if (!opencl_mode || kind != GARNET_GLIR_ARG_BUFFER) return raw_index;
    if (raw_index > UINT32_MAX - GARNET_OPENCL_HIDDEN_BUF_COUNT) return raw_index;
    return raw_index + GARNET_OPENCL_HIDDEN_BUF_COUNT;
}

#endif /* GARNET_GLIR_BRIDGE_H */
