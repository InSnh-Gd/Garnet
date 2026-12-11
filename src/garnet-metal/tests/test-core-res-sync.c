#include "core/gm_res_sync.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>

static void test_uncommitted_and_commit_transition(void) {
    gm_res_sync_t s;
    gm_res_sync_init(&s);

    assert(gm_res_sync_is_complete(&s, 0ull));
    assert(gm_res_sync_is_write_complete(&s, 0ull));
    assert(gm_res_sync_wait_serial(&s, 0ull) == 0ull);

    /* Uncommitted read-only encode: isComplete == false, isWriteComplete == true, wait_serial == 0. */
    gm_res_sync_begin_use(&s, false);
    assert(!gm_res_sync_is_complete(&s, 100ull));
    assert(gm_res_sync_is_write_complete(&s, 100ull));
    assert(gm_res_sync_wait_serial(&s, 0ull) == 0ull);

    /* Commit at serial 10: busy while completed < 10, complete once completed >= 10. */
    gm_res_sync_commit_use(&s, 10ull, false);
    assert(!gm_res_sync_is_complete(&s, 9ull));
    assert(gm_res_sync_is_write_complete(&s, 9ull));
    assert(gm_res_sync_wait_serial(&s, 9ull) == 10ull);
    assert(gm_res_sync_is_complete(&s, 10ull));
    assert(gm_res_sync_wait_serial(&s, 10ull) == 0ull);
    assert(gm_res_sync_is_complete(&s, 42ull));

    /* Write encode + commit at serial 20. */
    gm_res_sync_begin_use(&s, true);
    assert(!gm_res_sync_is_complete(&s, 100ull));
    assert(!gm_res_sync_is_write_complete(&s, 100ull));
    gm_res_sync_commit_use(&s, 20ull, true);
    assert(!gm_res_sync_is_complete(&s, 19ull));
    assert(!gm_res_sync_is_write_complete(&s, 19ull));
    assert(gm_res_sync_wait_serial(&s, 19ull) == 20ull);
    assert(gm_res_sync_is_complete(&s, 20ull));
    assert(gm_res_sync_is_write_complete(&s, 20ull));
    assert(gm_res_sync_wait_serial(&s, 20ull) == 0ull);

    /* Out-of-order smaller serial never regresses last_use_serial or last_write_serial. */
    gm_res_sync_begin_use(&s, true);
    gm_res_sync_commit_use(&s, 15ull, true);
    assert(atomic_load(&s.last_use_serial) == 20ull);
    assert(atomic_load(&s.last_write_serial) == 20ull);
}

static void test_abort_and_dedup_list(void) {
    gm_res_sync_t res[96];
    for (int i = 0; i < 96; ++i) gm_res_sync_init(&res[i]);

    gm_cb_res_sync_list_t cb1;
    gm_cb_res_sync_init(&cb1);
    /* Exercise both inline (<=32) and heap+hash-spill (>32), plus read -> write upgrade. */
    for (int i = 0; i < 96; ++i) {
        assert(gm_cb_res_sync_note(&cb1, &res[i], false));
        assert(gm_cb_res_sync_note(&cb1, &res[i], false)); /* duplicate read */
        if (i % 2 == 0) {
            assert(gm_cb_res_sync_note(&cb1, &res[i], true));  /* upgrade to write */
            assert(gm_cb_res_sync_note(&cb1, &res[i], true));  /* duplicate write */
        }
    }
    assert(cb1.count == 96u);
    assert(cb1.hash_slots != NULL);
    for (int i = 0; i < 96; ++i) {
        assert(atomic_load(&res[i].encode_use_count) == 1u);
        assert(atomic_load(&res[i].encode_write_count) == ((i % 2 == 0) ? 1u : 0u));
        assert(!gm_res_sync_is_complete(&res[i], 999ull));
        assert(gm_res_sync_is_write_complete(&res[i], 999ull) == (i % 2 != 0));
    }

    /* Abort never stamps serials and cleanly drops encode counts back to 0. */
    gm_cb_res_sync_destroy(&cb1);
    for (int i = 0; i < 96; ++i) {
        assert(atomic_load(&res[i].encode_use_count) == 0u);
        assert(atomic_load(&res[i].encode_write_count) == 0u);
        assert(gm_res_sync_is_complete(&res[i], 0ull));
        assert(gm_res_sync_is_write_complete(&res[i], 0ull));
    }

    /* Commit path stamps serial 55 on reads and writes cleanly. */
    gm_cb_res_sync_list_t cb2;
    gm_cb_res_sync_init(&cb2);
    assert(gm_cb_res_sync_note(&cb2, &res[0], false));
    assert(gm_cb_res_sync_note(&cb2, &res[1], false));
    assert(gm_cb_res_sync_note(&cb2, &res[1], true));
    gm_cb_res_sync_commit(&cb2, 55ull);
    gm_cb_res_sync_destroy(&cb2); /* idempotent after commit */

    assert(!gm_res_sync_is_complete(&res[0], 54ull));
    assert(gm_res_sync_is_write_complete(&res[0], 54ull));
    assert(gm_res_sync_is_complete(&res[0], 55ull));

    assert(!gm_res_sync_is_complete(&res[1], 54ull));
    assert(!gm_res_sync_is_write_complete(&res[1], 54ull));
    assert(gm_res_sync_is_complete(&res[1], 55ull));
    assert(gm_res_sync_is_write_complete(&res[1], 55ull));
}

typedef struct {
    gm_res_sync_t *sync;
    uint64_t       base;
    uint64_t       iters;
} thread_arg_t;

static void *worker_fn(void *p) {
    thread_arg_t *a = (thread_arg_t *)p;
    for (uint64_t i = 1ull; i <= a->iters; ++i) {
        bool w = (i & 1ull) != 0ull;
        gm_res_sync_begin_use(a->sync, w);
        gm_res_sync_commit_use(a->sync, a->base + i, w);
    }
    return NULL;
}

static void test_concurrent_monotonic_max(void) {
    gm_res_sync_t s;
    gm_res_sync_init(&s);

    pthread_t th[4];
    thread_arg_t args[4];
    for (int i = 0; i < 4; ++i) {
        args[i] = (thread_arg_t){ .sync = &s, .base = (uint64_t)(i + 1) * 10000ull, .iters = 2000ull };
        assert(pthread_create(&th[i], NULL, worker_fn, &args[i]) == 0);
    }
    for (int i = 0; i < 4; ++i) {
        assert(pthread_join(th[i], NULL) == 0);
    }
    assert(atomic_load(&s.encode_use_count) == 0u);
    assert(atomic_load(&s.encode_write_count) == 0u);
    assert(atomic_load(&s.last_use_serial) == 42000ull);
    assert(atomic_load(&s.last_write_serial) == 41999ull);
    assert(!gm_res_sync_is_complete(&s, 41999ull));
    assert(gm_res_sync_is_complete(&s, 42000ull));
    assert(!gm_res_sync_is_write_complete(&s, 41998ull));
    assert(gm_res_sync_is_write_complete(&s, 41999ull));
}

int main(void) {
    test_uncommitted_and_commit_transition();
    test_abort_and_dedup_list();
    test_concurrent_monotonic_max();
    printf("PASS test-core-res-sync\n");
    return 0;
}
