/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Pure MES 12.1 User-Mode Queue (UMQ) exclusive BAR2 doorbell page allocator
 * and validator.
 *
 * Hardware security invariant (NBIF 6.3.1):
 *   - BAR2 Page 0 ([0x0000..0x0FFF]) holds ALL kernel doorbells (KIQ/MEC/MES/
 *     GFX/SDMA0/IH/VCN) and MUST NEVER be mapped into userspace.
 *   - Per-session exclusive 4 KiB BAR2 doorbell pages begin at pageIdx = 1 + slot
 *     (byte offset = pageIdx * 0x1000, dword offset = pageIdx * 0x400), routed
 *     by NBIF 6.3.1 GC/MES wildcard S2A Entry 0/3 (RANGE_SIZE = 0).
 */
#ifndef GARNET_MES_UMQ_PURE_H
#define GARNET_MES_UMQ_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../GarnetNativeABI.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_UMQ_MAX_SLOTS         64u
#define GARNET_UMQ_PAGE_BYTES        4096u
#define GARNET_UMQ_PAGE_DWORDS       1024u /* 0x400 dwords per 4 KiB BAR2 page */
#define GARNET_UMQ_MIN_PAGE_IDX      1u    /* Page 0 is strictly kernel-private! */
#define GARNET_UMQ_MIN_RING_BYTES    (16u * 1024u)
#define GARNET_UMQ_MAX_RING_BYTES    (256u * 1024u)
#define GARNET_UMQ_USER_VA_MAX       0x0000800000000000ull
#define GARNET_UMQ_SLOT_NONE         0xFFFFFFFFu

enum {
    GARNET_UMQ_OK            = 0u,
    GARNET_UMQ_ERR_NO_MEMORY = 0xe00002bdu,
    GARNET_UMQ_ERR_NO_RES    = 0xe00002beu,
    GARNET_UMQ_ERR_BAD_ARG   = 0xe00002c2u,
    GARNET_UMQ_ERR_UNSUPP    = 0xe00002c7u,
    GARNET_UMQ_ERR_BUSY      = 0xe00002d5u,
    GARNET_UMQ_ERR_NOT_READY = 0xe00002d8u,
    GARNET_UMQ_ERR_NOT_PERM  = 0xe00002e2u,
    GARNET_UMQ_ERR_ABORTED   = 0xe00002ebu,
    GARNET_UMQ_ERR_NOT_FOUND = 0xe00002f0u,
};

static inline bool garnet_umq_is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static inline uint32_t garnet_umq_max_pages_for_bar2(uint64_t bar2_size) {
    if (bar2_size < 2ull * GARNET_UMQ_PAGE_BYTES) return 0u;
    const uint64_t usable = (bar2_size / GARNET_UMQ_PAGE_BYTES) - 1ull;
    return (usable > GARNET_UMQ_MAX_SLOTS) ? GARNET_UMQ_MAX_SLOTS : (uint32_t)usable;
}

/*
 * Computes the exclusive 4 KiB BAR2 page for `session_slot` (0..63).
 * Page 0 is strictly forbidden; slot s always receives pageIdx = 1 + s.
 */
static inline bool garnet_umq_page_for_slot(uint32_t session_slot,
                                            uint64_t bar2_size,
                                            uint32_t *out_page_idx,
                                            uint64_t *out_byte_off,
                                            uint32_t *out_dword_off) {
    if (session_slot >= GARNET_UMQ_MAX_SLOTS) return false;
    const uint32_t page_idx = GARNET_UMQ_MIN_PAGE_IDX + session_slot;
    const uint64_t byte_off = (uint64_t)page_idx * GARNET_UMQ_PAGE_BYTES;
    if (byte_off < GARNET_UMQ_PAGE_BYTES) return false;
    if (byte_off > bar2_size || GARNET_UMQ_PAGE_BYTES > bar2_size - byte_off) return false;
    if (out_page_idx)  *out_page_idx  = page_idx;
    if (out_byte_off)  *out_byte_off  = byte_off;
    if (out_dword_off) *out_dword_off = page_idx * GARNET_UMQ_PAGE_DWORDS;
    return true;
}

/*
 * Strict BAR2 subrange guard for clientMemoryForType(RDNA4N_MEM_UMQ_DOORBELL_PAGE):
 * refuses Page 0, non-page-aligned offsets, lengths != 4096, and out-of-bounds offsets.
 */
