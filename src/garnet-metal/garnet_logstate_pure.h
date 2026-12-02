// garnet_logstate_pure.h - Shared GPU shader logging ring-buffer ABI, validation,
// format dictionary JSON parser, and bounds-checked host decoder.
#ifndef GARNET_LOGSTATE_PURE_H
#define GARNET_LOGSTATE_PURE_H

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define RDNA4_LOGSTATE_ABI_VERSION          1u
#define RDNA4_LOGSTATE_RECORD_MAGIC         0x47524543u /* "GREC" */
#define RDNA4_LOGSTATE_HEADER_BYTES         32u
#define RDNA4_LOGSTATE_RECORD_HEADER_BYTES  32u
#define RDNA4_LOGSTATE_RECORD_ALIGN         8u
#define RDNA4_LOGSTATE_ALLOC_ALIGN          32u
#define RDNA4_LOGSTATE_MAX_ARGS             16u
#define RDNA4_LOGSTATE_MAX_RECORD_BYTES     4096u
#define RDNA4_LOGSTATE_MIN_BUFFER_SIZE      1024u
#define RDNA4_LOGSTATE_DEFAULT_BUFFER_SIZE  (1024u * 1024u)
#define RDNA4_LOGSTATE_MAX_BUFFER_SIZE      (1024u * 1024u * 1024u)
#define RDNA4_LOGSTATE_MAX_MESSAGE_BYTES    2048u
#define RDNA4_LOGSTATE_STRING_NULL          0xFFFFFFFFu

/* Dictionary parser caps to keep untrusted JSON allocation bounded. */
#define RDNA4_LOGSTATE_MAX_DICTS            64u
#define RDNA4_LOGSTATE_MAX_FORMATS_PER_DICT 4096u
#define RDNA4_LOGSTATE_MAX_STRINGS_PER_DICT 4096u
#define RDNA4_LOGSTATE_MAX_STRING_BYTES     4096u

/* Mirrors MTLLogLevel (Metal/MTLLogState.h). */
enum {
    RDNA4_LOG_LEVEL_UNDEFINED = 0u,
    RDNA4_LOG_LEVEL_DEBUG     = 1u,
    RDNA4_LOG_LEVEL_INFO      = 2u,
    RDNA4_LOG_LEVEL_NOTICE    = 3u,
    RDNA4_LOG_LEVEL_ERROR     = 4u,
    RDNA4_LOG_LEVEL_FAULT     = 5u,
};

/* Mirrors Darwin os_log_type_t emitted by Apple Clang AIR for air.os_log. */
enum {
    RDNA4_OS_LOG_TYPE_DEFAULT = 0u,
    RDNA4_OS_LOG_TYPE_INFO    = 1u,
    RDNA4_OS_LOG_TYPE_DEBUG   = 2u,
    RDNA4_OS_LOG_TYPE_ERROR   = 16u,
    RDNA4_OS_LOG_TYPE_FAULT   = 17u,
};

/* Mirrors MTLLogStateError (Metal/MTLLogState.h). */
enum {
    RDNA4_LOGSTATE_ERR_NONE         = 0u,
    RDNA4_LOGSTATE_ERR_INVALID_SIZE = 1u,
    RDNA4_LOGSTATE_ERR_INVALID      = 2u,
};

/* 4-bit argument type tags packed into rdna4_logstate_record_header_t.arg_types_mask. */
typedef enum {
    RDNA4_LOG_ARG_NONE      = 0u,
    RDNA4_LOG_ARG_I32       = 1u,
    RDNA4_LOG_ARG_U32       = 2u,
    RDNA4_LOG_ARG_I64       = 3u,
    RDNA4_LOG_ARG_U64       = 4u,
    RDNA4_LOG_ARG_F32       = 5u,
    RDNA4_LOG_ARG_F64       = 6u,
    RDNA4_LOG_ARG_BOOL      = 7u,
    RDNA4_LOG_ARG_STRING_ID = 8u,
    RDNA4_LOG_ARG_POINTER   = 9u,
    RDNA4_LOG_ARG_F16       = 10u,
    RDNA4_LOG_ARG_CHAR      = 11u,
} rdna4_logstate_arg_type_t;

/* 32-byte GPU-shared ring header at BDA offset 0.
 * Shaders atomicAdd write_offset and dropped_count via Vulkan PhysicalStorageBuffer. */
typedef struct {
    uint32_t write_offset;
    uint32_t capacity;
    uint32_t dropped_count;
    uint32_t min_level;
    uint32_t flags;
    uint32_t version;
    uint32_t reserved0;
    uint32_t reserved1;
} rdna4_logstate_ring_header_t;

/* 32-byte record header at BDA offset (32 + record_off), followed by arg_count uint64_t slots. */
typedef struct {
    uint32_t magic;
    uint32_t total_bytes;
    uint32_t level;
    uint32_t format_id;
    uint32_t arg_count;
    uint32_t dict_id;
    uint64_t arg_types_mask;
} rdna4_logstate_record_header_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(rdna4_logstate_ring_header_t) == RDNA4_LOGSTATE_HEADER_BYTES,
               "rdna4_logstate_ring_header_t must be 32 bytes");
_Static_assert(offsetof(rdna4_logstate_ring_header_t, write_offset) == 0u, "write_offset offset");
_Static_assert(offsetof(rdna4_logstate_ring_header_t, capacity) == 4u, "capacity offset");
_Static_assert(offsetof(rdna4_logstate_ring_header_t, dropped_count) == 8u, "dropped_count offset");
_Static_assert(offsetof(rdna4_logstate_ring_header_t, min_level) == 12u, "min_level offset");
_Static_assert(offsetof(rdna4_logstate_ring_header_t, flags) == 16u, "flags offset");
_Static_assert(offsetof(rdna4_logstate_ring_header_t, version) == 20u, "version offset");
_Static_assert(sizeof(rdna4_logstate_record_header_t) == RDNA4_LOGSTATE_RECORD_HEADER_BYTES,
               "rdna4_logstate_record_header_t must be 32 bytes");
_Static_assert(offsetof(rdna4_logstate_record_header_t, magic) == 0u, "magic offset");
_Static_assert(offsetof(rdna4_logstate_record_header_t, total_bytes) == 4u, "total_bytes offset");
_Static_assert(offsetof(rdna4_logstate_record_header_t, level) == 8u, "level offset");
_Static_assert(offsetof(rdna4_logstate_record_header_t, format_id) == 12u, "format_id offset");
_Static_assert(offsetof(rdna4_logstate_record_header_t, arg_count) == 16u, "arg_count offset");
_Static_assert(offsetof(rdna4_logstate_record_header_t, dict_id) == 20u, "dict_id offset");
_Static_assert(offsetof(rdna4_logstate_record_header_t, arg_types_mask) == 24u, "arg_types_mask offset");
#endif

