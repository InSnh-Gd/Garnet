#ifndef DGF_BLOCK_PURE_H
#define DGF_BLOCK_PURE_H

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DGF_BLOCK_BYTES         128u
#define DGF_BLOCK_WORDS         32u
#define DGF_BLOCK_BITS          1024u
#define DGF_MAGIC               0x6u
#define DGF_MAX_VERTS           64u
#define DGF_MAX_TRIS            64u
#define DGF_MAX_SLOTS           192u
#define DGF_HEADER_BITS         160u // 5 DWORDs = 20 bytes
#define DGF_ANCHOR_MIN          (-8388608)
#define DGF_ANCHOR_MAX          (8388607)

enum {
    DGF_STRIP_RESTART   = 0u,
    DGF_STRIP_EDGE1     = 1u, // inherits (prev_v2, prev_v1)
    DGF_STRIP_EDGE2     = 2u, // inherits (prev_v0, prev_v2)
    DGF_STRIP_BACKTRACK = 3u  // inherits unused edge of (t - 2)
};

typedef struct {
    uint32_t words[DGF_BLOCK_WORDS];
} DGFBlock;

typedef struct {
    float center[3];
    float radius;
    float cone_axis[3];
    float cone_cutoff;
} DGFBlockBounds;

typedef struct {
    uint8_t  magic;
    uint8_t  exponent;
    uint8_t  num_verts;
    uint8_t  num_tris;
    uint8_t  x_bits;
    uint8_t  y_bits;
    uint8_t  z_bits;
    uint8_t  index_bits;
    uint8_t  has_user_data;
    uint8_t  reuse_count;
    uint8_t  flags;
    uint16_t geom_id;
    uint16_t prim_base;
    int32_t  anchor[3];
    uint32_t user_data;
} DGFHeader;

typedef struct {
    DGFHeader header;
    float     verts[DGF_MAX_VERTS][3];
    int32_t   qverts[DGF_MAX_VERTS][3]; // exact quantized integer coordinates
    uint8_t   tris[DGF_MAX_TRIS][3];
} DGFDecodedBlock;

typedef struct {
    uint32_t num_verts;
    uint32_t num_tris;
    float   *positions; // 3 * num_verts
    uint32_t *indices;  // 3 * num_tris
} DGFMesh;

typedef struct {
    uint32_t        num_blocks;
    uint32_t        total_verts;
    uint32_t        total_tris;
    uint8_t         exponent;
    DGFBlock       *blocks;
    DGFBlockBounds *bounds;
} DGFEncodedMesh;

static inline void dgf_mesh_free(DGFMesh *m) {
    if (!m) return;
    free(m->positions);
    free(m->indices);
    memset(m, 0, sizeof(*m));
}

static inline void dgf_encoded_free(DGFEncodedMesh *e) {
    if (!e) return;
    free(e->blocks);
    free(e->bounds);
    memset(e, 0, sizeof(*e));
}

static inline uint32_t dgf_bits_needed(uint32_t max_val) {
    uint32_t bits = 1u;
    while (bits < 16u && ((1u << bits) - 1u) < max_val) bits++;
    return bits;
}

static inline int32_t dgf_sign_extend_24(uint32_t v) {
    v &= 0xffffffu;
    return (v & 0x800000u) ? (int32_t)(v | 0xff000000u) : (int32_t)v;
}

static inline uint32_t dgf_read_bits(const uint32_t words[DGF_BLOCK_WORDS], uint32_t bit_pos, uint32_t width) {
    if (width == 0u || bit_pos + width > DGF_BLOCK_BITS) return 0u;
    uint32_t widx = bit_pos >> 5;
    uint32_t shift = bit_pos & 31u;
    uint32_t mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    uint32_t lo = words[widx] >> shift;
    if (shift + width <= 32u) return lo & mask;
    uint32_t hi = words[widx + 1u] << (32u - shift);
    return (lo | hi) & mask;
}

static inline void dgf_write_bits(uint32_t words[DGF_BLOCK_WORDS], uint32_t bit_pos, uint32_t width, uint32_t val) {
    if (width == 0u || bit_pos + width > DGF_BLOCK_BITS) return;
    uint32_t widx = bit_pos >> 5;
    uint32_t shift = bit_pos & 31u;
    uint32_t mask = (width == 32u) ? 0xffffffffu : ((1u << width) - 1u);
    val &= mask;
    words[widx] = (words[widx] & ~(mask << shift)) | (val << shift);
    if (shift + width > 32u) {
        uint32_t rem = (shift + width) - 32u;
        uint32_t hi_mask = (1u << rem) - 1u;
        words[widx + 1u] = (words[widx + 1u] & ~hi_mask) | (val >> (32u - shift));
    }
}

static inline bool dgf_decode_header(const DGFBlock *blk, DGFHeader *hdr) {
    if (!blk || !hdr) return false;
    uint32_t w0 = blk->words[0];
    uint32_t w1 = blk->words[1];
    uint32_t w2 = blk->words[2];
    uint32_t w3 = blk->words[3];
    uint32_t w4 = blk->words[4];

    hdr->magic         = (uint8_t)(w0 & 0xfu);
    hdr->exponent      = (uint8_t)((w0 >> 4) & 0xffu);
    hdr->num_verts     = (uint8_t)(((w0 >> 12) & 0x3fu) + 1u);
    hdr->num_tris      = (uint8_t)(((w0 >> 18) & 0x3fu) + 1u);
    hdr->x_bits        = (uint8_t)(((w0 >> 24) & 0xfu) + 1u);
    hdr->y_bits        = (uint8_t)(((w0 >> 28) & 0xfu) + 1u);
    hdr->z_bits        = (uint8_t)((w1 & 0xfu) + 1u);
    hdr->index_bits    = (uint8_t)(((w1 >> 4) & 0x7u) + 1u);
    hdr->has_user_data = (uint8_t)((w1 >> 7) & 0x1u);
    hdr->anchor[0]     = dgf_sign_extend_24(w1 >> 8);
    hdr->anchor[1]     = dgf_sign_extend_24(w2 & 0xffffffu);
    hdr->anchor[2]     = dgf_sign_extend_24(w3 & 0xffffffu);
    hdr->geom_id       = (uint16_t)(((w2 >> 24) & 0xffu) | (((w3 >> 24) & 0xffu) << 8));
    hdr->prim_base     = (uint16_t)(w4 & 0xffffu);
    hdr->reuse_count   = (uint8_t)((w4 >> 16) & 0xffu);
    hdr->flags         = (uint8_t)((w4 >> 24) & 0xffu);
    hdr->user_data     = hdr->has_user_data ? blk->words[5] : 0u;

    if (hdr->magic != DGF_MAGIC) return false;
    if (hdr->num_verts == 0u || hdr->num_verts > DGF_MAX_VERTS) return false;
    if (hdr->num_tris == 0u || hdr->num_tris > DGF_MAX_TRIS) return false;
    if (hdr->index_bits > 6u) return false;
    return true;
}