static inline bool garnet_umq_bar2_subrange_safe(uint64_t byte_off,
                                                 uint64_t len,
                                                 uint64_t bar2_size) {
    if (len != GARNET_UMQ_PAGE_BYTES) return false;
    if (byte_off < GARNET_UMQ_PAGE_BYTES) return false; /* Page 0 strictly forbidden */
    if ((byte_off & (GARNET_UMQ_PAGE_BYTES - 1ull)) != 0ull) return false;
    if (byte_off > bar2_size || len > bar2_size - byte_off) return false;
    return true;
}

static inline bool garnet_umq_va_ok(uint64_t va, uint64_t align, uint64_t bytes) {
    if (va == 0ull || bytes == 0ull) return false;
    if ((va & (align - 1ull)) != 0ull) return false;
    if (va >= GARNET_UMQ_USER_VA_MAX || bytes > GARNET_UMQ_USER_VA_MAX - va) return false;
    return true;
}

static inline uint32_t garnet_umq_validate_create(const struct rdna4n_umq_create_in *in) {
    if (!in) return GARNET_UMQ_ERR_BAD_ARG;
    if (in->abi != GARNET_NATIVE_ABI_VERSION) return GARNET_UMQ_ERR_UNSUPP;
    if (in->flags != 0u || in->reserved != 0ull) return GARNET_UMQ_ERR_BAD_ARG;
    if (in->queue_type != RDNA4N_UMQ_TYPE_GFX && in->queue_type != RDNA4N_UMQ_TYPE_COMPUTE) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (!garnet_umq_is_pow2_u32(in->ring_size_bytes) ||
        in->ring_size_bytes < GARNET_UMQ_MIN_RING_BYTES ||
        in->ring_size_bytes > GARNET_UMQ_MAX_RING_BYTES) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (!garnet_umq_va_ok(in->ring_gpu_va, GARNET_UMQ_PAGE_BYTES, in->ring_size_bytes)) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (!garnet_umq_va_ok(in->rptr_gpu_va, 8ull, 8ull) ||
        !garnet_umq_va_ok(in->wptr_gpu_va, 8ull, 8ull)) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    if (in->eop_gpu_va != 0ull &&
        !garnet_umq_va_ok(in->eop_gpu_va, GARNET_UMQ_PAGE_BYTES, GARNET_UMQ_PAGE_BYTES)) {
        return GARNET_UMQ_ERR_BAD_ARG;
    }
    return GARNET_UMQ_OK;
}

struct GarnetUmqEntry {
    bool     active;
    bool     hw_mapped;
    uint32_t queue_id;
    uint32_t session_slot;
    uint32_t queue_type;
    uint32_t page_idx;
    uint32_t doorbell_dword_offset;
    uint32_t ring_size_bytes;
    uint64_t session_token;
    uint64_t doorbell_byte_offset;
    uint64_t ring_gpu_va;
    uint64_t rptr_gpu_va;
    uint64_t wptr_gpu_va;
    uint64_t eop_gpu_va;
    uint64_t mqd_gpu_va;
    uint64_t proc_ctx_gpu_va;
    uint64_t gang_ctx_gpu_va;
};

struct GarnetUmqTable {
    uint64_t              bar2_size;
    uint32_t              max_pages;
    uint32_t              active_count;
    uint32_t              next_queue_id;
    bool                  quarantined;
    bool                  s3_quiesced;
    struct GarnetUmqEntry slots[GARNET_UMQ_MAX_SLOTS];
};

static inline void garnet_umq_table_init(struct GarnetUmqTable *t, uint64_t bar2_size) {
    if (!t) return;
    uint8_t *raw = (uint8_t *)t;
    for (size_t i = 0u; i < sizeof(*t); ++i) raw[i] = 0u;
    t->bar2_size     = bar2_size;
    t->max_pages     = garnet_umq_max_pages_for_bar2(bar2_size);
    t->next_queue_id = 1u;
}

static inline uint32_t garnet_umq_find_by_session(const struct GarnetUmqTable *t,
                                                  uint64_t session_token) {
    if (!t || session_token == 0ull) return GARNET_UMQ_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        if (t->slots[i].active && t->slots[i].session_token == session_token) return i;
    }
    return GARNET_UMQ_SLOT_NONE;
}