typedef struct {
    uint32_t capacity;
    uint32_t alloc_bytes;
    uint32_t min_level;
    uint32_t err_code;
} rdna4_logstate_plan_t;

static inline uint32_t rdna4_logstate_level_from_os_log_type(uint32_t os_type) {
    switch (os_type) {
    case RDNA4_OS_LOG_TYPE_DEBUG:   return RDNA4_LOG_LEVEL_DEBUG;
    case RDNA4_OS_LOG_TYPE_INFO:    return RDNA4_LOG_LEVEL_INFO;
    case RDNA4_OS_LOG_TYPE_DEFAULT: return RDNA4_LOG_LEVEL_NOTICE;
    case RDNA4_OS_LOG_TYPE_ERROR:   return RDNA4_LOG_LEVEL_ERROR;
    case RDNA4_OS_LOG_TYPE_FAULT:   return RDNA4_LOG_LEVEL_FAULT;
    default:                        return RDNA4_LOG_LEVEL_UNDEFINED;
    }
}

static inline uint64_t rdna4_logstate_pack_arg_mask(const uint8_t *types, uint32_t count) {
    uint64_t mask = 0ull;
    if (!types) return 0ull;
    const uint32_t n = count <= RDNA4_LOGSTATE_MAX_ARGS ? count : RDNA4_LOGSTATE_MAX_ARGS;
    for (uint32_t i = 0u; i < n; i++)
        mask |= ((uint64_t)(types[i] & 0x0Fu)) << (4u * i);
    return mask;
}

static inline uint32_t rdna4_logstate_arg_type_at(uint64_t mask, uint32_t index) {
    if (index >= RDNA4_LOGSTATE_MAX_ARGS) return RDNA4_LOG_ARG_NONE;
    return (uint32_t)((mask >> (4u * index)) & 0x0Full);
}

static inline uint32_t rdna4_logstate_record_bytes(uint32_t arg_count) {
    if (arg_count > RDNA4_LOGSTATE_MAX_ARGS) return 0u;
    return RDNA4_LOGSTATE_RECORD_HEADER_BYTES + arg_count * 8u;
}

/* Validate MTLLogStateDescriptor parameters and compute aligned Vulkan buffer sizing. */
static inline bool rdna4_logstate_validate_descriptor(
    int64_t buffer_size,
    int64_t level,
    uint64_t max_device_buffer_bytes,
    rdna4_logstate_plan_t *out)
{
    if (!out) return false;
    memset(out, 0, sizeof *out);
    if (level < (int64_t)RDNA4_LOG_LEVEL_UNDEFINED || level > (int64_t)RDNA4_LOG_LEVEL_FAULT) {
        out->err_code = RDNA4_LOGSTATE_ERR_INVALID;
        return false;
    }
    uint64_t max_bytes = (uint64_t)RDNA4_LOGSTATE_MAX_BUFFER_SIZE;
    if (max_device_buffer_bytes > 0ull && max_device_buffer_bytes < max_bytes)
        max_bytes = max_device_buffer_bytes;
    if (max_bytes < (uint64_t)RDNA4_LOGSTATE_MIN_BUFFER_SIZE + (uint64_t)RDNA4_LOGSTATE_HEADER_BYTES) {
        out->err_code = RDNA4_LOGSTATE_ERR_INVALID_SIZE;
        return false;
    }
    if (buffer_size < (int64_t)RDNA4_LOGSTATE_MIN_BUFFER_SIZE || (uint64_t)buffer_size > max_bytes) {
        out->err_code = RDNA4_LOGSTATE_ERR_INVALID_SIZE;
        return false;
    }
    const uint64_t aligned_req = (uint64_t)buffer_size & ~(uint64_t)(RDNA4_LOGSTATE_RECORD_ALIGN - 1u);
    uint64_t capacity = aligned_req;
    uint64_t total = (capacity + (uint64_t)RDNA4_LOGSTATE_HEADER_BYTES + (uint64_t)(RDNA4_LOGSTATE_ALLOC_ALIGN - 1u)) &
                     ~(uint64_t)(RDNA4_LOGSTATE_ALLOC_ALIGN - 1u);
    if (total > max_bytes) {
        total = max_bytes & ~(uint64_t)(RDNA4_LOGSTATE_ALLOC_ALIGN - 1u);
        if (total < (uint64_t)RDNA4_LOGSTATE_HEADER_BYTES + (uint64_t)RDNA4_LOGSTATE_MIN_BUFFER_SIZE) {
            out->err_code = RDNA4_LOGSTATE_ERR_INVALID_SIZE;
            return false;
        }
        capacity = (total - (uint64_t)RDNA4_LOGSTATE_HEADER_BYTES) & ~(uint64_t)(RDNA4_LOGSTATE_RECORD_ALIGN - 1u);
    }
    if (capacity < RDNA4_LOGSTATE_MIN_BUFFER_SIZE || total > (uint64_t)UINT32_MAX) {
        out->err_code = RDNA4_LOGSTATE_ERR_INVALID_SIZE;
        return false;
    }
    out->capacity = (uint32_t)capacity;
    out->alloc_bytes = (uint32_t)total;
    out->min_level = (uint32_t)level;
    out->err_code = RDNA4_LOGSTATE_ERR_NONE;
    return true;
}

static inline bool rdna4_logstate_ring_init(
    void *ring_mem,
    size_t ring_bytes,
    uint32_t capacity,
    uint32_t min_level,
    uint32_t flags)
{
    if (!ring_mem || ring_bytes < RDNA4_LOGSTATE_HEADER_BYTES) return false;
    if ((capacity & (RDNA4_LOGSTATE_RECORD_ALIGN - 1u)) != 0u) return false;
    if ((size_t)capacity > ring_bytes - RDNA4_LOGSTATE_HEADER_BYTES) return false;
    if (min_level > RDNA4_LOG_LEVEL_FAULT) return false;
    rdna4_logstate_ring_header_t hdr;
    memset(&hdr, 0, sizeof hdr);
    hdr.write_offset = 0u;
    hdr.capacity = capacity;
    hdr.dropped_count = 0u;
    hdr.min_level = min_level;
    hdr.flags = flags;
    hdr.version = RDNA4_LOGSTATE_ABI_VERSION;
    memcpy(ring_mem, &hdr, sizeof hdr);
    return true;
}

static inline void rdna4_logstate_ring_reset(void *ring_mem, size_t ring_bytes) {
    if (!ring_mem || ring_bytes < RDNA4_LOGSTATE_HEADER_BYTES) return;
    rdna4_logstate_ring_header_t hdr;
    memcpy(&hdr, ring_mem, sizeof hdr);
    hdr.write_offset = 0u;
    hdr.dropped_count = 0u;
    hdr.version = RDNA4_LOGSTATE_ABI_VERSION;
    memcpy(ring_mem, &hdr, sizeof hdr);
}

