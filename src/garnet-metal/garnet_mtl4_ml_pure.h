#ifndef GARNET_MTL4_ML_PURE_H
#define GARNET_MTL4_ML_PURE_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "garnet_mtl4_pure.h"
#include "garnet_tensor_pure.h"

enum {
    GARNET_MTL4_ML_MANIFEST_MAX_BYTES = 65536u,
    GARNET_MTL4_ML_PKGNAME_MAX        = 256u,
    GARNET_MTL4_ML_PATH_MAX           = 4096u,
    GARNET_MTL4_ML_MAX_TENSORS        = 31u,
    GARNET_MTL4_ML_JSON_MAX_DEPTH     = 16u,
};

// Numeric MTLTensorDataType values (Metal/MTLDataType.h & Metal/MTLTensor.h).
enum {
    GARNET_ML_MTL_DTYPE_NONE     = 0u,
    GARNET_ML_MTL_DTYPE_FLOAT32  = 3u,
    GARNET_ML_MTL_DTYPE_FLOAT16  = 16u,
    GARNET_ML_MTL_DTYPE_INT32    = 29u,
    GARNET_ML_MTL_DTYPE_UINT32   = 33u,
    GARNET_ML_MTL_DTYPE_INT16    = 37u,
    GARNET_ML_MTL_DTYPE_UINT16   = 41u,
    GARNET_ML_MTL_DTYPE_INT8     = 45u,
    GARNET_ML_MTL_DTYPE_UINT8    = 49u,
    GARNET_ML_MTL_DTYPE_BFLOAT16 = 121u,
};

// Numeric MPSDataType values (MetalPerformanceShaders/MPSCoreTypes.h).
enum {
    GARNET_ML_MPS_DTYPE_INVALID  = 0x00000000u,
    GARNET_ML_MPS_DTYPE_FLOAT32  = 0x10000020u,
    GARNET_ML_MPS_DTYPE_FLOAT16  = 0x10000010u,
    GARNET_ML_MPS_DTYPE_BFLOAT16 = 0x90000010u,
    GARNET_ML_MPS_DTYPE_INT8     = 0x20000008u,
    GARNET_ML_MPS_DTYPE_INT16    = 0x20000010u,
    GARNET_ML_MPS_DTYPE_INT32    = 0x20000020u,
    GARNET_ML_MPS_DTYPE_UINT8    = 0x00000008u,
    GARNET_ML_MPS_DTYPE_UINT16   = 0x00000010u,
    GARNET_ML_MPS_DTYPE_UINT32   = 0x00000020u,
};

typedef enum {
    GARNET_MTL4_ML_OK = 0,
    GARNET_MTL4_ML_ERR_INVALID_ARG,
    GARNET_MTL4_ML_ERR_IO,
    GARNET_MTL4_ML_ERR_SYMLINK,
    GARNET_MTL4_ML_ERR_MANIFEST_JSON,
    GARNET_MTL4_ML_ERR_MANIFEST_VERSION,
    GARNET_MTL4_ML_ERR_MANIFEST_PKGTYPE,
    GARNET_MTL4_ML_ERR_MANIFEST_PKGNAME,
    GARNET_MTL4_ML_ERR_PATH_TRAVERSAL,
    GARNET_MTL4_ML_ERR_MISSING_PAYLOAD,
    GARNET_MTL4_ML_ERR_UNSUPPORTED_DTYPE,
    GARNET_MTL4_ML_ERR_RANK_MISMATCH,
    GARNET_MTL4_ML_ERR_EXTENT_MISMATCH,
    GARNET_MTL4_ML_ERR_DYNAMIC_DIM,
    GARNET_MTL4_ML_ERR_NON_CONTIGUOUS,
    GARNET_MTL4_ML_ERR_BUFFER_BOUNDS,
    GARNET_MTL4_ML_ERR_UNBOUND_SLOT,
    GARNET_MTL4_ML_ERR_OUTPUT_ALIAS,
    GARNET_MTL4_ML_ERR_OVERFLOW,
} garnet_mtl4_ml_status_t;

static inline const char *garnet_mtl4_ml_status_str(garnet_mtl4_ml_status_t status) {
    switch (status) {
    case GARNET_MTL4_ML_OK:                   return "ok";
    case GARNET_MTL4_ML_ERR_INVALID_ARG:      return "invalid argument";
    case GARNET_MTL4_ML_ERR_IO:               return "cannot read ML package";
    case GARNET_MTL4_ML_ERR_SYMLINK:          return "symlink refused inside ML package";
    case GARNET_MTL4_ML_ERR_MANIFEST_JSON:    return "malformed manifest.json";
    case GARNET_MTL4_ML_ERR_MANIFEST_VERSION: return "unsupported mtlpackage version";
    case GARNET_MTL4_ML_ERR_MANIFEST_PKGTYPE: return "unsupported mtlpackage pkgtype";
    case GARNET_MTL4_ML_ERR_MANIFEST_PKGNAME: return "missing or invalid mpspkgname";
    case GARNET_MTL4_ML_ERR_PATH_TRAVERSAL:   return "unsafe relative path in mpspkgname";
    case GARNET_MTL4_ML_ERR_MISSING_PAYLOAD:  return "missing MPSGraph package payload";
    case GARNET_MTL4_ML_ERR_UNSUPPORTED_DTYPE:return "unsupported tensor data type";
    case GARNET_MTL4_ML_ERR_RANK_MISMATCH:    return "tensor rank mismatch";
    case GARNET_MTL4_ML_ERR_EXTENT_MISMATCH:  return "tensor extent mismatch";
    case GARNET_MTL4_ML_ERR_DYNAMIC_DIM:      return "unspecified dynamic tensor dimension";
    case GARNET_MTL4_ML_ERR_NON_CONTIGUOUS:   return "non-contiguous tensor layout";
    case GARNET_MTL4_ML_ERR_BUFFER_BOUNDS:    return "tensor buffer bounds or alignment invalid";
    case GARNET_MTL4_ML_ERR_UNBOUND_SLOT:     return "unbound argument table tensor slot";
    case GARNET_MTL4_ML_ERR_OUTPUT_ALIAS:     return "aliasing output tensor storage";
    case GARNET_MTL4_ML_ERR_OVERFLOW:         return "tensor byte size overflow";
    }
    return "unknown ML error";
}

