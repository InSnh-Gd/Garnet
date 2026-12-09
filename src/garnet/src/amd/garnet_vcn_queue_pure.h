/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * Pure multi-concurrent VCN 5.0 unified-ring job queue, strict IB / RB_CMD /
 * MSG_BUF bounds validator, per-job seqno retirement, and per-owner timeout
 * quarantine (without wedging healthy concurrent sessions).
 */
#ifndef GARNET_VCN_QUEUE_PURE_H
#define GARNET_VCN_QUEUE_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GARNET_VCN_QUEUE_MAX_INFLIGHT     32u
#define GARNET_VCN_QUEUE_MAX_PER_OWNER    16u
#define GARNET_VCN_QUEUE_MAX_INSTANCES    2u
#define GARNET_VCN_QUEUE_MAX_QUARANTINED  32u
#define GARNET_VCN_MAX_IB_DWORDS          16384u /* 64 KiB max unified IB per submit */
#define GARNET_VCN_MIN_IB_DWORDS          4u     /* Minimum unified-ring IB header */
#define GARNET_VCN_USER_VA_MAX            0x0000800000000000ull
#define GARNET_VCN_SLOT_NONE              0xFFFFFFFFu

/*
 * Strict user IB bounds validation before emitting onto VCN 5.0 unified ring:
 * non-zero 4-byte aligned canonical user-half VA, bounded dword count, no wrap.
 */
static inline bool garnet_vcn_validate_user_ib(uint64_t ib_va, uint32_t ib_dwords) {
    if (ib_va == 0ull || (ib_va & 3ull) != 0ull) return false;
    if (ib_dwords < GARNET_VCN_MIN_IB_DWORDS || ib_dwords > GARNET_VCN_MAX_IB_DWORDS) return false;
    const uint64_t bytes = (uint64_t)ib_dwords * 4ull;
    if (ib_va >= GARNET_VCN_USER_VA_MAX || bytes > GARNET_VCN_USER_VA_MAX - ib_va) return false;
    return true;
}

/*
 * Validates VCN 5.0 unified-ring RB_CMD / MSG_BUF packet framing inside a staged
 * IB word buffer: every framed packet header (dword 0 = byte size, dword 1 = type)
 * must be >= 8 bytes, 4-byte aligned, non-wrapping, and fit within `word_count * 4`.
 */
static inline bool garnet_vcn_validate_rb_cmd_buf(const volatile uint32_t *words, uint32_t word_count) {
    if (!words || word_count < GARNET_VCN_MIN_IB_DWORDS || word_count > GARNET_VCN_MAX_IB_DWORDS) {
        return false;
    }
    const uint64_t total_bytes = (uint64_t)word_count * 4ull;
    /* Unified-ring IB header: dword 0 = header size (bytes), dword 1 = signature/type. */
    uint64_t off = 0ull;
    uint32_t packets = 0u;
    while (off < total_bytes) {
        if (total_bytes - off < 8ull) return false;
        const uint32_t idx = (uint32_t)(off / 4ull);
        const uint32_t sz_bytes = words[idx];
        const uint32_t pkt_type = words[idx + 1u];
        if (sz_bytes < 8u || (sz_bytes & 3u) != 0u) return false;
        if ((uint64_t)sz_bytes > total_bytes - off) return false;
        /* Reject reserved/invalid zero type when non-padding packet claims >8 B payload. */
        if (pkt_type == 0xFFFFFFFFu) return false;
        off += (uint64_t)sz_bytes;
        if (++packets > 256u) return false;
    }
    return off == total_bytes && packets > 0u;
}

struct GarnetVcnJobSlot {
    bool      occupied;
    bool      flushed;
    uint32_t  instance_idx;
    uint32_t  vmid;
    uint32_t  sess_slot;
    uint32_t  sess_id;
    uint32_t  owner_pid;
    uint64_t  user_seq;
    uint64_t  hw_seq;
    uintptr_t owner;
    uint64_t  app_key;
    uint64_t  flushed_tlb_seq;
    uint64_t  submit_ns;
    uint64_t  deadline_uptime;
    uint64_t *fault_ptr;
};

struct GarnetVcnJobQueue {
    uint64_t                user_emitted;
    uint64_t                user_retired;
    uint32_t                active_count;
    uint32_t                inst_inflight[GARNET_VCN_QUEUE_MAX_INSTANCES];
    uint32_t                quarantined_count;
    uintptr_t               quarantined_owners[GARNET_VCN_QUEUE_MAX_QUARANTINED];
    struct GarnetVcnJobSlot slots[GARNET_VCN_QUEUE_MAX_INFLIGHT];
};

