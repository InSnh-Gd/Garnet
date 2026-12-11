/*
 * gm_res_sync.h - Lock-free per-resource GPU completion tracking for MTLResourceSPI
 * (isComplete / isWriteComplete / waitUntilComplete) and deduplicated per-CB use list.
 */
#ifndef GARNET_METAL_CORE_GM_RES_SYNC_H
#define GARNET_METAL_CORE_GM_RES_SYNC_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gm_res_sync {
    _Atomic uint64_t last_use_serial;
    _Atomic uint64_t last_write_serial;
    _Atomic uint32_t encode_use_count;
    _Atomic uint32_t encode_write_count;
    _Atomic uint32_t pending_submit_count;
} gm_res_sync_t;

static inline void gm_res_sync_init(gm_res_sync_t *s) {
    if (!s) return;
    atomic_init(&s->last_use_serial, 0ull);
    atomic_init(&s->last_write_serial, 0ull);
    atomic_init(&s->encode_use_count, 0u);
    atomic_init(&s->encode_write_count, 0u);
    atomic_init(&s->pending_submit_count, 0u);
}

static inline uint64_t gm_res_sync_atomic_fetch_max_u64(_Atomic uint64_t *dst, uint64_t val) {
    uint64_t cur = atomic_load_explicit(dst, memory_order_acquire);
    while (val > cur) {
        if (atomic_compare_exchange_weak_explicit(dst, &cur, val,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            return val;
        }
    }
    return cur;
}

static inline void gm_res_sync_atomic_sat_dec_u32(_Atomic uint32_t *dst) {
    uint32_t cur = atomic_load_explicit(dst, memory_order_acquire);
    while (cur > 0u) {
        if (atomic_compare_exchange_weak_explicit(dst, &cur, cur - 1u,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire)) {
            return;
        }
    }
}

static inline void gm_res_sync_begin_use(gm_res_sync_t *s, bool is_write) {
    if (!s) return;
    atomic_fetch_add_explicit(&s->encode_use_count, 1u, memory_order_acq_rel);
    if (is_write) {
        atomic_fetch_add_explicit(&s->encode_write_count, 1u, memory_order_acq_rel);
    }
}

static inline void gm_res_sync_upgrade_to_write(gm_res_sync_t *s) {
    if (!s) return;
    atomic_fetch_add_explicit(&s->encode_write_count, 1u, memory_order_acq_rel);
}

/* Stamp submit serial BEFORE decrementing encode counts (release) so readers checking
 * encode_*_count (acquire) then last_*_serial (acquire) never observe a false-complete gap. */
static inline void gm_res_sync_commit_use(gm_res_sync_t *s, uint64_t serial, bool is_write) {
    if (!s) return;
    if (serial != 0ull) {
        (void)gm_res_sync_atomic_fetch_max_u64(&s->last_use_serial, serial);
        if (is_write) {
            (void)gm_res_sync_atomic_fetch_max_u64(&s->last_write_serial, serial);
        }
    }
    if (is_write) {
        gm_res_sync_atomic_sat_dec_u32(&s->encode_write_count);
    }
    gm_res_sync_atomic_sat_dec_u32(&s->encode_use_count);
}

static inline void gm_res_sync_abort_use(gm_res_sync_t *s, bool is_write) {
    if (!s) return;
    if (is_write) {
        gm_res_sync_atomic_sat_dec_u32(&s->encode_write_count);
    }
    gm_res_sync_atomic_sat_dec_u32(&s->encode_use_count);
}

static inline bool gm_res_sync_is_complete(const gm_res_sync_t *s, uint64_t completed_serial) {
    if (!s) return true;
    if (atomic_load_explicit(&s->encode_use_count, memory_order_acquire) != 0u) return false;
    uint64_t ser = atomic_load_explicit(&s->last_use_serial, memory_order_acquire);
    return (ser == 0ull || ser <= completed_serial);
}

static inline bool gm_res_sync_is_write_complete(const gm_res_sync_t *s, uint64_t completed_serial) {
    if (!s) return true;
    if (atomic_load_explicit(&s->encode_write_count, memory_order_acquire) != 0u) return false;
    uint64_t ser = atomic_load_explicit(&s->last_write_serial, memory_order_acquire);
    return (ser == 0ull || ser <= completed_serial);
}

static inline bool gm_res_sync_has_pending_submit(const gm_res_sync_t *s) {
    if (!s) return false;
    return atomic_load_explicit(&s->pending_submit_count, memory_order_acquire) != 0u;
}

/* Returns the submitted serial to wait on (0 if already complete or only uncommitted).
 * Never waits on uncommitted encode_use_count so self-thread uncommitted waits cannot deadlock. */
static inline uint64_t gm_res_sync_wait_serial(const gm_res_sync_t *s, uint64_t completed_serial) {
    if (!s) return 0ull;
    uint64_t ser = atomic_load_explicit(&s->last_use_serial, memory_order_acquire);
    return (ser > completed_serial) ? ser : 0ull;
}

/* Compact per-command-buffer deduplicated resource-use list (inline fast path + O(1) hash spill). */
#define GM_CB_RES_SYNC_INLINE_CAP 32u

typedef struct gm_cb_res_sync_entry {
    gm_res_sync_t *sync;
    uint8_t        is_write;
} gm_cb_res_sync_entry_t;

typedef struct gm_cb_res_sync_list {
    gm_cb_res_sync_entry_t  inline_entries[GM_CB_RES_SYNC_INLINE_CAP];
    gm_cb_res_sync_entry_t *heap_entries;
    uint32_t               *hash_slots; /* 1-based index into entries, 0 = empty */
    uint32_t                hash_cap;   /* power of 2 when allocated */
    uint32_t                count;
    uint32_t                cap;
    bool                    sealed;
    bool                    pending_submit;
} gm_cb_res_sync_list_t;

static inline void gm_cb_res_sync_init(gm_cb_res_sync_list_t *l) {
    if (!l) return;
    memset(l, 0, sizeof(*l));
    l->cap = GM_CB_RES_SYNC_INLINE_CAP;
}

static inline uint32_t gm_cb_res_sync_hash_ptr(const gm_res_sync_t *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 16;
    x *= (uintptr_t)0x45d9f3bu;
    x ^= x >> 16;
    return (uint32_t)x;
}

static inline bool gm_cb_res_sync_rehash(gm_cb_res_sync_list_t *l, uint32_t new_hcap) {
    uint32_t *slots = (uint32_t *)calloc(new_hcap, sizeof(uint32_t));
    if (!slots) return false;
    const uint32_t mask = new_hcap - 1u;
    const gm_cb_res_sync_entry_t *arr = l->heap_entries ? l->heap_entries : l->inline_entries;
    for (uint32_t i = 0u; i < l->count; ++i) {
        uint32_t h = gm_cb_res_sync_hash_ptr(arr[i].sync) & mask;
        while (slots[h] != 0u) h = (h + 1u) & mask;
        slots[h] = i + 1u;
    }
    free(l->hash_slots);
    l->hash_slots = slots;
    l->hash_cap = new_hcap;
    return true;
}

static inline bool gm_cb_res_sync_note(gm_cb_res_sync_list_t *l, gm_res_sync_t *sync, bool is_write) {
    if (!l || !sync || l->sealed) return false;
    gm_cb_res_sync_entry_t *arr = l->heap_entries ? l->heap_entries : l->inline_entries;

    if (l->hash_slots && l->hash_cap > 0u) {
        const uint32_t mask = l->hash_cap - 1u;
        uint32_t h = gm_cb_res_sync_hash_ptr(sync) & mask;
        while (l->hash_slots[h] != 0u) {
            uint32_t idx = l->hash_slots[h] - 1u;
            if (arr[idx].sync == sync) {
                if (is_write && !arr[idx].is_write) {
                    arr[idx].is_write = 1u;
                    gm_res_sync_upgrade_to_write(sync);
                }
                return true;
            }
            h = (h + 1u) & mask;
        }
    } else {
        for (uint32_t i = 0u; i < l->count; ++i) {
            if (arr[i].sync == sync) {
                if (is_write && !arr[i].is_write) {
                    arr[i].is_write = 1u;
                    gm_res_sync_upgrade_to_write(sync);
                }
                return true;
            }
        }
    }

    if (l->count == l->cap) {
        uint32_t new_cap = l->cap ? (l->cap * 2u) : (GM_CB_RES_SYNC_INLINE_CAP * 2u);
        gm_cb_res_sync_entry_t *na = NULL;
        if (l->heap_entries) {
            na = (gm_cb_res_sync_entry_t *)realloc(l->heap_entries, (size_t)new_cap * sizeof(*na));
            if (!na) return false;
        } else {
            na = (gm_cb_res_sync_entry_t *)malloc((size_t)new_cap * sizeof(*na));
            if (!na) return false;
            memcpy(na, l->inline_entries, (size_t)l->count * sizeof(*na));
        }
        l->heap_entries = na;
        l->cap = new_cap;
        arr = na;
        uint32_t want_hcap = new_cap * 2u;
        if (want_hcap < 128u) want_hcap = 128u;
        (void)gm_cb_res_sync_rehash(l, want_hcap);
    } else if (l->hash_slots && (l->count + 1u) * 2u >= l->hash_cap) {
        (void)gm_cb_res_sync_rehash(l, l->hash_cap * 2u);
    }

    uint32_t idx = l->count++;
    arr[idx].sync = sync;
    arr[idx].is_write = is_write ? 1u : 0u;
    if (l->hash_slots && l->hash_cap > 0u) {
        const uint32_t mask = l->hash_cap - 1u;
        uint32_t h = gm_cb_res_sync_hash_ptr(sync) & mask;
        while (l->hash_slots[h] != 0u) h = (h + 1u) & mask;
        l->hash_slots[h] = idx + 1u;
    }
    gm_res_sync_begin_use(sync, is_write);
    return true;
}

static inline void gm_cb_res_sync_begin_async_commit(gm_cb_res_sync_list_t *l) {
    if (!l || l->sealed || l->pending_submit) return;
    l->pending_submit = true;
    const gm_cb_res_sync_entry_t *arr = l->heap_entries ? l->heap_entries : l->inline_entries;
    for (uint32_t i = 0u; i < l->count; ++i) {
        atomic_fetch_add_explicit(&arr[i].sync->pending_submit_count, 1u, memory_order_acq_rel);
    }
}

static inline void gm_cb_res_sync_commit(gm_cb_res_sync_list_t *l, uint64_t serial) {
    if (!l || l->sealed) return;
    l->sealed = true;
    const bool had_pending = l->pending_submit;
    l->pending_submit = false;
    const gm_cb_res_sync_entry_t *arr = l->heap_entries ? l->heap_entries : l->inline_entries;
    for (uint32_t i = 0u; i < l->count; ++i) {
        gm_res_sync_commit_use(arr[i].sync, serial, arr[i].is_write != 0u);
        if (had_pending) {
            gm_res_sync_atomic_sat_dec_u32(&arr[i].sync->pending_submit_count);
        }
    }
    l->count = 0u;
}

static inline void gm_cb_res_sync_abort(gm_cb_res_sync_list_t *l) {
    if (!l || l->sealed) return;
    l->sealed = true;
    const bool had_pending = l->pending_submit;
    l->pending_submit = false;
    const gm_cb_res_sync_entry_t *arr = l->heap_entries ? l->heap_entries : l->inline_entries;
    for (uint32_t i = 0u; i < l->count; ++i) {
        gm_res_sync_abort_use(arr[i].sync, arr[i].is_write != 0u);
        if (had_pending) {
            gm_res_sync_atomic_sat_dec_u32(&arr[i].sync->pending_submit_count);
        }
    }
    l->count = 0u;
}

static inline void gm_cb_res_sync_destroy(gm_cb_res_sync_list_t *l) {
    if (!l) return;
    gm_cb_res_sync_abort(l);
    free(l->heap_entries);
    free(l->hash_slots);
    memset(l, 0, sizeof(*l));
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_RES_SYNC_H */
