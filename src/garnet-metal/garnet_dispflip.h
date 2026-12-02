/*
 * garnet_dispflip.h - Clean-room compatibility shim delegating to core/gm_surface_display.h.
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

#endif /* GARNET_DISPFLIP_H */