/* Host mirror of the GPU atomic-append protocol for offline tests and diagnostics.
 * Returns 1 if written, 0 if filtered by level, -1 if dropped due to overflow or invalid inputs. */
static inline int rdna4_logstate_ring_append(
    void *ring_mem,
    size_t ring_bytes,
    uint32_t level,
    uint32_t dict_id,
    uint32_t format_id,
    uint32_t arg_count,
    const uint8_t *arg_types,
    const uint64_t *arg_values)
{
    if (!ring_mem || ring_bytes < RDNA4_LOGSTATE_HEADER_BYTES) return -1;
    if (arg_count > RDNA4_LOGSTATE_MAX_ARGS) return -1;
    if (arg_count > 0u && (!arg_types || !arg_values)) return -1;
    if (level < RDNA4_LOG_LEVEL_DEBUG || level > RDNA4_LOG_LEVEL_FAULT) return 0;

    rdna4_logstate_ring_header_t hdr;
    memcpy(&hdr, ring_mem, sizeof hdr);
    if (hdr.version != RDNA4_LOGSTATE_ABI_VERSION) return -1;
    if (hdr.min_level == RDNA4_LOG_LEVEL_UNDEFINED || level < hdr.min_level) return 0;

    const size_t avail = ring_bytes - RDNA4_LOGSTATE_HEADER_BYTES;
    const uint32_t cap = ((size_t)hdr.capacity <= avail) ? hdr.capacity : (uint32_t)avail;
    const uint32_t total = rdna4_logstate_record_bytes(arg_count);
    if (total == 0u || hdr.write_offset >= cap || total > cap - hdr.write_offset) {
        if (hdr.dropped_count < UINT32_MAX) hdr.dropped_count++;
        memcpy(ring_mem, &hdr, sizeof hdr);
        return -1;
    }

    const uint32_t off = hdr.write_offset;
    hdr.write_offset = off + total;
    memcpy(ring_mem, &hdr, sizeof hdr);

    rdna4_logstate_record_header_t rec;
    rec.magic = RDNA4_LOGSTATE_RECORD_MAGIC;
    rec.total_bytes = total;
    rec.level = level;
    rec.format_id = format_id;
    rec.arg_count = arg_count;
    rec.dict_id = dict_id;
    rec.arg_types_mask = rdna4_logstate_pack_arg_mask(arg_types, arg_count);

    uint8_t *dst = (uint8_t *)ring_mem + RDNA4_LOGSTATE_HEADER_BYTES + off;
    memcpy(dst, &rec, sizeof rec);
    if (arg_count > 0u)
        memcpy(dst + RDNA4_LOGSTATE_RECORD_HEADER_BYTES, arg_values, (size_t)arg_count * sizeof(uint64_t));
    return 1;
}

/* ---- Format / subsystem / category dictionary structures & JSON parser ---- */

typedef struct {
    uint32_t format_id;
    const char *subsystem;
    const char *category;
    const char *format;
} rdna4_logstate_format_entry_t;

typedef struct {
    uint32_t dict_id;
    const rdna4_logstate_format_entry_t *formats;
    size_t format_count;
    const char * const *strings;
    size_t string_count;
} rdna4_logstate_dict_t;

typedef struct {
    uint32_t dict_id;
    rdna4_logstate_format_entry_t *formats;
    size_t format_count;
    char **strings;
    size_t string_count;
    char **owned_ptrs;
    size_t owned_count;
    size_t owned_cap;
} rdna4_logstate_owned_dict_t;

typedef struct {
    rdna4_logstate_owned_dict_t *dicts;
    rdna4_logstate_dict_t *views;
    size_t count;
    size_t cap;
} rdna4_logstate_owned_dict_set_t;

static inline void rdna4_logstate_owned_dict_free(rdna4_logstate_owned_dict_t *d) {
    if (!d) return;
    for (size_t i = 0; i < d->owned_count; i++) free(d->owned_ptrs[i]);
    free(d->owned_ptrs);
    free(d->formats);
    free(d->strings);
    memset(d, 0, sizeof *d);
}

static inline void rdna4_logstate_dict_set_free(rdna4_logstate_owned_dict_set_t *s) {
    if (!s) return;
    for (size_t i = 0; i < s->count; i++) rdna4_logstate_owned_dict_free(&s->dicts[i]);
    free(s->dicts);
    free(s->views);
    memset(s, 0, sizeof *s);
}

static inline char *rdna4_logstate_owned_strdup(rdna4_logstate_owned_dict_t *d, const char *src, size_t len) {
    if (!d || !src) return NULL;
    if (d->owned_count == d->owned_cap) {
        const size_t ncap = d->owned_cap ? d->owned_cap * 2u : 16u;
        if (ncap < d->owned_cap || ncap > SIZE_MAX / sizeof(char *)) return NULL;
        char **np = (char **)realloc(d->owned_ptrs, ncap * sizeof(char *));
        if (!np) return NULL;
        d->owned_ptrs = np;
        d->owned_cap = ncap;
    }
    char *copy = (char *)malloc(len + 1u);
    if (!copy) return NULL;
    if (len) memcpy(copy, src, len);
    copy[len] = '\0';
    d->owned_ptrs[d->owned_count++] = copy;
    return copy;
}

typedef struct {
    const char *p;
    const char *end;
} rdna4_logstate_jcur_t;

static inline void rdna4_logstate_jws(rdna4_logstate_jcur_t *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\n' || *c->p == '\r'))
        c->p++;
}

static inline int rdna4_logstate_jch(rdna4_logstate_jcur_t *c, char ch) {
    rdna4_logstate_jws(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return 1;
    }
    return 0;
}

static inline int rdna4_logstate_jnull(rdna4_logstate_jcur_t *c) {
    rdna4_logstate_jws(c);
    if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return 1;
    }
    return 0;
}

static inline int rdna4_logstate_jstr(rdna4_logstate_jcur_t *c, char *out, size_t cap, size_t *out_len) {
    rdna4_logstate_jws(c);
    if (c->p >= c->end || *c->p != '"') return 0;
    c->p++;
    size_t n = 0;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && cap) out[n < cap ? n : cap - 1u] = '\0';
            if (out_len) *out_len = (out && cap) ? (n < cap ? n : cap - 1u) : n;
            return 1;
        }
        if (ch == '\\') {
            if (c->p >= c->end) return 0;
            char esc = *c->p++;
            switch (esc) {
            case '"': ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/': ch = '/'; break;
            case 'b': ch = '\b'; break;
            case 'f': ch = '\f'; break;
            case 'n': ch = '\n'; break;
            case 'r': ch = '\r'; break;
            case 't': ch = '\t'; break;
            case 'u':
                if (c->end - c->p < 4) return 0;
                c->p += 4;
                ch = '?';
                break;
            default:
                return 0;
            }
        }
        if (out && n + 1u < cap) out[n] = ch;
        n++;
    }
    return 0;
}

