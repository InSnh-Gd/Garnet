/*
 * garnet_hotswap.h - Clean-room compatibility shim delegating to core/gm_shader_xlate.h.
 */
#ifndef GARNET_HOTSWAP_H
#define GARNET_HOTSWAP_H

#include "core/gm_shader_xlate.h"

typedef gm_hotswap_entry_t rdna4hs_entry;

#define RDNA4HS_FALLBACK GM_HS_FALLBACK
#define RDNA4HS_BUILDING GM_HS_BUILDING
#define RDNA4HS_SWAPPED  GM_HS_SWAPPED
#define RDNA4HS_GAVEUP   GM_HS_GAVEUP

static inline void rdna4hs_init(rdna4hs_entry *e, uintptr_t fb, uint64_t now_ns) {
    if (!e) return;
    memset(e, 0, sizeof(*e));
    e->st = GM_HS_FALLBACK;
    e->created_ns = now_ns;
    e->last_poll_ns = now_ns;
    e->poll_interval_ns = UINT64_C(250000000);
    e->min_age_ns = UINT64_C(500000000);
    e->meta_grace_ns = UINT64_C(1000000000);
    atomic_init(&e->refcnt, 0u);
    atomic_init(&e->active_handle, fb);
}

static inline int rdna4hs_build_done(rdna4hs_entry *e, int ok, int64_t now_ns) {
    if (!e || e->st != GM_HS_BUILDING) return 0;
    e->last_poll_ns = (uint64_t)(now_ns > 0 ? now_ns : 0);
    if (ok) {
        e->st = GM_HS_SWAPPED;
        return 1;
    }
    e->st = (e->attempts >= GM_HS_MAX_ATTEMPTS) ? GM_HS_GAVEUP : GM_HS_FALLBACK;
    return 0;
}

static inline uintptr_t rdna4hs_load(const _Atomic uintptr_t *slot) {
    return slot ? atomic_load_explicit(slot, memory_order_acquire) : 0u;
}

static inline int rdna4hs_install(_Atomic uintptr_t *slot, uintptr_t h) {
    if (!slot) return 0;
    uintptr_t expected = 0u;
    return atomic_compare_exchange_strong_explicit(slot, &expected, h,
                                                   memory_order_acq_rel, memory_order_acquire) ? 1 : 0;
}

#endif /* GARNET_HOTSWAP_H */
