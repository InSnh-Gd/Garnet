#ifndef RDNA4_GL_SURFACE_PURE_H
#define RDNA4_GL_SURFACE_PURE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RDNA4GL_MAX_SURFACES 256u
#define RDNA4GL_NUM_BUFFERS 2u
#define RDNA4GL_MAX_DIM 16384u
#define RDNA4GL_ROW_ALIGN 256u
#define RDNA4GL_CONNECT_TAG 0x47524e5400000000ULL
#define RDNA4GL_CTRL_GET_BUFFER 0x14u

static inline size_t rdna4gl_aligned_row_bytes_bpp(uint32_t width, uint32_t bpp) {
    if (width == 0u || width > RDNA4GL_MAX_DIM) return 0u;
    if (bpp != 4u && bpp != 8u) bpp = 4u;
    const size_t raw = (size_t)width * (size_t)bpp;
    return (raw + (size_t)(RDNA4GL_ROW_ALIGN - 1u)) & ~(size_t)(RDNA4GL_ROW_ALIGN - 1u);
}

static inline size_t rdna4gl_aligned_row_bytes(uint32_t width) {
    return rdna4gl_aligned_row_bytes_bpp(width, 4u);
}

static inline void rdna4gl_color_depth_to_fmt(uint32_t color_depth_mode,
                                              uint32_t *out_fourcc, uint32_t *out_bpp) {
    uint32_t fourcc = 0x42475241u; /* 'BGRA' */
    uint32_t bpp = 4u;
    if (color_depth_mode == 0xbu || color_depth_mode == 0xcu || color_depth_mode == 0xdu) {
        fourcc = 0x52476841u; /* 'RGhA' (RGBA16F) */
        bpp = 8u;
    } else if (color_depth_mode == 0xfu) {
        fourcc = 0x6C313072u; /* 'l10r' (BGR10A2) */
        bpp = 4u;
    }
    if (out_fourcc) *out_fourcc = fourcc;
    if (out_bpp) *out_bpp = bpp;
}

static inline float rdna4gl_clamp_line_width(float requested, float min_width, float max_width) {
    if (!(requested > 0.0f)) return 1.0f;
    if (!(min_width > 0.0f) || !(max_width >= min_width)) return 1.0f;
    if (requested < min_width) return min_width;
    if (requested > max_width) return max_width;
    return requested;
}

typedef struct rdna4gl_slot {
    uint8_t active;
    uint32_t sid;
    uint64_t connect;
    uint32_t width, height, buf_width, buf_height;
    uint32_t fourcc, buf_fourcc, bpp;
    uint64_t mode;
    uint32_t color_depth_mode;
    uint32_t scale_options;
    int32_t swap_interval, swap_limit;
    uint32_t swap_rect[4];
    void *buffers[RDNA4GL_NUM_BUFFERS];
} rdna4gl_slot;

typedef struct rdna4gl_table {
    uint32_t next_seq;
    rdna4gl_slot slots[RDNA4GL_MAX_SURFACES];
} rdna4gl_table;

static inline void rdna4gl_init(rdna4gl_table *t) {
    if (t) memset(t, 0, sizeof(*t));
}

static inline int rdna4gl_is_connect(uint64_t c) {
    return (c >> 32) == 0x47524e54u && ((c >> 24) & 0xffu) == 0u && (c & 0xffffffu) != 0u;
}

static inline int rdna4gl_parse_shape(const void *region, size_t region_bytes,
                                      uint32_t *out_w, uint32_t *out_h) {
    if (!region || region_bytes < 12u || !out_w || !out_h) return 0;
    int16_t bounds[4];
    memcpy(bounds, (const uint8_t *)region + 4u, sizeof(bounds));
    if (bounds[2] < 1 || bounds[2] > (int32_t)RDNA4GL_MAX_DIM ||
        bounds[3] < 1 || bounds[3] > (int32_t)RDNA4GL_MAX_DIM) return 0;
    *out_w = (uint32_t)bounds[2];
    *out_h = (uint32_t)bounds[3];
    return 1;
}

static inline rdna4gl_slot *rdna4gl_find_by_connect(rdna4gl_table *t, uint64_t connect) {
    if (!t || !rdna4gl_is_connect(connect)) return NULL;
    for (unsigned i = 0; i < RDNA4GL_MAX_SURFACES; ++i)
        if (t->slots[i].active && t->slots[i].connect == connect) return &t->slots[i];
    return NULL;
}

static inline rdna4gl_slot *rdna4gl_find_by_sid(rdna4gl_table *t, uint32_t sid) {
    if (!t || !sid) return NULL;
    for (unsigned i = 0; i < RDNA4GL_MAX_SURFACES; ++i)
        if (t->slots[i].active && t->slots[i].sid == sid) return &t->slots[i];
    return NULL;
}

