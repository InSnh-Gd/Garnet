#include "garnet_mtl4_pure.h"

#include <assert.h>
#include <stdio.h>

static void test_reset_does_not_recycle_live_buffers(void) {
    rdna4mtl4_allocator allocator = {0};
    rdna4mtl4_command first = {0}, second = {0};
    assert(!rdna4mtl4_command_submit(&first));
    assert(rdna4mtl4_command_begin(&first, &allocator));
    assert(!rdna4mtl4_command_begin(&first, &allocator));
    assert(!rdna4mtl4_allocator_reset(&allocator));
    assert(!rdna4mtl4_command_submit(&first));
    assert(rdna4mtl4_command_end(&first));
    assert(rdna4mtl4_command_begin(&second, &allocator));
    assert(rdna4mtl4_command_end(&second));
    assert(rdna4mtl4_command_submit(&first));
    assert(rdna4mtl4_command_submit(&second));
    assert(!rdna4mtl4_command_discard(&first));
    assert(!rdna4mtl4_allocator_reset(&allocator));
    assert(rdna4mtl4_command_retire(&second));
    assert(!rdna4mtl4_command_retire(&second));
    assert(!rdna4mtl4_allocator_reset(&allocator));
    assert(rdna4mtl4_command_retire(&first));
    assert(rdna4mtl4_allocator_reset(&allocator));
    assert(rdna4mtl4_command_begin(&first, &allocator));
    assert(rdna4mtl4_command_discard(&first));
    assert(rdna4mtl4_allocator_reset(&allocator));
}

static void test_reset_invalidates_old_recordings_only_in_its_pool(void) {
    rdna4mtl4_allocator allocator = {0}, unrelated = {0};
    rdna4mtl4_command stale = {0}, other = {0};
    assert(rdna4mtl4_command_begin(&stale, &allocator));
    assert(rdna4mtl4_command_end(&stale));
    assert(rdna4mtl4_command_begin(&other, &unrelated));
    assert(rdna4mtl4_command_end(&other));
    assert(rdna4mtl4_allocator_reset(&allocator));
    assert(!rdna4mtl4_command_submit(&stale));
    assert(rdna4mtl4_command_submit(&other));
    assert(rdna4mtl4_command_begin(&stale, &allocator));
    assert(rdna4mtl4_command_end(&stale));
    assert(rdna4mtl4_command_submit(&stale));
    assert(rdna4mtl4_command_retire(&stale));
    assert(rdna4mtl4_command_retire(&other));
}

static void test_address_range_must_fit_one_registered_buffer(void) {
    const VkBuffer first = (VkBuffer)(uintptr_t)1, second = (VkBuffer)(uintptr_t)2;
    const VkDeviceAddress base = UINT64_C(0x100000000);
    rdna4mtl4_bda_entry entries[2];
    garnet_bda_map_t map = {.entries = entries, .capacity = 2};
    VkBuffer buffer;
    VkDeviceSize offset;
    assert(rdna4mtl4_bda_insert(&map, base + 16, 8, second));
    assert(!rdna4mtl4_bda_insert(&map, base + 8, 9, first));
    assert(!rdna4mtl4_bda_insert(&map, UINT64_MAX - 3, 5, first));
    assert(rdna4mtl4_bda_insert(&map, base, 16, first));
    assert(!rdna4mtl4_bda_insert(&map, base + 32, 8, first));
    assert(rdna4mtl4_bda_lookup(&map, base + 11, 5, &buffer, &offset) && buffer == first && offset == 11);
    assert(!rdna4mtl4_bda_lookup(&map, base + 11, 6, &buffer, &offset));
    assert(rdna4mtl4_bda_lookup(&map, base + 16, 8, &buffer, &offset) && buffer == second && offset == 0);
    assert(!rdna4mtl4_bda_lookup(&map, base + 24, 1, &buffer, &offset));
    assert(!rdna4mtl4_bda_lookup(&map, base, 0, &buffer, &offset));
    assert(!rdna4mtl4_bda_remove(&map, base, second));
    assert(rdna4mtl4_bda_remove(&map, base, first));
    assert(!rdna4mtl4_bda_lookup(&map, base + 11, 5, &buffer, &offset));
    assert(rdna4mtl4_bda_insert(&map, base + 32, 8, first));
    assert(rdna4mtl4_bda_lookup(&map, base + 23, 1, &buffer, &offset) && buffer == second && offset == 7);
}

