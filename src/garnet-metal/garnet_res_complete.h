// garnet_res_complete.h - Pure C11 per-resource GPU completion tracking for
// MTLResource -isComplete / -isWriteComplete / -waitUntilComplete (OpenGL-on-Metal).
//
// Each resource tracks an atomic in-flight count of committed command buffers
// referencing it. Zero retain cycles (resources hold no CB pointer), zero lock
// overhead on already-complete queries or on completion without waiters, and no
// cross-queue or uncommitted-CB deadlocks.
#ifndef GARNET_RES_COMPLETE_H
#define GARNET_RES_COMPLETE_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    _Atomic uint32_t waiters;
} garnet_res_waiter_t;

#define GARNET_RES_WAITER_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, 0u }

static inline void garnet_res_waiter_init(garnet_res_waiter_t *w) {
    if (!w) return;
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    atomic_init(&w->waiters, 0u);
}

static inline void garnet_res_waiter_destroy(garnet_res_waiter_t *w) {
    if (!w) return;
    pthread_cond_destroy(&w->cv);
    pthread_mutex_destroy(&w->mu);
}

static inline void garnet_res_begin(_Atomic uint32_t *in_flight) {
    if (!in_flight) return;
    atomic_fetch_add_explicit(in_flight, 1u, memory_order_acq_rel);
}

static inline void garnet_res_end(garnet_res_waiter_t *w, _Atomic uint32_t *in_flight) {
    if (!in_flight) return;
    uint32_t cur = atomic_load_explicit(in_flight, memory_order_relaxed);
    while (cur > 0u) {
        if (atomic_compare_exchange_weak_explicit(in_flight, &cur, cur - 1u,
                memory_order_seq_cst, memory_order_relaxed)) {
            // Dekker pair with garnet_res_wait: seq_cst decrement then seq_cst waiters load.
            if (cur == 1u && w && atomic_load_explicit(&w->waiters, memory_order_seq_cst) > 0u) {
                pthread_mutex_lock(&w->mu);
                pthread_cond_broadcast(&w->cv);
                pthread_mutex_unlock(&w->mu);
            }
            return;
        }
    }
}

static inline int garnet_res_is_complete(const _Atomic uint32_t *in_flight) {
    return !in_flight || atomic_load_explicit(in_flight, memory_order_acquire) == 0u;
}

static inline void garnet_res_wait(garnet_res_waiter_t *w, const _Atomic uint32_t *in_flight) {
    if (!in_flight || atomic_load_explicit(in_flight, memory_order_acquire) == 0u) return;
    if (!w) return;
    pthread_mutex_lock(&w->mu);
    atomic_fetch_add_explicit(&w->waiters, 1u, memory_order_seq_cst);
    while (atomic_load_explicit(in_flight, memory_order_seq_cst) != 0u)
        pthread_cond_wait(&w->cv, &w->mu);
    atomic_fetch_sub_explicit(&w->waiters, 1u, memory_order_relaxed);
    pthread_mutex_unlock(&w->mu);
}

#endif /* GARNET_RES_COMPLETE_H */