static inline int rdna4_logstate_ju32(rdna4_logstate_jcur_t *c, uint32_t *out) {
    rdna4_logstate_jws(c);
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return 0;
    uint64_t v = 0;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) {
        v = v * 10ull + (uint64_t)(*c->p++ - '0');
        if (v > (uint64_t)UINT32_MAX) return 0;
    }
    if (out) *out = (uint32_t)v;
    return 1;
}

static inline int rdna4_logstate_jskip(rdna4_logstate_jcur_t *c, int depth) {
    if (depth > 48) return 0;
    rdna4_logstate_jws(c);
    if (c->p >= c->end) return 0;
    const char ch = *c->p;
    if (ch == '"') return rdna4_logstate_jstr(c, NULL, 0, NULL);
    if (ch == '{') {
        c->p++;
        if (rdna4_logstate_jch(c, '}')) return 1;
        for (;;) {
            if (!rdna4_logstate_jstr(c, NULL, 0, NULL) || !rdna4_logstate_jch(c, ':')) return 0;
            if (!rdna4_logstate_jskip(c, depth + 1)) return 0;
            if (rdna4_logstate_jch(c, ',')) continue;
            return rdna4_logstate_jch(c, '}');
        }
    }
    if (ch == '[') {
        c->p++;
        if (rdna4_logstate_jch(c, ']')) return 1;
        for (;;) {
            if (!rdna4_logstate_jskip(c, depth + 1)) return 0;
            if (rdna4_logstate_jch(c, ',')) continue;
            return rdna4_logstate_jch(c, ']');
        }
    }
    if (ch == 't' && c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) { c->p += 4; return 1; }
    if (ch == 'f' && c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) { c->p += 5; return 1; }
    if (ch == 'n' && c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) { c->p += 4; return 1; }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (*c->p == '-') c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return 0;
        while (c->p < c->end && (isdigit((unsigned char)*c->p) || *c->p == '.' ||
               *c->p == 'e' || *c->p == 'E' || *c->p == '+' || *c->p == '-'))
            c->p++;
        return 1;
    }
    return 0;
}

static inline int rdna4_logstate_parse_format_obj(
    rdna4_logstate_jcur_t *c,
    rdna4_logstate_owned_dict_t *dict,
    rdna4_logstate_format_entry_t *out,
    uint32_t default_id)
{
    memset(out, 0, sizeof *out);
    out->format_id = default_id;
    if (!rdna4_logstate_jch(c, '{')) return 0;
    if (rdna4_logstate_jch(c, '}')) return 1;
    char k[48];
    char *buf = (char *)malloc(RDNA4_LOGSTATE_MAX_STRING_BYTES);
    if (!buf) return 0;
    int ok = 1;
    for (;;) {
        if (!rdna4_logstate_jstr(c, k, sizeof k, NULL) || !rdna4_logstate_jch(c, ':')) { ok = 0; break; }
        if (strcmp(k, "format_id") == 0) {
            if (!rdna4_logstate_ju32(c, &out->format_id)) { ok = 0; break; }
        } else if (strcmp(k, "subsystem") == 0) {
            if (rdna4_logstate_jnull(c)) {
                out->subsystem = NULL;
            } else {
                size_t len = 0;
                if (!rdna4_logstate_jstr(c, buf, RDNA4_LOGSTATE_MAX_STRING_BYTES, &len)) { ok = 0; break; }
                out->subsystem = len ? rdna4_logstate_owned_strdup(dict, buf, len) : NULL;
                if (len && !out->subsystem) { ok = 0; break; }
            }
        } else if (strcmp(k, "category") == 0) {
            if (rdna4_logstate_jnull(c)) {
                out->category = NULL;
            } else {
                size_t len = 0;
                if (!rdna4_logstate_jstr(c, buf, RDNA4_LOGSTATE_MAX_STRING_BYTES, &len)) { ok = 0; break; }
                out->category = len ? rdna4_logstate_owned_strdup(dict, buf, len) : NULL;
                if (len && !out->category) { ok = 0; break; }
            }
        } else if (strcmp(k, "format") == 0) {
            if (rdna4_logstate_jnull(c)) {
                out->format = NULL;
            } else {
                size_t len = 0;
                if (!rdna4_logstate_jstr(c, buf, RDNA4_LOGSTATE_MAX_STRING_BYTES, &len)) { ok = 0; break; }
                out->format = rdna4_logstate_owned_strdup(dict, buf, len);
                if (!out->format) { ok = 0; break; }
            }
        } else if (!rdna4_logstate_jskip(c, 0)) {
            ok = 0;
            break;
        }
        if (rdna4_logstate_jch(c, ',')) continue;
        ok = rdna4_logstate_jch(c, '}');
        break;
    }
    free(buf);
    return ok;
}

