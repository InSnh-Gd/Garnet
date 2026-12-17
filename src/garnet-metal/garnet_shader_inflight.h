// garnet_shader_inflight.h - In-flight shader translation coalescer.
// Deduplicates concurrent translations of the same cache key so async compile
// threads (Blender Cycles, games, WindowServer) wait on one leader instead of
// spawning duplicate 64 MiB worker stacks and running redundant Rust compiles.
#ifndef GARNET_SHADER_INFLIGHT_H
#define GARNET_SHADER_INFLIGHT_H

#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

#define GARNET_XLATE_INFLIGHT_CAP   64u
#define GARNET_XLATE_KEY_LEN        65u   /* 1-byte kind tag ('S'/'R') + 64 hex chars */
#define GARNET_XLATE_ERR_MAX        256u

enum {
    GARNET_XLATE_LEADER           = 0, /* caller owns slot and must call finish() */
    GARNET_XLATE_FOLLOWER_OK      = 1, /* leader finished cleanly; re-read cache */
    GARNET_XLATE_FOLLOWER_FAIL    = 2, /* leader failed; err_out has its message */
    GARNET_XLATE_BYPASS           = 3, /* table full or invalid key; run untracked */
    GARNET_XLATE_FOLLOWER_TIMEOUT = 4, /* follower wait hit monotonic deadline_ns */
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

static inline uint64_t garnet_xlate_mono_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

// Acquire leadership for (kind, sha64) or wait for an existing leader to finish up to
// deadline_mono_ns (CLOCK_MONOTONIC ns; 0 or UINT64_MAX means unbounded).
// Never holds t->mu across translation work.
static inline int garnet_xlate_inflight_begin_timed(garnet_xlate_inflight_t *t,
                                                    char kind,
                                                    const char *sha64,
                                                    uint64_t deadline_mono_ns,
                                                    char *err_out,
                                                    size_t err_cap,
                                                    uint32_t *slot_out) {
    if (slot_out) *slot_out = UINT32_MAX;
    if (err_out && err_cap) err_out[0] = '\0';
    if (!t || !sha64 || strlen(sha64) != 64u) return GARNET_XLATE_BYPASS;

    char key[GARNET_XLATE_KEY_LEN];
    key[0] = kind;
    memcpy(key + 1, sha64, 64u);

    const int has_deadline = (deadline_mono_ns != 0ull && deadline_mono_ns != UINT64_MAX);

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
            while (!s->done) {
                if (!has_deadline) {
                    pthread_cond_wait(&t->cv, &t->mu);
                    continue;
                }
                const uint64_t now_ns = garnet_xlate_mono_now_ns();
                if (now_ns >= deadline_mono_ns) break;
                const uint64_t rem_ns = deadline_mono_ns - now_ns;
#ifdef __APPLE__
                struct timespec rel;
                rel.tv_sec = (time_t)(rem_ns / UINT64_C(1000000000));
                rel.tv_nsec = (long)(rem_ns % UINT64_C(1000000000));
                int wrc = pthread_cond_timedwait_relative_np(&t->cv, &t->mu, &rel);
#else
                const uint64_t chunk_ns = (rem_ns > UINT64_C(60000000000))
                    ? UINT64_C(60000000000) : rem_ns;
                struct timespec abs_rt;
                clock_gettime(CLOCK_REALTIME, &abs_rt);
                const uint64_t nsec_sum = (uint64_t)abs_rt.tv_nsec + (chunk_ns % UINT64_C(1000000000));
                abs_rt.tv_sec += (time_t)(chunk_ns / UINT64_C(1000000000) + nsec_sum / UINT64_C(1000000000));
                abs_rt.tv_nsec = (long)(nsec_sum % UINT64_C(1000000000));
                int wrc = pthread_cond_timedwait(&t->cv, &t->mu, &abs_rt);
#endif
                if (wrc == ETIMEDOUT && !s->done && garnet_xlate_mono_now_ns() >= deadline_mono_ns) {
                    break;
                }
            }
            if (!s->done) {
                /* Leader is still active and will reclaim this slot in finish(). */
                s->waiters--;
                if (err_out && err_cap) {
                    static const char kTimeoutMsg[] = "coalesced translation timed out";
                    size_t n = sizeof(kTimeoutMsg) - 1u;
                    if (n >= err_cap) n = err_cap - 1u;
                    memcpy(err_out, kTimeoutMsg, n);
                    err_out[n] = '\0';
                }
                pthread_mutex_unlock(&t->mu);
                return GARNET_XLATE_FOLLOWER_TIMEOUT;
            }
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

static inline int garnet_xlate_inflight_begin(garnet_xlate_inflight_t *t,
                                              char kind,
                                              const char *sha64,
                                              char *err_out,
                                              size_t err_cap,
                                              uint32_t *slot_out) {
    return garnet_xlate_inflight_begin_timed(t, kind, sha64, 0ull, err_out, err_cap, slot_out);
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

#endif /* GARNET_SHADER_INFLIGHT_H */
