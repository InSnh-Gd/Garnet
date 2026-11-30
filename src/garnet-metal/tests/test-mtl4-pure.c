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
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 0, &binding) && binding.kind == RDNA4MTL4_UNSET);
    assert(rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_TEXTURE, 0, 0}));
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_TEXTURE, 0, &binding) && binding.kind == RDNA4MTL4_NIL);
    assert(!rdna4mtl4_argument_write(&table, 0, (rdna4mtl4_binding){RDNA4MTL4_ADDRESS_STRIDED, 0x2000, 0}));
    assert(rdna4mtl4_arguments_init(&table, 1, 1, 0, true, false));
    assert(rdna4mtl4_argument_read(&table, RDNA4MTL4_ADDRESS, 0, &binding) && binding.kind == RDNA4MTL4_NIL);
    assert(!rdna4mtl4_argument_read(&table, RDNA4MTL4_SAMPLER, 0, &binding));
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
    test_fence_batch_dependency_plan();
    puts("Metal 4 allocator, address lookup, stage barriers, argument tables, and batch fences passed");
    return 0;
}
