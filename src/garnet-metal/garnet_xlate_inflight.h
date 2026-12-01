// garnet_xlate_inflight.h - Pure-C in-flight shader translation coalescer.
// Deduplicates concurrent translations of the same cache key so async compile
// threads (Blender Cycles, games, WindowServer) wait on one leader instead of
// spawning duplicate 64 MiB worker stacks and running redundant Rust compiles.
#ifndef GARNET_XLATE_INFLIGHT_H
#define GARNET_XLATE_INFLIGHT_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GARNET_XLATE_INFLIGHT_CAP   64u
#define GARNET_XLATE_KEY_LEN        65u   /* 1-byte kind tag ('S'/'R') + 64 hex chars */
#define GARNET_XLATE_ERR_MAX        256u

enum {
    GARNET_XLATE_LEADER        = 0,   /* caller owns slot and must call finish() */
    GARNET_XLATE_FOLLOWER_OK   = 1,   /* leader finished cleanly; re-read cache */
    GARNET_XLATE_FOLLOWER_FAIL = 2,   /* leader failed; err_out has its message */
    GARNET_XLATE_BYPASS        = 3,   /* table full or invalid key; run untracked */
};

typedef struct {
    int active;
    int done;
    int ok;
    uint32_t waiters;
    char key[GARNET_XLATE_KEY_LEN];
    char err[GARNET_XLATE_ERR_MAX];
} garnet_xlate_inflight_slot_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    garnet_xlate_inflight_slot_t slots[GARNET_XLATE_INFLIGHT_CAP];
} garnet_xlate_inflight_t;

#define GARNET_XLATE_INFLIGHT_INIT { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, {{0}} }

static inline void garnet_xlate_inflight_init(garnet_xlate_inflight_t *t) {
    memset(t, 0, sizeof *t);
    pthread_mutex_init(&t->mu, NULL);
    pthread_cond_init(&t->cv, NULL);
}

static inline void garnet_xlate_inflight_destroy(garnet_xlate_inflight_t *t) {
    pthread_cond_destroy(&t->cv);
    pthread_mutex_destroy(&t->mu);
}

// Acquire leadership for (kind, sha64) or wait for an existing leader to finish.
// Never holds t->mu across translation work.
static inline int garnet_xlate_inflight_begin(garnet_xlate_inflight_t *t,
                                              char kind,
                                              const char *sha64,
                                              char *err_out,
                                              size_t err_cap,
                                              uint32_t *slot_out) {
    if (slot_out) *slot_out = UINT32_MAX;
    if (err_out && err_cap) err_out[0] = '\0';
    if (!t || !sha64 || strlen(sha64) != 64u) return GARNET_XLATE_BYPASS;

    char key[GARNET_XLATE_KEY_LEN];
    key[0] = kind;
    memcpy(key + 1, sha64, 64u);

    pthread_mutex_lock(&t->mu);
    uint32_t free_idx = UINT32_MAX;
    for (uint32_t i = 0; i < GARNET_XLATE_INFLIGHT_CAP; i++) {
        garnet_xlate_inflight_slot_t *s = &t->slots[i];
        if (!s->active) {
            if (free_idx == UINT32_MAX) free_idx = i;
            continue;
        }
        if (!s->done && memcmp(s->key, key, GARNET_XLATE_KEY_LEN) == 0) {
            s->waiters++;
            while (!s->done)
                pthread_cond_wait(&t->cv, &t->mu);
            const int ok = s->ok;
            if (!ok && err_out && err_cap) {
                size_t n = strlen(s->err);
                if (n >= err_cap) n = err_cap - 1u;
                memcpy(err_out, s->err, n);
                err_out[n] = '\0';
            }
            s->waiters--;
            if (s->waiters == 0u) s->active = 0;
            pthread_mutex_unlock(&t->mu);
            return ok ? GARNET_XLATE_FOLLOWER_OK : GARNET_XLATE_FOLLOWER_FAIL;
        }
    }
    if (free_idx == UINT32_MAX) {
        pthread_mutex_unlock(&t->mu);
        return GARNET_XLATE_BYPASS;
    }
    garnet_xlate_inflight_slot_t *s = &t->slots[free_idx];
    s->active = 1;
    s->done = 0;
    s->ok = 0;
    s->waiters = 0u;
    memcpy(s->key, key, GARNET_XLATE_KEY_LEN);
    s->err[0] = '\0';
    pthread_mutex_unlock(&t->mu);
    if (slot_out) *slot_out = free_idx;
    return GARNET_XLATE_LEADER;
}

// Publish leader result and wake any coalesced followers.
// Caller MUST populate the disk/memory cache BEFORE calling finish(..., 1, NULL).
static inline void garnet_xlate_inflight_finish(garnet_xlate_inflight_t *t,
                                                uint32_t slot,
                                                int ok,
                                                const char *err_msg) {
    if (!t || slot >= GARNET_XLATE_INFLIGHT_CAP) return;
    pthread_mutex_lock(&t->mu);
    garnet_xlate_inflight_slot_t *s = &t->slots[slot];
    s->ok = ok ? 1 : 0;
    if (!ok && err_msg && err_msg[0]) {
        size_t n = strlen(err_msg);
        if (n >= GARNET_XLATE_ERR_MAX) n = GARNET_XLATE_ERR_MAX - 1u;
        memcpy(s->err, err_msg, n);
        s->err[n] = '\0';
    } else {
        s->err[0] = '\0';
    }
    s->done = 1;
    if (s->waiters == 0u) {
        s->active = 0;
    } else {
        pthread_cond_broadcast(&t->cv);
    }
    pthread_mutex_unlock(&t->mu);
}

#endif /* GARNET_XLATE_INFLIGHT_H */
