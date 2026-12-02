/*
 * test-sparse-metal.c - Clean-room C11 behavioral tests for garnet_sparse.h:
 * 64 KiB GFX12 PRT tile shapes, sparse capability gating, page size validation
 * (64 KiB native, 16 KiB fail-closed), and format lookup.
 */
#include "garnet_sparse.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* 1. Capability gating: requires sparse_binding + sparse_residency_image_2d. */
    rdna4dc_metal3_caps caps = { 0 };
    assert(!rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2D, 1u));
    assert(rdna4sp_tile_size_in_bytes(&caps) == 0u);

    caps.sparse_binding = 1u;
    caps.sparse_residency_image_2d = 1u;
    caps.sparse_residency_image_3d = 1u;
    caps.sparse_residency_4_samples = 1u;
    assert(rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2D, 1u));
    assert(rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_3D, 1u));
    assert(rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2DMS, 4u));
    assert(!rdna4sp_caps_support_texture(&caps, RDNA4TD_MTL_2DMS, 8u));

    /* 2. Native GFX12 PRT tile granularity is strictly 64 KiB (16 KiB fails closed). */
    assert(rdna4sp_tile_size_in_bytes(&caps) == RDNA4SP_TILE_BYTES);
    assert(rdna4sp_tile_size_in_bytes_for_page_size(&caps, RDNA4SP_PAGE_SIZE_64) == RDNA4SP_TILE_BYTES);
    assert(rdna4sp_tile_size_in_bytes_for_page_size(&caps, RDNA4SP_PAGE_SIZE_16) == 0u);

    /* 3. Vulkan standard 64 KiB sparse block shapes for uncompressed & BC formats. */
    rdna4sp_size sz;
    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_2D, RDNA4SP_PF_RGBA8Unorm, 1u, &sz));
    assert(sz.width == 128u && sz.height == 128u && sz.depth == 1u);
    assert(sz.width * sz.height * 4u == RDNA4SP_TILE_BYTES);

    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_2D, RDNA4SP_PF_RGBA16Float, 1u, &sz));
    assert(sz.width == 128u && sz.height == 64u && sz.depth == 1u);
    assert(sz.width * sz.height * 8u == RDNA4SP_TILE_BYTES);

    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_2D, RDNA4SP_PF_BC7_RGBAUnorm, 1u, &sz));
    assert(sz.width == 256u && sz.height == 256u && sz.depth == 1u);

    assert(rdna4sp_tile_size_for_format(RDNA4TD_MTL_3D, RDNA4SP_PF_R32Float, 1u, &sz));
    assert(sz.width == 32u && sz.height == 32u && sz.depth == 16u);
    assert(sz.width * sz.height * sz.depth * 4u == RDNA4SP_TILE_BYTES);

    /* BC format with MSAA is invalid. */
    assert(!rdna4sp_tile_size_for_format(RDNA4TD_MTL_2DMS, RDNA4SP_PF_BC7_RGBAUnorm, 4u, &sz));

    printf("PASS test-sparse-metal\n");
    return 0;
}
