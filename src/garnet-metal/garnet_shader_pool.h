#pragma once
/* garnet_shader_pool.h - Lazy persistent 64 MiB-stack worker pool for in-process shader translation. */
#ifndef GARNET_SHADER_POOL_H
#define GARNET_SHADER_POOL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define GARNET_XLATE_POOL_MIN_WORKERS 1u
#define GARNET_XLATE_POOL_MAX_WORKERS 6u
#define GARNET_XLATE_POOL_STACK_BYTES (64u * 1024u * 1024u)

static inline uint32_t garnet_xlate_pool_worker_count(long ncpu) {
    if (ncpu <= (long)GARNET_XLATE_POOL_MIN_WORKERS) return GARNET_XLATE_POOL_MIN_WORKERS;
    if (ncpu >= (long)GARNET_XLATE_POOL_MAX_WORKERS) return GARNET_XLATE_POOL_MAX_WORKERS;
    return (uint32_t)ncpu;
}

typedef struct garnet_xlate_task {
    void *(*fn)(void *);
    void *arg;
    void *result;
    int done;
    pthread_cond_t done_cv;
    struct garnet_xlate_task *next;
} garnet_xlate_task_t;

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t work_cv;
    garnet_xlate_task_t *head;
    garnet_xlate_task_t *tail;
    pthread_t workers[GARNET_XLATE_POOL_MAX_WORKERS];
    uint32_t max_workers;
    uint32_t spawned;
    uint32_t busy;
    uint32_t queued;
    size_t stack_bytes;
    int shutdown;
    int initialized;
} garnet_xlate_pool_t;

static __thread int garnet_xlate_pool_in_worker = 0;

static inline void *garnet_xlate_pool_worker_main(void *opaque) {
    garnet_xlate_pool_t *p = (garnet_xlate_pool_t *)opaque;
    garnet_xlate_pool_in_worker = 1;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (!p->head && !p->shutdown)
            pthread_cond_wait(&p->work_cv, &p->mu);
        if (!p->head && p->shutdown)
            break;
        garnet_xlate_task_t *task = p->head;
        p->head = task->next;
        if (!p->head) p->tail = NULL;
        if (p->queued > 0u) p->queued--;
        p->busy++;
        pthread_mutex_unlock(&p->mu);

        void *ret = task->fn(task->arg);

        pthread_mutex_lock(&p->mu);
        p->busy--;
        task->result = ret;
        task->done = 1;
        pthread_cond_signal(&task->done_cv);
    }
    pthread_mutex_unlock(&p->mu);
    garnet_xlate_pool_in_worker = 0;
    return NULL;
}

static inline int garnet_xlate_pool_init(garnet_xlate_pool_t *p, uint32_t max_workers, size_t stack_bytes) {
    if (!p) return -1;
    memset(p, 0, sizeof *p);
    if (pthread_mutex_init(&p->mu, NULL) != 0) return -1;
    if (pthread_cond_init(&p->work_cv, NULL) != 0) {
        pthread_mutex_destroy(&p->mu);
        return -1;
    }
    if (max_workers < GARNET_XLATE_POOL_MIN_WORKERS) max_workers = GARNET_XLATE_POOL_MIN_WORKERS;
    if (max_workers > GARNET_XLATE_POOL_MAX_WORKERS) max_workers = GARNET_XLATE_POOL_MAX_WORKERS;
    p->max_workers = max_workers;
    p->stack_bytes = stack_bytes ? stack_bytes : GARNET_XLATE_POOL_STACK_BYTES;
    p->initialized = 1;
    return 0;
}

static inline int garnet_xlate_pool_spawn_one_locked(garnet_xlate_pool_t *p) {
    if (p->spawned >= p->max_workers) return 0;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) return -1;
    int rc = pthread_attr_setstacksize(&attr, p->stack_bytes);
    if (rc == 0)
        rc = pthread_create(&p->workers[p->spawned], &attr, garnet_xlate_pool_worker_main, p);
    pthread_attr_destroy(&attr);
    if (rc != 0) return -1;
    p->spawned++;
    return 0;
}

/* Executes fn(arg) on a persistent worker with stack_bytes stack, blocking until completion.
 * Nested calls from within a pool worker run inline to avoid self-deadlock while keeping the large stack. */
static inline int garnet_xlate_pool_run(garnet_xlate_pool_t *p, void *(*fn)(void *), void *arg) {
    if (!p || !p->initialized || !fn) return -1;
    if (garnet_xlate_pool_in_worker) {
        (void)fn(arg);
        return 0;
    }

    garnet_xlate_task_t task;
    memset(&task, 0, sizeof task);
    task.fn = fn;
    task.arg = arg;
    if (pthread_cond_init(&task.done_cv, NULL) != 0) return -1;

    pthread_mutex_lock(&p->mu);
    if (p->shutdown) {
        pthread_mutex_unlock(&p->mu);
        pthread_cond_destroy(&task.done_cv);
        return -1;
    }
    if (p->tail) p->tail->next = &task;
    else p->head = &task;
    p->tail = &task;
    p->queued++;

    /* Lazily spawn another worker when active+queued work exceeds current pool size. */
    if (p->spawned < p->max_workers && (p->busy + p->queued) > p->spawned) {
        if (garnet_xlate_pool_spawn_one_locked(p) != 0 && p->spawned == 0u) {
            /* Failed to create even the first worker: unlink task and fail closed. */
            garnet_xlate_task_t *prev = NULL, *cur = p->head;
            while (cur && cur != &task) { prev = cur; cur = cur->next; }
            if (cur == &task) {
                if (prev) prev->next = task.next;
                else p->head = task.next;
                if (p->tail == &task) p->tail = prev;
                if (p->queued > 0u) p->queued--;
            }
            pthread_mutex_unlock(&p->mu);
            pthread_cond_destroy(&task.done_cv);
            return -1;
        }
    }
    pthread_cond_signal(&p->work_cv);

    while (!task.done)
        pthread_cond_wait(&task.done_cv, &p->mu);
    pthread_mutex_unlock(&p->mu);
    pthread_cond_destroy(&task.done_cv);
    return 0;
}

static inline void garnet_xlate_pool_shutdown(garnet_xlate_pool_t *p) {
    if (!p || !p->initialized) return;
    pthread_mutex_lock(&p->mu);
    p->shutdown = 1;
    uint32_t n = p->spawned;
    pthread_cond_broadcast(&p->work_cv);
    pthread_mutex_unlock(&p->mu);

    for (uint32_t i = 0u; i < n; i++)
        (void)pthread_join(p->workers[i], NULL);

    pthread_mutex_lock(&p->mu);
    p->spawned = 0u;
    p->initialized = 0;
    pthread_mutex_unlock(&p->mu);
    pthread_cond_destroy(&p->work_cv);
    pthread_mutex_destroy(&p->mu);
}

#endif /* GARNET_SHADER_POOL_H */