typedef struct {
    uint32_t version_major;
    uint32_t version_minor;
    uint32_t version_patch;
    char pkgtype[32];
    char mpspkgname[GARNET_MTL4_ML_PKGNAME_MAX];
} garnet_mtl4_ml_manifest_t;

typedef struct {
    garnet_mtl4_ml_manifest_t manifest;
    char mps_pkg_path[GARNET_MTL4_ML_PATH_MAX];
} garnet_mtl4_ml_package_t;

typedef struct {
    uint32_t rank;
    uint32_t mtl_data_type;
    uint32_t mps_data_type;
    unsigned element_bytes;
    int64_t  mtl_extents[RDNA4_TENSOR_MAX_RANK]; // innermost-first (MTLTensorExtents)
    int64_t  mps_shape[RDNA4_TENSOR_MAX_RANK];   // outermost-first (MPSShape)
    uint64_t packed_bytes;
    uint32_t buffer_index;
    bool     is_output;
} garnet_mtl4_ml_tensor_spec_t;

typedef struct {
    uint32_t rank;
    uint32_t mtl_data_type;
    uint64_t buffer_offset;
    int64_t  extents[RDNA4_TENSOR_MAX_RANK];     // innermost-first
    rdna4_tensor_layout layout;
} garnet_mtl4_ml_tensor_info_t;

typedef struct {
    uint64_t backing_id;
    uint64_t backing_length;
    garnet_mtl4_ml_tensor_info_t info;
} garnet_mtl4_ml_bound_tensor_t;

// ---- Data type conversion ----

static inline bool garnet_mtl4_ml_mps_to_mtl_dtype(
    uint32_t mps_dtype, uint32_t *mtl_dtype_out, unsigned *elem_bytes_out) {
    uint32_t mtl = GARNET_ML_MTL_DTYPE_NONE;
    unsigned bytes = 0u;
    switch (mps_dtype) {
    case GARNET_ML_MPS_DTYPE_FLOAT32:  mtl = GARNET_ML_MTL_DTYPE_FLOAT32;  bytes = 4u; break;
    case GARNET_ML_MPS_DTYPE_FLOAT16:  mtl = GARNET_ML_MTL_DTYPE_FLOAT16;  bytes = 2u; break;
    case GARNET_ML_MPS_DTYPE_BFLOAT16: mtl = GARNET_ML_MTL_DTYPE_BFLOAT16; bytes = 2u; break;
    case GARNET_ML_MPS_DTYPE_INT8:     mtl = GARNET_ML_MTL_DTYPE_INT8;     bytes = 1u; break;
    case GARNET_ML_MPS_DTYPE_UINT8:    mtl = GARNET_ML_MTL_DTYPE_UINT8;    bytes = 1u; break;
    case GARNET_ML_MPS_DTYPE_INT16:    mtl = GARNET_ML_MTL_DTYPE_INT16;    bytes = 2u; break;
    case GARNET_ML_MPS_DTYPE_UINT16:   mtl = GARNET_ML_MTL_DTYPE_UINT16;   bytes = 2u; break;
    case GARNET_ML_MPS_DTYPE_INT32:    mtl = GARNET_ML_MTL_DTYPE_INT32;    bytes = 4u; break;
    case GARNET_ML_MPS_DTYPE_UINT32:   mtl = GARNET_ML_MTL_DTYPE_UINT32;   bytes = 4u; break;
    default: return false;
    }
    if (mtl_dtype_out) *mtl_dtype_out = mtl;
    if (elem_bytes_out) *elem_bytes_out = bytes;
    return true;
}