static inline int rdna4_logstate_parse_dict_obj(
    rdna4_logstate_jcur_t *c,
    rdna4_logstate_owned_dict_set_t *set)
{
    if (rdna4_logstate_jnull(c)) return 1;
    if (!rdna4_logstate_jch(c, '{')) return 0;
    if (set->count >= RDNA4_LOGSTATE_MAX_DICTS) return 0;

    rdna4_logstate_owned_dict_t dict;
    memset(&dict, 0, sizeof dict);
    if (rdna4_logstate_jch(c, '}')) return 1;

    size_t fmt_cap = 0, str_cap = 0;
    char k[48];
    char *sbuf = (char *)malloc(RDNA4_LOGSTATE_MAX_STRING_BYTES);
    if (!sbuf) return 0;
    int ok = 1;
    for (;;) {
        if (!rdna4_logstate_jstr(c, k, sizeof k, NULL) || !rdna4_logstate_jch(c, ':')) { ok = 0; break; }
        if (strcmp(k, "dict_id") == 0) {
            if (!rdna4_logstate_ju32(c, &dict.dict_id)) { ok = 0; break; }
        } else if (strcmp(k, "formats") == 0) {
            if (!rdna4_logstate_jch(c, '[')) { ok = 0; break; }
            if (!rdna4_logstate_jch(c, ']')) {
                for (;;) {
                    if (dict.format_count >= RDNA4_LOGSTATE_MAX_FORMATS_PER_DICT) { ok = 0; break; }
                    if (dict.format_count == fmt_cap) {
                        const size_t ncap = fmt_cap ? fmt_cap * 2u : 8u;
                        rdna4_logstate_format_entry_t *nf = (rdna4_logstate_format_entry_t *)realloc(
                            dict.formats, ncap * sizeof(*nf));
                        if (!nf) { ok = 0; break; }
                        dict.formats = nf;
                        fmt_cap = ncap;
                    }
                    if (!rdna4_logstate_parse_format_obj(c, &dict, &dict.formats[dict.format_count],
                                                         (uint32_t)dict.format_count)) {
                        ok = 0;
                        break;
                    }
                    dict.format_count++;
                    if (rdna4_logstate_jch(c, ',')) continue;
                    if (!rdna4_logstate_jch(c, ']')) ok = 0;
                    break;
                }
            }
            if (!ok) break;
        } else if (strcmp(k, "strings") == 0) {
            if (!rdna4_logstate_jch(c, '[')) { ok = 0; break; }
            if (!rdna4_logstate_jch(c, ']')) {
                for (;;) {
                    if (dict.string_count >= RDNA4_LOGSTATE_MAX_STRINGS_PER_DICT) { ok = 0; break; }
                    if (dict.string_count == str_cap) {
                        const size_t ncap = str_cap ? str_cap * 2u : 8u;
                        char **ns = (char **)realloc(dict.strings, ncap * sizeof(*ns));
                        if (!ns) { ok = 0; break; }
                        dict.strings = ns;
                        str_cap = ncap;
                    }
                    if (rdna4_logstate_jnull(c)) {
                        dict.strings[dict.string_count++] = NULL;
                    } else {
                        size_t len = 0;
                        if (!rdna4_logstate_jstr(c, sbuf, RDNA4_LOGSTATE_MAX_STRING_BYTES, &len)) { ok = 0; break; }
                        char *dup = rdna4_logstate_owned_strdup(&dict, sbuf, len);
                        if (!dup) { ok = 0; break; }
                        dict.strings[dict.string_count++] = dup;
                    }
                    if (rdna4_logstate_jch(c, ',')) continue;
                    if (!rdna4_logstate_jch(c, ']')) ok = 0;
                    break;
                }
            }
            if (!ok) break;
        } else if (!rdna4_logstate_jskip(c, 0)) {
            ok = 0;
            break;
        }
        if (rdna4_logstate_jch(c, ',')) continue;
        ok = rdna4_logstate_jch(c, '}');
        break;
    }
    free(sbuf);
    if (!ok) {
        rdna4_logstate_owned_dict_free(&dict);
        return 0;
    }
    if (dict.format_count == 0u && dict.string_count == 0u) {
        rdna4_logstate_owned_dict_free(&dict);
        return 1;
    }
    if (set->count == set->cap) {
        const size_t ncap = set->cap ? set->cap * 2u : 4u;
        rdna4_logstate_owned_dict_t *nd = (rdna4_logstate_owned_dict_t *)realloc(set->dicts, ncap * sizeof(*nd));
        if (!nd) { rdna4_logstate_owned_dict_free(&dict); return 0; }
        set->dicts = nd;
        rdna4_logstate_dict_t *nv = (rdna4_logstate_dict_t *)realloc(set->views, ncap * sizeof(*nv));
        if (!nv) { rdna4_logstate_owned_dict_free(&dict); return 0; }
        set->views = nv;
        set->cap = ncap;
    }
    const size_t idx = set->count++;
    set->dicts[idx] = dict;
    set->views[idx].dict_id = dict.dict_id;
    set->views[idx].formats = dict.formats;
    set->views[idx].format_count = dict.format_count;
    set->views[idx].strings = (const char * const *)dict.strings;
    set->views[idx].string_count = dict.string_count;
    return 1;
}

static inline int rdna4_logstate_parse_stage_dicts(
    rdna4_logstate_jcur_t *c,
    rdna4_logstate_owned_dict_set_t *set)
{
    if (!rdna4_logstate_jch(c, '{')) return 0;
    if (rdna4_logstate_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4_logstate_jstr(c, k, sizeof k, NULL) || !rdna4_logstate_jch(c, ':')) return 0;
        if (strcmp(k, "log_dict") == 0) {
            if (!rdna4_logstate_parse_dict_obj(c, set)) return 0;
        } else if (!rdna4_logstate_jskip(c, 0)) {
            return 0;
        }
        if (rdna4_logstate_jch(c, ',')) continue;
        return rdna4_logstate_jch(c, '}');
    }
}

