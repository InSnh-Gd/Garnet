#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct vcn5_rbsp_writer {
    uint8_t *buf;
    size_t capacity;
    size_t byte_len;
    uint8_t cur;
    uint8_t bits;
    bool overflow;
};

static inline void rw_init(struct vcn5_rbsp_writer *w, uint8_t *buf, size_t capacity) {
    *w = (struct vcn5_rbsp_writer){ .buf = buf, .capacity = capacity };
}

static inline void rw_put_bits(struct vcn5_rbsp_writer *w, uint32_t val, uint32_t nbits) {
    if (w->overflow) return;
    for (uint32_t i = nbits; i > 0u; --i) {
        w->cur = (uint8_t)((w->cur << 1u) | ((val >> (i - 1u)) & 1u));
        w->bits++;
        if (w->bits == 8u) {
            if (w->byte_len >= w->capacity) {
                w->overflow = true;
                return;
            }
            w->buf[w->byte_len++] = w->cur;
            w->cur = 0u;
            w->bits = 0u;
        }
    }
}

static inline void rw_put_ue(struct vcn5_rbsp_writer *w, uint32_t val) {
    if (val == UINT32_MAX) { w->overflow = true; return; }
    uint32_t code = val + 1u;
    uint32_t zeros = 0u;
    uint32_t tmp = code;
    while (tmp > 1u) {
        tmp >>= 1u;
        ++zeros;
    }
    if (zeros) rw_put_bits(w, 0u, zeros);
    rw_put_bits(w, code, zeros + 1u);
}

static inline void rw_put_se(struct vcn5_rbsp_writer *w, int32_t val) {
    if (val == INT32_MIN) { w->overflow = true; return; }
    uint32_t code = (val <= 0) ? 2u * (uint32_t)(-val) : 2u * (uint32_t)val - 1u;
    rw_put_ue(w, code);
}

static inline void rw_trailing_bits(struct vcn5_rbsp_writer *w) {
    rw_put_bits(w, 1u, 1u);
    if (w->bits != 0u) rw_put_bits(w, 0u, 8u - w->bits);
}

/* Emit Annex-B 4-byte start code + NAL header + EPB-escaped RBSP payload. */
static inline size_t rw_emit_annex_b_nal(const uint8_t *hdr, size_t hdr_len,
                                  const struct vcn5_rbsp_writer *rbsp,
                                  uint8_t *out, size_t cap) {
    if (!rbsp || rbsp->overflow || !out) return 0u;
    size_t pos = 0u;
    if (cap < 4u + hdr_len) return 0u;
    out[pos++] = 0x00u;
    out[pos++] = 0x00u;
    out[pos++] = 0x00u;
    out[pos++] = 0x01u;
    for (size_t i = 0; i < hdr_len; ++i) out[pos++] = hdr[i];
    uint32_t zeros = 0u;
    for (size_t i = 0; i < rbsp->byte_len; ++i) {
        uint8_t b = rbsp->buf[i];
        if (zeros >= 2u && b <= 0x03u) {
            if (pos >= cap) return 0u;
            out[pos++] = 0x03u;
            zeros = 0u;
        }
        if (pos >= cap) return 0u;
        out[pos++] = b;
        zeros = (b == 0x00u) ? (zeros + 1u) : 0u;
    }
    return pos;
}
static inline void rw_hevc_ptl(struct vcn5_rbsp_writer *w, uint32_t profile_idc, uint32_t level_idc) {
    rw_put_bits(w, 0u, 2u);                           /* general_profile_space */
    rw_put_bits(w, 0u, 1u);                           /* general_tier_flag */
    rw_put_bits(w, profile_idc & 31u, 5u);            /* general_profile_idc (1=Main, 2=Main10) */
    rw_put_bits(w, 1u << (31u - (profile_idc & 31u)), 32u); /* compatibility flags */
    rw_put_bits(w, 1u, 1u);                           /* general_progressive_source_flag */
    rw_put_bits(w, 0u, 1u);                           /* general_interlaced_source_flag */
    rw_put_bits(w, 0u, 1u);                           /* general_non_packed_constraint_flag */
    rw_put_bits(w, 1u, 1u);                           /* general_frame_only_constraint_flag */
    rw_put_bits(w, 0u, 32u);                          /* 44 reserved zero bits (32 + 12) */
    rw_put_bits(w, 0u, 12u);
    rw_put_bits(w, level_idc & 0xffu, 8u);            /* general_level_idc */
}
