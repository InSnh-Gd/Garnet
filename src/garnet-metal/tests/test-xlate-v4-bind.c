// test-xlate-v4-bind.c - Behavioral unit tests for ABI v4 bind_plan JSON parsing,
// PushConstant + ArgumentTable spill packing, dynamic SpecKey (DeepThreadgroup),
// Set-1 Bindless heap layout/allocator, and optional live libgarnetxlate roundtrip.
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../garnet_xlate_v4_bind.h"

static void test_bind_plan_parse_and_pack_compute(void) {
    static const char json[] =
        "{"
        "\"abi_version\":4,"
        "\"bind_plan\":{"
        "  \"push_window\":256,"
        "  \"push_range_offset\":0,"
        "  \"push_range_size\":80,"
        "  \"push_stage_mask\":32,"
        "  \"uses_bindless_heap\":1,"
        "  \"binds_kernel_buffers\":0,"
        "  \"private_arena_slot_bytes\":64,"
        "  \"needs_zero_address\":1,"
        "  \"set0\":[{\"binding\":0,\"vk_type\":7,\"count\":1,\"stage_mask\":32,\"source_kind\":1,\"slot_stage\":2,\"slot_index\":0}],"
        "  \"constexpr_samplers\":[{\"set1_binding\":2,\"mag_filter\":1,\"min_filter\":1,\"mipmap_mode\":1,"
        "    \"addr_u\":0,\"addr_v\":2,\"addr_w\":2,\"border_color\":0,\"compare_enable\":0,\"compare_op\":0,"
        "    \"reduction_mode\":1,\"max_anisotropy\":4.0,\"min_lod\":0.0,\"max_lod\":8.0,\"mip_lod_bias\":0.5}],"
        "  \"stages\":[{"
        "    \"stage\":2,\"vk_stage\":32,\"entry\":\"main_kernel\",\"required_subgroup_size\":32,"
        "    \"argument_table_size\":32,\"has_tail_word\":1,\"tail_word\":76,\"push_offset\":0,\"push_size\":80,"
        "    \"spec\":["
        "      {\"id\":0,\"kind\":0,\"index\":0,\"default_val\":1},"
        "      {\"id\":1,\"kind\":1,\"index\":0,\"default_val\":1},"
        "      {\"id\":2,\"kind\":2,\"index\":0,\"default_val\":1},"
        "      {\"id\":3,\"kind\":3,\"index\":0,\"default_val\":1},"
        "      {\"id\":4,\"kind\":4,\"index\":0,\"default_val\":0},"
        "      {\"id\":5,\"kind\":5,\"index\":0,\"default_val\":1},"
        "      {\"id\":6,\"kind\":6,\"index\":0,\"default_val\":1},"
        "      {\"id\":7,\"kind\":7,\"index\":0,\"default_val\":1},"
        "      {\"id\":8,\"kind\":8,\"index\":0,\"default_val\":0},"
        "      {\"id\":9,\"kind\":9,\"index\":0,\"default_val\":256}"
        "    ],"
        "    \"push\":["
        "      {\"kind\":1,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":0,\"size\":8},"
        "      {\"kind\":2,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":8,\"size\":8},"
        "      {\"kind\":2,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":1,\"in_arg_table\":0,\"offset\":16,\"size\":8},"
        "      {\"kind\":3,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":24,\"size\":8},"
        "      {\"kind\":5,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":32,\"size\":8},"
        "      {\"kind\":6,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":40,\"size\":8},"
        "      {\"kind\":7,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":1,\"offset\":0,\"size\":32},"
        "      {\"kind\":2,\"slot_stage\":2,\"slot_class\":1,\"slot_index\":3,\"in_arg_table\":0,\"offset\":48,\"size\":8},"
        "      {\"kind\":2,\"slot_stage\":2,\"slot_class\":2,\"slot_index\":1,\"in_arg_table\":0,\"offset\":56,\"size\":8},"
        "      {\"kind\":13,\"slot_stage\":2,\"slot_class\":2,\"slot_index\":0,\"in_arg_table\":0,\"offset\":64,\"size\":4},"
        "      {\"kind\":4,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":0,\"in_arg_table\":0,\"offset\":68,\"size\":4}"
        "    ]"
        "  }],"
        "  \"vertex_bindings\":[],"
        "  \"vertex_attributes\":[]"
        "}"
        "}";

    rdna4x_v4_bind_plan_t plan;
    char err[256] = "";
    assert(rdna4x_v4_bind_plan_parse(json, sizeof(json) - 1u, &plan, err, sizeof err) == 0);
    assert(plan.abi_version == 4u);
    assert(plan.push_range_size == 80u);
    assert(plan.uses_bindless_heap == 1u);
    assert(plan.private_arena_slot_bytes == 64u);
    assert(plan.nset0 == 1u && plan.set0[0].source_kind == RDNA4X_V4_SET0_SRC_BUFFER);
    assert(plan.nconstexpr == 1u && fabsf(plan.constexpr_samplers[0].max_anisotropy - 4.0f) < 1e-5f);

    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_KERNEL);
    assert(sp != NULL);
    assert(strcmp(sp->entry, "main_kernel") == 0);
    assert(sp->required_subgroup_size == 32u);
    assert(sp->has_tail_word == 1u && sp->tail_word == 76u);
    assert(sp->argument_table_size == 32u);
    assert(sp->nspec == 10u);
    assert(sp->npush == 11u);

    /* Pack PushConstants + spilled ArgumentTable; pre-poison TailWord to verify zeroing. */
    rdna4x_v4_stage_inputs_t in;
    memset(&in, 0, sizeof in);
    in.arg_table_addr = UINT64_C(0x200000000);
    /* Slot 0: low VA < 2 GiB (verifies wrapping mod 2^64). Slot 1: nil -> falls back to zero_addr. */
    in.buf_gpu_addr[0] = UINT64_C(0x00400000);
    in.buf_bind_offset[0] = 64u;
    in.buf_length[0] = UINT64_C(0x180000000); /* 6 GiB -> SlotBounds clamps to UINT32_MAX - 1 */
    in.buf_desc_residual[0] = 64u;
    in.zero_addr = UINT64_C(0x300000000);
    in.private_arena_addr = UINT64_C(0x400000000);
    in.tex_res_id[3] = rdna4x_v4_encode_resource_id(7u, 0xAABBCCDDu);
    in.samp_res_id[1] = rdna4x_v4_encode_resource_id(5u, 0x11223344u);
    in.constexpr_samp_idx[0] = 9u;
    const uint32_t fg[3] = { 1u, 2u, 3u }, loc[3] = { 4u, 2u, 3u }, grid[3] = { 10u, 20u, 30u };
    assert(rdna4x_v4_pack_dispatch_region(in.dispatch_region, fg, loc, grid, 0u) == 0);

    uint8_t pushBuf[256];
    uint8_t argBuf[32];
    memset(pushBuf, 0xFF, sizeof pushBuf);
    memset(argBuf, 0xAA, sizeof argBuf);
    assert(rdna4x_v4_pack_stage_push(sp, &in, pushBuf, sizeof pushBuf, argBuf, sizeof argBuf) == 0);

    uint64_t u64 = 0;
    uint32_t u32 = 0;
    memcpy(&u64, pushBuf + 0, 8);  assert(u64 == UINT64_C(0x200000000));
    memcpy(&u64, pushBuf + 8, 8);  assert(u64 == (UINT64_C(0x00400040) - RDNA4X_V4_SLOT_GUEST_BIAS));
    memcpy(&u64, pushBuf + 16, 8); assert(u64 == (UINT64_C(0x300000000) - RDNA4X_V4_SLOT_GUEST_BIAS));
    memcpy(&u32, pushBuf + 24, 4); assert(u32 == 64u);
    memcpy(&u32, pushBuf + 28, 4); assert(u32 == UINT32_MAX - 1u);
    memcpy(&u64, pushBuf + 32, 8); assert(u64 == UINT64_C(0x300000000));
    memcpy(&u64, pushBuf + 40, 8); assert(u64 == UINT64_C(0x400000000));
    memcpy(&u64, pushBuf + 48, 8); assert(u64 == in.tex_res_id[3]);
    memcpy(&u64, pushBuf + 56, 8); assert(u64 == in.samp_res_id[1]);
    memcpy(&u32, pushBuf + 64, 4); assert(u32 == 9u);
    memcpy(&u32, pushBuf + 68, 4); assert(u32 == 64u);
    memcpy(&u32, pushBuf + 76, 4); assert(u32 == 0u); /* TailWord MUST be zeroed */

    /* Spilled DispatchRegion in argBuf matches upstream region_bytes([1,2,3], [10,20,30], [4,2,3]). */
    uint32_t dr[8];
    memcpy(dr, argBuf, 32);
    assert(dr[0] == 1u && dr[1] == 2u && dr[2] == 3u);
    assert(dr[3] == (3u | (1u << 10) | (2u << 20)));
    assert(dr[4] == 10u && dr[5] == 20u && dr[6] == 30u && dr[7] == 0u);

    /* Dynamic VkSpecializationInfo: shallow (8x8x1=64) vs deep (16x16x1=256). */
    VkSpecializationMapEntry me[RDNA4X_V4_MAX_SPEC];
    uint32_t vals[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo si;
    const uint32_t tgLens[1] = { 4096u };
    rdna4x_v4_spec_ctx_t sctx = { { 8u, 8u, 1u }, 0u, 0, tgLens, 1u, 1u, 1u };
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &si) == 0);
    assert(si.mapEntryCount == 10u);
    assert(vals[3] == 64u && vals[4] == 0u && vals[5] == 8u && vals[6] == 8u && vals[7] == 1u && vals[9] == 4096u);

    sctx.local_xyz[0] = 16u; sctx.local_xyz[1] = 16u; sctx.local_xyz[2] = 1u; sctx.multi_region = 1;
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &si) == 0);
    assert(vals[3] == 256u && vals[4] == 1u && vals[5] == 256u && vals[6] == 1u && vals[7] == 1u && vals[8] == 1u);

    /* Constexpr sampler CI preserves reduction mode chain. */
    VkSamplerReductionModeCreateInfo red;
    VkSamplerCreateInfo sci = rdna4x_v4_constexpr_sampler_ci(&plan.constexpr_samplers[0], &red);
    assert(sci.magFilter == VK_FILTER_LINEAR && sci.anisotropyEnable == VK_TRUE);
    assert(sci.pNext == &red && red.reductionMode == VK_SAMPLER_REDUCTION_MODE_MIN);
}

