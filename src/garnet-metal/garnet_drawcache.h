/* garnet_drawcache.h - Clean-room compatibility shim delegating to core/gm_binding_encode.h. */
#ifndef GARNET_DRAWCACHE_H
#define GARNET_DRAWCACHE_H

#include "core/gm_binding_encode.h"

typedef gm_draw_cache_t rdna4dc_draw_t;

typedef struct {
    uint64_t pipe;
    uint32_t dirty;
} rdna4dc_enc;

static inline int rdna4dc_enc_pipe_same(rdna4dc_enc *e, uint64_t pipe) {
    if (!e) return 0;
    if (e->pipe == pipe && pipe != 0ull) return 1;
    e->pipe = pipe;
    return 0;
}

static inline void rdna4dc_enc_reset_bound(rdna4dc_enc *e) {
    if (!e) return;
    e->pipe = 0ull;
    e->dirty = 0xFFFFFFFFu;
}

typedef struct {
    uint64_t h;
} rdna4dc_sig;

static inline void rdna4dc_sig_push(rdna4dc_sig *sig, uint64_t v) {
    if (!sig) return;
    uint64_t x = sig->h ^ (v + 0x9E3779B97F4A7C15ull);
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    sig->h = x ^ (x >> 31);
}

#endif