static inline int rdna4_logstate_parse_bind_plan_dicts(
    rdna4_logstate_jcur_t *c,
    rdna4_logstate_owned_dict_set_t *set)
{
    if (!rdna4_logstate_jch(c, '{')) return 0;
    if (rdna4_logstate_jch(c, '}')) return 1;
    char k[48];
    for (;;) {
        if (!rdna4_logstate_jstr(c, k, sizeof k, NULL) || !rdna4_logstate_jch(c, ':')) return 0;
        if (strcmp(k, "log_dict") == 0) {
            if (!rdna4_logstate_parse_dict_obj(c, set)) return 0;
        } else if (strcmp(k, "log_dicts") == 0) {
            if (!rdna4_logstate_jch(c, '[')) return 0;
            if (!rdna4_logstate_jch(c, ']')) {
                for (;;) {
                    if (!rdna4_logstate_parse_dict_obj(c, set)) return 0;
                    if (rdna4_logstate_jch(c, ',')) continue;
                    if (!rdna4_logstate_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (strcmp(k, "stages") == 0) {
            if (!rdna4_logstate_jch(c, '[')) return 0;
            if (!rdna4_logstate_jch(c, ']')) {
                for (;;) {
                    if (!rdna4_logstate_parse_stage_dicts(c, set)) return 0;
                    if (rdna4_logstate_jch(c, ',')) continue;
                    if (!rdna4_logstate_jch(c, ']')) return 0;
                    break;
                }
            }
        } else if (!rdna4_logstate_jskip(c, 0)) {
            return 0;
        }
        if (rdna4_logstate_jch(c, ',')) continue;
        return rdna4_logstate_jch(c, '}');
    }
}

/* Parse optional log_dict / log_dicts from an ABI v4 .meta.json payload.
 * Returns 0 on success (including when no log dictionaries are present), -1 on malformed JSON. */
static inline int rdna4_logstate_dict_set_parse_json(
    const char *json,
    size_t len,
    rdna4_logstate_owned_dict_set_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof *out);
    if (!json || len == 0u) return -1;
    rdna4_logstate_jcur_t c = { json, json + len };
    if (!rdna4_logstate_jch(&c, '{')) return -1;
    if (rdna4_logstate_jch(&c, '}')) return 0;
    char k[48];
    for (;;) {
        if (!rdna4_logstate_jstr(&c, k, sizeof k, NULL) || !rdna4_logstate_jch(&c, ':')) {
            rdna4_logstate_dict_set_free(out);
            return -1;
        }
        int ok = 1;
        if (strcmp(k, "bind_plan") == 0) {
            ok = rdna4_logstate_parse_bind_plan_dicts(&c, out);
        } else if (strcmp(k, "log_dict") == 0) {
            ok = rdna4_logstate_parse_dict_obj(&c, out);
        } else if (strcmp(k, "log_dicts") == 0) {
            ok = rdna4_logstate_jch(&c, '[');
            if (ok && !rdna4_logstate_jch(&c, ']')) {
                for (;;) {
                    if (!rdna4_logstate_parse_dict_obj(&c, out)) { ok = 0; break; }
                    if (rdna4_logstate_jch(&c, ',')) continue;
                    if (!rdna4_logstate_jch(&c, ']')) ok = 0;
                    break;
                }
            }
        } else {
            ok = rdna4_logstate_jskip(&c, 0);
        }
        if (!ok) {
            rdna4_logstate_dict_set_free(out);
            return -1;
        }
        if (rdna4_logstate_jch(&c, ',')) continue;
        if (!rdna4_logstate_jch(&c, '}')) {
            rdna4_logstate_dict_set_free(out);
            return -1;
        }
        break;
    }
    return 0;
}

/* ---- Printf / os_log formatting ---- */

static inline double rdna4_logstate_f16_to_f64(uint16_t bits) {
    const uint32_t sign = ((uint32_t)bits >> 15) & 1u;
    const uint32_t exp = ((uint32_t)bits >> 10) & 0x1Fu;
    const uint32_t frac = (uint32_t)bits & 0x03FFu;
    uint32_t f32 = 0u;
    if (exp == 0u) {
        if (frac == 0u) {
            f32 = sign << 31;
        } else {
            uint32_t f = frac;
            int32_t e = -14;
            while ((f & 0x0400u) == 0u) { f <<= 1; e--; }
            f &= 0x03FFu;
            f32 = (sign << 31) | ((uint32_t)(e + 127) << 23) | (f << 13);
        }
    } else if (exp == 31u) {
        f32 = (sign << 31) | 0x7F800000u | (frac << 13);
    } else {
        f32 = (sign << 31) | ((exp + 112u) << 23) | (frac << 13);
    }
    float fv = 0.0f;
    memcpy(&fv, &f32, sizeof fv);
    return (double)fv;
}

static inline void rdna4_logstate_buf_append(char *dst, size_t cap, size_t *pos, const char *src, size_t len) {
    if (!dst || cap == 0u || !pos || !src || len == 0u) return;
    if (*pos >= cap - 1u) return;
    const size_t avail = (cap - 1u) - *pos;
    const size_t n = len < avail ? len : avail;
    memcpy(dst + *pos, src, n);
    *pos += n;
    dst[*pos] = '\0';
}

static inline void rdna4_logstate_buf_putc(char *dst, size_t cap, size_t *pos, char ch) {
    if (!dst || cap == 0u || !pos || *pos >= cap - 1u) return;
    dst[(*pos)++] = ch;
    dst[*pos] = '\0';
}

static inline int64_t rdna4_logstate_arg_as_i64(uint32_t tag, uint64_t raw) {
    switch (tag) {
    case RDNA4_LOG_ARG_I32:  return (int64_t)(int32_t)(uint32_t)raw;
    case RDNA4_LOG_ARG_U32:  return (int64_t)(uint32_t)raw;
    case RDNA4_LOG_ARG_I64:  return (int64_t)raw;
    case RDNA4_LOG_ARG_U64:  return (int64_t)raw;
    case RDNA4_LOG_ARG_BOOL: return ((uint32_t)raw != 0u) ? 1 : 0;
    case RDNA4_LOG_ARG_CHAR: return (int64_t)(signed char)(uint8_t)raw;
    case RDNA4_LOG_ARG_F32: {
        uint32_t u = (uint32_t)raw;
        float f = 0.0f;
        memcpy(&f, &u, sizeof f);
        return (int64_t)f;
    }
    case RDNA4_LOG_ARG_F64: {
        double d = 0.0;
        memcpy(&d, &raw, sizeof d);
        return (int64_t)d;
    }
    case RDNA4_LOG_ARG_F16:  return (int64_t)rdna4_logstate_f16_to_f64((uint16_t)raw);
    default:                 return (int64_t)raw;
    }
}

static inline uint64_t rdna4_logstate_arg_as_u64(uint32_t tag, uint64_t raw) {
    switch (tag) {
    case RDNA4_LOG_ARG_I32:  return (uint64_t)(uint32_t)raw;
    case RDNA4_LOG_ARG_U32:  return (uint64_t)(uint32_t)raw;
    case RDNA4_LOG_ARG_I64:  return raw;
    case RDNA4_LOG_ARG_U64:  return raw;
    case RDNA4_LOG_ARG_BOOL: return ((uint32_t)raw != 0u) ? 1ull : 0ull;
    case RDNA4_LOG_ARG_CHAR: return (uint64_t)(uint8_t)raw;
    case RDNA4_LOG_ARG_POINTER: return raw;
    default:                 return raw;
    }
}

static inline double rdna4_logstate_arg_as_f64(uint32_t tag, uint64_t raw) {
    switch (tag) {
    case RDNA4_LOG_ARG_F32: {
        uint32_t u = (uint32_t)raw;
        float f = 0.0f;
        memcpy(&f, &u, sizeof f);
        return (double)f;
    }
    case RDNA4_LOG_ARG_F64: {
        double d = 0.0;
        memcpy(&d, &raw, sizeof d);
        return d;
    }
    case RDNA4_LOG_ARG_F16:  return rdna4_logstate_f16_to_f64((uint16_t)raw);
    case RDNA4_LOG_ARG_I32:  return (double)(int32_t)(uint32_t)raw;
    case RDNA4_LOG_ARG_U32:  return (double)(uint32_t)raw;
    case RDNA4_LOG_ARG_I64:  return (double)(int64_t)raw;
    case RDNA4_LOG_ARG_U64:  return (double)raw;
    case RDNA4_LOG_ARG_BOOL: return ((uint32_t)raw != 0u) ? 1.0 : 0.0;
    default:                 return 0.0;
    }
}

static inline void rdna4_logstate_format_one_scalar(
    char *out, size_t cap, size_t *pos,
    const char *flags, int width, int has_prec, int prec,
    char conv, bool annot_bool,
    uint32_t tag, uint64_t raw,
    const rdna4_logstate_dict_t *dict)
{
    char spec[64];
    char tmp[256];
    size_t sp = 0;
    spec[sp++] = '%';
    for (const char *f = flags; *f && sp + 16u < sizeof spec; f++) spec[sp++] = *f;
    if (width > 0) {
        int w = snprintf(spec + sp, sizeof spec - sp, "%d", width);
        if (w > 0 && (size_t)w < sizeof spec - sp) sp += (size_t)w;
    }
    if (has_prec) {
        int w = snprintf(spec + sp, sizeof spec - sp, ".%d", prec);
        if (w > 0 && (size_t)w < sizeof spec - sp) sp += (size_t)w;
    }

    if (annot_bool && (conv == 'd' || conv == 'i' || conv == 'u' || conv == 's')) {
        const char *bs = (rdna4_logstate_arg_as_u64(tag, raw) != 0ull) ? "true" : "false";
        spec[sp++] = 's';
        spec[sp] = '\0';
        int n = snprintf(tmp, sizeof tmp, spec, bs);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        return;
    }

    switch (conv) {
    case 'd':
    case 'i': {
        if (sp + 4u >= sizeof spec) return;
        spec[sp++] = 'l'; spec[sp++] = 'l'; spec[sp++] = conv; spec[sp] = '\0';
        const long long v = (long long)rdna4_logstate_arg_as_i64(tag, raw);
        int n = snprintf(tmp, sizeof tmp, spec, v);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        break;
    }
    case 'u':
    case 'x':
    case 'X':
    case 'o': {
        if (sp + 4u >= sizeof spec) return;
        spec[sp++] = 'l'; spec[sp++] = 'l'; spec[sp++] = conv; spec[sp] = '\0';
        const unsigned long long v = (unsigned long long)rdna4_logstate_arg_as_u64(tag, raw);
        int n = snprintf(tmp, sizeof tmp, spec, v);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        break;
    }
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A': {
        if (sp + 2u >= sizeof spec) return;
        spec[sp++] = conv; spec[sp] = '\0';
        const double v = rdna4_logstate_arg_as_f64(tag, raw);
        int n = snprintf(tmp, sizeof tmp, spec, v);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        break;
    }
    case 'c': {
        if (sp + 2u >= sizeof spec) return;
        spec[sp++] = 'c'; spec[sp] = '\0';
        const int ch = (int)(unsigned char)(rdna4_logstate_arg_as_u64(tag, raw) & 0xFFu);
        int n = snprintf(tmp, sizeof tmp, spec, ch);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        break;
    }
    case 'p': {
        const unsigned long long ptr = (unsigned long long)rdna4_logstate_arg_as_u64(tag, raw);
        int n = snprintf(tmp, sizeof tmp, "0x%llx", ptr);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        break;
    }
    case 's': {
        const char *sv = "(null)";
        if (tag == RDNA4_LOG_ARG_BOOL) {
            sv = ((uint32_t)raw != 0u) ? "true" : "false";
        } else if (tag == RDNA4_LOG_ARG_STRING_ID) {
            const uint32_t sid = (uint32_t)raw;
            if (sid == RDNA4_LOGSTATE_STRING_NULL) sv = "(null)";
            else if (dict && dict->strings && (size_t)sid < dict->string_count)
                sv = dict->strings[sid] ? dict->strings[sid] : "(null)";
            else
                sv = "<invalid-string>";
        } else {
            sv = "<non-string>";
        }
        if (sp + 2u >= sizeof spec) return;
        spec[sp++] = 's'; spec[sp] = '\0';
        int n = snprintf(tmp, sizeof tmp, spec, sv);
        if (n > 0) rdna4_logstate_buf_append(out, cap, pos, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1u);
        break;
    }
    default:
        break;
    }
}

/* Format a shader log message without passing untrusted format strings directly to printf.
 * Supports standard printf flags/width/precision, Apple os_log %{...} annotations, and
 * Metal/OpenCL vector specifiers (%v2..4[hh|h|hl|l|ll]<conv>). */
static inline void rdna4_logstate_format_message(
    const char *fmt,
    uint32_t arg_count,
    uint64_t arg_types_mask,
    const uint64_t *args,
    const rdna4_logstate_dict_t *dict,
    char *out,
    size_t out_cap)
{
    if (!out || out_cap == 0u) return;
    out[0] = '\0';
    if (!fmt) return;
    if (arg_count > RDNA4_LOGSTATE_MAX_ARGS) arg_count = RDNA4_LOGSTATE_MAX_ARGS;

    size_t pos = 0;
    uint32_t ai = 0;
    const char *p = fmt;

    while (*p && pos < out_cap - 1u) {
        if (*p != '%') {
            rdna4_logstate_buf_putc(out, out_cap, &pos, *p++);
            continue;
        }
        const char *spec_start = p++;
        if (*p == '%') {
            rdna4_logstate_buf_putc(out, out_cap, &pos, '%');
            p++;
            continue;
        }
        if (*p == '\0') {
            rdna4_logstate_buf_putc(out, out_cap, &pos, '%');
            break;
        }

        /* Optional Apple os_log %{public}, %{private}, %{bool}, etc. */
        bool annot_bool = false;
        if (*p == '{') {
            const char *close = strchr(p + 1, '}');
            if (!close) {
                rdna4_logstate_buf_append(out, out_cap, &pos, spec_start, strlen(spec_start));
                break;
            }
            const size_t alen = (size_t)(close - (p + 1));
            if (alen == 4u && memcmp(p + 1, "bool", 4u) == 0) annot_bool = true;
            p = close + 1;
        }

        /* Flags */
        char flags[8];
        size_t fl = 0;
        while (*p == '-' || *p == '+' || *p == ' ' || *p == '#' || *p == '0') {
            if (fl + 1u < sizeof flags) {
                bool dup = false;
                for (size_t k = 0; k < fl; k++) if (flags[k] == *p) dup = true;
                if (!dup) flags[fl++] = *p;
            }
            p++;
        }
        flags[fl] = '\0';

        /* Width (capped at 64 so untrusted format widths stay bounded). */
        int width = 0;
        while (isdigit((unsigned char)*p)) {
            if (width < 64) width = width * 10 + (*p - '0');
            if (width > 64) width = 64;
            p++;
        }

        /* Precision (capped at 64). */
        int has_prec = 0;
        int prec = 0;
        if (*p == '.') {
            has_prec = 1;
            p++;
            while (isdigit((unsigned char)*p)) {
                if (prec < 64) prec = prec * 10 + (*p - '0');
                if (prec > 64) prec = 64;
                p++;
            }
        }

        /* Optional Metal/OpenCL vector lane count: v2 / v3 / v4 / v8 / v16. */
        uint32_t vec_lanes = 1u;
        if (*p == 'v' && (p[1] == '2' || p[1] == '3' || p[1] == '4')) {
            vec_lanes = (uint32_t)(p[1] - '0');
            p += 2;
        }

        /* Length modifiers: hh, hl, h, ll, l, z, t, j, L. */
        if (p[0] == 'h' && (p[1] == 'h' || p[1] == 'l')) p += 2;
        else if (p[0] == 'l' && p[1] == 'l') p += 2;
        else if (*p == 'h' || *p == 'l' || *p == 'z' || *p == 't' || *p == 'j' || *p == 'L') p++;

        const char conv = *p;
        if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X' || conv == 'o' ||
            conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' || conv == 'g' || conv == 'G' ||
            conv == 'a' || conv == 'A' || conv == 'c' || conv == 'p' || conv == 's') {
            p++;
            for (uint32_t lane = 0u; lane < vec_lanes; lane++) {
                if (lane > 0u) rdna4_logstate_buf_putc(out, out_cap, &pos, ',');
                if (ai >= arg_count || !args) {
                    rdna4_logstate_buf_append(out, out_cap, &pos, "<missing-arg>", 13u);
                } else {
                    const uint32_t tag = rdna4_logstate_arg_type_at(arg_types_mask, ai);
                    rdna4_logstate_format_one_scalar(out, out_cap, &pos, flags, width, has_prec, prec,
                                                     conv, annot_bool, tag, args[ai], dict);
                    ai++;
                }
            }
        } else {
            /* Reject %n and unknown specifiers safely by emitting literal text. */
            if (*p) p++;
            rdna4_logstate_buf_append(out, out_cap, &pos, spec_start, (size_t)(p - spec_start));
        }
    }
}

/* ---- Bounds-checked Ring-Buffer Decoder ---- */

typedef void (*rdna4_logstate_emit_fn)(
    const char *subsystem,
    const char *category,
    uint32_t level,
    const char *message,
    void *ctx);

typedef struct {
    uint32_t records_decoded;
    uint32_t records_filtered;
    uint32_t dropped_count;
    uint32_t corrupt_stopped;
} rdna4_logstate_decode_stats_t;

static inline const rdna4_logstate_dict_t *rdna4_logstate_find_dict(
    const rdna4_logstate_dict_t *dicts,
    size_t dict_count,
    uint32_t dict_id)
{
    if (!dicts || dict_count == 0u) return NULL;
    for (size_t i = 0; i < dict_count; i++) {
        if (dicts[i].dict_id == dict_id) return &dicts[i];
    }
    if (dict_id == 0u && dict_count == 1u) return &dicts[0];
    return NULL;
}

static inline const rdna4_logstate_format_entry_t *rdna4_logstate_find_format(
    const rdna4_logstate_dict_t *dict,
    uint32_t format_id)
{
    if (!dict || !dict->formats || dict->format_count == 0u) return NULL;
    if ((size_t)format_id < dict->format_count && dict->formats[format_id].format_id == format_id)
        return &dict->formats[format_id];
    for (size_t i = 0; i < dict->format_count; i++) {
        if (dict->formats[i].format_id == format_id) return &dict->formats[i];
    }
    return NULL;
}

static inline rdna4_logstate_decode_stats_t rdna4_logstate_decode_ring(
    const void *ring_mem,
    size_t ring_bytes,
    uint32_t host_min_level,
    const rdna4_logstate_dict_t *dicts,
    size_t dict_count,
    rdna4_logstate_emit_fn emit,
    void *ctx)
{
    rdna4_logstate_decode_stats_t stats;
    memset(&stats, 0, sizeof stats);
    if (!ring_mem || ring_bytes < RDNA4_LOGSTATE_HEADER_BYTES) {
        stats.corrupt_stopped = 1u;
        return stats;
    }

    rdna4_logstate_ring_header_t hdr;
    memcpy(&hdr, ring_mem, sizeof hdr);
    if (hdr.version != RDNA4_LOGSTATE_ABI_VERSION) {
        stats.corrupt_stopped = 1u;
        return stats;
    }

    const size_t avail_sz = ring_bytes - RDNA4_LOGSTATE_HEADER_BYTES;
    const uint32_t max_cap = (avail_sz > (size_t)UINT32_MAX) ? UINT32_MAX : (uint32_t)avail_sz;
    const uint32_t cap = (hdr.capacity <= max_cap) ? hdr.capacity : max_cap;
    const uint32_t used = (hdr.write_offset <= cap) ? hdr.write_offset : cap;
    stats.dropped_count = hdr.dropped_count;

    const uint32_t eff_min = (host_min_level > hdr.min_level) ? host_min_level : hdr.min_level;
    const bool disabled = (host_min_level == RDNA4_LOG_LEVEL_UNDEFINED || hdr.min_level == RDNA4_LOG_LEVEL_UNDEFINED);

    const uint8_t *payload = (const uint8_t *)ring_mem + RDNA4_LOGSTATE_HEADER_BYTES;
    uint32_t pos = 0u;
    char msg[RDNA4_LOGSTATE_MAX_MESSAGE_BYTES];

    while (pos < used) {
        const uint32_t rem = used - pos;
        if (rem < RDNA4_LOGSTATE_RECORD_HEADER_BYTES) {
            stats.corrupt_stopped = 1u;
            break;
        }
        rdna4_logstate_record_header_t rec;
        memcpy(&rec, payload + pos, sizeof rec);
        if (rec.magic != RDNA4_LOGSTATE_RECORD_MAGIC ||
            rec.total_bytes < RDNA4_LOGSTATE_RECORD_HEADER_BYTES ||
            rec.total_bytes > RDNA4_LOGSTATE_MAX_RECORD_BYTES ||
            (rec.total_bytes & (RDNA4_LOGSTATE_RECORD_ALIGN - 1u)) != 0u ||
            rec.total_bytes > rem ||
            rec.arg_count > RDNA4_LOGSTATE_MAX_ARGS ||
            RDNA4_LOGSTATE_RECORD_HEADER_BYTES + rec.arg_count * 8u > rec.total_bytes ||
            rec.level < RDNA4_LOG_LEVEL_DEBUG || rec.level > RDNA4_LOG_LEVEL_FAULT) {
            stats.corrupt_stopped = 1u;
            break;
        }

        if (disabled || rec.level < eff_min) {
            stats.records_filtered++;
            pos += rec.total_bytes;
            continue;
        }

        uint64_t args[RDNA4_LOGSTATE_MAX_ARGS];
        if (rec.arg_count > 0u) {
            memcpy(args, payload + pos + RDNA4_LOGSTATE_RECORD_HEADER_BYTES,
                   (size_t)rec.arg_count * sizeof(uint64_t));
        }

        const rdna4_logstate_dict_t *dict = rdna4_logstate_find_dict(dicts, dict_count, rec.dict_id);
        const rdna4_logstate_format_entry_t *fe = rdna4_logstate_find_format(dict, rec.format_id);
        const char *sub = fe ? fe->subsystem : NULL;
        const char *cat = fe ? fe->category : NULL;

        if (fe && fe->format) {
            rdna4_logstate_format_message(fe->format, rec.arg_count, rec.arg_types_mask,
                                          rec.arg_count ? args : NULL, dict, msg, sizeof msg);
        } else {
            snprintf(msg, sizeof msg, "<shader-log dict=%u format=%u args=%u>",
                     rec.dict_id, rec.format_id, rec.arg_count);
        }

        if (emit) emit(sub, cat, rec.level, msg, ctx);
        stats.records_decoded++;
        pos += rec.total_bytes;
    }

    if (hdr.dropped_count > 0u && !disabled && emit) {
        const uint32_t warn_level = (eff_min > RDNA4_LOG_LEVEL_ERROR) ? eff_min : RDNA4_LOG_LEVEL_ERROR;
        snprintf(msg, sizeof msg, "shader log buffer overflow: %u message(s) dropped (capacity %u bytes)",
                 hdr.dropped_count, cap);
        emit("org.garnet.metal", "logstate", warn_level, msg, ctx);
    }

    return stats;
}

#endif /* GARNET_LOGSTATE_PURE_H */