static inline bool garnet_mtl4_ml_mtl_to_mps_dtype(
    uint32_t mtl_dtype, uint32_t *mps_dtype_out, unsigned *elem_bytes_out) {
    uint32_t mps = GARNET_ML_MPS_DTYPE_INVALID;
    unsigned bytes = 0u;
    switch (mtl_dtype) {
    case GARNET_ML_MTL_DTYPE_FLOAT32:  mps = GARNET_ML_MPS_DTYPE_FLOAT32;  bytes = 4u; break;
    case GARNET_ML_MTL_DTYPE_FLOAT16:  mps = GARNET_ML_MPS_DTYPE_FLOAT16;  bytes = 2u; break;
    case GARNET_ML_MTL_DTYPE_BFLOAT16: mps = GARNET_ML_MPS_DTYPE_BFLOAT16; bytes = 2u; break;
    case GARNET_ML_MTL_DTYPE_INT8:     mps = GARNET_ML_MPS_DTYPE_INT8;     bytes = 1u; break;
    case GARNET_ML_MTL_DTYPE_UINT8:    mps = GARNET_ML_MPS_DTYPE_UINT8;    bytes = 1u; break;
    case GARNET_ML_MTL_DTYPE_INT16:    mps = GARNET_ML_MPS_DTYPE_INT16;    bytes = 2u; break;
    case GARNET_ML_MTL_DTYPE_UINT16:   mps = GARNET_ML_MPS_DTYPE_UINT16;   bytes = 2u; break;
    case GARNET_ML_MTL_DTYPE_INT32:    mps = GARNET_ML_MPS_DTYPE_INT32;    bytes = 4u; break;
    case GARNET_ML_MTL_DTYPE_UINT32:   mps = GARNET_ML_MPS_DTYPE_UINT32;   bytes = 4u; break;
    default: return false;
    }
    if (mps_dtype_out) *mps_dtype_out = mps;
    if (elem_bytes_out) *elem_bytes_out = bytes;
    return true;
}

// ---- Relative path validation (zero traversal / absolute escape) ----

static inline bool garnet_mtl4_ml_validate_relpath(const char *rel) {
    if (!rel || !rel[0]) return false;
    const size_t len = strnlen(rel, GARNET_MTL4_ML_PKGNAME_MAX);
    if (len == 0u || len >= GARNET_MTL4_ML_PKGNAME_MAX) return false;
    if (rel[0] == '/' || rel[len - 1u] == '/') return false;

    size_t seg_start = 0u;
    for (size_t i = 0u; i <= len; ++i) {
        const unsigned char c = (unsigned char)rel[i];
        if (i < len) {
            if (c < 0x20u || c == 0x7fu || c == '\\') return false;
        }
        if (i == len || c == '/') {
            const size_t seg_len = i - seg_start;
            if (seg_len == 0u) return false; // empty segment "//"
            if (seg_len == 1u && rel[seg_start] == '.') return false;
            if (seg_len == 2u && rel[seg_start] == '.' && rel[seg_start + 1u] == '.') return false;
            seg_start = i + 1u;
        }
    }
    return true;
}

// ---- Strict bounded JSON parser for .mtlpackage/manifest.json ----

typedef struct {
    const char *src;
    size_t len;
    size_t pos;
    unsigned depth;
} garnet_mtl4_ml_json_t;

static inline void garnet_mtl4_ml_json_ws(garnet_mtl4_ml_json_t *p) {
    while (p->pos < p->len) {
        const char c = p->src[p->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') ++p->pos;
        else break;
    }
}

static inline int garnet_mtl4_ml_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static inline bool garnet_mtl4_ml_json_string(
    garnet_mtl4_ml_json_t *p, char *out, size_t out_cap, bool *truncated_out) {
    if (truncated_out) *truncated_out = false;
    garnet_mtl4_ml_json_ws(p);
    if (p->pos >= p->len || p->src[p->pos] != '"') return false;
    ++p->pos;
    size_t written = 0u;
    bool truncated = false;
    while (p->pos < p->len) {
        const unsigned char c = (unsigned char)p->src[p->pos++];
        if (c == '"') {
            if (out && out_cap) out[written] = '\0';
            if (truncated_out) *truncated_out = truncated;
            return true;
        }
        if (c < 0x20u) return false;
        char emit = (char)c;
        if (c == '\\') {
            if (p->pos >= p->len) return false;
            const char esc = p->src[p->pos++];
            switch (esc) {
            case '"':  emit = '"';  break;
            case '\\': emit = '\\'; break;
            case '/':  emit = '/';  break;
            case 'b':  emit = '\b'; break;
            case 'f':  emit = '\f'; break;
            case 'n':  emit = '\n'; break;
            case 'r':  emit = '\r'; break;
            case 't':  emit = '\t'; break;
            case 'u': {
                if (p->len - p->pos < 4u) return false;
                int h0 = garnet_mtl4_ml_hex(p->src[p->pos]);
                int h1 = garnet_mtl4_ml_hex(p->src[p->pos + 1u]);
                int h2 = garnet_mtl4_ml_hex(p->src[p->pos + 2u]);
                int h3 = garnet_mtl4_ml_hex(p->src[p->pos + 3u]);
                if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) return false;
                p->pos += 4u;
                const uint32_t cp = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
                if (cp == 0u) return false; // reject embedded NUL
                if (cp <= 0x7fu) {
                    emit = (char)cp;
                } else {
                    if (out && out_cap) {
                        if (!truncated_out) return false;
                        truncated = true;
                    }
                    continue;
                }
                break;
            }
            default: return false;
            }
        }
        if (out && out_cap) {
            if (written + 1u >= out_cap) {
                if (!truncated_out) return false;
                truncated = true;
            } else {
                out[written++] = emit;
            }
        }
    }
    return false;
}

