/*
 * test-io-residency.c - Clean-room C11 behavioral tests for garnet_io_queue.h,
 * garnet_residency_set.h, and garnet_devcaps.h.
 */
#include "garnet_io_queue.h"
#include "garnet_residency_set.h"
#include "garnet_devcaps.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* 1. Metal 3 IO compression negotiation: uncompressed ok, compressed refused explicitly. */
    int mtl_err = 0;
    const char *why = NULL;
    assert(rdna4io_check_compression(RDNA4IO_COMP_NONE, &mtl_err, &why) == RDNA4IO_OK);
    assert(mtl_err == RDNA4IO_ERR_NONE);
    assert(rdna4io_check_compression(RDNA4IO_COMP_ZLIB, &mtl_err, &why) == RDNA4IO_R_UNSUPPORTED_COMPRESSION);
    assert(mtl_err == RDNA4IO_ERR_INTERNAL && why != NULL);
    assert(rdna4io_check_compression(RDNA4IO_COMP_LZFSE, &mtl_err, &why) == RDNA4IO_R_UNSUPPORTED_COMPRESSION);
    assert(rdna4io_reason_text(RDNA4IO_R_COMMAND_LIMIT) != NULL);

    /* 2. Metal 3.2 ResidencySet staged mutations vs committed snapshots & diffs. */
    rdna4rs_set_t rs;
    assert(rdna4rs_validate_capacity(1024u));
    assert(!rdna4rs_validate_capacity(RDNA4RS_MAX_INITIAL_CAPACITY + 1u));
    assert(rdna4rs_init(&rs, 16u));

    assert(rdna4rs_add(&rs, 0x1001u, 4096u));
    assert(rdna4rs_add(&rs, 0x1002u, 8192u));
    /* Uncommitted additions are NOT visible in committed queries yet. */
    assert(!rdna4rs_contains(&rs, 0x1001u));
    assert(rdna4rs_count(&rs) == 0u);

    rdna4rs_diff_t diff;
    assert(rdna4rs_commit(&rs, &diff));
    assert(diff.added_count == 2u && diff.removed_count == 0u);
    assert(rdna4rs_count(&rs) == 2u);
    assert(rdna4rs_allocated_size(&rs) == 12288u);
    assert(rdna4rs_contains(&rs, 0x1001u) && rdna4rs_contains(&rs, 0x1002u));
    rdna4rs_diff_destroy(&diff);

    /* Stage removal & commit -> exact diff. */
    int rem_pending = 0;
    assert(rdna4rs_remove(&rs, 0x1001u, &rem_pending));
    assert(rdna4rs_commit(&rs, &diff));
    assert(diff.removed_count == 1u && diff.removed[0] == 0x1001u);
    assert(!rdna4rs_contains(&rs, 0x1001u) && rdna4rs_contains(&rs, 0x1002u));
    assert(rdna4rs_allocated_size(&rs) == 8192u);
    rdna4rs_diff_destroy(&diff);

    /* Remove all & commit clears cleanly. */
    rdna4rs_remove_all(&rs);
    assert(rdna4rs_commit(&rs, &diff));
    assert(rdna4rs_count(&rs) == 0u && rdna4rs_allocated_size(&rs) == 0u);
    rdna4rs_diff_destroy(&diff);

    rdna4rs_request_residency(&rs);
    assert(rs.resident_requested == 1);
    rdna4rs_end_residency(&rs);
    assert(rs.resident_requested == 0);
    rdna4rs_destroy(&rs);

    printf("PASS test-io-residency\n");
    return 0;
}
