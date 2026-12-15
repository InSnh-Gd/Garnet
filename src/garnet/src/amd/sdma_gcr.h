/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */
/* Pure helpers for RDNA 4 SDMA_OP_GCR_REQ (5-dword GL2/GL1/GL0 cache rinse). */

#ifndef RDNA4_SDMA_GCR_H
#define RDNA4_SDMA_GCR_H

#include <stdint.h>

#define RDNA4_SDMA_OP_GCR_REQ               17u
#define RDNA4_SDMA_GCR_REQ_DWORDS           5u
#define RDNA4_SDMA_TILED_SUB_WINDOW_DWORDS  14u
#define RDNA4_SDMA_LINEAR_COPY_DWORDS       8u
#define RDNA4_SDMA_FENCE_DWORDS             4u

/* GCR control flags (amdgpu_sdma.h / gc_12_0_0_sh_mask.h):
 * GL2_WB | GL2_INV | GL2_US | GL1_INV | GLV_INV | GLK_INV | GLI_INV = 0xC3A1.
 */
#define SDMA_GCR_GLI_INV    (1u << 0)
#define SDMA_GCR_GLK_INV    (1u << 5)
#define SDMA_GCR_GLV_INV    (1u << 7)
#define SDMA_GCR_GL1_INV    (1u << 8)
#define SDMA_GCR_GL2_US     (1u << 9)
#define SDMA_GCR_GL2_INV    (1u << 14)
#define SDMA_GCR_GL2_WB     (1u << 15)

#define RDNA4_SDMA_GCR_CNTL \
    (SDMA_GCR_GL2_WB | SDMA_GCR_GL2_INV | SDMA_GCR_GL2_US | \
     SDMA_GCR_GL1_INV | SDMA_GCR_GLV_INV | SDMA_GCR_GLK_INV | SDMA_GCR_GLI_INV)

#define RDNA4_SCANOUT_MODE_MASK  0x7Fu
#define RDNA4_SCANOUT_GCR_FLAG   0x80u

enum {
    kRDNA4GcrSrcOk      = 0u,
    kRDNA4GcrSrcAlign   = 1u,
    kRDNA4GcrSrcRange   = 2u,
    kRDNA4GcrSrcOverlap = 3u,
};

static inline uint32_t rdna4_sdma_gcr_req(uint32_t *pkt) {
    if (!pkt) return 0u;
    pkt[0] = RDNA4_SDMA_OP_GCR_REQ;
    pkt[1] = 0u;
    pkt[2] = (RDNA4_SDMA_GCR_CNTL & 0xFFFFu) << 16;
    pkt[3] = (RDNA4_SDMA_GCR_CNTL >> 16) & 0x7u;
    pkt[4] = 0u;
    return RDNA4_SDMA_GCR_REQ_DWORDS;
}

static inline uint64_t rdna4_scanout7_scalar(uint64_t vramOff, int gcr) {
    return (vramOff & ~0xFFFull) | 7ull | (gcr ? static_cast<uint64_t>(RDNA4_SCANOUT_GCR_FLAG) : 0ull);
}

static inline uint64_t rdna4_scanout7_off(uint64_t scalar) {
    return scalar & ~0xFFFull;
}

static inline uint32_t rdna4_scanout7_gcr(uint64_t scalar) {
    return (scalar & RDNA4_SCANOUT_GCR_FLAG) ? 1u : 0u;
}

static inline uint32_t rdna4_gcr_src_reason(uint64_t off, uint64_t bytes, uint64_t vramBytes,
                                            uint64_t poolABase, uint64_t poolASize,
                                            uint64_t poolHiBase, uint64_t poolHiSize) {
    if (bytes == 0ull) return kRDNA4GcrSrcRange;
    if ((off & 0xFFFull) != 0ull) return kRDNA4GcrSrcAlign;
    if (off > vramBytes || bytes > vramBytes - off) return kRDNA4GcrSrcRange;
    const uint64_t end = off + bytes;
    if (poolASize > 0ull && poolABase <= UINT64_MAX - poolASize) {
        if (off < poolABase + poolASize && poolABase < end) return kRDNA4GcrSrcOverlap;
    }
    if (poolHiSize > 0ull && poolHiBase <= UINT64_MAX - poolHiSize) {
        if (off < poolHiBase + poolHiSize && poolHiBase < end) return kRDNA4GcrSrcOverlap;
    }
    return kRDNA4GcrSrcOk;
}

static inline uint32_t rdna4_sdma_tiled_copy_dwords(int withGcr) {
    return RDNA4_SDMA_TILED_SUB_WINDOW_DWORDS + RDNA4_SDMA_FENCE_DWORDS +
           (withGcr ? RDNA4_SDMA_GCR_REQ_DWORDS : 0u);
}

static inline uint32_t rdna4_sdma_linear_copy_dwords(int withGcr) {
    return RDNA4_SDMA_LINEAR_COPY_DWORDS + RDNA4_SDMA_FENCE_DWORDS +
           (withGcr ? RDNA4_SDMA_GCR_REQ_DWORDS : 0u);
}

static inline uint32_t rdna4_sdma_linear_batch_max_ops(uint32_t ringSizeDwords) {
    return (ringSizeDwords >= 128u)
               ? ((ringSizeDwords / 2u -
                   (RDNA4_SDMA_GCR_REQ_DWORDS + RDNA4_SDMA_FENCE_DWORDS)) /
                  RDNA4_SDMA_LINEAR_COPY_DWORDS)
               : 1u;
}

#endif /* RDNA4_SDMA_GCR_H */