static inline bool garnet_mtl4_ml_json_uint32(garnet_mtl4_ml_json_t *p, uint32_t *out) {
    garnet_mtl4_ml_json_ws(p);
    if (p->pos >= p->len) return false;
    const char first = p->src[p->pos];
    if (first < '0' || first > '9') return false;
    uint64_t val = 0u;
    if (first == '0') {
        ++p->pos;
        if (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') return false;
    } else {
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') {
            val = val * 10u + (uint64_t)(p->src[p->pos++] - '0');
            if (val > UINT32_MAX) return false;
        }
    }
    if (p->pos < p->len && (p->src[p->pos] == '.' || p->src[p->pos] == 'e' || p->src[p->pos] == 'E'))
        return false; // version components must be exact integers
    *out = (uint32_t)val;
    return true;
}

static inline bool garnet_mtl4_ml_json_skip_value(garnet_mtl4_ml_json_t *p);

static inline bool garnet_mtl4_ml_json_skip_number(garnet_mtl4_ml_json_t *p) {
    if (p->pos < p->len && p->src[p->pos] == '-') ++p->pos;
    if (p->pos >= p->len) return false;
    if (p->src[p->pos] == '0') {
        ++p->pos;
        if (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') return false;
    } else if (p->src[p->pos] >= '1' && p->src[p->pos] <= '9') {
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') ++p->pos;
    } else {
        return false;
    }
    if (p->pos < p->len && p->src[p->pos] == '.') {
        ++p->pos;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') return false;
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') ++p->pos;
    }
    if (p->pos < p->len && (p->src[p->pos] == 'e' || p->src[p->pos] == 'E')) {
        ++p->pos;
        if (p->pos < p->len && (p->src[p->pos] == '+' || p->src[p->pos] == '-')) ++p->pos;
        if (p->pos >= p->len || p->src[p->pos] < '0' || p->src[p->pos] > '9') return false;
        while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '9') ++p->pos;
    }
    return true;
}

static inline bool garnet_mtl4_ml_json_skip_value(garnet_mtl4_ml_json_t *p) {
    garnet_mtl4_ml_json_ws(p);
    if (p->pos >= p->len) return false;
    const char c = p->src[p->pos];
    if (c == '"') return garnet_mtl4_ml_json_string(p, NULL, 0u, NULL);
    if (c == '-' || (c >= '0' && c <= '9')) return garnet_mtl4_ml_json_skip_number(p);
    if (c == 't') {
        if (p->len - p->pos < 4u || memcmp(p->src + p->pos, "true", 4u) != 0) return false;
        p->pos += 4u;
        return true;
    }
    if (c == 'f') {
        if (p->len - p->pos < 5u || memcmp(p->src + p->pos, "false", 5u) != 0) return false;
        p->pos += 5u;
        return true;
    }
    if (c == 'n') {
        if (p->len - p->pos < 4u || memcmp(p->src + p->pos, "null", 4u) != 0) return false;
        p->pos += 4u;
        return true;
    }
    if (c == '[') {
        if (++p->depth > GARNET_MTL4_ML_JSON_MAX_DEPTH) return false;
        ++p->pos;
        garnet_mtl4_ml_json_ws(p);
        if (p->pos < p->len && p->src[p->pos] == ']') { ++p->pos; --p->depth; return true; }
        for (;;) {
            if (!garnet_mtl4_ml_json_skip_value(p)) return false;
            garnet_mtl4_ml_json_ws(p);
            if (p->pos >= p->len) return false;
            if (p->src[p->pos] == ',') { ++p->pos; continue; }
            if (p->src[p->pos] == ']') { ++p->pos; --p->depth; return true; }
            return false;
        }
    }
    if (c == '{') {
        if (++p->depth > GARNET_MTL4_ML_JSON_MAX_DEPTH) return false;
        ++p->pos;
        garnet_mtl4_ml_json_ws(p);
        if (p->pos < p->len && p->src[p->pos] == '}') { ++p->pos; --p->depth; return true; }
        for (;;) {
            if (!garnet_mtl4_ml_json_string(p, NULL, 0u, NULL)) return false;
            garnet_mtl4_ml_json_ws(p);
            if (p->pos >= p->len || p->src[p->pos] != ':') return false;
            ++p->pos;
            if (!garnet_mtl4_ml_json_skip_value(p)) return false;
            garnet_mtl4_ml_json_ws(p);
            if (p->pos >= p->len) return false;
            if (p->src[p->pos] == ',') { ++p->pos; continue; }
            if (p->src[p->pos] == '}') { ++p->pos; --p->depth; return true; }
            return false;
        }
    }
    return false;
}

