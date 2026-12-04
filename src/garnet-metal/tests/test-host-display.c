/*
 * test-host-display.c - Clean-room C11 behavioral tests for pitch alignment,
 * texture transfer bounds, display commit tracking, CRC32 row-sampled diff,
 * and plane geometry overflow/bounds checks.
 */
#include "core/gm_surface_display.h"
#include "core/gm_texture_format.h"
#include "garnet_pitch.h"
#include "garnet_texture_transfer.h"
#include "garnet_display_commits.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    /* 1. Explicit pitch alignment policy (garnet_pitch.h). */
    assert(rdna4p_explicit_pitch_reason(1024u, 256u, 4u, 1024u, 0u, 1u, 1u, 1u, 1) == RDNA4P_EXPLICIT_MATCH);
    assert(rdna4p_explicit_pitch_reason(1280u, 256u, 4u, 1024u, 0u, 1u, 1u, 1u, 1) == RDNA4P_EXPLICIT_TRY);
    assert(rdna4p_explicit_pitch_reason(1280u, 256u, 4u, 1024u, 0u, 1u, 1u, 1u, 0) == RDNA4P_EXPLICIT_NO_EXTENSION);
    assert(rdna4p_explicit_pitch_reason(1100u, 256u, 4u, 1024u, 0u, 1u, 1u, 1u, 1) == RDNA4P_EXPLICIT_PITCH);

    /* 2. Texture transfer layout & overflow checks (garnet_texture_transfer.h). */
    rdna4_texture_transfer tt;
    assert(rdna4_texture_transfer_layout(16u, 8u, 1u, 4u, 128u, 0u, &tt) == 1);
    assert(tt.row_bytes == 64u && tt.packed_bytes == 512u && tt.span == 7u * 128u + 64u);
    assert(rdna4_texture_transfer_layout(16u, 8u, 1u, 4u, 32u, 0u, &tt) == 0); /* row_stride < row */
    assert(rdna4_texture_transfer_layout(SIZE_MAX, 2u, 1u, 4u, 128u, 0u, &tt) == 0);

    /* 3. Display commit list ordering (garnet_display_commits.h). */
    rdna4_display_commit *head = NULL;
    rdna4_display_commit c1 = { 0 }, c2 = { 0 };
    rdna4dc_commit_add(&head, &c1, 42u, 10u);
    rdna4dc_commit_add(&head, &c2, 42u, 20u);
    assert(rdna4dc_commit_newer(head, 42u, 10u) == 1);
    assert(rdna4dc_commit_newer(head, 42u, 20u) == 0);
    rdna4dc_commit_remove(&head, &c2);
    assert(rdna4dc_commit_newer(head, 42u, 10u) == 0);
    rdna4dc_commit_remove(&head, &c1);

    /* 4. IEEE 802.3 CRC32 standard test vector ("123456789" -> 0xCBF43926) & row diff. */
    assert(gm_crc32("123456789", 9u) == 0xCBF43926u);
    uint8_t fb[16 * 16 * 4];
    memset(fb, 0x33, sizeof(fb));
    uint32_t sig0 = gm_surface_row_crc(fb, 16u, 16u, 4u, 64u, 8u);
    fb[8 * 64 + 4] ^= 0xFFu;
    uint32_t sig1 = gm_surface_row_crc(fb, 16u, 16u, 4u, 64u, 8u);
    assert(sig0 != sig1);

    /* 5. Plane geometry validation & overflow rejection. */
    gm_plane_geom_t pg = {
        .width = 64u, .height = 32u, .bytes_per_row = 256u, .offset = 0u, .total_bytes = 8192u,
        .bytes_per_element = 4u, .texture_width = 64u, .texture_height = 32u,
    };
    uint64_t req = 0u;
    assert(gm_plane_validate(&pg, 4u, &req) && req == 8192u);
    pg.total_bytes = 4096u;
    assert(!gm_plane_validate(&pg, 4u, &req));
    pg.total_bytes = UINT64_MAX;
    pg.width = UINT32_MAX;
    assert(!gm_plane_validate(&pg, 4u, &req));

    pg = (gm_plane_geom_t){
        .width = 320u, .height = 576u, .bytes_per_row = 1280u,
        .offset = 4096u, .total_bytes = 4096u + 1280u * 576u,
        .bytes_per_element = 4u, .texture_width = 308u, .texture_height = 514u,
    };
    assert(gm_plane_validate(&pg, 4u, &req) && req == 1280u * 514u);
    pg.texture_width = 321u;
    assert(!gm_plane_validate(&pg, 4u, &req));
    pg.texture_width = 308u;
    assert(!gm_plane_validate(&pg, 2u, &req));

    const uint8_t surface[] = {1, 2, 3, 0xac, 4, 5, 6, 0xdb};
    uint8_t staging[sizeof surface];
    memset(staging, 0xcc, sizeof staging);
    gm_plane_copy_rows(staging, surface, 3, 4, 2);
    assert(!memcmp(staging, (uint8_t[]){1, 2, 3, 0xcc, 4, 5, 6, 0xcc}, sizeof staging));
    gm_plane_copy_rows(staging, surface, 4, 4, 2);
    assert(!memcmp(staging, surface, sizeof staging));

    printf("PASS test-host-display\n");
    return 0;
}