static inline bool dgf_decode_block(const DGFBlock *blk, DGFDecodedBlock *out) {
    if (!blk || !out) return false;
    if (!dgf_decode_header(blk, &out->header)) return false;
    const DGFHeader *h = &out->header;

    const uint32_t front_bit0 = DGF_HEADER_BITS + (h->has_user_data ? 32u : 0u);
    const uint32_t v_stride = (uint32_t)h->x_bits + (uint32_t)h->y_bits + (uint32_t)h->z_bits;
    const uint32_t front_end = front_bit0 + (uint32_t)h->num_verts * v_stride;
    const uint32_t ctrl_bit0 = DGF_BLOCK_BITS - 2u * (uint32_t)h->num_tris;
    if (front_end > ctrl_bit0) return false;

    uint8_t ctrl[DGF_MAX_TRIS];
    uint32_t slot_base[DGF_MAX_TRIS];
    uint32_t n_slots = 0u;
    for (uint32_t t = 0u; t < h->num_tris; ++t) {
        ctrl[t] = (uint8_t)dgf_read_bits(blk->words, ctrl_bit0 + 2u * t, 2u);
        if (t == 0u && ctrl[t] != DGF_STRIP_RESTART) return false;
        if (ctrl[t] == DGF_STRIP_BACKTRACK && (t < 2u || ctrl[t - 1u] == DGF_STRIP_RESTART || ctrl[t - 1u] == DGF_STRIP_BACKTRACK))
            return false;
        slot_base[t] = n_slots;
        n_slots += (ctrl[t] == DGF_STRIP_RESTART) ? 3u : 1u;
    }
    if (n_slots > DGF_MAX_SLOTS || n_slots < h->num_verts) return false;
    if (n_slots - h->num_verts != h->reuse_count) return false;

    const uint32_t is_first_bits = n_slots;
    const uint32_t reuse_bits = (uint32_t)h->reuse_count * (uint32_t)h->index_bits;
    if (is_first_bits + reuse_bits > ctrl_bit0) return false;
    const uint32_t is_first_bit0 = ctrl_bit0 - is_first_bits;
    const uint32_t reuse_bit0 = is_first_bit0 - reuse_bits;
    if (front_end > reuse_bit0) return false;

    // Decode front-buffer quantized vertices using shared grid exponent.
    const int exp_shift = (int)h->exponent - 127;
    for (uint32_t v = 0u; v < h->num_verts; ++v) {
        uint32_t bp = front_bit0 + v * v_stride;
        uint32_t dx = dgf_read_bits(blk->words, bp, h->x_bits);
        uint32_t dy = dgf_read_bits(blk->words, bp + h->x_bits, h->y_bits);
        uint32_t dz = dgf_read_bits(blk->words, bp + h->x_bits + h->y_bits, h->z_bits);
        int32_t qx = h->anchor[0] + (int32_t)dx;
        int32_t qy = h->anchor[1] + (int32_t)dy;
        int32_t qz = h->anchor[2] + (int32_t)dz;
        out->qverts[v][0] = qx;
        out->qverts[v][1] = qy;
        out->qverts[v][2] = qz;
        out->verts[v][0] = ldexpf((float)qx, exp_shift);
        out->verts[v][1] = ldexpf((float)qy, exp_shift);
        out->verts[v][2] = ldexpf((float)qz, exp_shift);
    }

    // Decode slot vertex indices via is_first prefix count + reuse index buffer.
    uint8_t slot_vert[DGF_MAX_SLOTS];
    uint32_t next_new = 0u;
    uint32_t next_reuse = 0u;
    for (uint32_t s = 0u; s < n_slots; ++s) {
        uint32_t is_first = dgf_read_bits(blk->words, is_first_bit0 + s, 1u);
        if (is_first) {
            if (next_new >= h->num_verts) return false;
            slot_vert[s] = (uint8_t)(next_new++);
        } else {
            if (next_reuse >= h->reuse_count) return false;
            uint32_t idx = dgf_read_bits(blk->words, reuse_bit0 + next_reuse * h->index_bits, h->index_bits);
            next_reuse++;
            if (idx >= h->num_verts) return false;
            slot_vert[s] = (uint8_t)idx;
        }
    }
    if (next_new != h->num_verts || next_reuse != h->reuse_count) return false;

    // Reconstruct generalized triangle strip.
    for (uint32_t t = 0u; t < h->num_tris; ++t) {
        uint32_t b = slot_base[t];
        uint8_t v0, v1, v2;
        if (ctrl[t] == DGF_STRIP_RESTART) {
            v0 = slot_vert[b + 0u];
            v1 = slot_vert[b + 1u];
            v2 = slot_vert[b + 2u];
        } else if (ctrl[t] == DGF_STRIP_EDGE1) {
            v0 = out->tris[t - 1u][2];
            v1 = out->tris[t - 1u][1];
            v2 = slot_vert[b];
        } else if (ctrl[t] == DGF_STRIP_EDGE2) {
            v0 = out->tris[t - 1u][0];
            v1 = out->tris[t - 1u][2];
            v2 = slot_vert[b];
        } else { // DGF_STRIP_BACKTRACK
            if (ctrl[t - 1u] == DGF_STRIP_EDGE1) {
                v0 = out->tris[t - 2u][0];
                v1 = out->tris[t - 2u][2];
            } else {
                v0 = out->tris[t - 2u][2];
                v1 = out->tris[t - 2u][1];
            }
            v2 = slot_vert[b];
        }
        out->tris[t][0] = v0;
        out->tris[t][1] = v1;
        out->tris[t][2] = v2;
    }
    return true;
}