static inline bool garnet_mtl4_ml_parse_version_obj(
    garnet_mtl4_ml_json_t *p, garnet_mtl4_ml_manifest_t *out, bool *has_major) {
    garnet_mtl4_ml_json_ws(p);
    if (p->pos >= p->len || p->src[p->pos] != '{') return false;
    if (++p->depth > GARNET_MTL4_ML_JSON_MAX_DEPTH) return false;
    ++p->pos;
    bool seen_major = false, seen_minor = false, seen_patch = false;
    garnet_mtl4_ml_json_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '}') {
        ++p->pos; --p->depth;
        *has_major = false;
        return true;
    }
    for (;;) {
        char key[32];
        bool trunc = false;
        if (!garnet_mtl4_ml_json_string(p, key, sizeof(key), &trunc)) return false;
        garnet_mtl4_ml_json_ws(p);
        if (p->pos >= p->len || p->src[p->pos] != ':') return false;
        ++p->pos;
        if (!trunc && strcmp(key, "major") == 0) {
            if (seen_major || !garnet_mtl4_ml_json_uint32(p, &out->version_major)) return false;
            seen_major = true;
        } else if (!trunc && strcmp(key, "minor") == 0) {
            if (seen_minor || !garnet_mtl4_ml_json_uint32(p, &out->version_minor)) return false;
            seen_minor = true;
        } else if (!trunc && strcmp(key, "patch") == 0) {
            if (seen_patch || !garnet_mtl4_ml_json_uint32(p, &out->version_patch)) return false;
            seen_patch = true;
        } else {
            if (!garnet_mtl4_ml_json_skip_value(p)) return false;
        }
        garnet_mtl4_ml_json_ws(p);
        if (p->pos >= p->len) return false;
        if (p->src[p->pos] == ',') { ++p->pos; continue; }
        if (p->src[p->pos] == '}') { ++p->pos; --p->depth; *has_major = seen_major; return true; }
        return false;
    }
}

static inline bool garnet_mtl4_ml_parse_content_obj(
    garnet_mtl4_ml_json_t *p, garnet_mtl4_ml_manifest_t *out, bool *has_mpspkgname) {
    garnet_mtl4_ml_json_ws(p);
    if (p->pos >= p->len || p->src[p->pos] != '{') return false;
    if (++p->depth > GARNET_MTL4_ML_JSON_MAX_DEPTH) return false;
    ++p->pos;
    bool seen_pkg = false;
    garnet_mtl4_ml_json_ws(p);
    if (p->pos < p->len && p->src[p->pos] == '}') {
        ++p->pos; --p->depth;
        *has_mpspkgname = false;
        return true;
    }
    for (;;) {
        char key[32];
        bool trunc = false;
        if (!garnet_mtl4_ml_json_string(p, key, sizeof(key), &trunc)) return false;
        garnet_mtl4_ml_json_ws(p);
        if (p->pos >= p->len || p->src[p->pos] != ':') return false;
        ++p->pos;
        if (!trunc && strcmp(key, "mpspkgname") == 0) {
            if (seen_pkg || !garnet_mtl4_ml_json_string(p, out->mpspkgname, sizeof(out->mpspkgname), NULL))
                return false;
            seen_pkg = true;
        } else {
            if (!garnet_mtl4_ml_json_skip_value(p)) return false;
        }
        garnet_mtl4_ml_json_ws(p);
        if (p->pos >= p->len) return false;
        if (p->src[p->pos] == ',') { ++p->pos; continue; }
        if (p->src[p->pos] == '}') { ++p->pos; --p->depth; *has_mpspkgname = seen_pkg; return true; }
        return false;
    }
}

static inline garnet_mtl4_ml_status_t garnet_mtl4_ml_parse_manifest(
    const char *json, size_t len, garnet_mtl4_ml_manifest_t *out) {
    if (!json || !out || len == 0u || len > GARNET_MTL4_ML_MANIFEST_MAX_BYTES)
        return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
    memset(out, 0, sizeof(*out));
    for (size_t i = 0u; i < len; ++i) {
        if (json[i] == '\0') return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
    }

    garnet_mtl4_ml_json_t p = { .src = json, .len = len, .pos = 0u, .depth = 0u };
    garnet_mtl4_ml_json_ws(&p);
    if (p.pos >= p.len || p.src[p.pos] != '{') return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
    ++p.pos;
    ++p.depth;

    bool has_mtlpackage = false;
    bool has_version = false, has_major = false;
    bool has_pkgtype = false, has_content = false, has_mpspkgname = false;

    garnet_mtl4_ml_json_ws(&p);
    if (p.pos < p.len && p.src[p.pos] == '}') {
        ++p.pos;
    } else {
        for (;;) {
            char key[32];
            bool trunc = false;
            if (!garnet_mtl4_ml_json_string(&p, key, sizeof(key), &trunc)) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
            garnet_mtl4_ml_json_ws(&p);
            if (p.pos >= p.len || p.src[p.pos] != ':') return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
            ++p.pos;
            if (!trunc && strcmp(key, "mtlpackage") == 0) {
                if (has_mtlpackage) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                has_mtlpackage = true;
                garnet_mtl4_ml_json_ws(&p);
                if (p.pos >= p.len || p.src[p.pos] != '{') return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                if (++p.depth > GARNET_MTL4_ML_JSON_MAX_DEPTH) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                ++p.pos;
                garnet_mtl4_ml_json_ws(&p);
                if (p.pos < p.len && p.src[p.pos] == '}') {
                    ++p.pos; --p.depth;
                } else {
                    for (;;) {
                        char subkey[32];
                        bool subtrunc = false;
                        if (!garnet_mtl4_ml_json_string(&p, subkey, sizeof(subkey), &subtrunc))
                            return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                        garnet_mtl4_ml_json_ws(&p);
                        if (p.pos >= p.len || p.src[p.pos] != ':') return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                        ++p.pos;
                        if (!subtrunc && strcmp(subkey, "version") == 0) {
                            if (has_version || !garnet_mtl4_ml_parse_version_obj(&p, out, &has_major))
                                return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                            has_version = true;
                        } else if (!subtrunc && strcmp(subkey, "pkgtype") == 0) {
                            if (has_pkgtype || !garnet_mtl4_ml_json_string(&p, out->pkgtype, sizeof(out->pkgtype), NULL))
                                return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                            has_pkgtype = true;
                        } else if (!subtrunc && strcmp(subkey, "content") == 0) {
                            if (has_content || !garnet_mtl4_ml_parse_content_obj(&p, out, &has_mpspkgname))
                                return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                            has_content = true;
                        } else {
                            if (!garnet_mtl4_ml_json_skip_value(&p)) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                        }
                        garnet_mtl4_ml_json_ws(&p);
                        if (p.pos >= p.len) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                        if (p.src[p.pos] == ',') { ++p.pos; continue; }
                        if (p.src[p.pos] == '}') { ++p.pos; --p.depth; break; }
                        return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
                    }
                }
            } else {
                if (!garnet_mtl4_ml_json_skip_value(&p)) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
            }
            garnet_mtl4_ml_json_ws(&p);
            if (p.pos >= p.len) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
            if (p.src[p.pos] == ',') { ++p.pos; continue; }
            if (p.src[p.pos] == '}') { ++p.pos; break; }
            return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
        }
    }

    garnet_mtl4_ml_json_ws(&p);
    if (p.pos != p.len) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
    if (!has_mtlpackage) return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
    if (!has_version || !has_major || out->version_major != 1u)
        return GARNET_MTL4_ML_ERR_MANIFEST_VERSION;
    if (!has_pkgtype || strcmp(out->pkgtype, "MLLibrary") != 0)
        return GARNET_MTL4_ML_ERR_MANIFEST_PKGTYPE;
    if (!has_content || !has_mpspkgname || !out->mpspkgname[0])
        return GARNET_MTL4_ML_ERR_MANIFEST_PKGNAME;
    if (!garnet_mtl4_ml_validate_relpath(out->mpspkgname))
        return GARNET_MTL4_ML_ERR_PATH_TRAVERSAL;
    return GARNET_MTL4_ML_OK;
}

