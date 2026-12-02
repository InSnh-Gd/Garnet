/*
 * garnet_pool.h - Clean-room compatibility shim delegating to core/gm_memory_pool.h.
 */
#ifndef GARNET_POOL_H
#define GARNET_POOL_H

#include "core/gm_memory_pool.h"

typedef gm_memory_pool_t rdna4p_pool;

static inline void rdna4p_init(rdna4p_pool *p, gm_vk_device_t *vkd, uint64_t cap) {
    gm_memory_pool_init(p, vkd, cap);
}
static inline void rdna4p_destroy(rdna4p_pool *p) {
    gm_memory_pool_destroy(p);
}
static inline uint64_t rdna4p_submit(rdna4p_pool *p) {
    return gm_memory_pool_next_serial(p);
}
static inline void rdna4p_cancel_last(rdna4p_pool *p, uint64_t serial) {
    if (!p || serial == 0ull) return;
    uint64_t cur = serial;
    (void)atomic_compare_exchange_strong_explicit(&p->submitted_serial, &cur, serial - 1ull,
                                                  memory_order_acq_rel, memory_order_acquire);
}

#endif /* GARNET_POOL_H */
