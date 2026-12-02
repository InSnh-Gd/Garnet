#pragma once
/* garnet_async_pso.h - First-frame policy, opt-in graphics-only async placeholder PSO
 * state machine, and non-blocking Vulkan pipeline cache probe classification. */
#ifndef GARNET_ASYNC_PSO_H
#define GARNET_ASYNC_PSO_H

#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

/* Vulkan 1.3 VK_PIPELINE_COMPILE_REQUIRED numeric value (validated statically in garnet_pipelines.m). */
#define GARNET_VK_PIPELINE_COMPILE_REQUIRED 1000297000

typedef enum {
    GARNET_ASYNC_PSO_SYNC = 0u,
    GARNET_ASYNC_PSO_PENDING = 1u,
    GARNET_ASYNC_PSO_READY = 2u,
    GARNET_ASYNC_PSO_FAILED = 3u,
} garnet_async_pso_state_t;

typedef enum {
    GARNET_PROBE_HIT = 0,
    GARNET_PROBE_COMPILE_REQUIRED = 1,
    GARNET_PROBE_ERROR = 2,
} garnet_vk_probe_result_t;

static inline int garnet_async_prewarm_disabled_env(const char *env) {
    return (env && env[0] == '0' && env[1] == '\0') ? 1 : 0;
}

static inline int garnet_app_async_pso_disabled_env(const char *env) {
    return (env && env[0] == '0' && env[1] == '\0') ? 1 : 0;
}

/* Decide whether a pipeline creation may return an opt-in graphics-only async placeholder PSO.
 * Default is strictly synchronous exact rendering (0). Compute/CoreML/MPS always return 0 even
 * when GARNET_APP_ASYNC_PSO=1, and GARNET_APP_ASYNC_PSO=0 unconditionally disables async PSOs. */
static inline int garnet_async_pso_enabled(int is_ws, int is_compute, int no_fallback,
                                           int wants_reflection, int is_icb, int is_tess,
                                           const char *app_async_env) {
    if (is_compute || is_ws || no_fallback || wants_reflection || is_icb || is_tess)
        return 0;
    if (!app_async_env || garnet_app_async_pso_disabled_env(app_async_env))
        return 0;
    return (app_async_env[0] == '1' && app_async_env[1] == '\0') ? 1 : 0;
}

static inline garnet_vk_probe_result_t garnet_vk_probe_classify(int vk_result) {
    if (vk_result == 0) return GARNET_PROBE_HIT;
    if (vk_result == GARNET_VK_PIPELINE_COMPILE_REQUIRED) return GARNET_PROBE_COMPILE_REQUIRED;
    return GARNET_PROBE_ERROR;
}

typedef struct {
    _Atomic uint32_t state;
    _Atomic uintptr_t real_ptr;
} garnet_async_pso_t;

static inline void garnet_async_pso_init_sync(garnet_async_pso_t *p) {
    if (!p) return;
    atomic_store_explicit(&p->real_ptr, (uintptr_t)0, memory_order_relaxed);
    atomic_store_explicit(&p->state, (uint32_t)GARNET_ASYNC_PSO_SYNC, memory_order_release);
}

static inline void garnet_async_pso_init_pending(garnet_async_pso_t *p) {
    if (!p) return;
    atomic_store_explicit(&p->real_ptr, (uintptr_t)0, memory_order_relaxed);
    atomic_store_explicit(&p->state, (uint32_t)GARNET_ASYNC_PSO_PENDING, memory_order_release);
}

/* Publishes the compiled real pipeline pointer once and transitions PENDING -> READY.
 * Returns 1 if published, 0 if another transition already completed. */
static inline int garnet_async_pso_publish_ready(garnet_async_pso_t *p, uintptr_t real_ptr) {
    if (!p || !real_ptr) return 0;
    uintptr_t expected_ptr = 0;
    if (!atomic_compare_exchange_strong_explicit(&p->real_ptr, &expected_ptr, real_ptr,
                                                 memory_order_acq_rel, memory_order_acquire))
        return 0;
    uint32_t expected_state = (uint32_t)GARNET_ASYNC_PSO_PENDING;
    (void)atomic_compare_exchange_strong_explicit(&p->state, &expected_state,
                                                  (uint32_t)GARNET_ASYNC_PSO_READY,
                                                  memory_order_release, memory_order_relaxed);
    return 1;
}

static inline void garnet_async_pso_mark_failed(garnet_async_pso_t *p) {
    if (!p) return;
    uint32_t expected = (uint32_t)GARNET_ASYNC_PSO_PENDING;
    (void)atomic_compare_exchange_strong_explicit(&p->state, &expected,
                                                  (uint32_t)GARNET_ASYNC_PSO_FAILED,
                                                  memory_order_release, memory_order_relaxed);
}

static inline uintptr_t garnet_async_pso_load_real(const garnet_async_pso_t *p) {
    if (!p) return 0;
    if (atomic_load_explicit(&p->state, memory_order_acquire) != (uint32_t)GARNET_ASYNC_PSO_READY)
        return 0;
    return atomic_load_explicit(&p->real_ptr, memory_order_acquire);
}

static inline garnet_async_pso_state_t garnet_async_pso_state(const garnet_async_pso_t *p) {
    if (!p) return GARNET_ASYNC_PSO_SYNC;
    return (garnet_async_pso_state_t)atomic_load_explicit(&p->state, memory_order_acquire);
}

static inline int garnet_async_pso_should_skip_draw(const garnet_async_pso_t *p) {
    if (!p) return 0;
    const uint32_t st = atomic_load_explicit(&p->state, memory_order_acquire);
    return (st == (uint32_t)GARNET_ASYNC_PSO_PENDING || st == (uint32_t)GARNET_ASYNC_PSO_FAILED) ? 1 : 0;
}

#endif /* GARNET_ASYNC_PSO_H */