static inline void rdna4gl_retire_slot_buffers(rdna4gl_slot *s,
                                               void *retired[RDNA4GL_NUM_BUFFERS], unsigned *n_retired) {
    if (n_retired) *n_retired = 0u;
    if (!s) return;
    if (retired && n_retired) {
        for (unsigned i = 0; i < RDNA4GL_NUM_BUFFERS; ++i)
            if (s->buffers[i]) retired[(*n_retired)++] = s->buffers[i];
    }
    s->buffers[0] = NULL;
    s->buffers[1] = NULL;
    s->buf_width = 0u;
    s->buf_height = 0u;
    s->buf_fourcc = 0u;
}

static inline int rdna4gl_create(rdna4gl_table *t, uint32_t sid, uint64_t *out_connect) {
    if (!t || !sid || !out_connect) return 0;
    rdna4gl_slot *slot = NULL;
    for (unsigned i = 0; i < RDNA4GL_MAX_SURFACES; ++i)
        if (!t->slots[i].active) { slot = &t->slots[i]; break; }
    if (!slot) return 0;
    uint32_t seq = t->next_seq;
    for (unsigned attempt = 0; attempt < (RDNA4GL_MAX_SURFACES + 1u); ++attempt) {
        seq = seq >= 0xffffffu ? 1u : seq + 1u;
        t->next_seq = seq;
        const uint64_t connect = RDNA4GL_CONNECT_TAG | seq;
        if (!rdna4gl_find_by_connect(t, connect)) {
            memset(slot, 0, sizeof(*slot));
            slot->active = 1u;
            slot->sid = sid;
            slot->connect = connect;
            *out_connect = connect;
            return 1;
        }
    }
    return 0;
}

static inline int rdna4gl_destroy(rdna4gl_table *t, uint64_t connect,
                                  void *retired[RDNA4GL_NUM_BUFFERS], unsigned *n_retired) {
    if (n_retired) *n_retired = 0u;
    rdna4gl_slot *s = rdna4gl_find_by_connect(t, connect);
    if (!s) return 0;
    rdna4gl_retire_slot_buffers(s, retired, n_retired);
    memset(s, 0, sizeof(*s));
    return 1;
}

static inline int rdna4gl_set_shape(rdna4gl_table *t, uint64_t connect,
                                    const void *region, size_t region_bytes,
                                    void *retired[RDNA4GL_NUM_BUFFERS], unsigned *n_retired) {
    if (n_retired) *n_retired = 0u;
    rdna4gl_slot *s = rdna4gl_find_by_connect(t, connect);
    uint32_t width, height;
    if (!s || !rdna4gl_parse_shape(region, region_bytes, &width, &height)) return 0;
    if (s->width == width && s->height == height) return 1;
    rdna4gl_retire_slot_buffers(s, retired, n_retired);
    s->width = width;
    s->height = height;
    return 1;
}

static inline int rdna4gl_needs_buffer(const rdna4gl_slot *s, unsigned idx) {
    if (!s || !s->active || !s->width || !s->height || idx >= RDNA4GL_NUM_BUFFERS) return 0;
    const uint32_t want_fourcc = s->fourcc ? s->fourcc : 0x42475241u;
    return !s->buffers[idx] || s->buf_width != s->width || s->buf_height != s->height ||
           (s->buf_fourcc && s->buf_fourcc != want_fourcc);
}

static inline void rdna4gl_install_buffers(rdna4gl_slot *s, void *b0, void *b1,
                                           void *retired[RDNA4GL_NUM_BUFFERS], unsigned *n_retired) {
    if (n_retired) *n_retired = 0u;
    if (!s || !s->active) return;
    rdna4gl_retire_slot_buffers(s, retired, n_retired);
    s->buffers[0] = b0;
    s->buffers[1] = b1;
    s->buf_width = s->width;
    s->buf_height = s->height;
    s->buf_fourcc = s->fourcc ? s->fourcc : 0x42475241u;
}

static inline void rdna4gl_set_color_depth(rdna4gl_slot *s, uint32_t color_depth_mode,
                                           void *retired[RDNA4GL_NUM_BUFFERS], unsigned *n_retired) {
    if (n_retired) *n_retired = 0u;
    if (!s || !s->active) return;
    uint32_t fourcc = 0u, bpp = 0u;
    rdna4gl_color_depth_to_fmt(color_depth_mode, &fourcc, &bpp);
    s->color_depth_mode = color_depth_mode;
    s->fourcc = fourcc;
    s->bpp = bpp;
    if (s->buf_fourcc && s->buf_fourcc != fourcc) {
        rdna4gl_retire_slot_buffers(s, retired, n_retired);
    }
}

static inline void *rdna4gl_control_buffer(const rdna4gl_table *t, uint64_t connect,
                                           uint32_t cmd, uint32_t arg) {
    if (!t || cmd != RDNA4GL_CTRL_GET_BUFFER || arg >= RDNA4GL_NUM_BUFFERS) return NULL;
    for (unsigned i = 0; i < RDNA4GL_MAX_SURFACES; ++i) {
        const rdna4gl_slot *s = &t->slots[i];
        if (s->active && s->connect == connect && rdna4gl_is_connect(connect)) return s->buffers[arg];
    }
    return NULL;
}

#ifdef __cplusplus
}
#endif

#endif