static void test_barrier_scopes_cover_compute_copy_and_render_writes(void) {
    VkMemoryBarrier2 barrier;
    assert(rdna4mtl4_barrier((1ull << 27) | (1ull << 28), 1ull << 1, 1, 0, &barrier));
    assert(barrier.sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    assert((barrier.srcStageMask & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0);
    assert((barrier.srcStageMask & VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT) != 0);
    assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
    assert(barrier.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
}

static void test_execution_barrier_and_unavailable_stages(void) {
    VkMemoryBarrier2 barrier;
    assert(rdna4mtl4_barrier(INT64_MAX, 1ull << 27, 0, 0, &barrier));
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    assert(barrier.srcAccessMask == 0 && barrier.dstAccessMask == 0);
    const VkPipelineStageFlags2 mesh = VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT;
    const VkPipelineStageFlags2 task = VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT;
    const VkPipelineStageFlags2 accel = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    assert(!rdna4mtl4_barrier(1ull << 26, 1ull << 27, 1, 0, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 27, 1ull << 29, 1, mesh | task, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 27, (1ull << 3) | (1ull << 4), 1, mesh, &barrier));
    assert(!rdna4mtl4_barrier(1ull << 27, 1ull << 28, 4, 0, &barrier));
    assert(rdna4mtl4_barrier(1ull << 29, (1ull << 3) | (1ull << 4), 2, mesh | task | accel, &barrier));
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_TASK_SHADER_BIT_EXT) != 0);
    assert((barrier.dstStageMask & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) != 0);
    assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
}

static void test_argument_table_keeps_binding_banks_and_bounds(void) {
    rdna4mtl4_arguments table;
    rdna4mtl4_binding binding;
    assert(!rdna4mtl4_arguments_init(&table, 32, 128, 16, false, false));
    assert(!rdna4mtl4_arguments_init(&table, 31, 129, 16, false, false));
    assert(!rdna4mtl4_arguments_init(&table, 31, 128, 17, false, false));
    assert(rdna4mtl4_arguments_init(&table, 31, 128, 16, false, true));
    assert(rdna4mtl4_argument_write(&table, 30, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, 0x2000, 32}));
    assert(rdna4mtl4_argument_write(&table, 127, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0x44, 0}));
    assert(rdna4mtl4_argument_write(&table, 15, (rdna4mtl4_binding){RDNA4MTL4_SAMPLER, 0x55, 0}));
    assert(!rdna4mtl4_argument_write(&table, 31, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS, 0x3000, 0}));
    assert(!rdna4mtl4_argument_write(&table, 128, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0x66, 0}));
    assert(!rdna4mtl4_argument_write(&table, 16, (rdna4mtl4_binding){RDNA4MTL4_SAMPLER, 0x77, 0}));
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 30, &binding));
    assert(binding.kind == RDNA4MTL4_ADDRESS_STRIDED && binding.value == 0x2000 && binding.stride == 32);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 127, &binding) && binding.value == 0x44);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_SAMPLER, 15, &binding) && binding.value == 0x55);
    assert(rdna4mtl4_argument_write(&table, 30, (rdna4mtl4_binding){RDNA4MTL4_BUFFER_RESOURCE, 0x99, 0}));
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 30, &binding));
    assert(binding.kind == RDNA4MTL4_BUFFER_RESOURCE && binding.value == 0x99 && binding.stride == 0);
}

static void test_argument_table_distinguishes_unset_from_explicit_nil(void) {
    rdna4mtl4_arguments table;
    rdna4mtl4_binding binding;
    assert(rdna4mtl4_arguments_init(&table, 1, 1, 0, false, false));
    assert(table.generation == 1);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 0, &binding) && binding.kind == RDNA4MTL4_UNSET);
    assert(rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0, 0}));
    assert(table.generation == 2);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 0, &binding) && binding.kind == RDNA4MTL4_NIL);
    assert(!rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, 0x2000, 0}));
    assert(table.generation == 2);
    table.generation = UINT64_MAX;
    assert(rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS, 0x2000, 0}));
    assert(table.generation == 1);
    assert(rdna4mtl4_arguments_init(&table, 1, 1, 0, true, false));
    assert(table.generation == 1);
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 0, &binding) && binding.kind == RDNA4MTL4_NIL);
    assert(!rdna4mtl4_argument_read(&table, RDNA4MTL4_SAMPLER, 0, &binding));
}