// Compute a global power-of-two quantization exponent so all mesh coordinates fit inside signed 24-bit integer grid.
// When precision_bits <= 0, derives grid step from average edge length (~8 steps/edge = 3 sub-edge bits),
// matching DGFBaker sub-edge quantization across arbitrary mesh densities.
static inline uint8_t dgf_choose_exponent_mesh(const DGFMesh *mesh, int precision_bits) {
    float max_abs = 1e-6f;
    for (uint32_t i = 0u; i < mesh->num_verts * 3u; ++i) {
        float a = fabsf(mesh->positions[i]);
        if (a > max_abs) max_abs = a;
    }
    int max_e = 0;
    (void)frexpf(max_abs, &max_e);
    int unbiased;
    if (precision_bits > 0) {
        if (precision_bits < 8) precision_bits = 8;
        if (precision_bits > 22) precision_bits = 22;
        unbiased = max_e - precision_bits;
    } else {
        // Sample up to 4096 triangles to measure mean edge length.
        uint32_t step_t = (mesh->num_tris > 4096u) ? (mesh->num_tris / 4096u) : 1u;
        double edge_sum = 0.0;
        uint32_t edge_cnt = 0u;
        for (uint32_t t = 0u; t < mesh->num_tris; t += step_t) {
            uint32_t i0 = mesh->indices[3u * t + 0u];
            uint32_t i1 = mesh->indices[3u * t + 1u];
            uint32_t i2 = mesh->indices[3u * t + 2u];
            if (i0 >= mesh->num_verts || i1 >= mesh->num_verts || i2 >= mesh->num_verts) continue;
            const float *p0 = &mesh->positions[3u * i0];
            const float *p1 = &mesh->positions[3u * i1];
            const float *p2 = &mesh->positions[3u * i2];
            float dx0 = p1[0] - p0[0], dy0 = p1[1] - p0[1], dz0 = p1[2] - p0[2];
            float dx1 = p2[0] - p1[0], dy1 = p2[1] - p1[1], dz1 = p2[2] - p1[2];
            edge_sum += sqrt((double)dx0 * dx0 + (double)dy0 * dy0 + (double)dz0 * dz0);
            edge_sum += sqrt((double)dx1 * dx1 + (double)dy1 * dy1 + (double)dz1 * dz1);
            edge_cnt += 2u;
        }
        float avg_edge = (edge_cnt > 0u) ? (float)(edge_sum / (double)edge_cnt) : (max_abs * 1e-3f);
        float target_step = avg_edge * 0.20f; // ~5..10 grid steps per edge (sub-edge quantization)
        if (target_step < 1e-7f) target_step = 1e-7f;
        int e_step = 0;
        (void)frexpf(target_step, &e_step);
        unbiased = e_step - 1;
        // Clamp so quantized coordinates stay strictly inside signed 24-bit integer anchor range [-2^23, 2^23-1].
        if (unbiased < max_e - 22) unbiased = max_e - 22;
        if (unbiased > max_e - 8) unbiased = max_e - 8;
    }
    int biased = unbiased + 127;
    if (biased < 1) biased = 1;
    if (biased > 254) biased = 254;
    return (uint8_t)biased;
}

static inline int32_t dgf_quantize_coord(float v, uint8_t exponent) {
    float scaled = ldexpf(v, 127 - (int)exponent);
    long long q = llroundf(scaled);
    if (q < DGF_ANCHOR_MIN) q = DGF_ANCHOR_MIN;
    if (q > DGF_ANCHOR_MAX) q = DGF_ANCHOR_MAX;
    return (int32_t)q;
}

typedef struct {
    int32_t  qverts[DGF_MAX_VERTS][3];
    uint8_t  tris[DGF_MAX_TRIS][3];
    uint8_t  ctrl[DGF_MAX_TRIS];
    uint8_t  num_verts;
    uint8_t  num_tris;
    uint8_t  exponent;
    uint16_t geom_id;
    uint16_t prim_base;
    uint8_t  has_user_data;
    uint32_t user_data;
} DGFBlockInput;

