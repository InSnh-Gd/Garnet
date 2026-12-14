/*
 * garnet_dispflip.h - Compatibility shim delegating to core/gm_surface_display.h.
 */
#ifndef GARNET_DISPFLIP_H
#define GARNET_DISPFLIP_H

#include "core/gm_surface_display.h"

#define RDNA4DF_MAX_SLOTS           ((int)GM_DF_MAX_SLOTS)
#define RDNA4DF_OFF                 0
#define RDNA4DF_ACTIVE              1
#define RDNA4DF_SLOT_REUSABLE       1
#define RDNA4DF_K_FULL              1
#define RDNA4DF_W_CLEAR             (1u << 0)
#define RDNA4DF_W_COMPUTE           (1u << 1)
#define RDNA4DF_W_DRAW_COMP         (1u << 2)
#define RDNA4DF_W_DRAW_FINAL        (1u << 3)
#define RDNA4DF_W_PASS              (1u << 4)
#define RDNA4DF_W_SHADER_FALLBACK   (1u << 5)
#define RDNA4DF_W_DRAW_OTHER        (1u << 6)
#define RDNA4DF_W_DRAW_FILL         (1u << 7)
#define RDNA4DF_W_BLIT              (1u << 8)
#define RDNA4DF_W_PRIMARY_PLANE     (1u << 9)
#define RDNA4DF_INCOMPLETE_MAX_NS   UINT64_C(16000000)
#define RDNA4DF_INCOMPLETE_QUIET_NS UINT64_C(4000000)

typedef gm_rect_t rdna4df_rect_t;

typedef struct {
    int      state;
    int      inflight[RDNA4DF_MAX_SLOTS];
    uint32_t sub_sid[RDNA4DF_MAX_SLOTS];
    uint64_t sub_commit[RDNA4DF_MAX_SLOTS];
    int      commit_sup[RDNA4DF_MAX_SLOTS];
    int      retry_slot;
    uint32_t retry_sid;
    uint64_t retry_commit;
    uint64_t retry_dropped;
    gm_dispflip_t core;
} rdna4df_t;

typedef struct {
    uint32_t single_streak;
    int      armed;
    uint64_t window_ns;
    uint64_t last_single_ns;
} rdna4df_hold_adapt_t;

typedef struct {
    int      kind;
    int      slot;
    uint32_t sid;
    uint64_t commit_order;
    rdna4df_rect_t damage;
} rdna4df_plan_t;

typedef struct {
    uint32_t flags;
    uint32_t sid;
    rdna4df_rect_t damage;
} rdna4df_wr_t;

static inline void rdna4df_init(rdna4df_t *st, uint32_t nslots) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->retry_slot = -1;
    gm_dispflip_init(&st->core, nslots);
}

static inline void rdna4df_retry_clear(rdna4df_t *st) {
    if (!st) return;
    st->retry_slot = -1;
    st->retry_sid = 0u;
    st->retry_commit = 0ull;
}

static inline void rdna4df_activate(rdna4df_t *st, int active) {
    if (!st) return;
    st->state = active ? RDNA4DF_ACTIVE : RDNA4DF_OFF;
    st->core.active = active != 0;
}

/* Classify a render draw's display write bits by fragment function name. */
static inline uint32_t rdna4df_draw_bits(const char *fragment_name) {
    if (fragment_name && strstr(fragment_name, "GPUPass") != NULL) {
        return RDNA4DF_W_DRAW_FINAL;
    }
    if (fragment_name && strstr(fragment_name, "ColorFill") != NULL) {
        return RDNA4DF_W_DRAW_OTHER | RDNA4DF_W_DRAW_FILL;
    }
    return RDNA4DF_W_DRAW_OTHER | RDNA4DF_W_DRAW_COMP;
}

/* Present final GPUPass draws, composites/compute passes on confirmed primary surfaces,
 * or composites on surfaces previously targeted by GPUPass; skip clear-only, ColorFill,
 * pass-nodraw, blit, unconfirmed compute, and shader-fallback passes so recycled swapchain
 * surfaces never flash stale frames. */
static inline int rdna4df_should_present(uint32_t mask, int presentall, int is_scan_surf) {
    if (mask & RDNA4DF_W_SHADER_FALLBACK) return 0;
    if (presentall) return 1;
    if (mask & RDNA4DF_W_DRAW_FINAL) return 1;
    if ((mask & RDNA4DF_W_PRIMARY_PLANE) &&
        (mask & (RDNA4DF_W_DRAW_COMP | RDNA4DF_W_COMPUTE))) return 1;
    if (is_scan_surf && (mask & RDNA4DF_W_DRAW_COMP)) return 1;
    return 0;
}

static inline uint64_t rdna4df_hold_cap_ns(uint32_t refresh_mhz, uint64_t default_cap_ns) {
    uint64_t h = default_cap_ns ? default_cap_ns : GM_DF_HOLD_WINDOW_NS;
    if (refresh_mhz > 0u) {
        uint64_t half = (UINT64_C(1000000000000) / (uint64_t)refresh_mhz) / 2ull;
        if (half < UINT64_C(1000000)) half = UINT64_C(1000000);
        if (h > half) h = half;
    }
    return h;
}

static inline uint64_t rdna4df_retry_delay_ns(uint32_t refresh_mhz) {
    if (refresh_mhz == 0u) return UINT64_C(16000000);
    uint64_t period = UINT64_C(1000000000000) / (uint64_t)refresh_mhz;
    if (period < UINT64_C(2000000)) period = UINT64_C(2000000);
    if (period > UINT64_C(16000000)) period = UINT64_C(16000000);
    return period;
}

/* Modeset / link-retrain transitions can hold displayTransitionBusy() for 500-900 ms
 * (or longer across chained HDR / dual-display transitions). Floor transient scanout
 * bind/acquire retry pacing at 50 ms so GM_SCAN_MAX_TRANSIENT_ACQUIRE (60 retries)
 * covers at least 3.0 s even at 240+ Hz instead of failing closed mid-modeset. */
static inline uint64_t rdna4df_acquire_retry_delay_ns(uint32_t refresh_mhz) {
    uint64_t delay = rdna4df_retry_delay_ns(refresh_mhz);
    if (delay < UINT64_C(50000000)) delay = UINT64_C(50000000);
    return delay;
}

static inline uint64_t rdna4df_hold_wait_ns(uint64_t commit_ns, uint64_t now_ns, uint64_t cap_ns) {
    if (commit_ns == 0ull || cap_ns == 0ull || now_ns >= commit_ns + cap_ns) return 0ull;
    uint64_t rem = (commit_ns + cap_ns) - now_ns;
    return rem > cap_ns ? cap_ns : rem;
}

#endif /* GARNET_DISPFLIP_H */
