// Offline host unit tests for unified image layouts, host image copy gates,
// and Metal 4 ABI v4 argument-table BDA packing.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "garnet_radv_v021_pure.h"

static void test_unified_layouts_and_hazards(void) {
    // Extension + kill-switch parsing
    assert(garnet_radv_v021_unified_layouts_enabled(1, NULL) == 1);
    assert(garnet_radv_v021_unified_layouts_enabled(1, "") == 1);
    assert(garnet_radv_v021_unified_layouts_enabled(1, "0") == 1);
    assert(garnet_radv_v021_unified_layouts_enabled(1, "1") == 0);
    assert(garnet_radv_v021_unified_layouts_enabled(1, "true") == 0);
    assert(garnet_radv_v021_unified_layouts_enabled(0, NULL) == 0);

    // Layout selection when unified layouts are enabled vs disabled
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) == VK_IMAGE_LAYOUT_GENERAL);
    // Special layouts remain intact
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_UNDEFINED) == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_PREINITIALIZED) == VK_IMAGE_LAYOUT_PREINITIALIZED);
    assert(garnet_radv_v021_use_layout(1, 0, 0, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    // Texel buffers bypass image layout rewriting
    assert(garnet_radv_v021_use_layout(1, 0, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    // Legacy mode preserves optimal layouts while keeping linear images in GENERAL
    assert(garnet_radv_v021_use_layout(0, 0, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    assert(garnet_radv_v021_use_layout(0, 0, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(garnet_radv_v021_use_layout(0, 1, 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_GENERAL);

    // Render-pass attachment initialLayout rules
    // First use of a single-level image under unified layouts must start from UNDEFINED
    assert(garnet_radv_v021_attachment_initial_layout(1, 0, 0, 0, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(garnet_radv_v021_attachment_initial_layout(1, 0, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_UNDEFINED);
    // Initialized single-level image with load preserves GENERAL without transition
    assert(garnet_radv_v021_attachment_initial_layout(1, 0, 0, 0, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_GENERAL);
    // Initialized single-level image with discarding clear may use UNDEFINED initialLayout
    assert(garnet_radv_v021_attachment_initial_layout(1, 0, 0, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_UNDEFINED);
    // Whole-image pre-transitioned multi-level/layered attachment matches finalLayout
    assert(garnet_radv_v021_attachment_initial_layout(1, 0, 1, 1, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_GENERAL);
    // Linear IOSurface pre-initialized via linear_init always enters in GENERAL
    assert(garnet_radv_v021_attachment_initial_layout(1, 1, 0, 1, VK_IMAGE_LAYOUT_PREINITIALIZED, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_attachment_initial_layout(0, 1, 0, 1, VK_IMAGE_LAYOUT_PREINITIALIZED, VK_IMAGE_LAYOUT_GENERAL) == VK_IMAGE_LAYOUT_GENERAL);
    // Legacy mode preserves current layout on load and uses UNDEFINED on discarding clear
    assert(garnet_radv_v021_attachment_initial_layout(0, 0, 0, 0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(garnet_radv_v021_attachment_initial_layout(0, 0, 0, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(garnet_radv_v021_attachment_initial_layout(0, 0, 1, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    // Async-compute GFX attachment hazard tracking (must catch hazard even when layout == GENERAL)
    assert(garnet_radv_v021_tex_has_gfx_attachment_hazard(1, VK_IMAGE_LAYOUT_GENERAL, 1) == 1);
    assert(garnet_radv_v021_tex_has_gfx_attachment_hazard(1, VK_IMAGE_LAYOUT_GENERAL, 0) == 0);
    assert(garnet_radv_v021_tex_has_gfx_attachment_hazard(0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0) == 1);
    assert(garnet_radv_v021_tex_has_gfx_attachment_hazard(0, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, 0) == 1);
    assert(garnet_radv_v021_tex_has_gfx_attachment_hazard(0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0) == 0);
    assert(garnet_radv_v021_tex_has_gfx_attachment_hazard(0, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 1) == 1);
}

static void test_hic_eligibility_and_thresholds(void) {
    // Runtime enablement: requires extension + Full-BAR + !GARNET_NO_HIC
    assert(garnet_radv_v021_hic_enabled(1, 1, NULL) == 1);
    assert(garnet_radv_v021_hic_enabled(1, 1, "") == 1);
    assert(garnet_radv_v021_hic_enabled(1, 1, "0") == 1);
    assert(garnet_radv_v021_hic_enabled(1, 1, "1") == 0);
    assert(garnet_radv_v021_hic_enabled(1, 0, NULL) == 0);
    assert(garnet_radv_v021_hic_enabled(0, 1, NULL) == 0);

    // Default-ON HIC env gate (GARNET_HIC=0 or GARNET_NO_HIC=1 disables) + strict WS exclusion
    assert(garnet_radv_v021_hic_env_enabled(1, 1, NULL, NULL) == 1);
    assert(garnet_radv_v021_hic_env_enabled(1, 1, "0", "1") == 1);
    assert(garnet_radv_v021_hic_env_enabled(1, 1, NULL, "1") == 1);
    assert(garnet_radv_v021_hic_env_enabled(1, 1, NULL, "0") == 0);
    assert(garnet_radv_v021_hic_env_enabled(1, 1, "1", "1") == 0);
    assert(garnet_radv_v021_hic_env_enabled(1, 1, "1", NULL) == 0);
    assert(garnet_radv_v021_hic_env_enabled(1, 0, NULL, NULL) == 0);
    assert(garnet_radv_v021_hic_env_enabled(1, 0, NULL, "1") == 0);
    assert(garnet_radv_v021_hic_runtime_allowed(0, 1, 1, NULL, NULL) == 1);
    assert(garnet_radv_v021_hic_runtime_allowed(1, 1, 1, NULL, NULL) == 0);
    assert(garnet_radv_v021_hic_runtime_allowed(1, 1, 1, NULL, "1") == 0);
    assert(garnet_radv_v021_hic_runtime_allowed(0, 1, 1, NULL, "0") == 0);
    assert(garnet_radv_v021_hic_runtime_allowed(0, 1, 1, "1", NULL) == 0);

    // Default-ON non-WS SDMA blit gate (disabled for WS, !asyncTransferOn, or 0/off/false)
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, NULL) == 1);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "") == 1);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "1") == 1);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "0") == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "off") == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "OFF") == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "false") == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 1, "FALSE") == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(1, 1, NULL) == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(1, 1, "1") == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 0, NULL) == 0);
    assert(garnet_radv_v021_sdma_blit_enabled(0, 0, "1") == 0);

    // Default-ON non-WS RT curves gate (disabled for WS, !allow_rt, or GARNET_RT_CURVES=0)
    assert(garnet_radv_v021_rt_curves_enabled(0, 1, NULL) == 1);
    assert(garnet_radv_v021_rt_curves_enabled(0, 1, "") == 1);
    assert(garnet_radv_v021_rt_curves_enabled(0, 1, "1") == 1);
    assert(garnet_radv_v021_rt_curves_enabled(0, 1, "0") == 0);
    assert(garnet_radv_v021_rt_curves_enabled(1, 1, NULL) == 0);
    assert(garnet_radv_v021_rt_curves_enabled(1, 1, "1") == 0);
    assert(garnet_radv_v021_rt_curves_enabled(0, 0, NULL) == 0);

    // HIC layout transition vs direct-copy vs fail-closed fallback dispatch
    VkImageLayout targetLay = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_UNDEFINED, 1, 1, &targetLay) == GARNET_HIC_LAY_TRANSITION);
    assert(targetLay == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_UNDEFINED, 1, 0, &targetLay) == GARNET_HIC_LAY_TRANSITION);
    assert(targetLay == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_GENERAL, 1, 1, &targetLay) == GARNET_HIC_LAY_READY);
    assert(targetLay == VK_IMAGE_LAYOUT_GENERAL);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, 0, &targetLay) == GARNET_HIC_LAY_READY);
    assert(targetLay == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, 0, &targetLay) == GARNET_HIC_LAY_READY);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0, &targetLay) == GARNET_HIC_LAY_FALLBACK);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, 0, &targetLay) == GARNET_HIC_LAY_READY);
    assert(garnet_radv_v021_hic_layout_action(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, 0, &targetLay) == GARNET_HIC_LAY_FALLBACK);

    // Per-texture fail-closed eligibility gate
    const garnet_hic_tex_caps_t base = {
        .hic_enabled = 1,
        .full_bar = 1,
        .storage_mode_shared_or_managed = 1,
        .sample_count = 1,
        .is_depth_stencil = 0,
        .is_iosurface = 0,
        .is_buf_linear = 0,
        .is_sparse = 0,
        .is_heap_backed = 0,
        .is_texel_buf = 0,
        .fmt_supports_host_transfer = 1,
    };
    assert(garnet_radv_v021_hic_tex_eligible(NULL) == 0);
    assert(garnet_radv_v021_hic_tex_eligible(&base) == 1);

    garnet_hic_tex_caps_t c = base; c.hic_enabled = 0; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.full_bar = 0; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.storage_mode_shared_or_managed = 0; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.sample_count = 0; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.sample_count = 4; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.is_depth_stencil = 1; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.is_iosurface = 1; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.is_buf_linear = 1; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.is_sparse = 1; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.is_heap_backed = 1; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.is_texel_buf = 1; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);
    c = base; c.fmt_supports_host_transfer = 0; assert(garnet_radv_v021_hic_tex_eligible(&c) == 0);

    // Readback threshold parsing (default 64 KiB, env override, fail-closed on invalid)
    assert(garnet_radv_v021_hic_read_max_bytes(NULL) == 65536ull);
    assert(garnet_radv_v021_hic_read_max_bytes("") == 65536ull);
    assert(garnet_radv_v021_hic_read_max_bytes("64") == 65536ull);
    assert(garnet_radv_v021_hic_read_max_bytes("128") == 131072ull);
    assert(garnet_radv_v021_hic_read_max_bytes("0") == 0ull);
    assert(garnet_radv_v021_hic_read_max_bytes("-1") == 0ull);
    assert(garnet_radv_v021_hic_read_max_bytes("abc") == 0ull);
    assert(garnet_radv_v021_hic_read_max_bytes("64kb") == 0ull);
    assert(garnet_radv_v021_hic_read_max_bytes("9999999999999999999999") == 0ull);

    // Bidirectional tiered policy: writes full-size, reads <= threshold only
    assert(garnet_radv_v021_hic_should_use_write(1, 1, 16ull) == 1);
    assert(garnet_radv_v021_hic_should_use_write(1, 1, 65536ull) == 1);
    assert(garnet_radv_v021_hic_should_use_write(1, 1, 16ull * 1024ull * 1024ull) == 1);
    assert(garnet_radv_v021_hic_should_use_write(1, 1, 0ull) == 0);
    assert(garnet_radv_v021_hic_should_use_write(0, 1, 4096ull) == 0);
    assert(garnet_radv_v021_hic_should_use_write(1, 0, 4096ull) == 0);

    assert(garnet_radv_v021_hic_should_use_read(1, 1, 16ull, 65536ull) == 1);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 65536ull, 65536ull) == 1);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 65537ull, 65536ull) == 0);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 4ull * 1024ull * 1024ull, 65536ull) == 0);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 65537ull, 131072ull) == 1);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 131073ull, 131072ull) == 0);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 16ull, 0ull) == 0);
    assert(garnet_radv_v021_hic_should_use_read(1, 1, 0ull, 65536ull) == 0);
    assert(garnet_radv_v021_hic_should_use_read(0, 1, 16ull, 65536ull) == 0);
    assert(garnet_radv_v021_hic_should_use_read(1, 0, 16ull, 65536ull) == 0);

    // Vulkan texel-unit memoryRowLength / memoryImageHeight calculation
    uint32_t rowLen = 0, imgH = 0;
    uint64_t packed = 0;
    assert(garnet_radv_v021_hic_compute_memory_strides(64, 32, 1, 4, 0, 256, 0, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 64 && imgH == 0 && packed == 8192ull);

    assert(garnet_radv_v021_hic_compute_memory_strides(64, 32, 1, 4, 0, 320, 0, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 80 && imgH == 0 && packed == 8192ull);

    assert(garnet_radv_v021_hic_compute_memory_strides(16, 1, 1, 4, 0, 0, 0, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 0 && imgH == 0 && packed == 64ull);

    // 4x4 block-compressed 2D (rowLen in texels = rowBlocks * 4)
    assert(garnet_radv_v021_hic_compute_memory_strides(64, 32, 1, 16, 1, 256, 0, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 64 && imgH == 0 && packed == 2048ull);
    assert(garnet_radv_v021_hic_compute_memory_strides(5, 5, 1, 16, 1, 32, 0, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 8 && imgH == 0 && packed == 64ull);

    // 3D uncompressed and 3D 4x4 block-compressed
    assert(garnet_radv_v021_hic_compute_memory_strides(16, 8, 4, 4, 0, 64, 640, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 16 && imgH == 10 && packed == 2048ull);
    assert(garnet_radv_v021_hic_compute_memory_strides(16, 8, 2, 16, 1, 64, 192, &rowLen, &imgH, &packed) == 1);
    assert(rowLen == 16 && imgH == 12 && packed == 256ull);

    // Fail-closed invalid strides / dimensions
    assert(garnet_radv_v021_hic_compute_memory_strides(64, 32, 1, 4, 0, 258, 0, &rowLen, &imgH, &packed) == 0);
    assert(garnet_radv_v021_hic_compute_memory_strides(64, 32, 1, 4, 0, 128, 0, &rowLen, &imgH, &packed) == 0);
    assert(garnet_radv_v021_hic_compute_memory_strides(64, 32, 1, 4, 0, 0, 0, &rowLen, &imgH, &packed) == 0);
    assert(garnet_radv_v021_hic_compute_memory_strides(16, 8, 4, 4, 0, 64, 514, &rowLen, &imgH, &packed) == 0);
    assert(garnet_radv_v021_hic_compute_memory_strides(16, 8, 4, 4, 0, 64, 256, &rowLen, &imgH, &packed) == 0);
    assert(garnet_radv_v021_hic_compute_memory_strides(0, 8, 1, 4, 0, 64, 0, &rowLen, &imgH, &packed) == 0);
    assert(garnet_radv_v021_hic_compute_memory_strides(16, 8, 1, 0, 0, 64, 0, &rowLen, &imgH, &packed) == 0);
}

static void test_mtl4_bda_fast_path(void) {
    rdna4x_v4_stage_plan_t sp;
    memset(&sp, 0, sizeof sp);
    sp.stage = RDNA4X_V4_STAGE_KERNEL;
    sp.push_offset = 0;
    sp.push_size = 64;
    sp.npush = 6;
    sp.push[0] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_class = RDNA4X_V4_SLOT_BUFFER, .slot_index = 0, .offset = 0, .size = 8 };
    sp.push[1] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_class = RDNA4X_V4_SLOT_BUFFER, .slot_index = 1, .offset = 8, .size = 8 };
    sp.push[2] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_class = RDNA4X_V4_SLOT_BUFFER, .slot_index = 2, .offset = 16, .size = 8 };
    sp.push[3] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_class = RDNA4X_V4_SLOT_TEXTURE, .slot_index = 0, .offset = 24, .size = 8 };
    sp.push[4] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_SLOT_GUEST_BASE, .slot_class = RDNA4X_V4_SLOT_SAMPLER, .slot_index = 0, .offset = 32, .size = 8 };
    sp.push[5] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_VBUF_STRIDE, .slot_class = RDNA4X_V4_SLOT_BUFFER, .slot_index = 1, .offset = 40, .size = 4 };
    assert(garnet_radv_v021_mtl4_stage_plan_fast_ok(&sp) == 1);

    // Reject push fields needing ObjC resource metadata
    const uint32_t badKinds[] = {
        RDNA4X_V4_PF_UNKNOWN,
        RDNA4X_V4_PF_SLOT_BOUNDS,
        RDNA4X_V4_PF_SLOT_BIND_OFFSET,
        RDNA4X_V4_PF_PRIVATE_ARENA_ADDR,
        RDNA4X_V4_PF_TEX_LEVELS,
        RDNA4X_V4_PF_TEX_LEVEL_BASE,
        RDNA4X_V4_PF_TEX_INT_CHANNELS,
        RDNA4X_V4_PF_BICUBIC_TEXELS,
        RDNA4X_V4_PF_FETCHED_COLOR,
        RDNA4X_V4_PF_INSTANCE_COUNT,
        RDNA4X_V4_PF_RT_SIDECAR_ADDR,
        RDNA4X_V4_PF_INDIRECT_RANGE,
    };
    for (size_t i = 0; i < sizeof(badKinds) / sizeof(badKinds[0]); ++i) {
        rdna4x_v4_stage_plan_t bad = sp;
        bad.push[bad.npush++] = (rdna4x_v4_push_entry_t){ .kind = badKinds[i], .offset = 44, .size = 8 };
        assert(garnet_radv_v021_mtl4_stage_plan_fast_ok(&bad) == 0);
    }

    // Reject sparse texture specialization key
    rdna4x_v4_stage_plan_t sparseSp = sp;
    sparseSp.nspec = 1;
    sparseSp.spec[0] = (rdna4x_v4_stage_spec_t){ .id = 0, .kind = RDNA4X_V4_SPEC_SPARSE_TEXTURE, .index = 0 };
    assert(garnet_radv_v021_mtl4_stage_plan_fast_ok(&sparseSp) == 0);

    // Eligibility gate matrix
    const garnet_mtl4_v4_fast_gate_t baseGate = {
        .has_table = 1,
        .is_v4_bindless = 1,
    };
    assert(garnet_radv_v021_mtl4_v4_fast_eligible(&baseGate, &sp) == 1);
    assert(garnet_radv_v021_mtl4_v4_fast_eligible(NULL, &sp) == 0);
    assert(garnet_radv_v021_mtl4_v4_fast_eligible(&baseGate, NULL) == 0);

    garnet_mtl4_v4_fast_gate_t g = baseGate; g.has_table = 0; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.is_v4_bindless = 0; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.is_noop = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.is_tensor_matrix = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.is_mps_wmma = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.has_arg_tables = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.has_addr_reg = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.has_dirty_managed = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.has_io_touches = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.has_ro_bufs = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.has_icb_or_rt = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.is_icb = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.nset0 = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.nvtx_bindings = 1; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);
    g = baseGate; g.private_arena_slot_bytes = 64; assert(garnet_radv_v021_mtl4_v4_fast_eligible(&g, &sp) == 0);

    // Direct slot packing into rdna4x_v4_stage_inputs_t + rdna4x_v4_pack_stage_push
    rdna4mtl4_arguments args;
    assert(rdna4mtl4_arguments_init(&args, 4, 2, 2, true, true));
    assert(rdna4mtl4_argument_write(&args, 0, (rdna4mtl4_binding){ .kind = RDNA4MTL4_ADDRESS, .value = 0x100001000ull }));
    assert(rdna4mtl4_argument_write(&args, 1, (rdna4mtl4_binding){ .kind = RDNA4MTL4_ADDRESS_STRIDED, .value = 0x100002000ull, .stride = 48ull }));
    // Slot 2 left nil -> falls back to zero_addr in push packing
    const uint64_t texId = (UINT64_C(1) << 32) | 7ull;
    const uint64_t smpId = (UINT64_C(2) << 32) | 3ull;
    assert(rdna4mtl4_argument_write(&args, 0, (rdna4mtl4_binding){ .kind = RDNA4MTL4_TEXTURE, .value = texId }));
    assert(rdna4mtl4_argument_write(&args, 0, (rdna4mtl4_binding){ .kind = RDNA4MTL4_SAMPLER, .value = smpId }));

    sp.push[sp.npush++] = (rdna4x_v4_push_entry_t){ .kind = RDNA4X_V4_PF_CONSTEXPR_SAMPLER, .slot_index = 0, .offset = 44, .size = 4 };
    const uint32_t constexprIdx[1] = { 11u };
    const uint64_t zeroAddr = 0x200000000ull;

    rdna4x_v4_stage_inputs_t sinp;
    assert(garnet_radv_v021_mtl4_fill_v4_stage_inputs(&sp, &args, constexprIdx, 1, zeroAddr, 1, &sinp) == 1);
    assert(sinp.buf_gpu_addr[0] == 0x100001000ull && sinp.buf_bind_offset[0] == 0ull);
    assert(sinp.buf_gpu_addr[1] == 0x100002000ull && sinp.vbuf_stride[1] == 48u);
    assert(sinp.buf_gpu_addr[2] == 0ull);
    assert(sinp.tex_res_id[0] == texId);
    assert(sinp.samp_res_id[0] == smpId);
    assert(sinp.constexpr_samp_idx[0] == 11u);

    uint8_t pushBuf[RDNA4X_V4_MAX_PUSH_BYTES];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(&sp, &sinp, pushBuf, sizeof pushBuf, NULL, 0) == 0);
    uint64_t p0 = 0, p1 = 0, p2 = 0, pt = 0, ps = 0;
    uint32_t stride = 0, cs = 0;
    memcpy(&p0, pushBuf + 0, 8);
    memcpy(&p1, pushBuf + 8, 8);
    memcpy(&p2, pushBuf + 16, 8);
    memcpy(&pt, pushBuf + 24, 8);
    memcpy(&ps, pushBuf + 32, 8);
    memcpy(&stride, pushBuf + 40, 4);
    memcpy(&cs, pushBuf + 44, 4);
    assert(p0 == 0x100001000ull - RDNA4X_V4_SLOT_GUEST_BIAS);
    assert(p1 == 0x100002000ull - RDNA4X_V4_SLOT_GUEST_BIAS);
    assert(p2 == zeroAddr - RDNA4X_V4_SLOT_GUEST_BIAS);
    assert(pt == texId);
    assert(ps == smpId);
    assert(stride == 48u);
    assert(cs == 11u);

    // Fail-closed checks: strided disallowed on fragment stage, tensor resource, invalid zero-index resId
    assert(garnet_radv_v021_mtl4_fill_v4_stage_inputs(&sp, &args, constexprIdx, 1, zeroAddr, 0, &sinp) == 0);

    rdna4mtl4_arguments tensorArgs = args;
    assert(rdna4mtl4_argument_write(&tensorArgs, 0, (rdna4mtl4_binding){ .kind = RDNA4MTL4_BUFFER_RESOURCE, .value = 99ull }));
    assert(garnet_radv_v021_mtl4_fill_v4_stage_inputs(&sp, &tensorArgs, constexprIdx, 1, zeroAddr, 1, &sinp) == 0);

    rdna4mtl4_arguments badSmpArgs = args;
    assert(rdna4mtl4_argument_write(&badSmpArgs, 0, (rdna4mtl4_binding){ .kind = RDNA4MTL4_SAMPLER, .value = (UINT64_C(3) << 32) }));
    assert(garnet_radv_v021_mtl4_fill_v4_stage_inputs(&sp, &badSmpArgs, constexprIdx, 1, zeroAddr, 1, &sinp) == 0);
}

int main(void) {
    test_unified_layouts_and_hazards();
    test_hic_eligibility_and_thresholds();
    test_mtl4_bda_fast_path();
    puts("test-radv-v021: PASS");
    return 0;
}