// Encodes a pre-stripified block (1..64 verts, 1..64 tris) into exactly 128 bytes.
// Returns false if bit budget exceeds 1024 bits or offsets exceed 16 bits/axis.
static inline bool dgf_encode_block(const DGFBlockInput *in, DGFBlock *out_blk, DGFBlockBounds *out_bounds) {
    if (!in || !out_blk || in->num_verts == 0u || in->num_verts > DGF_MAX_VERTS ||
        in->num_tris == 0u || in->num_tris > DGF_MAX_TRIS)
        return false;

    int32_t mn[3] = { in->qverts[0][0], in->qverts[0][1], in->qverts[0][2] };
    int32_t mx[3] = { mn[0], mn[1], mn[2] };
    for (uint32_t v = 1u; v < in->num_verts; ++v) {
        for (int a = 0; a < 3; ++a) {
            if (in->qverts[v][a] < mn[a]) mn[a] = in->qverts[v][a];
            if (in->qverts[v][a] > mx[a]) mx[a] = in->qverts[v][a];
        }
    }
    uint32_t span[3];
    uint8_t axis_bits[3];
    for (int a = 0; a < 3; ++a) {
        if (mn[a] < DGF_ANCHOR_MIN || mn[a] > DGF_ANCHOR_MAX) return false;
        int64_t diff = (int64_t)mx[a] - (int64_t)mn[a];
        if (diff < 0 || diff > 65535) return false;
        span[a] = (uint32_t)diff;
        axis_bits[a] = (uint8_t)dgf_bits_needed(span[a]);
    }

    // Build canonical slot sequence & vertex order (first-seen vertex gets sequential local id 0..num_verts-1).
    uint8_t old_to_new[DGF_MAX_VERTS];
    uint8_t new_to_old[DGF_MAX_VERTS];
    memset(old_to_new, 0xff, sizeof(old_to_new));
    uint8_t next_new = 0u;

    uint8_t slot_is_first[DGF_MAX_SLOTS];
    uint8_t reuse_indices[DGF_MAX_SLOTS];
    uint32_t n_slots = 0u;
    uint32_t n_reuse = 0u;
    uint8_t max_reuse_idx = 0u;

    for (uint32_t t = 0u; t < in->num_tris; ++t) {
        uint8_t c = in->ctrl[t];
        if (t == 0u && c != DGF_STRIP_RESTART) return false;
        if (c == DGF_STRIP_BACKTRACK && (t < 2u || in->ctrl[t - 1u] == DGF_STRIP_RESTART || in->ctrl[t - 1u] == DGF_STRIP_BACKTRACK))
            return false;
        uint32_t k_start = (c == DGF_STRIP_RESTART) ? 0u : 2u;
        for (uint32_t k = k_start; k < 3u; ++k) {
            uint8_t ov = in->tris[t][k];
            if (ov >= in->num_verts || n_slots >= DGF_MAX_SLOTS) return false;
            if (old_to_new[ov] == 0xffu) {
                old_to_new[ov] = next_new;
                new_to_old[next_new] = ov;
                slot_is_first[n_slots++] = 1u;
                next_new++;
            } else {
                uint8_t nv = old_to_new[ov];
                slot_is_first[n_slots++] = 0u;
                reuse_indices[n_reuse++] = nv;
                if (nv > max_reuse_idx) max_reuse_idx = nv;
            }
        }
    }
    if (next_new != in->num_verts) return false; // unused vertices in block

    uint8_t index_bits = (n_reuse > 0u) ? (uint8_t)dgf_bits_needed(max_reuse_idx) : 1u;
    if (index_bits > 6u) return false;

    const uint32_t front_bit0 = DGF_HEADER_BITS + (in->has_user_data ? 32u : 0u);
    const uint32_t v_stride = (uint32_t)axis_bits[0] + (uint32_t)axis_bits[1] + (uint32_t)axis_bits[2];
    const uint32_t front_end = front_bit0 + (uint32_t)in->num_verts * v_stride;
    const uint32_t ctrl_bit0 = DGF_BLOCK_BITS - 2u * (uint32_t)in->num_tris;
    const uint32_t is_first_bit0 = ctrl_bit0 - n_slots;
    const uint32_t reuse_bit0 = is_first_bit0 - n_reuse * (uint32_t)index_bits;
    if (front_end > reuse_bit0 || n_slots + n_reuse * (uint32_t)index_bits > ctrl_bit0)
        return false;

    memset(out_blk, 0, sizeof(*out_blk));
    out_blk->words[0] = (DGF_MAGIC & 0xfu) |
                        (((uint32_t)in->exponent & 0xffu) << 4) |
                        (((uint32_t)(in->num_verts - 1u) & 0x3fu) << 12) |
                        (((uint32_t)(in->num_tris - 1u) & 0x3fu) << 18) |
                        (((uint32_t)(axis_bits[0] - 1u) & 0xfu) << 24) |
                        (((uint32_t)(axis_bits[1] - 1u) & 0xfu) << 28);
    out_blk->words[1] = ((uint32_t)(axis_bits[2] - 1u) & 0xfu) |
                        (((uint32_t)(index_bits - 1u) & 0x7u) << 4) |
                        (((uint32_t)(in->has_user_data ? 1u : 0u)) << 7) |
                        (((uint32_t)mn[0] & 0xffffffu) << 8);
    out_blk->words[2] = ((uint32_t)mn[1] & 0xffffffu) |
                        (((uint32_t)in->geom_id & 0xffu) << 24);
    out_blk->words[3] = ((uint32_t)mn[2] & 0xffffffu) |
                        ((((uint32_t)in->geom_id >> 8) & 0xffu) << 24);
    out_blk->words[4] = ((uint32_t)in->prim_base & 0xffffu) |
                        (((uint32_t)n_reuse & 0xffu) << 16) |
                        (1u << 24);
    if (in->has_user_data) out_blk->words[5] = in->user_data;

    // Pack front buffer vertices in canonical first-seen order.
    for (uint32_t nv = 0u; nv < in->num_verts; ++nv) {
        uint8_t ov = new_to_old[nv];
        uint32_t dx = (uint32_t)(in->qverts[ov][0] - mn[0]);
        uint32_t dy = (uint32_t)(in->qverts[ov][1] - mn[1]);
        uint32_t dz = (uint32_t)(in->qverts[ov][2] - mn[2]);
        uint32_t bp = front_bit0 + nv * v_stride;
        dgf_write_bits(out_blk->words, bp, axis_bits[0], dx);
        dgf_write_bits(out_blk->words, bp + axis_bits[0], axis_bits[1], dy);
        dgf_write_bits(out_blk->words, bp + axis_bits[0] + axis_bits[1], axis_bits[2], dz);
    }

    // Pack back buffer: strip control codes, is_first flags, reuse indices.
    for (uint32_t t = 0u; t < in->num_tris; ++t)
        dgf_write_bits(out_blk->words, ctrl_bit0 + 2u * t, 2u, in->ctrl[t]);
    for (uint32_t s = 0u; s < n_slots; ++s)
        dgf_write_bits(out_blk->words, is_first_bit0 + s, 1u, slot_is_first[s]);
    for (uint32_t r = 0u; r < n_reuse; ++r)
        dgf_write_bits(out_blk->words, reuse_bit0 + r * index_bits, index_bits, reuse_indices[r]);

    if (out_bounds) {
        int exp_shift = (int)in->exponent - 127;
        float lo[3] = { ldexpf((float)mn[0], exp_shift), ldexpf((float)mn[1], exp_shift), ldexpf((float)mn[2], exp_shift) };
        float hi[3] = { ldexpf((float)mx[0], exp_shift), ldexpf((float)mx[1], exp_shift), ldexpf((float)mx[2], exp_shift) };
        float c[3] = { 0.5f * (lo[0] + hi[0]), 0.5f * (lo[1] + hi[1]), 0.5f * (lo[2] + hi[2]) };
        float r2 = 0.0f;
        for (uint32_t v = 0u; v < in->num_verts; ++v) {
            float vx = ldexpf((float)in->qverts[v][0], exp_shift) - c[0];
            float vy = ldexpf((float)in->qverts[v][1], exp_shift) - c[1];
            float vz = ldexpf((float)in->qverts[v][2], exp_shift) - c[2];
            float d2 = vx * vx + vy * vy + vz * vz;
            if (d2 > r2) r2 = d2;
        }
        out_bounds->center[0] = c[0];
        out_bounds->center[1] = c[1];
        out_bounds->center[2] = c[2];
        out_bounds->radius = sqrtf(r2);
        out_bounds->cone_axis[0] = 0.0f;
        out_bounds->cone_axis[1] = 1.0f;
        out_bounds->cone_axis[2] = 0.0f;
        out_bounds->cone_cutoff = 1.0f; // conservative (never over-culls double-sided geometry)
    }
    return true;
}

