/*
 * test-ioalias.c - Clean-room C11 behavioral tests for IOSurface byte-range
 * alias detection (gm_surface_display / gm_ioalias_t).
 */
#include "core/gm_surface_display.h"

#include <assert.h>
#include <stdio.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    gm_ioalias_t a;
    gm_ioalias_init(&a, true);

    /* Overlapping ranges on same IOSurface ID alias; disjoint ranges or different IDs do not. */
    assert(gm_ioalias_register(&a, 0x101u, 50u, 0u, 4096u));
    assert(gm_ioalias_register(&a, 0x102u, 50u, 2048u, 4096u));
    assert(gm_ioalias_register(&a, 0x103u, 50u, 4096u, 4096u));
    assert(gm_ioalias_register(&a, 0x104u, 51u, 0u, 4096u));

    assert(gm_ioalias_overlaps(&a, 0x101u, 0x102u));
    assert(!gm_ioalias_overlaps(&a, 0x101u, 0x103u)); /* [0,4096) vs [4096,8192) */
    assert(gm_ioalias_overlaps(&a, 0x102u, 0x103u));
    assert(!gm_ioalias_overlaps(&a, 0x101u, 0x104u)); /* Different sid */

    /* Writer marks overlapping peers dirty. */
    assert(gm_ioalias_mark_overlapping_dirty(&a, 0x102u) == 2u); /* 0x101 and 0x103 */

    gm_ioalias_unregister(&a, 0x103u);
    assert(!gm_ioalias_overlaps(&a, 0x102u, 0x103u));

    /* Disabled detector reports no aliases even for identical ranges. */
    gm_ioalias_t dis;
    gm_ioalias_init(&dis, false);
    (void)gm_ioalias_register(&dis, 0x1u, 10u, 0u, 1024u);
    (void)gm_ioalias_register(&dis, 0x2u, 10u, 0u, 1024u);
    assert(!gm_ioalias_overlaps(&dis, 0x1u, 0x2u));

    printf("PASS test-ioalias\n");
    return 0;
}
