/* garnet_t1.h - Clean-room compatibility shim delegating to core/gm_vk_device.h. */
#ifndef GARNET_T1_H
#define GARNET_T1_H

#include "core/gm_vk_device.h"

typedef gm_t1_telemetry_t rdna4t1_t;

typedef struct {
    _Atomic uint64_t count;
    _Atomic uint64_t total_ns;
    _Atomic uint64_t max_ns;
} rdna4t_stat_t;

typedef struct {
    _Atomic uint64_t valid;
    _Atomic uint64_t hits;
    _Atomic uint64_t base_accel;
    _Atomic uint64_t total_ns;
    _Atomic uint64_t stage_ns;
} rdna4t_pipe_fb_t;

struct rdna4t1_global {
    rdna4t_stat_t    cmp;
    rdna4t_stat_t    gfx;
    rdna4t_pipe_fb_t cmpFb;
    rdna4t_pipe_fb_t gfxFb;
};

static inline void rdna4t_add(rdna4t_stat_t *s, uint64_t ns) {
    if (!s) return;
    atomic_fetch_add_explicit(&s->count, 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&s->total_ns, ns, memory_order_relaxed);
    uint64_t prev = atomic_load_explicit(&s->max_ns, memory_order_relaxed);
    while (ns > prev && !atomic_compare_exchange_weak_explicit(&s->max_ns, &prev, ns,
                                                               memory_order_relaxed,
                                                               memory_order_relaxed)) {
    }
}

static inline int rdna4t_pipe_fb_record(rdna4t_pipe_fb_t *fb, uint32_t flags,
                                        uint64_t duration_ns, uint64_t stage_ns) {
    if (!fb) return 0;
    if (!(flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT)) return 0;
    atomic_fetch_add_explicit(&fb->valid, 1ull, memory_order_relaxed);
    atomic_fetch_add_explicit(&fb->total_ns, duration_ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&fb->stage_ns, stage_ns, memory_order_relaxed);
    if (flags & VK_PIPELINE_CREATION_FEEDBACK_BASE_PIPELINE_ACCELERATION_BIT)
        atomic_fetch_add_explicit(&fb->base_accel, 1ull, memory_order_relaxed);
    if (flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) {
        atomic_fetch_add_explicit(&fb->hits, 1ull, memory_order_relaxed);
        return 1;
    }
    return 0;
}

#endif