// Fast O(1) bit-budget calculation for greedily growing a block; returns UINT32_MAX if invalid/overflow.
static inline uint32_t dgf_block_total_bits(const DGFBlockInput *in, uint32_t n_slots,
                                            int32_t mn[3], int32_t mx[3]) {
    if (in->num_verts == 0u || in->num_verts > DGF_MAX_VERTS ||
        in->num_tris == 0u || in->num_tris > DGF_MAX_TRIS ||
        n_slots > DGF_MAX_SLOTS)
        return UINT32_MAX;
    uint32_t v_stride = 0u;
    for (int a = 0; a < 3; ++a) {
        int64_t diff = (int64_t)mx[a] - (int64_t)mn[a];
        if (diff < 0 || diff > 65535) return UINT32_MAX;
        v_stride += dgf_bits_needed((uint32_t)diff);
    }
    uint32_t n_reuse = (n_slots > in->num_verts) ? (n_slots - in->num_verts) : 0u;
    uint32_t idx_bits = (n_reuse > 0u) ? dgf_bits_needed((uint32_t)(in->num_verts - 1u)) : 1u;
    if (idx_bits > 6u) return UINT32_MAX;
    uint32_t front = DGF_HEADER_BITS + (in->has_user_data ? 32u : 0u) + (uint32_t)in->num_verts * v_stride;
    uint32_t back = 2u * (uint32_t)in->num_tris + n_slots + n_reuse * idx_bits;
    uint32_t total = front + back;
    return (total <= DGF_BLOCK_BITS) ? total : UINT32_MAX;
}

// Stripify a small set of cluster triangles (<= 64) using RESTART/EDGE1/EDGE2/BACKTRACK into a DGFBlockInput.
static inline bool dgf_stripify_cluster(const uint32_t *cluster_tris, uint32_t count,
                                        const uint32_t *indices, const int32_t *qpos,
                                        uint8_t exponent, uint16_t prim_base,
                                        DGFBlockInput *out_blk, uint32_t *out_slots) {
    memset(out_blk, 0, sizeof(*out_blk));
    out_blk->exponent = exponent;
    out_blk->prim_base = prim_base;

    uint8_t local_used[DGF_MAX_TRIS];
    memset(local_used, 0, sizeof(local_used));
    uint32_t gverts[DGF_MAX_VERTS];
    uint32_t gtris[DGF_MAX_TRIS][3];
    uint32_t n_slots = 0u;

    for (uint32_t emitted = 0u; emitted < count; ++emitted) {
        int pick = -1;
        uint8_t pick_ctrl = DGF_STRIP_RESTART;
        uint32_t pick_g[3] = { 0u, 0u, 0u };

        if (emitted > 0u) {
            uint32_t prev = emitted - 1u;
            uint32_t pa = gtris[prev][0], pb = gtris[prev][1], pc = gtris[prev][2];
            // Search cluster triangles for EDGE1 (pc, pb), EDGE2 (pa, pc), or BACKTRACK off (emitted-2).
            for (uint32_t i = 0u; i < count && pick < 0; ++i) {
                if (local_used[i]) continue;
                uint32_t t = cluster_tris[i];
                uint32_t a = indices[3u * t + 0u], b = indices[3u * t + 1u], c = indices[3u * t + 2u];
                if (a == pc && b == pb) { pick = (int)i; pick_ctrl = DGF_STRIP_EDGE1; pick_g[0] = a; pick_g[1] = b; pick_g[2] = c; }
                else if (b == pc && c == pb) { pick = (int)i; pick_ctrl = DGF_STRIP_EDGE1; pick_g[0] = b; pick_g[1] = c; pick_g[2] = a; }
                else if (c == pc && a == pb) { pick = (int)i; pick_ctrl = DGF_STRIP_EDGE1; pick_g[0] = c; pick_g[1] = a; pick_g[2] = b; }
            }
            for (uint32_t i = 0u; i < count && pick < 0; ++i) {
                if (local_used[i]) continue;
                uint32_t t = cluster_tris[i];
                uint32_t a = indices[3u * t + 0u], b = indices[3u * t + 1u], c = indices[3u * t + 2u];
                if (a == pa && b == pc) { pick = (int)i; pick_ctrl = DGF_STRIP_EDGE2; pick_g[0] = a; pick_g[1] = b; pick_g[2] = c; }
                else if (b == pa && c == pc) { pick = (int)i; pick_ctrl = DGF_STRIP_EDGE2; pick_g[0] = b; pick_g[1] = c; pick_g[2] = a; }
                else if (c == pa && a == pc) { pick = (int)i; pick_ctrl = DGF_STRIP_EDGE2; pick_g[0] = c; pick_g[1] = a; pick_g[2] = b; }
            }
            if (pick < 0 && emitted >= 2u &&
                out_blk->ctrl[prev] != DGF_STRIP_RESTART && out_blk->ctrl[prev] != DGF_STRIP_BACKTRACK) {
                uint32_t pp = emitted - 2u;
                uint32_t e0 = (out_blk->ctrl[prev] == DGF_STRIP_EDGE1) ? gtris[pp][0] : gtris[pp][2];
                uint32_t e1 = (out_blk->ctrl[prev] == DGF_STRIP_EDGE1) ? gtris[pp][2] : gtris[pp][1];
                for (uint32_t i = 0u; i < count && pick < 0; ++i) {
                    if (local_used[i]) continue;
                    uint32_t t = cluster_tris[i];
                    uint32_t a = indices[3u * t + 0u], b = indices[3u * t + 1u], c = indices[3u * t + 2u];
                    if (a == e0 && b == e1) { pick = (int)i; pick_ctrl = DGF_STRIP_BACKTRACK; pick_g[0] = a; pick_g[1] = b; pick_g[2] = c; }
                    else if (b == e0 && c == e1) { pick = (int)i; pick_ctrl = DGF_STRIP_BACKTRACK; pick_g[0] = b; pick_g[1] = c; pick_g[2] = a; }
                    else if (c == e0 && a == e1) { pick = (int)i; pick_ctrl = DGF_STRIP_BACKTRACK; pick_g[0] = c; pick_g[1] = a; pick_g[2] = b; }
                }
            }
        }
        if (pick < 0) {
            for (uint32_t i = 0u; i < count; ++i) {
                if (!local_used[i]) {
                    pick = (int)i;
                    uint32_t t = cluster_tris[i];
                    pick_ctrl = DGF_STRIP_RESTART;
                    pick_g[0] = indices[3u * t + 0u];
                    pick_g[1] = indices[3u * t + 1u];
                    pick_g[2] = indices[3u * t + 2u];
                    break;
                }
            }
        }
        if (pick < 0) return false;
        local_used[pick] = 1u;

        uint8_t lv[3];
        for (int k = 0; k < 3; ++k) {
            int found = -1;
            for (uint32_t v = 0u; v < out_blk->num_verts; ++v) {
                if (gverts[v] == pick_g[k]) { found = (int)v; break; }
            }
            if (found < 0) {
                if (out_blk->num_verts >= DGF_MAX_VERTS) return false;
                found = (int)out_blk->num_verts;
                gverts[out_blk->num_verts] = pick_g[k];
                out_blk->qverts[out_blk->num_verts][0] = qpos[3u * pick_g[k] + 0u];
                out_blk->qverts[out_blk->num_verts][1] = qpos[3u * pick_g[k] + 1u];
                out_blk->qverts[out_blk->num_verts][2] = qpos[3u * pick_g[k] + 2u];
                out_blk->num_verts++;
            }
            lv[k] = (uint8_t)found;
        }
        out_blk->tris[emitted][0] = lv[0];
        out_blk->tris[emitted][1] = lv[1];
        out_blk->tris[emitted][2] = lv[2];
        out_blk->ctrl[emitted] = pick_ctrl;
        gtris[emitted][0] = pick_g[0];
        gtris[emitted][1] = pick_g[1];
        gtris[emitted][2] = pick_g[2];
        out_blk->num_tris++;
        n_slots += (pick_ctrl == DGF_STRIP_RESTART) ? 3u : 1u;
    }
    *out_slots = n_slots;
    return true;
}