// ---- O_NOFOLLOW-safe .mtlpackage directory validation ----

static inline garnet_mtl4_ml_status_t garnet_mtl4_ml_open_package(
    const char *pkg_dir_path, garnet_mtl4_ml_package_t *out) {
    if (!pkg_dir_path || !pkg_dir_path[0] || !out) return GARNET_MTL4_ML_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));

    // Strip trailing slashes from caller path (except bare "/") so O_NOFOLLOW tests the leaf itself.
    char clean_root[GARNET_MTL4_ML_PATH_MAX];
    size_t root_len = strnlen(pkg_dir_path, sizeof(clean_root));
    if (root_len == 0u || root_len >= sizeof(clean_root)) return GARNET_MTL4_ML_ERR_INVALID_ARG;
    memcpy(clean_root, pkg_dir_path, root_len + 1u);
    while (root_len > 1u && clean_root[root_len - 1u] == '/') clean_root[--root_len] = '\0';

    int pkg_fd = open(clean_root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (pkg_fd < 0) {
        if (errno == ELOOP) return GARNET_MTL4_ML_ERR_SYMLINK;
        if (errno == ENOTDIR) {
            struct stat lst;
            if (lstat(clean_root, &lst) == 0 && S_ISLNK(lst.st_mode))
                return GARNET_MTL4_ML_ERR_SYMLINK;
        }
        return GARNET_MTL4_ML_ERR_IO;
    }

    int manifest_fd = openat(pkg_fd, "manifest.json", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (manifest_fd < 0) {
        const int err = errno;
        close(pkg_fd);
        return (err == ELOOP) ? GARNET_MTL4_ML_ERR_SYMLINK : GARNET_MTL4_ML_ERR_IO;
    }

    struct stat mst;
    if (fstat(manifest_fd, &mst) != 0 || !S_ISREG(mst.st_mode) ||
        mst.st_size <= 0 || (uint64_t)mst.st_size > GARNET_MTL4_ML_MANIFEST_MAX_BYTES) {
        close(manifest_fd);
        close(pkg_fd);
        return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
    }

    char buf[GARNET_MTL4_ML_MANIFEST_MAX_BYTES + 1u];
    size_t got = 0u;
    for (;;) {
        const ssize_t n = read(manifest_fd, buf + got, (GARNET_MTL4_ML_MANIFEST_MAX_BYTES + 1u) - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            close(manifest_fd);
            close(pkg_fd);
            return GARNET_MTL4_ML_ERR_IO;
        }
        if (n == 0) break;
        got += (size_t)n;
        if (got > GARNET_MTL4_ML_MANIFEST_MAX_BYTES) {
            close(manifest_fd);
            close(pkg_fd);
            return GARNET_MTL4_ML_ERR_MANIFEST_JSON;
        }
    }
    close(manifest_fd);

    const garnet_mtl4_ml_status_t st = garnet_mtl4_ml_parse_manifest(buf, got, &out->manifest);
    if (st != GARNET_MTL4_ML_OK) {
        close(pkg_fd);
        return st;
    }

    // Walk every component of mpspkgname with O_NOFOLLOW | O_DIRECTORY so no symlink escapes the bundle.
    int cur_fd = pkg_fd;
    const char *cursor = out->manifest.mpspkgname;
    while (*cursor) {
        const char *slash = strchr(cursor, '/');
        const size_t seglen = slash ? (size_t)(slash - cursor) : strlen(cursor);
        char seg[GARNET_MTL4_ML_PKGNAME_MAX];
        if (seglen == 0u || seglen >= sizeof(seg)) {
            close(cur_fd);
            return GARNET_MTL4_ML_ERR_PATH_TRAVERSAL;
        }
        memcpy(seg, cursor, seglen);
        seg[seglen] = '\0';
        int next_fd = openat(cur_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next_fd < 0) {
            const int err = errno;
            bool is_link = (err == ELOOP);
            if (!is_link && err == ENOTDIR) {
                struct stat lst;
                if (fstatat(cur_fd, seg, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode))
                    is_link = true;
            }
            close(cur_fd);
            return is_link ? GARNET_MTL4_ML_ERR_SYMLINK : GARNET_MTL4_ML_ERR_MISSING_PAYLOAD;
        }
        close(cur_fd);
        cur_fd = next_fd;
        cursor = slash ? (slash + 1u) : (cursor + seglen);
    }

    // Verify manifest.plist exists inside the resolved .mpsgraphpackage as a regular non-symlink file.
    int plist_fd = openat(cur_fd, "manifest.plist", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (plist_fd < 0) {
        const int err = errno;
        close(cur_fd);
        return (err == ELOOP) ? GARNET_MTL4_ML_ERR_SYMLINK : GARNET_MTL4_ML_ERR_MISSING_PAYLOAD;
    }
    struct stat pst;
    const bool plist_ok = (fstat(plist_fd, &pst) == 0 && S_ISREG(pst.st_mode) && pst.st_size > 0);
    close(plist_fd);
    close(cur_fd);
    if (!plist_ok) return GARNET_MTL4_ML_ERR_MISSING_PAYLOAD;

    const int n = snprintf(out->mps_pkg_path, sizeof(out->mps_pkg_path), "%s/%s",
                           clean_root, out->manifest.mpspkgname);
    if (n <= 0 || (size_t)n >= sizeof(out->mps_pkg_path)) return GARNET_MTL4_ML_ERR_PATH_TRAVERSAL;
    return GARNET_MTL4_ML_OK;
}

// ---- Tensor shape, dtype, stride, and dispatch validation ----

static inline garnet_mtl4_ml_status_t garnet_mtl4_ml_packed_bytes(
    uint32_t rank, const int64_t *extents, unsigned elem_bytes, uint64_t *bytes_out) {
    if (!bytes_out || rank > RDNA4_TENSOR_MAX_RANK ||
        (elem_bytes != 1u && elem_bytes != 2u && elem_bytes != 4u))
        return GARNET_MTL4_ML_ERR_INVALID_ARG;
    if (rank && !extents) return GARNET_MTL4_ML_ERR_INVALID_ARG;
    uint64_t total = elem_bytes;
    for (uint32_t d = 0u; d < rank; ++d) {
        if (extents[d] <= 0) return GARNET_MTL4_ML_ERR_EXTENT_MISMATCH;
        const uint64_t dim = (uint64_t)extents[d];
        if (dim > UINT64_MAX / total) return GARNET_MTL4_ML_ERR_OVERFLOW;
        total *= dim;
    }
    *bytes_out = total;
    return GARNET_MTL4_ML_OK;
}

// Build a concrete tensor spec from an MPSGraph tensor's outermost-first shape & MPSDataType,
// optionally specialized by Metal 4's innermost-first MTLTensorExtents.
static inline garnet_mtl4_ml_status_t garnet_mtl4_ml_build_spec(
    uint32_t graph_rank, const int64_t *graph_mps_shape, uint32_t mps_data_type,
    bool has_override, uint32_t override_rank, const int64_t *override_mtl_extents,
    uint32_t buffer_index, bool is_output, garnet_mtl4_ml_tensor_spec_t *out) {
    if (!out || graph_rank > RDNA4_TENSOR_MAX_RANK || buffer_index >= RDNA4MTL4_MAX_BUFFERS)
        return GARNET_MTL4_ML_ERR_INVALID_ARG;
    if (graph_rank && !graph_mps_shape) return GARNET_MTL4_ML_ERR_INVALID_ARG;
    if (has_override && override_rank && !override_mtl_extents) return GARNET_MTL4_ML_ERR_INVALID_ARG;

    uint32_t mtl_dtype = 0u;
    unsigned elem_bytes = 0u;
    if (!garnet_mtl4_ml_mps_to_mtl_dtype(mps_data_type, &mtl_dtype, &elem_bytes))
        return GARNET_MTL4_ML_ERR_UNSUPPORTED_DTYPE;

    if (has_override && override_rank != graph_rank)
        return GARNET_MTL4_ML_ERR_RANK_MISMATCH;

    garnet_mtl4_ml_tensor_spec_t spec;
    memset(&spec, 0, sizeof(spec));
    spec.rank = graph_rank;
    spec.mtl_data_type = mtl_dtype;
    spec.mps_data_type = mps_data_type;
    spec.element_bytes = elem_bytes;
    spec.buffer_index = buffer_index;
    spec.is_output = is_output;

    for (uint32_t mps_d = 0u; mps_d < graph_rank; ++mps_d) {
        const uint32_t mtl_d = graph_rank - 1u - mps_d;
        const int64_t graph_dim = graph_mps_shape[mps_d];
        int64_t resolved = 0;
        if (has_override) {
            const int64_t ov = override_mtl_extents[mtl_d];
            if (ov <= 0) return GARNET_MTL4_ML_ERR_EXTENT_MISMATCH;
            if (graph_dim >= 0 && graph_dim != ov) return GARNET_MTL4_ML_ERR_EXTENT_MISMATCH;
            resolved = ov;
        } else {
            if (graph_dim < 0) return GARNET_MTL4_ML_ERR_DYNAMIC_DIM;
            if (graph_dim == 0) return GARNET_MTL4_ML_ERR_EXTENT_MISMATCH;
            resolved = graph_dim;
        }
        spec.mps_shape[mps_d] = resolved;
        spec.mtl_extents[mtl_d] = resolved;
    }

    const garnet_mtl4_ml_status_t bst =
        garnet_mtl4_ml_packed_bytes(spec.rank, spec.mtl_extents, elem_bytes, &spec.packed_bytes);
    if (bst != GARNET_MTL4_ML_OK) return bst;

    *out = spec;
    return GARNET_MTL4_ML_OK;
}

static inline bool garnet_mtl4_ml_is_contiguous(
    const garnet_mtl4_ml_tensor_info_t *info, unsigned elem_bytes) {
    if (!info || info->rank > RDNA4_TENSOR_MAX_RANK || info->layout.alignment != elem_bytes)
        return false;
    uint64_t expected_stride = elem_bytes;
    for (uint32_t d = 0u; d < info->rank; ++d) {
        if (info->extents[d] <= 0) return false;
        if (info->layout.byte_strides[d] != expected_stride) return false;
        const uint64_t dim = (uint64_t)info->extents[d];
        if (dim > UINT64_MAX / expected_stride) return false;
        expected_stride *= dim;
    }
    return info->layout.bytes == expected_stride;
}

static inline garnet_mtl4_ml_status_t garnet_mtl4_ml_validate_binding(
    const garnet_mtl4_ml_tensor_spec_t *spec, const garnet_mtl4_ml_bound_tensor_t *bound) {
    if (!spec || !bound) return GARNET_MTL4_ML_ERR_INVALID_ARG;
    if (bound->info.mtl_data_type != spec->mtl_data_type)
        return GARNET_MTL4_ML_ERR_UNSUPPORTED_DTYPE;
    if (bound->info.rank != spec->rank)
        return GARNET_MTL4_ML_ERR_RANK_MISMATCH;
    for (uint32_t d = 0u; d < spec->rank; ++d) {
        if (bound->info.extents[d] != spec->mtl_extents[d])
            return GARNET_MTL4_ML_ERR_EXTENT_MISMATCH;
    }
    if (!garnet_mtl4_ml_is_contiguous(&bound->info, spec->element_bytes))
        return GARNET_MTL4_ML_ERR_NON_CONTIGUOUS;
    if (!bound->backing_id ||
        (bound->info.buffer_offset % spec->element_bytes) != 0u ||
        bound->info.buffer_offset > bound->backing_length ||
        spec->packed_bytes > bound->backing_length - bound->info.buffer_offset)
        return GARNET_MTL4_ML_ERR_BUFFER_BOUNDS;
    return GARNET_MTL4_ML_OK;
}

static inline garnet_mtl4_ml_status_t garnet_mtl4_ml_validate_dispatch(
    const garnet_mtl4_ml_tensor_spec_t *specs, size_t spec_count,
    const rdna4mtl4_arguments *arg_table,
    const garnet_mtl4_ml_bound_tensor_t *bound_per_spec) {
    if (!specs || !arg_table || !bound_per_spec ||
        spec_count == 0u || spec_count > GARNET_MTL4_ML_MAX_TENSORS)
        return GARNET_MTL4_ML_ERR_INVALID_ARG;

    for (size_t i = 0u; i < spec_count; ++i) {
        rdna4mtl4_binding slot = {0};
        if (!rdna4mtl4_argument_read(arg_table, RDNA4MTL4_BUFFER_RESOURCE, specs[i].buffer_index, &slot) ||
            slot.kind != RDNA4MTL4_BUFFER_RESOURCE || !slot.value)
            return GARNET_MTL4_ML_ERR_UNBOUND_SLOT;
        const garnet_mtl4_ml_status_t st = garnet_mtl4_ml_validate_binding(&specs[i], &bound_per_spec[i]);
        if (st != GARNET_MTL4_ML_OK) return st;
    }

    // Fail closed if any output tensor storage overlaps another output or any input tensor on the same backing buffer.
    for (size_t i = 0u; i < spec_count; ++i) {
        if (!specs[i].is_output) continue;
        for (size_t j = 0u; j < spec_count; ++j) {
            if (i == j) continue;
            if (bound_per_spec[i].backing_id != bound_per_spec[j].backing_id) continue;
            if (rdna4_tensor_ranges_overlap(bound_per_spec[i].info.buffer_offset, specs[i].packed_bytes,
                                            bound_per_spec[j].info.buffer_offset, specs[j].packed_bytes))
                return GARNET_MTL4_ML_ERR_OUTPUT_ALIAS;
        }
    }
    return GARNET_MTL4_ML_OK;
}

#endif