static inline uint32_t garnet_umq_find_by_id(const struct GarnetUmqTable *t,
                                             uint64_t session_token,
                                             uint32_t queue_id) {
    if (!t || session_token == 0ull || queue_id == 0u) return GARNET_UMQ_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        if (t->slots[i].active &&
            t->slots[i].session_token == session_token &&
            t->slots[i].queue_id == queue_id) {
            return i;
        }
    }
    return GARNET_UMQ_SLOT_NONE;
}

/*
 * Reserves exclusive slot `session_slot` (BAR2 page `1 + session_slot`) for `session_token`.
 * Fails closed if BAR2 has insufficient pages, session already owns a queue, or page overlaps.
 */
static inline uint32_t garnet_umq_reserve(struct GarnetUmqTable *t,
                                          uint32_t session_slot,
                                          uint64_t session_token,
                                          const struct rdna4n_umq_create_in *in,
                                          uint32_t *out_slot) {
    if (!t || !in || session_token == 0ull) return GARNET_UMQ_ERR_BAD_ARG;
    if (t->quarantined) return GARNET_UMQ_ERR_ABORTED;
    if (t->s3_quiesced) return GARNET_UMQ_ERR_NOT_READY;
    const uint32_t vrc = garnet_umq_validate_create(in);
    if (vrc != GARNET_UMQ_OK) return vrc;
    if (session_slot >= GARNET_UMQ_MAX_SLOTS) return GARNET_UMQ_ERR_BAD_ARG;
    if (garnet_umq_find_by_session(t, session_token) != GARNET_UMQ_SLOT_NONE) {
        return GARNET_UMQ_ERR_BUSY;
    }
    if (t->slots[session_slot].active) return GARNET_UMQ_ERR_BUSY;

    uint32_t page_idx = 0u, dw_off = 0u;
    uint64_t byte_off = 0ull;
    if (!garnet_umq_page_for_slot(session_slot, t->bar2_size, &page_idx, &byte_off, &dw_off)) {
        return GARNET_UMQ_ERR_NO_RES;
    }
    if (!garnet_umq_bar2_subrange_safe(byte_off, GARNET_UMQ_PAGE_BYTES, t->bar2_size)) {
        return GARNET_UMQ_ERR_NOT_PERM;
    }

    /* Defensive check: ensure no other active slot holds this page index. */
    for (uint32_t i = 0u; i < GARNET_UMQ_MAX_SLOTS; ++i) {
        if (t->slots[i].active && t->slots[i].page_idx == page_idx) {
            return GARNET_UMQ_ERR_BUSY;
        }
    }

    uint32_t qid = t->next_queue_id++;
    if (qid == 0u) qid = t->next_queue_id++;

    struct GarnetUmqEntry *e = &t->slots[session_slot];
    e->active                = true;
    e->hw_mapped             = false;
    e->queue_id              = qid;
    e->session_slot          = session_slot;
    e->queue_type            = in->queue_type;
    e->page_idx              = page_idx;
    e->doorbell_dword_offset = dw_off;
    e->ring_size_bytes       = in->ring_size_bytes;
    e->session_token         = session_token;
    e->doorbell_byte_offset  = byte_off;
    e->ring_gpu_va           = in->ring_gpu_va;
    e->rptr_gpu_va           = in->rptr_gpu_va;
    e->wptr_gpu_va           = in->wptr_gpu_va;
    e->eop_gpu_va            = in->eop_gpu_va;
    e->mqd_gpu_va            = 0ull;
    e->proc_ctx_gpu_va       = 0ull;
    e->gang_ctx_gpu_va       = 0ull;
    t->active_count++;
    if (out_slot) *out_slot = session_slot;
    return GARNET_UMQ_OK;
}

static inline void garnet_umq_release_slot(struct GarnetUmqTable *t, uint32_t slot) {
    if (!t || slot >= GARNET_UMQ_MAX_SLOTS || !t->slots[slot].active) return;
    struct GarnetUmqEntry *e = &t->slots[slot];
    uint8_t *raw = (uint8_t *)e;
    for (size_t i = 0u; i < sizeof(*e); ++i) raw[i] = 0u;
    if (t->active_count > 0u) t->active_count--;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_MES_UMQ_PURE_H */