// Encodes an arbitrary indexed triangle mesh into watertight 128-byte DGF blocks using
// 2D-compact vertex-sharing clustering followed by generalized triangle stripification.
// Pass precision_bits <= 0 to auto-select sub-edge grid precision from mesh density.
static inline bool dgf_encode_mesh(const DGFMesh *mesh, int precision_bits, DGFEncodedMesh *out) {
    if (!mesh || !out || mesh->num_verts == 0u || mesh->num_tris == 0u || !mesh->positions || !mesh->indices)
        return false;
    memset(out, 0, sizeof(*out));

    const uint32_t nv = mesh->num_verts;
    const uint32_t nt = mesh->num_tris;
    out->exponent = dgf_choose_exponent_mesh(mesh, precision_bits);

    int32_t *qpos = (int32_t *)malloc((size_t)nv * 3u * sizeof(int32_t));
    uint32_t *v_off = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    uint32_t *v_tris = (uint32_t *)malloc((size_t)nt * 3u * sizeof(uint32_t));
    uint8_t *used = (uint8_t *)calloc(nt, 1u);
    int32_t *v_local = (int32_t *)malloc((size_t)nv * sizeof(int32_t));
    if (!qpos || !v_off || !v_tris || !used || !v_local) {
        free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
        return false;
    }

    for (uint32_t i = 0u; i < nv; ++i) {
        qpos[3u * i + 0u] = dgf_quantize_coord(mesh->positions[3u * i + 0u], out->exponent);
        qpos[3u * i + 1u] = dgf_quantize_coord(mesh->positions[3u * i + 1u], out->exponent);
        qpos[3u * i + 2u] = dgf_quantize_coord(mesh->positions[3u * i + 2u], out->exponent);
        v_local[i] = -1;
    }
    for (uint32_t t = 0u; t < nt; ++t) {
        for (int k = 0; k < 3; ++k) {
            uint32_t vi = mesh->indices[3u * t + (uint32_t)k];
            if (vi >= nv) {
                free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
                return false;
            }
            v_off[vi + 1u]++;
        }
    }
    for (uint32_t i = 0u; i < nv; ++i) v_off[i + 1u] += v_off[i];
    uint32_t *v_cur = (uint32_t *)malloc((size_t)nv * sizeof(uint32_t));
    if (!v_cur) {
        free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
        return false;
    }
    memcpy(v_cur, v_off, (size_t)nv * sizeof(uint32_t));
    for (uint32_t t = 0u; t < nt; ++t) {
        for (int k = 0; k < 3; ++k) {
            uint32_t vi = mesh->indices[3u * t + (uint32_t)k];
            v_tris[v_cur[vi]++] = t;
        }
    }
    free(v_cur);

    uint32_t cap = (nt / 32u) + 16u;
    out->blocks = (DGFBlock *)malloc((size_t)cap * sizeof(DGFBlock));
    out->bounds = (DGFBlockBounds *)malloc((size_t)cap * sizeof(DGFBlockBounds));
    if (!out->blocks || !out->bounds) {
        free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
        dgf_encoded_free(out);
        return false;
    }

    uint32_t seed_cursor = 0u;
    uint32_t prim_accum = 0u;
    uint32_t touched_gverts[DGF_MAX_VERTS];
    uint32_t cluster_tris[DGF_MAX_TRIS];

    while (seed_cursor < nt) {
        while (seed_cursor < nt && used[seed_cursor]) seed_cursor++;
        if (seed_cursor >= nt) break;

        uint32_t n_touched = 0u;
        uint32_t n_cluster = 0u;
        int32_t blk_mn[3] = { DGF_ANCHOR_MAX, DGF_ANCHOR_MAX, DGF_ANCHOR_MAX };
        int32_t blk_mx[3] = { DGF_ANCHOR_MIN, DGF_ANCHOR_MIN, DGF_ANCHOR_MIN };
        int64_t sum_q[3] = { 0, 0, 0 };

        // Seed cluster with seed_cursor triangle.
        uint32_t t0 = seed_cursor;
        cluster_tris[n_cluster++] = t0;
        used[t0] = 1u;
        for (int k = 0; k < 3; ++k) {
            uint32_t gv = mesh->indices[3u * t0 + (uint32_t)k];
            if (v_local[gv] < 0) {
                v_local[gv] = (int32_t)n_touched;
                touched_gverts[n_touched++] = gv;
                for (int a = 0; a < 3; ++a) {
                    int32_t q = qpos[3u * gv + (uint32_t)a];
                    if (q < blk_mn[a]) blk_mn[a] = q;
                    if (q > blk_mx[a]) blk_mx[a] = q;
                    sum_q[a] += q;
                }
            }
        }

        // Grow spatially compact 2D cluster by picking adjacent triangle minimizing (new_verts, AABB bits, distance to centroid).
        while (n_cluster < DGF_MAX_TRIS) {
            int best_t = -1;
            int64_t best_score = INT64_MAX;
            int32_t cx = (int32_t)(sum_q[0] / (int64_t)n_touched);
            int32_t cy = (int32_t)(sum_q[1] / (int64_t)n_touched);
            int32_t cz = (int32_t)(sum_q[2] / (int64_t)n_touched);

            for (uint32_t vi = 0u; vi < n_touched; ++vi) {
                uint32_t gv = touched_gverts[vi];
                for (uint32_t k = v_off[gv]; k < v_off[gv + 1u]; ++k) {
                    uint32_t t = v_tris[k];
                    if (used[t]) continue;
                    uint32_t g[3] = {
                        mesh->indices[3u * t + 0u],
                        mesh->indices[3u * t + 1u],
                        mesh->indices[3u * t + 2u]
                    };
                    uint32_t add_v = 0u;
                    int32_t nmn[3] = { blk_mn[0], blk_mn[1], blk_mn[2] };
                    int32_t nmx[3] = { blk_mx[0], blk_mx[1], blk_mx[2] };
                    int64_t dist2 = 0;
                    for (int j = 0; j < 3; ++j) {
                        uint32_t v = g[j];
                        int64_t dx = (int64_t)qpos[3u * v + 0u] - cx;
                        int64_t dy = (int64_t)qpos[3u * v + 1u] - cy;
                        int64_t dz = (int64_t)qpos[3u * v + 2u] - cz;
                        dist2 += dx * dx + dy * dy + dz * dz;
                        if (v_local[v] < 0) {
                            bool dup = false;
                            for (int p = 0; p < j; ++p) if (g[p] == v) dup = true;
                            if (!dup) {
                                add_v++;
                                for (int a = 0; a < 3; ++a) {
                                    int32_t q = qpos[3u * v + (uint32_t)a];
                                    if (q < nmn[a]) nmn[a] = q;
                                    if (q > nmx[a]) nmx[a] = q;
                                }
                            }
                        }
                    }
                    if (n_touched + add_v > DGF_MAX_VERTS) continue;
                    uint32_t stride = 0u;
                    bool span_ok = true;
                    for (int a = 0; a < 3; ++a) {
                        int64_t diff = (int64_t)nmx[a] - (int64_t)nmn[a];
                        if (diff < 0 || diff > 65535) { span_ok = false; break; }
                        stride += dgf_bits_needed((uint32_t)diff);
                    }
                    if (!span_ok) continue;
                    // Conservative fast upper check before picking: front + min_back <= 1024
                    uint32_t est_front = DGF_HEADER_BITS + (n_touched + add_v) * stride;
                    uint32_t est_back = 3u * (n_cluster + 1u) + 6u;
                    if (est_front + est_back > DGF_BLOCK_BITS) continue;

                    // Prioritize 0-new-vertex closures, then minimal front bit cost, then closest to centroid.
                    int64_t sc = ((int64_t)add_v << 46) + ((int64_t)est_front << 34) + (dist2 >> 2);
                    if (sc < best_score) {
                        best_score = sc;
                        best_t = (int)t;
                    }
                }
            }
            if (best_t < 0) break;

            // Trial-append triangle and verify exact stripified block fits in 128 bytes.
            cluster_tris[n_cluster] = (uint32_t)best_t;
            DGFBlockInput trial;
            uint32_t trial_slots = 0u;
            if (!dgf_stripify_cluster(cluster_tris, n_cluster + 1u, mesh->indices, qpos,
                                      out->exponent, (uint16_t)(prim_accum & 0xffffu), &trial, &trial_slots))
                break;
            int32_t tmn[3] = { trial.qverts[0][0], trial.qverts[0][1], trial.qverts[0][2] };
            int32_t tmx[3] = { tmn[0], tmn[1], tmn[2] };
            for (uint32_t v = 1u; v < trial.num_verts; ++v) {
                for (int a = 0; a < 3; ++a) {
                    if (trial.qverts[v][a] < tmn[a]) tmn[a] = trial.qverts[v][a];
                    if (trial.qverts[v][a] > tmx[a]) tmx[a] = trial.qverts[v][a];
                }
            }
            if (dgf_block_total_bits(&trial, trial_slots, tmn, tmx) == UINT32_MAX)
                break;

            n_cluster++;
            used[best_t] = 1u;
            for (int k = 0; k < 3; ++k) {
                uint32_t gv = mesh->indices[3u * (uint32_t)best_t + (uint32_t)k];
                if (v_local[gv] < 0) {
                    v_local[gv] = (int32_t)n_touched;
                    touched_gverts[n_touched++] = gv;
                    for (int a = 0; a < 3; ++a) {
                        int32_t q = qpos[3u * gv + (uint32_t)a];
                        if (q < blk_mn[a]) blk_mn[a] = q;
                        if (q > blk_mx[a]) blk_mx[a] = q;
                        sum_q[a] += q;
                    }
                }
            }
        }

        DGFBlockInput blk;
        uint32_t n_slots = 0u;
        if (!dgf_stripify_cluster(cluster_tris, n_cluster, mesh->indices, qpos,
                                  out->exponent, (uint16_t)(prim_accum & 0xffffu), &blk, &n_slots)) {
            free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
            dgf_encoded_free(out);
            return false;
        }

        if (out->num_blocks == cap) {
            cap *= 2u;
            DGFBlock *nb = (DGFBlock *)realloc(out->blocks, (size_t)cap * sizeof(DGFBlock));
            DGFBlockBounds *nbnd = (DGFBlockBounds *)realloc(out->bounds, (size_t)cap * sizeof(DGFBlockBounds));
            if (!nb || !nbnd) {
                free(nb ? nb : out->blocks);
                free(nbnd ? nbnd : out->bounds);
                out->blocks = NULL; out->bounds = NULL;
                free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
                return false;
            }
            out->blocks = nb;
            out->bounds = nbnd;
        }
        if (!dgf_encode_block(&blk, &out->blocks[out->num_blocks], &out->bounds[out->num_blocks])) {
            free(qpos); free(v_off); free(v_tris); free(used); free(v_local);
            dgf_encoded_free(out);
            return false;
        }
        out->num_blocks++;
        out->total_verts += blk.num_verts;
        out->total_tris += blk.num_tris;
        prim_accum += blk.num_tris;

        for (uint32_t i = 0u; i < n_touched; ++i)
            v_local[touched_gverts[i]] = -1;
    }

    free(qpos);
    free(v_off);
    free(v_tris);
    free(used);
    free(v_local);
    return true;
}