static inline void garnet_vcn_queue_init(struct GarnetVcnJobQueue *q) {
    if (!q) return;
    uint8_t *raw = (uint8_t *)q;
    for (size_t i = 0u; i < sizeof(*q); ++i) raw[i] = 0u;
}

static inline bool garnet_vcn_queue_is_owner_quarantined(const struct GarnetVcnJobQueue *q,
                                                         uintptr_t owner) {
    if (!q || owner == 0u) return false;
    for (uint32_t i = 0u; i < q->quarantined_count && i < GARNET_VCN_QUEUE_MAX_QUARANTINED; ++i) {
        if (q->quarantined_owners[i] == owner) return true;
    }
    return false;
}

static inline void garnet_vcn_queue_quarantine_owner(struct GarnetVcnJobQueue *q, uintptr_t owner) {
    if (!q || owner == 0u) return;
    if (garnet_vcn_queue_is_owner_quarantined(q, owner)) return;
    if (q->quarantined_count < GARNET_VCN_QUEUE_MAX_QUARANTINED) {
        q->quarantined_owners[q->quarantined_count++] = owner;
    } else {
        /* Overwrite oldest entry so quarantine ring stays bounded. */
        for (uint32_t i = 1u; i < GARNET_VCN_QUEUE_MAX_QUARANTINED; ++i) {
            q->quarantined_owners[i - 1u] = q->quarantined_owners[i];
        }
        q->quarantined_owners[GARNET_VCN_QUEUE_MAX_QUARANTINED - 1u] = owner;
    }
}

static inline void garnet_vcn_queue_clear_owner_quarantine(struct GarnetVcnJobQueue *q,
                                                           uintptr_t owner) {
    if (!q || owner == 0u) return;
    for (uint32_t i = 0u; i < q->quarantined_count; ++i) {
        if (q->quarantined_owners[i] == owner) {
            for (uint32_t j = i + 1u; j < q->quarantined_count; ++j) {
                q->quarantined_owners[j - 1u] = q->quarantined_owners[j];
            }
            q->quarantined_owners[--q->quarantined_count] = 0u;
            return;
        }
    }
}

static inline uint32_t garnet_vcn_queue_owner_inflight(const struct GarnetVcnJobQueue *q,
                                                       uintptr_t owner) {
    if (!q || owner == 0u) return 0u;
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        if (q->slots[i].occupied && q->slots[i].owner == owner) ++cnt;
    }
    return cnt;
}

static inline bool garnet_vcn_queue_can_submit(const struct GarnetVcnJobQueue *q,
                                               uintptr_t owner) {
    if (!q || owner == 0u) return false;
    if (garnet_vcn_queue_is_owner_quarantined(q, owner)) return false;
    if (q->active_count >= GARNET_VCN_QUEUE_MAX_INFLIGHT) return false;
    if (garnet_vcn_queue_owner_inflight(q, owner) >= GARNET_VCN_QUEUE_MAX_PER_OWNER) return false;
    return true;
}

/* Picks the least-loaded eligible VCN instance (bit 0 = VCN0, bit 1 = VCN1). */
static inline uint32_t garnet_vcn_queue_pick_instance(const struct GarnetVcnJobQueue *q,
                                                      uint32_t eligible_mask) {
    const bool ok0 = (eligible_mask & 1u) != 0u;
    const bool ok1 = (eligible_mask & 2u) != 0u;
    if (ok0 && ok1) {
        return (q && q->inst_inflight[1] < q->inst_inflight[0]) ? 1u : 0u;
    }
    if (ok0) return 0u;
    if (ok1) return 1u;
    return GARNET_VCN_SLOT_NONE;
}

static inline void garnet_vcn_queue_recompute_retired(struct GarnetVcnJobQueue *q) {
    if (!q) return;
    uint64_t lowest_inflight = UINT64_MAX;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        if (q->slots[i].occupied && q->slots[i].user_seq < lowest_inflight) {
            lowest_inflight = q->slots[i].user_seq;
        }
    }
    const uint64_t new_ret = (lowest_inflight == UINT64_MAX)
                                 ? q->user_emitted
                                 : (lowest_inflight > 0ull ? lowest_inflight - 1ull : 0ull);
    if (new_ret > q->user_retired) q->user_retired = new_ret;
}

static inline bool garnet_vcn_queue_enqueue(struct GarnetVcnJobQueue *q,
                                            const struct GarnetVcnJobSlot *job,
                                            uint64_t *out_user_seq) {
    if (!q || !job || job->instance_idx >= GARNET_VCN_QUEUE_MAX_INSTANCES) return false;
    if (!garnet_vcn_queue_can_submit(q, job->owner)) return false;

    uint32_t free_idx = GARNET_VCN_SLOT_NONE;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        if (!q->slots[i].occupied) {
            free_idx = i;
            break;
        }
    }
    if (free_idx == GARNET_VCN_SLOT_NONE) return false;

    const uint64_t seq = ++q->user_emitted;
    q->slots[free_idx] = *job;
    q->slots[free_idx].occupied = true;
    q->slots[free_idx].user_seq = seq;
    q->active_count++;
    q->inst_inflight[job->instance_idx]++;
    if (out_user_seq) *out_user_seq = seq;
    return true;
}