static void test_narrow_compute_barrier_mask_table(void) {
    VkMemoryBarrier2 barrier;
    const VkPipelineStageFlags2 narrowDstStage =
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    const VkAccessFlags2 narrowDstAccess =
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
        VK_ACCESS_2_UNIFORM_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
        VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;

    assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH,
                             RDNA4MTL4_VISIBILITY_DEVICE, 0, &barrier));
    assert(barrier.sType == VK_STRUCTURE_TYPE_MEMORY_BARRIER_2);
    assert(barrier.srcStageMask == VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    assert(barrier.srcAccessMask == VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    assert(barrier.dstStageMask == narrowDstStage);
    assert(barrier.dstAccessMask == narrowDstAccess);

    // Execution-only Dispatch->Dispatch stays access-free.
    assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH, 0, 0, &barrier));
    assert(barrier.srcStageMask == narrowDstStage && barrier.dstStageMask == narrowDstStage);
    assert(barrier.srcAccessMask == 0 && barrier.dstAccessMask == 0);

    // Resource-alias visibility keeps full memory accesses even for Dispatch->Dispatch.
    const uint64_t broadVis[] = {
        RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS,
        RDNA4MTL4_VISIBILITY_DEVICE | RDNA4MTL4_VISIBILITY_RESOURCE_ALIAS,
    };
    for (size_t i = 0; i < sizeof(broadVis) / sizeof(broadVis[0]); ++i) {
        assert(rdna4mtl4_barrier(RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH, broadVis[i], 0, &barrier));
        assert(barrier.srcStageMask == narrowDstStage && barrier.dstStageMask == narrowDstStage);
        assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
        assert(barrier.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
    }

    // Any non-Dispatch stage in after or before keeps broad memory accesses.
    const struct { uint64_t after, before; } broadPairs[] = {
        {RDNA4MTL4_STAGE_DISPATCH | RDNA4MTL4_STAGE_BLIT, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_DISPATCH | RDNA4MTL4_STAGE_BLIT},
        {RDNA4MTL4_STAGE_BLIT, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_BLIT},
        {RDNA4MTL4_STAGE_VERTEX, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, RDNA4MTL4_STAGE_FRAGMENT},
        {INT64_MAX, RDNA4MTL4_STAGE_DISPATCH},
        {RDNA4MTL4_STAGE_DISPATCH, INT64_MAX},
    };
    for (size_t i = 0; i < sizeof(broadPairs) / sizeof(broadPairs[0]); ++i) {
        assert(rdna4mtl4_barrier(broadPairs[i].after, broadPairs[i].before,
                                 RDNA4MTL4_VISIBILITY_DEVICE, 0, &barrier));
        assert(barrier.srcAccessMask == VK_ACCESS_2_MEMORY_WRITE_BIT);
        assert(barrier.dstAccessMask == (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT));
    }
}