// Deterministic procedural displaced torus/terrain generator (target_tris rounded to 2 * grid_u * grid_v).
static inline bool dgf_generate_displaced_torus(uint32_t target_tris, DGFMesh *out) {
    if (!out || target_tris < 8u) return false;
    uint32_t quads = target_tris / 2u;
    uint32_t nu = (uint32_t)sqrtf((float)quads * 2.0f);
    if (nu < 4u) nu = 4u;
    uint32_t nv = (quads + nu - 1u) / nu;
    if (nv < 4u) nv = 4u;

    const uint32_t num_verts = nu * nv;
    const uint32_t num_tris = 2u * nu * nv;
    out->positions = (float *)malloc((size_t)num_verts * 3u * sizeof(float));
    out->indices = (uint32_t *)malloc((size_t)num_tris * 3u * sizeof(uint32_t));
    if (!out->positions || !out->indices) {
        dgf_mesh_free(out);
        return false;
    }
    out->num_verts = num_verts;
    out->num_tris = num_tris;

    const float two_pi = 6.28318530717958647692f;
    for (uint32_t j = 0u; j < nv; ++j) {
        float v = (float)j / (float)nv * two_pi;
        float cv = cosf(v), sv = sinf(v);
        for (uint32_t i = 0u; i < nu; ++i) {
            float u = (float)i / (float)nu * two_pi;
            float cu = cosf(u), su = sinf(u);
            // Multi-frequency deterministic surface displacement
            float disp = 0.08f * sinf(5.0f * u + 3.0f * v) + 0.03f * cosf(11.0f * u - 7.0f * v);
            float R = 1.0f;
            float r = 0.38f + disp;
            uint32_t idx = j * nu + i;
            out->positions[3u * idx + 0u] = (R + r * cv) * cu;
            out->positions[3u * idx + 1u] = r * sv;
            out->positions[3u * idx + 2u] = (R + r * cv) * su;
        }
    }
    uint32_t t = 0u;
    for (uint32_t j = 0u; j < nv; ++j) {
        uint32_t j1 = (j + 1u) % nv;
        for (uint32_t i = 0u; i < nu; ++i) {
            uint32_t i1 = (i + 1u) % nu;
            uint32_t a = j * nu + i;
            uint32_t b = j * nu + i1;
            uint32_t c = j1 * nu + i1;
            uint32_t d = j1 * nu + i;
            out->indices[3u * t + 0u] = a;
            out->indices[3u * t + 1u] = b;
            out->indices[3u * t + 2u] = c;
            t++;
            out->indices[3u * t + 0u] = a;
            out->indices[3u * t + 1u] = c;
            out->indices[3u * t + 2u] = d;
            t++;
        }
    }
    return true;
}

