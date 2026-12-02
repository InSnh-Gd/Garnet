/*
 * test-ledger.c - Clean-room C11 behavioral tests for gm_ledger_t:
 * insertion, lookup, touch/untouch active-use refcounts, duplicate/missing
 * handling, and release accounting.
 */
#include "core/gm_surface_display.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    gm_ledger_t l;
    gm_ledger_init(&l);

    assert(gm_ledger_insert(&l, 100u, 1u, 4096u));
    assert(gm_ledger_insert(&l, 200u, 2u, 65536u));
    assert(l.count == 2u);

    const gm_ledger_entry_t *e = gm_ledger_find(&l, 100u);
    assert(e != NULL && e->bytes == 4096u && e->active_uses == 0u);

    assert(gm_ledger_touch(&l, 100u));
    assert(gm_ledger_touch(&l, 100u));
    e = gm_ledger_find(&l, 100u);
    assert(e->active_uses == 2u && e->touch_count == 2u);

    assert(gm_ledger_untouch(&l, 100u));
    assert(gm_ledger_find(&l, 100u)->active_uses == 1u);
    assert(gm_ledger_untouch(&l, 100u));
    assert(gm_ledger_find(&l, 100u)->active_uses == 0u);

    assert(gm_ledger_remove(&l, 100u));
    assert(gm_ledger_find(&l, 100u) == NULL);
    assert(l.count == 1u && l.total_releases == 2u);
    assert(!gm_ledger_touch(&l, 999u));

    printf("PASS test-ledger\n");
    return 0;
}