static void test_encoder_family_and_segment_routing(void) {
    // Full 2^7 truth table: only non-WS, asyncOn, compute encoder with zero fallbacks routes to COMPUTE.
    for (int mask = 0; mask < 128; ++mask) {
        const int isWs = (mask >> 0) & 1;
        const int asyncOn = (mask >> 1) & 1;
        const int isRender = (mask >> 2) & 1;
        const int needsGfxOnly = (mask >> 3) & 1;
        const int argPrep = (mask >> 4) & 1;
        const int icbOrRt = (mask >> 5) & 1;
        const int incompatTex = (mask >> 6) & 1;
        const rdna4mtl4_family got = rdna4mtl4_encoder_family(
            isWs, asyncOn, isRender, needsGfxOnly, argPrep, icbOrRt, incompatTex);
        const rdna4mtl4_family expected =
            (!isWs && asyncOn && !isRender && !needsGfxOnly && !argPrep && !icbOrRt && !incompatTex)
                ? RDNA4MTL4_FAM_COMPUTE
                : RDNA4MTL4_FAM_GFX;
        assert(got == expected);
    }

    // Segment cap and reservation: alternating GFX <-> COMPUTE never strands on COMPUTE at cap.
    uint32_t out = 99;
    assert(!rdna4mtl4_segment_next(RDNA4MTL4_FAM_GFX, RDNA4MTL4_FAM_COMPUTE, 0, 0, &out) && out == 0);
    assert(rdna4mtl4_segment_next(RDNA4MTL4_FAM_GFX, RDNA4MTL4_FAM_GFX, 0, RDNA4MTL4_MAX_SEGMENTS, &out) && out == 1);
    assert(!rdna4mtl4_segment_next(RDNA4MTL4_FAM_GFX, RDNA4MTL4_FAM_GFX, 1, RDNA4MTL4_MAX_SEGMENTS, &out) && out == 1);

    // Starting on GFX and alternating hits the reserved GFX slot at nseg=7 and stays GFX thereafter.
    rdna4mtl4_family cur = RDNA4MTL4_FAM_GFX;
    uint32_t nseg = 1;
    for (int step = 0; step < 12; ++step) {
        const rdna4mtl4_family want = (step & 1) ? RDNA4MTL4_FAM_GFX : RDNA4MTL4_FAM_COMPUTE;
        if (rdna4mtl4_segment_next(cur, want, nseg, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            assert(out == nseg + 1);
            nseg = out;
            cur = want;
        } else if (cur != want) {
            assert(cur == RDNA4MTL4_FAM_GFX && nseg >= RDNA4MTL4_MAX_SEGMENTS - 1);
        }
    }
    assert(cur == RDNA4MTL4_FAM_GFX && nseg == RDNA4MTL4_MAX_SEGMENTS - 1);

    // Starting on COMPUTE fills all 8 slots ending on GFX, then stays GFX on overflow.
    cur = RDNA4MTL4_FAM_COMPUTE;
    nseg = 1;
    for (int step = 0; step < 12; ++step) {
        const rdna4mtl4_family want = (step & 1) ? RDNA4MTL4_FAM_COMPUTE : RDNA4MTL4_FAM_GFX;
        if (rdna4mtl4_segment_next(cur, want, nseg, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            nseg = out;
            cur = want;
        } else if (cur != want) {
            assert(cur == RDNA4MTL4_FAM_GFX && nseg == RDNA4MTL4_MAX_SEGMENTS);
        }
    }
    assert(cur == RDNA4MTL4_FAM_GFX && nseg == RDNA4MTL4_MAX_SEGMENTS);

    // Render -> Compute -> Compute -> Render yields 3 segments with timeline waits on both transitions.
    const int isRenderSeq[] = {1, 0, 0, 1};
    rdna4mtl4_family segs[RDNA4MTL4_MAX_SEGMENTS];
    uint32_t count = 0;
    for (size_t i = 0; i < sizeof(isRenderSeq) / sizeof(isRenderSeq[0]); ++i) {
        const rdna4mtl4_family want = rdna4mtl4_encoder_family(0, 1, isRenderSeq[i], 0, 0, 0, 0);
        const rdna4mtl4_family active = count ? segs[count - 1] : RDNA4MTL4_FAM_GFX;
        if (rdna4mtl4_segment_next(active, want, count, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            segs[out - 1] = want;
            count = out;
        }
    }
    assert(count == 3);
    assert(segs[0] == RDNA4MTL4_FAM_GFX && segs[1] == RDNA4MTL4_FAM_COMPUTE && segs[2] == RDNA4MTL4_FAM_GFX);
    garnet_async_qorder_t qorder = {0, 0};
    const garnet_async_submit_order_t s0 = garnet_async_qorder_next(&qorder, segs[0] == RDNA4MTL4_FAM_COMPUTE);
    const garnet_async_submit_order_t s1 = garnet_async_qorder_next(&qorder, segs[1] == RDNA4MTL4_FAM_COMPUTE);
    const garnet_async_submit_order_t s2 = garnet_async_qorder_next(&qorder, segs[2] == RDNA4MTL4_FAM_COMPUTE);
    assert(s0.wait_value == 0u && s0.signal_value == 1u);
    assert(s1.wait_value == 1u && s1.signal_value == 2u);
    assert(s2.wait_value == 2u && s2.signal_value == 3u);

    // WindowServer stays on a single GFX segment with zero cross-queue waits.
    count = 0;
    for (size_t i = 0; i < sizeof(isRenderSeq) / sizeof(isRenderSeq[0]); ++i) {
        const rdna4mtl4_family want = rdna4mtl4_encoder_family(1, 1, isRenderSeq[i], 0, 0, 0, 0);
        const rdna4mtl4_family active = count ? segs[count - 1] : RDNA4MTL4_FAM_GFX;
        if (rdna4mtl4_segment_next(active, want, count, RDNA4MTL4_MAX_SEGMENTS, &out)) {
            segs[out - 1] = want;
            count = out;
        }
    }
    assert(count == 1 && segs[0] == RDNA4MTL4_FAM_GFX);
}

static void test_fence_batch_dependency_plan(void) {
    uint64_t ext[4] = {0};
    size_t ext_count = 99;
    {
        // Same-batch producer -> consumer chain needs no external wait.
        const rdna4mtl4_fence_batch_item items[] = {
            {.wait_offset = 0, .wait_count = 0, .update_offset = 0, .update_count = 1},
            {.wait_offset = 0, .wait_count = 1, .update_offset = 1, .update_count = 1},
            {.wait_offset = 1, .wait_count = 2, .update_offset = 2, .update_count = 0},
        };
        const uint64_t waits[] = {10, 10, 20};
        const uint64_t updates[] = {10, 20};
        assert(rdna4mtl4_fence_batch_plan(items, 3, waits, updates, ext, 4, &ext_count));
        assert(ext_count == 0);
    }
    {
        // External waits deduplicate while earlier same-batch updates drop out.
        const rdna4mtl4_fence_batch_item items[] = {
            {.wait_offset = 0, .wait_count = 1, .update_offset = 0, .update_count = 1},
            {.wait_offset = 1, .wait_count = 3, .update_offset = 1, .update_count = 0},
        };
        const uint64_t waits[] = {99, 10, 99, 100};
        const uint64_t updates[] = {10};
        assert(rdna4mtl4_fence_batch_plan(items, 2, waits, updates, ext, 4, &ext_count));
        assert(ext_count == 2 && ext[0] == 99 && ext[1] == 100);
        // Tight output capacity fails closed.
        assert(!rdna4mtl4_fence_batch_plan(items, 2, waits, updates, ext, 1, &ext_count));
    }
    {
        // Reverse-order same-batch consumer before producer fails closed.
        const rdna4mtl4_fence_batch_item items[] = {
            {.wait_offset = 0, .wait_count = 1, .update_offset = 0, .update_count = 0},
            {.wait_offset = 1, .wait_count = 0, .update_offset = 0, .update_count = 1},
        };
        const uint64_t waits[] = {10};
        const uint64_t updates[] = {10};
        assert(!rdna4mtl4_fence_batch_plan(items, 2, waits, updates, ext, 4, &ext_count));
    }
    {
        // Self-cycle and zero tokens fail closed.
        const rdna4mtl4_fence_batch_item self_cycle[] = {
            {.wait_offset = 0, .wait_count = 1, .update_offset = 0, .update_count = 1},
        };
        const uint64_t tok[] = {7}, zero[] = {0};
        assert(!rdna4mtl4_fence_batch_plan(self_cycle, 1, tok, tok, ext, 4, &ext_count));
        assert(!rdna4mtl4_fence_batch_plan(self_cycle, 1, zero, tok, ext, 4, &ext_count));
    }
}

int main(void) {
    test_reset_does_not_recycle_live_buffers();
    test_reset_invalidates_old_recordings_only_in_its_pool();
    test_address_range_must_fit_one_registered_buffer();
    test_barrier_scopes_cover_compute_copy_and_render_writes();
    test_execution_barrier_and_unavailable_stages();
    test_argument_table_keeps_binding_banks_and_bounds();
    test_argument_table_distinguishes_unset_from_explicit_nil();
    test_narrow_compute_barrier_mask_table();
    test_encoder_family_and_segment_routing();
    test_fence_batch_dependency_plan();
    puts("Metal 4 allocator, address lookup, stage barriers, segment routing, argument tables, and batch fences passed");
    return 0;
}