// Minimal Wavefront .obj loader (supports v and f with positive or negative indices, fan-triangulates quads/ngons).
static inline bool dgf_load_obj(const char *path, DGFMesh *out) {
    if (!path || !out) return false;
    memset(out, 0, sizeof(*out));
    FILE *f = fopen(path, "r");
    if (!f) return false;

    uint32_t vcap = 1024u, tcap = 2048u;
    out->positions = (float *)malloc((size_t)vcap * 3u * sizeof(float));
    out->indices = (uint32_t *)malloc((size_t)tcap * 3u * sizeof(uint32_t));
    if (!out->positions || !out->indices) {
        fclose(f);
        dgf_mesh_free(out);
        return false;
    }

    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == 'v' && isspace((unsigned char)line[1])) {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            if (sscanf(line + 2, "%f %f %f", &x, &y, &z) == 3) {
                if (out->num_verts == vcap) {
                    vcap *= 2u;
                    float *np = (float *)realloc(out->positions, (size_t)vcap * 3u * sizeof(float));
                    if (!np) { fclose(f); dgf_mesh_free(out); return false; }
                    out->positions = np;
                }
                out->positions[3u * out->num_verts + 0u] = x;
                out->positions[3u * out->num_verts + 1u] = y;
                out->positions[3u * out->num_verts + 2u] = z;
                out->num_verts++;
            }
        } else if (line[0] == 'f' && isspace((unsigned char)line[1])) {
            uint32_t fv[64];
            uint32_t nf = 0u;
            char *p = line + 2;
            while (*p && nf < 64u) {
                while (*p && isspace((unsigned char)*p)) p++;
                if (!*p || *p == '#') break;
                char *end = NULL;
                long idx = strtol(p, &end, 10);
                if (end == p) break;
                if (idx < 0) idx = (long)out->num_verts + idx;
                else idx -= 1;
                if (idx >= 0 && (uint32_t)idx < out->num_verts)
                    fv[nf++] = (uint32_t)idx;
                while (*p && !isspace((unsigned char)*p)) p++;
            }
            for (uint32_t k = 1u; k + 1u < nf; ++k) {
                if (out->num_tris == tcap) {
                    tcap *= 2u;
                    uint32_t *ni = (uint32_t *)realloc(out->indices, (size_t)tcap * 3u * sizeof(uint32_t));
                    if (!ni) { fclose(f); dgf_mesh_free(out); return false; }
                    out->indices = ni;
                }
                out->indices[3u * out->num_tris + 0u] = fv[0];
                out->indices[3u * out->num_tris + 1u] = fv[k];
                out->indices[3u * out->num_tris + 2u] = fv[k + 1u];
                out->num_tris++;
            }
        }
    }
    fclose(f);
    if (out->num_verts == 0u || out->num_tris == 0u) {
        dgf_mesh_free(out);
        return false;
    }
    return true;
}

#endif