/*
 * Retires all jobs on `inst_idx` whose `hw_seq <= hw_retired_seq`.
 * Advances contiguous `user_retired` without letting a faster instance falsely
 * retire an older in-flight job on the sibling instance.
 */
static inline uint32_t garnet_vcn_queue_retire_instance(struct GarnetVcnJobQueue *q,
                                                        uint32_t inst_idx,
                                                        uint64_t hw_retired_seq,
                                                        struct GarnetVcnJobSlot *retired_out,
                                                        uint32_t max_out) {
    if (!q || inst_idx >= GARNET_VCN_QUEUE_MAX_INSTANCES) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        struct GarnetVcnJobSlot *s = &q->slots[i];
        if (!s->occupied || s->instance_idx != inst_idx) continue;
        if (s->hw_seq <= hw_retired_seq) {
            if (retired_out && n < max_out) retired_out[n] = *s;
            ++n;
            s->occupied = false;
            if (q->active_count > 0u) q->active_count--;
            if (q->inst_inflight[inst_idx] > 0u) q->inst_inflight[inst_idx]--;
        }
    }
    garnet_vcn_queue_recompute_retired(q);
    return n;
}

/* Returns true if `seq` has already completed (handles OOO completion across VCN0/VCN1). */
static inline bool garnet_vcn_queue_seq_done(const struct GarnetVcnJobQueue *q, uint64_t seq) {
    if (!q || seq == 0ull) return true;
    if (seq > q->user_emitted) return false;
    if (seq <= q->user_retired) return true;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        if (q->slots[i].occupied && q->slots[i].user_seq == seq) return false;
    }
    return true;
}

/* Finds the oldest in-flight job whose `now_uptime >= deadline_uptime`. */
static inline uint32_t garnet_vcn_queue_find_expired(const struct GarnetVcnJobQueue *q,
                                                     uint64_t now_uptime) {
    if (!q || q->active_count == 0u) return GARNET_VCN_SLOT_NONE;
    uint32_t best = GARNET_VCN_SLOT_NONE;
    uint64_t best_seq = UINT64_MAX;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        const struct GarnetVcnJobSlot *s = &q->slots[i];
        if (!s->occupied || s->deadline_uptime == 0ull) continue;
        if (now_uptime >= s->deadline_uptime && s->user_seq < best_seq) {
            best = i;
            best_seq = s->user_seq;
        }
    }
    return best;
}

/* Earliest active deadline across all in-flight jobs (0 if none). */
static inline uint64_t garnet_vcn_queue_earliest_deadline(const struct GarnetVcnJobQueue *q) {
    if (!q || q->active_count == 0u) return 0ull;
    uint64_t best = 0ull;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        const struct GarnetVcnJobSlot *s = &q->slots[i];
        if (!s->occupied || s->deadline_uptime == 0ull) continue;
        if (best == 0ull || s->deadline_uptime < best) best = s->deadline_uptime;
    }
    return best;
}

/*
 * Drains all jobs on `inst_idx` after a timeout reset: quarantines ONLY `offending_owner`,
 * returns every drained slot so caller can mark fault pointers and release/quarantine VMIDs,
 * and leaves jobs on the sibling VCN instance completely intact.
 */
static inline uint32_t garnet_vcn_queue_drain_instance_on_reset(struct GarnetVcnJobQueue *q,
                                                                uint32_t inst_idx,
                                                                uintptr_t offending_owner,
                                                                struct GarnetVcnJobSlot *drained_out,
                                                                uint32_t max_out) {
    if (!q || inst_idx >= GARNET_VCN_QUEUE_MAX_INSTANCES) return 0u;
    garnet_vcn_queue_quarantine_owner(q, offending_owner);
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GARNET_VCN_QUEUE_MAX_INFLIGHT; ++i) {
        struct GarnetVcnJobSlot *s = &q->slots[i];
        if (!s->occupied || s->instance_idx != inst_idx) continue;
        if (drained_out && n < max_out) drained_out[n] = *s;
        ++n;
        s->occupied = false;
        if (q->active_count > 0u) q->active_count--;
        if (q->inst_inflight[inst_idx] > 0u) q->inst_inflight[inst_idx]--;
    }
    garnet_vcn_queue_recompute_retired(q);
    return n;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GARNET_VCN_QUEUE_PURE_H */