static void test_heap_caps_and_slot_allocator(void) {
    rdna4x_v4_heap_caps_t c = rdna4x_v4_clamp_heap_caps(1000000u, 500000u, 3000u, 1000000u, 500000u);
    assert(c.sampled_images == 65536u);
    assert(c.storage_images == 65536u);
    assert(c.samplers_per_array == 1000u);
    VkDescriptorSetLayoutBinding b[RDNA4X_V4_HEAP_BINDING_COUNT];
    VkDescriptorBindingFlags f[RDNA4X_V4_HEAP_BINDING_COUNT];
    rdna4x_v4_heap_layout_bindings(&c, b, f);
    assert(b[RDNA4X_V4_HEAP_BINDING_SAMPLED_IMAGES].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    assert(b[RDNA4X_V4_HEAP_BINDING_STORAGE_IMAGES].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
    assert(b[RDNA4X_V4_HEAP_BINDING_SAMPLERS_PLAIN].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER);
    assert(b[RDNA4X_V4_HEAP_BINDING_SAMPLERS_COMPARE].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER);
    assert(b[RDNA4X_V4_HEAP_BINDING_SAMPLERS_INTEGER].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER);
    assert(b[RDNA4X_V4_HEAP_BINDING_UNIFORM_TEXEL_BUFS].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER);
    assert(b[RDNA4X_V4_HEAP_BINDING_STORAGE_TEXEL_BUFS].descriptorType == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER);
    for (uint32_t i = 0; i < RDNA4X_V4_HEAP_BINDING_COUNT; i++) {
        assert(b[i].binding == i);
        assert((f[i] & VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT) != 0u);
    }

    rdna4x_v4_slot_alloc_t a;
    assert(rdna4x_v4_slot_alloc_init(&a, 4u) == 0);
    assert(rdna4x_v4_slot_alloc_take(&a) == 1u);
    assert(rdna4x_v4_slot_alloc_take(&a) == 2u);
    assert(rdna4x_v4_slot_alloc_take(&a) == 3u);
    assert(rdna4x_v4_slot_alloc_take(&a) == 0u); /* exhausted */
    rdna4x_v4_slot_alloc_give(&a, 2u);
    assert(rdna4x_v4_slot_alloc_take(&a) == 2u); /* reused */
    assert(rdna4x_v4_slot_alloc_take(&a) == 0u);
    rdna4x_v4_slot_alloc_destroy(&a);
}

static void test_fail_closed_bad_json(void) {
    rdna4x_v4_bind_plan_t plan;
    char err[128] = "";
    const char *wrongAbi = "{\"abi_version\":3,\"bind_plan\":{}}";
    assert(rdna4x_v4_bind_plan_parse(wrongAbi, strlen(wrongAbi), &plan, err, sizeof err) != 0);
    const char *missingPlan = "{\"abi_version\":4}";
    assert(rdna4x_v4_bind_plan_parse(missingPlan, strlen(missingPlan), &plan, err, sizeof err) != 0);
    const char *truncated = "{\"abi_version\":4,\"bind_plan\":{\"push_window\":";
    assert(rdna4x_v4_bind_plan_parse(truncated, strlen(truncated), &plan, err, sizeof err) != 0);
}

int main(void) {
    test_bind_plan_parse_and_pack_compute();
    test_heap_caps_and_slot_allocator();
    test_fail_closed_bad_json();
    puts("test-xlate-v4-bind: PASS");
    return 0;
}
