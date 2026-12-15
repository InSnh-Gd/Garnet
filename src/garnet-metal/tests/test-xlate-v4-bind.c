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
#include "../garnet_sampler.h"
#include "../garnet_spvrefl.h"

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

    /* Dynamic VkSpecializationInfo: shallow 2D (16x16x1, Z=1) vs deep Z (2x2x128, Z>64). */
    VkSpecializationMapEntry me[RDNA4X_V4_MAX_SPEC];
    uint32_t vals[RDNA4X_V4_MAX_SPEC];
    VkSpecializationInfo si;
    const uint32_t tgLens[1] = { 4096u };
    rdna4x_v4_spec_ctx_t sctx = {
        .local_xyz = { 16u, 16u, 1u },
        .tg_lengths = tgLens,
        .tg_length_count = 1u,
        .sample_count = 1u,
        .amp_count = 1u,
    };
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &si) == 0);
    assert(si.mapEntryCount == 10u);
    assert(vals[3] == 256u && vals[4] == 0u && vals[5] == 16u && vals[6] == 16u && vals[7] == 1u && vals[9] == 4096u);

    sctx.local_xyz[0] = 2u; sctx.local_xyz[1] = 2u; sctx.local_xyz[2] = 128u; sctx.multi_region = 1;
    assert(rdna4x_v4_build_vk_spec(sp, &sctx, me, vals, &si) == 0);
    assert(vals[3] == 512u && vals[4] == 1u && vals[5] == 512u && vals[6] == 1u && vals[7] == 1u && vals[8] == 1u);

    /* SparseTexture specialization resolves slots 0..63 and 64..127 from sparse_tex_mask_{lo,hi}. */
    rdna4x_v4_stage_plan_t sparseStage;
    memset(&sparseStage, 0, sizeof sparseStage);
    sparseStage.nspec = 3u;
    sparseStage.spec[0] = (rdna4x_v4_stage_spec_t){ 0u, RDNA4X_V4_SPEC_SPARSE_TEXTURE, 0u, 0u };
    sparseStage.spec[1] = (rdna4x_v4_stage_spec_t){ 1u, RDNA4X_V4_SPEC_SPARSE_TEXTURE, 5u, 0u };
    sparseStage.spec[2] = (rdna4x_v4_stage_spec_t){ 2u, RDNA4X_V4_SPEC_SPARSE_TEXTURE, 70u, 0u };
    sctx.sparse_tex_mask_lo = (1ull << 0);
    sctx.sparse_tex_mask_hi = (1ull << 6);
    assert(rdna4x_v4_build_vk_spec(&sparseStage, &sctx, me, vals, &si) == 0);
    assert(si.mapEntryCount == 3u && vals[0] == 1u && vals[1] == 0u && vals[2] == 1u);

    /* TextureSwizzle (kind 13) resolves explicit swizzle words (including all-zero 0u) and keeps
     * default_val when unset in tex_swizzle_mask_{lo,hi}. */
    const uint32_t defaultSwz = rdna4x_v4_pack_texture_swizzle_word(2u, 3u, 4u, 5u);
    const uint32_t bgraOneSwz = rdna4x_v4_pack_texture_swizzle_word(4u, 3u, 2u, 1u);
    const uint32_t zeroSwz    = rdna4x_v4_pack_texture_swizzle_word(0u, 0u, 0u, 0u);
    assert(defaultSwz == 0x0B1Au && zeroSwz == 0u);
    uint32_t swzTable[4] = { bgraOneSwz, zeroSwz, 0u, 0u };
    rdna4x_v4_stage_plan_t swzStage;
    memset(&swzStage, 0, sizeof swzStage);
    swzStage.nspec = 3u;
    swzStage.spec[0] = (rdna4x_v4_stage_spec_t){ 10u, RDNA4X_V4_SPEC_TEXTURE_SWIZZLE, 0u, defaultSwz };
    swzStage.spec[1] = (rdna4x_v4_stage_spec_t){ 11u, RDNA4X_V4_SPEC_TEXTURE_SWIZZLE, 1u, defaultSwz };
    swzStage.spec[2] = (rdna4x_v4_stage_spec_t){ 12u, RDNA4X_V4_SPEC_TEXTURE_SWIZZLE, 2u, defaultSwz };
    sctx.tex_swizzles = swzTable;
    sctx.tex_swizzle_count = 4u;
    sctx.tex_swizzle_mask_lo = (1ull << 0) | (1ull << 1);
    assert(rdna4x_v4_build_vk_spec(&swzStage, &sctx, me, vals, &si) == 0);
    assert(si.mapEntryCount == 3u && vals[0] == bgraOneSwz && vals[1] == zeroSwz && vals[2] == defaultSwz);

    /* PushField::FetchedColor (19u) detection and packing for [[color(n)]] under IdentityDomains. */
    rdna4x_v4_bind_plan_t fetchPlan;
    memset(&fetchPlan, 0, sizeof fetchPlan);
    fetchPlan.nstages = 1u;
    fetchPlan.stages[0].stage = RDNA4X_V4_STAGE_FRAGMENT;
    fetchPlan.stages[0].npush = 2u;
    fetchPlan.stages[0].push[0] = (rdna4x_v4_push_entry_t){
        .kind = RDNA4X_V4_PF_FETCHED_COLOR, .slot_stage = RDNA4X_V4_STAGE_FRAGMENT,
        .slot_index = 0u, .offset = 0u, .size = 4u
    };
    fetchPlan.stages[0].push[1] = (rdna4x_v4_push_entry_t){
        .kind = RDNA4X_V4_PF_FETCHED_COLOR, .slot_stage = RDNA4X_V4_STAGE_FRAGMENT,
        .slot_index = 2u, .offset = 4u, .size = 4u
    };
    uint32_t fetchMax = 0u;
    int usesPushed = 0;
    assert(rdna4x_v4_plan_detect_fetch(&fetchPlan, &fetchMax, &usesPushed) == 1);
    assert(fetchMax == 3u && usesPushed == 1);
    rdna4x_v4_stage_inputs_t fetchIn;
    memset(&fetchIn, 0, sizeof fetchIn);
    fetchIn.fetched_color[0] = 42u;
    fetchIn.fetched_color[2] = 99u;
    uint8_t fetchPush[16];
    memset(fetchPush, 0xCC, sizeof fetchPush);
    assert(rdna4x_v4_pack_stage_push(&fetchPlan.stages[0], &fetchIn, fetchPush, sizeof fetchPush, NULL, 0u) == 0);
    uint32_t fc0 = 0u, fc2 = 0u;
    memcpy(&fc0, fetchPush + 0, 4u);
    memcpy(&fc2, fetchPush + 4, 4u);
    assert(fc0 == 42u && fc2 == 99u);

    /* Constexpr sampler CI preserves reduction mode chain. */
    VkSamplerReductionModeCreateInfo red;
    VkSamplerCreateInfo sci = rdna4x_v4_constexpr_sampler_ci(&plan.constexpr_samplers[0], &red);
    assert(sci.magFilter == VK_FILTER_LINEAR && sci.anisotropyEnable == VK_TRUE);
    assert(sci.pNext == &red && red.reductionMode == VK_SAMPLER_REDUCTION_MODE_MIN);
}

static void test_heap_caps_and_slot_allocator(void) {
    rdna4x_v4_heap_caps_t c = rdna4x_v4_clamp_heap_caps(1000000u, 500000u, 3000u, 1000000u, 500000u);
    assert(c.sampled_images == 65536u);
    assert(c.tex_slots == 65536u);
    assert(c.level_run_base == 65536u);
    assert(c.level_run_count == 4096u);
    assert(c.storage_images == 65536u + 4096u * RDNA4X_V4_LEVEL_RUN);
    assert(c.samplers_per_array == 1000u);

    /* Constrained maxStorageUAB partitions [0..tex_slots) + 16-slot runs without exceeding limit. */
    rdna4x_v4_heap_caps_t sm = rdna4x_v4_clamp_heap_caps(1024u, 512u, 900u, 1024u, 1024u);
    assert(sm.storage_images <= 512u && sm.level_run_count > 0u);
    assert(sm.level_run_base == sm.tex_slots);
    assert(sm.storage_images == sm.tex_slots + sm.level_run_count * RDNA4X_V4_LEVEL_RUN);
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

static void test_subgroup_mlas_rt_sidecar_and_vertex_cache(void) {
    /* 1. bind_plan parsing for Wave32 subgroup flags, MLAS metadata, and 16B RT sidecar push field. */
    static const char json[] =
        "{"
        "\"abi_version\":4,"
        "\"bind_plan\":{"
        "  \"push_window\":256,"
        "  \"push_range_offset\":0,"
        "  \"push_range_size\":32,"
        "  \"push_stage_mask\":32,"
        "  \"uses_bindless_heap\":0,"
        "  \"binds_kernel_buffers\":0,"
        "  \"private_arena_slot_bytes\":0,"
        "  \"needs_zero_address\":0,"
        "  \"uses_multi_level_rt\":1,"
        "  \"max_rt_levels\":3,"
        "  \"set0\":[],"
        "  \"constexpr_samplers\":[],"
        "  \"stages\":[{"
        "    \"stage\":2,\"vk_stage\":32,\"entry\":\"rt_mlas_k\","
        "    \"required_subgroup_size\":32,\"require_full_subgroups\":1,\"allow_varying_subgroup_size\":0,"
        "    \"argument_table_size\":0,\"has_tail_word\":0,\"tail_word\":0,\"push_offset\":0,\"push_size\":16,"
        "    \"spec\":[],"
        "    \"push\":["
        "      {\"kind\":32,\"slot_stage\":2,\"slot_class\":0,\"slot_index\":2,\"in_arg_table\":0,\"offset\":0,\"size\":16}"
        "    ]"
        "  }],"
        "  \"vertex_bindings\":[],"
        "  \"vertex_attributes\":[]"
        "}"
        "}";
    rdna4x_v4_bind_plan_t plan;
    char err[128] = "";
    assert(rdna4x_v4_bind_plan_parse(json, sizeof(json) - 1u, &plan, err, sizeof err) == 0);
    assert(plan.uses_multi_level_rt == 1u && plan.max_rt_levels == 3u);
    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(&plan, RDNA4X_V4_STAGE_KERNEL);
    assert(sp != NULL && sp->required_subgroup_size == 32u &&
           sp->require_full_subgroups == 1u && sp->allow_varying_subgroup_size == 0u);

    rdna4x_v4_stage_inputs_t in;
    memset(&in, 0, sizeof in);
    in.rt_sidecar_bda[2] = UINT64_C(0x1122334455667788);
    in.rt_sidecar_curve_off[2] = 0x100u;
    in.rt_sidecar_motion_off[2] = 0x240u;
    uint8_t pushBuf[32];
    memset(pushBuf, 0, sizeof pushBuf);
    assert(rdna4x_v4_pack_stage_push(sp, &in, pushBuf, sizeof pushBuf, NULL, 0u) == 0);
    uint32_t w[4];
    memcpy(w, pushBuf, 16u);
    assert(w[0] == 0x55667788u && w[1] == 0x11223344u && w[2] == 0x100u && w[3] == 0x240u);

    /* 2. RADV Rev 1 RT-MLAS VkPipelineCreateFlags2CreateInfo chain helper. */
    rdna4x_v4_pipeline_flags2_t f2;
    int sentinel = 42;
    assert(rdna4x_v4_fill_mlas_create_flags2(&f2, &sentinel, 0) == &sentinel);
    assert(rdna4x_v4_fill_mlas_create_flags2(&f2, &sentinel, 1) == &f2);
    assert((uint32_t)f2.sType == 1000470005u && f2.pNext == &sentinel && f2.flags == (UINT64_C(1) << 47));

    /* 3. Vulkan Subgroup Size Control VUID-02755 / VUID-02756 / VUID-02758 enforcement. */
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo sgCi;
    VkPipelineShaderStageCreateFlags sFlags = 0u;
    int chain = 0;
    const uint32_t l64[3] = { 64u, 1u, 1u };
    const uint32_t l8x8[3] = { 8u, 8u, 1u };
    rdna4x_v4_compute_subgroup_config(32u, 1, 1, 1, 1, 32u, 64u, l64, &sgCi, &sFlags, &chain);
    assert(chain == 1 && sgCi.requiredSubgroupSize == 32u);
    assert((sFlags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) != 0u);
    assert((sFlags & VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT) == 0u);

    rdna4x_v4_compute_subgroup_config(32u, 1, 0, 1, 1, 32u, 64u, l8x8, &sgCi, &sFlags, &chain);
    assert(chain == 1 && sgCi.requiredSubgroupSize == 32u);
    assert((sFlags & VK_PIPELINE_SHADER_STAGE_CREATE_REQUIRE_FULL_SUBGROUPS_BIT) == 0u); /* VUID-02758 */

    rdna4x_v4_compute_subgroup_config(32u, 1, 0, 0, 1, 32u, 64u, l64, &sgCi, &sFlags, &chain);
    assert(chain == 0 && sFlags == 0u); /* VUID-02756: subgroupSizeControl disabled */

    rdna4x_v4_compute_subgroup_config(0u, 0, 1, 1, 1, 32u, 64u, l64, &sgCi, &sFlags, &chain);
    assert(chain == 0 && sFlags == VK_PIPELINE_SHADER_STAGE_CREATE_ALLOW_VARYING_SUBGROUP_SIZE_BIT);

    /* 4. garnet_spvrefl.h GroupNonUniform (v3 Wave32) and MLAS (5192) capability detection. */
    const uint32_t spvSubgroup[] = {
        0x07230203u, 0x00010500u, 0u, 4u, 0u,
        (2u << 16) | 17u, 1u,          /* OpCapability Shader */
        (2u << 16) | 17u, 63u,         /* OpCapability GroupNonUniformArithmetic */
        (2u << 16) | 17u, 5192u,       /* OpCapability RayQueryMultiLevelAccelerationStructureAMDX */
        (3u << 16) | 14u, 0u, 1u,      /* OpMemoryModel Logical GLSL450 */
        (5u << 16) | 15u, 5u, 1u, 0x0000006bu, 0u, /* OpEntryPoint GLCompute %1 "k" */
    };
    RDNA4sMod mod = {0};
    RDNA4sRefl refl = {0};
    assert(rdna4s_parse(spvSubgroup, sizeof(spvSubgroup) / 4u, &mod, err, sizeof err) == 0);
    assert(mod.uses_subgroup == 1 && mod.uses_mlas == 1);
    assert(rdna4s_reflect(&mod, 2, &refl) == 0);
    assert(refl.uses_subgroup == 1 && refl.uses_mlas == 1);
    rdna4s_free(&mod);

    /* 5. Render cache SHA v2 folds MTLVertexDescriptor cleanly. */
    const uint32_t fmts[1] = { 70u };
    const char *vsha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    const char *fsha = "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";
    char shaLegacy[65], shaNull[65], shaVd1[65], shaVd2[65];
    assert(rdna4x_v4_render_cache_sha(shaLegacy, vsha, fsha, fmts, 1u, 0u, 0u, 1u) == 0);
    assert(rdna4x_v4_render_cache_sha_v2(shaNull, vsha, fsha, fmts, 1u, 0u, 0u, 1u, NULL) == 0);
    assert(strcmp(shaLegacy, shaNull) == 0);
    rdna4x_v4_vertex_buffer_layout_t lay1 = { 0u, 20u, 1u, 1u };
    rdna4x_v4_vertex_buffer_layout_t lay2 = { 0u, 24u, 1u, 1u };
    rdna4x_v4_vertex_attribute_t attr1 = { 0u, 31u, 0u, 0u };
    rdna4x_v4_vertex_descriptor_t vd1 = { (uint32_t)sizeof vd1, 1u, 1u, 0u, &lay1, &attr1 };
    rdna4x_v4_vertex_descriptor_t vd2 = { (uint32_t)sizeof vd2, 1u, 1u, 0u, &lay2, &attr1 };
    assert(rdna4x_v4_render_cache_sha_v2(shaVd1, vsha, fsha, fmts, 1u, 0u, 0u, 1u, &vd1) == 0);
    assert(rdna4x_v4_render_cache_sha_v2(shaVd2, vsha, fsha, fmts, 1u, 0u, 0u, 1u, &vd2) == 0);
    assert(strcmp(shaNull, shaVd1) != 0 && strcmp(shaVd1, shaVd2) != 0);
}

static void test_arg_table_inline_bump_allocator(void) {
    const uint64_t base = UINT64_C(0x100000000);
    const size_t cap = RDNA4X_V4_ARG_INLINE_CHUNK;
    size_t used = 0u, off = 0u;
    uint64_t gpu = 0ull;

    /* 1. Sequential 16-byte-aligned packing from aligned and unaligned cursors. */
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 24u, RDNA4X_V4_ARG_TABLE_ALIGN, base, &off, &gpu) == 1);
    assert(off == 0u && gpu == base && used == 24u);

    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 32u, RDNA4X_V4_ARG_TABLE_ALIGN, base, &off, &gpu) == 1);
    assert(off == 32u && (off % 16u) == 0u && gpu == base + 32u && used == 64u);

    /* 2. Interleaved 256-byte upload-ring alignment (mirrors RDNA4CommandBuffer rdna4Bytes:). */
    const size_t bytesOff = (used + 255u) & ~(size_t)255u;
    assert(bytesOff == 256u);
    used = bytesOff + 256u; /* 512 */
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 48u, RDNA4X_V4_ARG_TABLE_ALIGN, base, &off, &gpu) == 1);
    assert(off == 512u && gpu == base + 512u && used == 560u);

    /* 3. Exact end-of-chunk boundary fit and overflow fallback leaving *ioUsed untouched. */
    used = cap - 32u;
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 32u, RDNA4X_V4_ARG_TABLE_ALIGN, base, &off, &gpu) == 1);
    assert(off == cap - 32u && gpu == base + (cap - 32u) && used == cap);

    used = cap - 24u; /* aligns to cap - 16, leaving only 16 B */
    size_t savedUsed = used;
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 32u, RDNA4X_V4_ARG_TABLE_ALIGN, base, &off, &gpu) == 0);
    assert(used == savedUsed); /* unchanged on fallback */

    /* Oversized request (> inline chunk) rejects cleanly for dedicated-buffer fallback. */
    used = 0u;
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, cap + 16u, RDNA4X_V4_ARG_TABLE_ALIGN, base, &off, &gpu) == 0);
    assert(used == 0u);

    /* 4. Invalid arguments, misaligned base BDA, and arithmetic wrap guards. */
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 0u, 16u, base, &off, &gpu) == 0);
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 16u, 16u, 0ull, &off, &gpu) == 0);
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 16u, 8u, base, &off, &gpu) == 0);
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 16u, 24u, base, &off, &gpu) == 0);
    assert(rdna4x_v4_arg_bump_alloc(&used, cap, 16u, 16u, base + 8u, &off, &gpu) == 0);
    used = SIZE_MAX - 8u;
    assert(rdna4x_v4_arg_bump_alloc(&used, SIZE_MAX, 16u, 16u, base, &off, &gpu) == 0);
    used = 32u;
    assert(rdna4x_v4_arg_bump_alloc(&used, 256u, 16u, 16u, UINT64_MAX - 15ull, &off, &gpu) == 0);
    assert(used == 32u);
}

static uint32_t mock_bicubic_fn(uint32_t fmt, uint32_t swz) {
    (void)swz;
    return fmt == 70u ? 0x12345678u : 0u;
}
static uint32_t mock_int_ch_fn(uint32_t fmt) {
    return fmt == 23u ? 0x10101010u : 0u;
}

static void test_bicubic_int_channels_set0_push_retire_and_int_sampler(void) {
    const uint32_t identity = 0x05040302u; /* (R,G,B,A) */

    /* 1. Bicubic & int_channels fallbacks match verified m2v-v02 values bit-for-bit. */
    assert(RDNA4X_V4_BICUBIC_TEXELS_UNBOUND == 0x00D240F0u);
    assert(rdna4x_v4_bicubic_texels_fallback(0u, identity) == 0x00D240F0u);
    assert(rdna4x_v4_bicubic_texels_fallback(0u, 0u) == 0x00D240F0u);
    assert(rdna4x_v4_bicubic_texels_fallback(23u, identity) == 0u);          /* R16Uint */
    assert(rdna4x_v4_bicubic_texels_fallback(70u, identity) == 0x00D241F2u); /* RGBA8Unorm */
    assert(rdna4x_v4_bicubic_texels_fallback(80u, identity) == 0x00D241F2u); /* BGRA8Unorm */
    assert(rdna4x_v4_bicubic_texels_fallback(73u, identity) == 0u);          /* RGBA8Uint */
    assert(rdna4x_v4_bicubic_texels_fallback(113u, identity) == 0u);         /* RGBA16Uint */
    assert(rdna4x_v4_bicubic_texels_fallback(114u, identity) == 0u);         /* RGBA16Sint */
    assert(rdna4x_v4_bicubic_texels_fallback(115u, identity) == 0x00D240F8u);/* RGBA16Float */
    assert(rdna4x_v4_bicubic_texels_fallback(125u, identity) == 0x00D240F1u);/* RGBA32Float */
    assert(rdna4x_v4_bicubic_texels_fallback(71u, identity) == 0u);          /* RGBA8Unorm_sRGB -> unsupported */
    /* Invalid swizzle nibble (> 5) returns 0; non-identity swizzle alters border bits. */
    assert(rdna4x_v4_bicubic_texels_fallback(70u, 0x06040302u) == 0u);
    assert(rdna4x_v4_bicubic_texels_fallback(70u, 0x01020304u) != 0x00D241F2u);

    /* Query helper prefers optional dylib FFI when present and never emits 0. */
    rdna4x_v4_xlib xl;
    memset(&xl, 0, sizeof xl);
    assert(rdna4x_v4_query_bicubic_texels(&xl, 0u, identity) == 0x00D240F0u);
    assert(rdna4x_v4_query_bicubic_texels(&xl, 70u, identity) == 0x00D241F2u);
    assert(rdna4x_v4_query_bicubic_texels(&xl, 23u, identity) == 0x00D240F0u);
    xl.bicubic_texels = mock_bicubic_fn;
    xl.int_channels = mock_int_ch_fn;
    assert(rdna4x_v4_query_bicubic_texels(&xl, 70u, identity) == 0x12345678u);
    assert(rdna4x_v4_query_bicubic_texels(&xl, 115u, identity) == 0x00D240F0u);
    assert(rdna4x_v4_query_int_channels(&xl, 23u) == 0x10101010u);

    assert(rdna4x_v4_int_channels_fallback(0u) == 0u);
    assert(rdna4x_v4_int_channels_fallback(23u) == 0x10101010u);
    assert(rdna4x_v4_int_channels_fallback(70u) == 0u);
    assert(rdna4x_v4_int_channels_fallback(80u) == 0u);
    assert(rdna4x_v4_int_channels_fallback(73u) == 0x18181818u);
    assert(rdna4x_v4_int_channels_fallback(113u) == 0x10101010u);
    assert(rdna4x_v4_int_channels_fallback(114u) == 0x10101010u);
    assert(rdna4x_v4_int_channels_fallback(91u) == 0x1E161616u);
    assert(rdna4x_v4_int_channels_fallback(115u) == 0u);
    assert(rdna4x_v4_int_channels_fallback(125u) == 0u);

    /* 2. PF_BICUBIC_TEXELS on unbound/zero slot emits BICUBIC_TEXELS_UNBOUND, never 0; stage_in_region packs 8 words. */
    rdna4x_v4_stage_plan_t sp;
    memset(&sp, 0, sizeof sp);
    sp.npush = 3u;
    sp.push[0] = (rdna4x_v4_push_entry_t){ RDNA4X_V4_PF_BICUBIC_TEXELS, 2u, 1u, 0u, 0u, 0u, 4u };
    sp.push[1] = (rdna4x_v4_push_entry_t){ RDNA4X_V4_PF_TEX_INT_CHANNELS, 2u, 1u, 1u, 0u, 4u, 4u };
    sp.push[2] = (rdna4x_v4_push_entry_t){ RDNA4X_V4_PF_STAGE_IN_REGION, 2u, 0u, 0u, 0u, 8u, 32u };
    rdna4x_v4_stage_inputs_t in;
    memset(&in, 0, sizeof in);
    in.tex_int_channels[1] = rdna4x_v4_int_channels_fallback(113u);
    rdna4x_v4_pack_stage_in_region(in.stage_in_region, 10u, 20u, 30u, 64u, 32u, 4u);
    uint8_t pbuf[64];
    memset(pbuf, 0, sizeof pbuf);
    assert(rdna4x_v4_pack_stage_push(&sp, &in, pbuf, sizeof pbuf, NULL, 0u) == 0);
    uint32_t outW[10];
    memcpy(outW, pbuf, sizeof outW);
    assert(outW[0] == RDNA4X_V4_BICUBIC_TEXELS_UNBOUND);
    assert(outW[1] == 0x10101010u);
    assert(outW[2] == 10u && outW[3] == 20u && outW[4] == 30u && outW[5] == 0u);
    assert(outW[6] == 64u && outW[7] == 32u && outW[8] == 4u && outW[9] == 0u);

    /* 3. Set-0 buffer window 64-bit math (>4 GiB offset, residual, empty-at-end -> zero, overflow reject). */
    uint64_t vkOff = 0ull, vkRange = 0ull;
    uint32_t residual = 0u;
    int useZero = 0;
    const uint64_t bigOff = (UINT64_C(5) << 30) + 12u;
    const uint64_t bigLen = (UINT64_C(6) << 30);
    assert(rdna4x_v4_compute_set0_buf_window(256ull, bigOff, bigLen, 64ull, 1024ull * 1024ull,
                                             &vkOff, &vkRange, &residual, &useZero) == 1);
    assert(useZero == 0 && (vkOff % 64ull) == 0ull && residual == 12u);
    assert(vkOff + residual == 256ull + bigOff && vkRange == 1024ull * 1024ull);
    assert(rdna4x_v4_compute_set0_buf_window(0ull, 4096ull, 4096ull, 16ull, 0ull,
                                             &vkOff, &vkRange, &residual, &useZero) == 1);
    assert(useZero == 1);
    assert(rdna4x_v4_compute_set0_buf_window(0ull, 4097ull, 4096ull, 16ull, 0ull,
                                             &vkOff, &vkRange, &residual, &useZero) == 0);

    /* 4. Push-descriptor eligibility (<=32 descriptors OK, >32 or dynamic buffer rejected). */
    rdna4x_v4_bind_plan_t bp;
    memset(&bp, 0, sizeof bp);
    bp.nset0 = 2u;
    bp.set0[0] = (rdna4x_v4_set0_binding_t){ 0u, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 16u, 32u, 1u, 2u, 0u };
    bp.set0[1] = (rdna4x_v4_set0_binding_t){ 1u, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 16u, 32u, 1u, 2u, 1u };
    assert(rdna4x_v4_can_use_push_desc(1, 32u, &bp) == 1);
    assert(rdna4x_v4_can_use_push_desc(0, 32u, &bp) == 0);
    bp.set0[1].count = 17u;
    assert(rdna4x_v4_can_use_push_desc(1, 32u, &bp) == 0);
    bp.set0[1].count = 1u;
    bp.set0[1].vk_type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    assert(rdna4x_v4_can_use_push_desc(1, 32u, &bp) == 0);

    /* 5. Fence-gated FIFO retirement ring. */
    rdna4x_v4_retire_ring_t rr;
    memset(&rr, 0, sizeof rr);
    for (uint32_t i = 1u; i <= 80u; i++) {
        rdna4x_v4_retire_entry_t e = { i, RDNA4X_V4_RETIRE_TEX_SLOT, i, { 0, 0, 0, 0 } };
        assert(rdna4x_v4_retire_push(&rr, e) == 1);
    }
    assert(rdna4x_v4_retire_pending(&rr) == 80u);
    rdna4x_v4_retire_entry_t got;
    assert(rdna4x_v4_retire_pop(&rr, 0u, &got) == 0);
    for (uint32_t i = 1u; i <= 50u; i++) {
        assert(rdna4x_v4_retire_pop(&rr, 50u, &got) == 1 && got.index == i);
    }
    assert(rdna4x_v4_retire_pop(&rr, 50u, &got) == 0 && rdna4x_v4_retire_pending(&rr) == 30u);
    /* Deferred texture handles preserve FIFO view -> image -> memory order at stamp 90. */
    assert(rdna4x_v4_retire_push(&rr, (rdna4x_v4_retire_entry_t){ 90u, RDNA4X_V4_RETIRE_IMAGE_VIEW, 0u, { 0x101u, 0x102u, 0u, 0u } }) == 1);
    assert(rdna4x_v4_retire_push(&rr, (rdna4x_v4_retire_entry_t){ 90u, RDNA4X_V4_RETIRE_IMAGE, 0u, { 0x201u, 0u, 0u, 0u } }) == 1);
    assert(rdna4x_v4_retire_push(&rr, (rdna4x_v4_retire_entry_t){ 90u, RDNA4X_V4_RETIRE_MEMORY, 0u, { 0x301u, 0u, 0u, 0u } }) == 1);
    for (uint32_t i = 51u; i <= 80u; i++) {
        assert(rdna4x_v4_retire_pop(&rr, 89u, &got) == 1 && got.index == i);
    }
    assert(rdna4x_v4_retire_pop(&rr, 89u, &got) == 0 && rdna4x_v4_retire_pending(&rr) == 3u);
    assert(rdna4x_v4_retire_pop(&rr, 90u, &got) == 1 && got.kind == RDNA4X_V4_RETIRE_IMAGE_VIEW && got.handles[0] == 0x101u && got.handles[1] == 0x102u);
    assert(rdna4x_v4_retire_pop(&rr, 90u, &got) == 1 && got.kind == RDNA4X_V4_RETIRE_IMAGE && got.handles[0] == 0x201u);
    assert(rdna4x_v4_retire_pop(&rr, 90u, &got) == 1 && got.kind == RDNA4X_V4_RETIRE_MEMORY && got.handles[0] == 0x301u);
    assert(rdna4x_v4_retire_pending(&rr) == 0u);
    rdna4x_v4_retire_destroy(&rr);

    /* 6. Integer sampler variant forces NEAREST + INT border colors and clears aniso/compare/unnorm. */
    RDNA4SampCfg sc = { 1, 1, 2, 5, 5, 5, 2, 3, 0, 0.0f, 10.0f, 8u }; /* LINEAR + aniso + opaque white border */
    VkSamplerCreateInfo sci;
    assert(rdna4_sampler_info_integer(&sc, 1, &sci) == NULL);
    assert(sci.minFilter == VK_FILTER_NEAREST && sci.magFilter == VK_FILTER_NEAREST);
    assert(sci.mipmapMode == VK_SAMPLER_MIPMAP_MODE_NEAREST);
    assert(sci.anisotropyEnable == VK_FALSE && sci.compareEnable == VK_FALSE && sci.unnormalizedCoordinates == VK_FALSE);
    assert(sci.borderColor == VK_BORDER_COLOR_INT_OPAQUE_WHITE);
    sc.border = 1;
    assert(rdna4_sampler_info_integer(&sc, 1, &sci) == NULL);
    assert(sci.borderColor == VK_BORDER_COLOR_INT_OPAQUE_BLACK);
    sc.as = 4; /* ClampToZero preserves opaque black rather than overriding it */
    assert(rdna4_sampler_info_integer(&sc, 1, &sci) == NULL);
    assert(sci.borderColor == VK_BORDER_COLOR_INT_OPAQUE_BLACK);
    sc.border = 0; /* Explicit transparent black -> INT_TRANSPARENT_BLACK */
    assert(rdna4_sampler_info_integer(&sc, 1, &sci) == NULL);
    assert(sci.borderColor == VK_BORDER_COLOR_INT_TRANSPARENT_BLACK);
}

static char *build_push_heavy_meta_json(uint32_t totalPushCount, size_t *outLen) {
    /* First 6 fields mirror the 128-texture Winograd MPS compute kernel layout:
     * 1 ARG_TABLE_ADDR + 1 DISPATCH_REGION + 3 SLOT_BIND_OFFSET + 1 CONSTEXPR_SAMPLER,
     * followed by texture SLOT_GUEST_BASE entries spilled into the argument table. */
    const size_t cap = (size_t)totalPushCount * 128u + 1024u;
    char *buf = (char *)malloc(cap);
    assert(buf != NULL);
    const uint32_t argTableEntries = totalPushCount > 6u ? (totalPushCount - 6u) : 0u;
    const uint32_t argTableSize = argTableEntries * 8u;
    int pos = snprintf(
        buf, cap,
        "{"
        "\"abi_version\":4,"
        "\"bind_plan\":{"
        "  \"push_window\":256,"
        "  \"push_range_offset\":0,"
        "  \"push_range_size\":64,"
        "  \"push_stage_mask\":32,"
        "  \"uses_bindless_heap\":1,"
        "  \"binds_kernel_buffers\":0,"
        "  \"private_arena_slot_bytes\":0,"
        "  \"needs_zero_address\":0,"
        "  \"set0\":[],"
        "  \"constexpr_samplers\":[],"
        "  \"stages\":[{"
        "    \"stage\":2,\"vk_stage\":32,\"entry\":\"conv_128tex\",\"required_subgroup_size\":32,"
        "    \"argument_table_size\":%u,\"has_tail_word\":1,\"tail_word\":60,\"push_offset\":0,\"push_size\":64,"
        "    \"spec\":[],"
        "    \"push\":[",
        argTableSize);
    assert(pos > 0 && (size_t)pos < cap);

    for (uint32_t i = 0u; i < totalPushCount; ++i) {
        uint32_t kind = RDNA4X_V4_PF_SLOT_GUEST_BASE;
        uint32_t sclass = RDNA4X_V4_SLOT_TEXTURE;
        uint32_t sidx = 0u;
        uint32_t inArg = 1u;
        uint32_t off = 0u;
        uint32_t sz = 8u;
        if (i == 0u) {
            kind = RDNA4X_V4_PF_ARG_TABLE_ADDR; sclass = 0u; sidx = 0u; inArg = 0u; off = 0u; sz = 8u;
        } else if (i == 1u) {
            kind = RDNA4X_V4_PF_DISPATCH_REGION; sclass = 0u; sidx = 0u; inArg = 0u; off = 8u; sz = 32u;
        } else if (i >= 2u && i <= 4u) {
            kind = RDNA4X_V4_PF_SLOT_BIND_OFFSET; sclass = RDNA4X_V4_SLOT_BUFFER; sidx = i - 2u; inArg = 0u; off = 40u + (i - 2u) * 4u; sz = 4u;
        } else if (i == 5u) {
            kind = RDNA4X_V4_PF_CONSTEXPR_SAMPLER; sclass = RDNA4X_V4_SLOT_SAMPLER; sidx = 0u; inArg = 0u; off = 52u; sz = 4u;
        } else {
            sidx = (i - 6u) % 128u;
            off = (i - 6u) * 8u;
        }
        int n = snprintf(
            buf + pos, cap - (size_t)pos,
            "%s{\"kind\":%u,\"slot_stage\":2,\"slot_class\":%u,\"slot_index\":%u,\"in_arg_table\":%u,\"offset\":%u,\"size\":%u}",
            (i > 0u) ? "," : "", kind, sclass, sidx, inArg, off, sz);
        assert(n > 0 && (size_t)n < cap - (size_t)pos);
        pos += n;
    }

    int tail = snprintf(buf + pos, cap - (size_t)pos, "]}],\"vertex_bindings\":[],\"vertex_attributes\":[]}}");
    assert(tail > 0 && (size_t)tail < cap - (size_t)pos);
    pos += tail;
    if (outLen) *outLen = (size_t)pos;
    return buf;
}

static void test_128_texture_mps_push_fields_and_limit(void) {
    assert(RDNA4X_V4_MAX_PUSH_FIELDS == 256u);

    /* 1. 134-push-field kernel (128 textures + arg_table + dispatch_region + 3 bind_offsets + 1 constexpr_sampler). */
    size_t len134 = 0u;
    char *json134 = build_push_heavy_meta_json(134u, &len134);
    rdna4x_v4_bind_plan_t *plan = (rdna4x_v4_bind_plan_t *)calloc(1u, sizeof(*plan));
    assert(plan != NULL);
    char err[256] = "";
    assert(rdna4x_v4_bind_plan_parse(json134, len134, plan, err, sizeof err) == 0);
    assert(rdna4x_v4_meta_is_compatible(json134, len134, 0) == 1);

    const rdna4x_v4_stage_plan_t *sp = rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL);
    assert(sp != NULL && sp->npush == 134u && sp->argument_table_size == 1024u);

    rdna4x_v4_stage_inputs_t *in = (rdna4x_v4_stage_inputs_t *)calloc(1u, sizeof(*in));
    assert(in != NULL);
    in->arg_table_addr = UINT64_C(0x500000000);
    in->buf_desc_residual[0] = 16u;
    in->buf_desc_residual[1] = 32u;
    in->buf_desc_residual[2] = 48u;
    in->constexpr_samp_idx[0] = 5u;
    const uint32_t fg[3] = { 0u, 0u, 0u }, loc[3] = { 8u, 8u, 1u }, grid[3] = { 64u, 64u, 1u };
    assert(rdna4x_v4_pack_dispatch_region(in->dispatch_region, fg, loc, grid, 0u) == 0);
    for (uint32_t t = 0u; t < 128u; ++t) {
        in->tex_res_id[t] = rdna4x_v4_encode_resource_id(t + 1u, 0xCAFE0000u | t);
    }

    uint8_t pushBuf[256];
    uint8_t argBuf[1024];
    memset(pushBuf, 0xFF, sizeof pushBuf);
    memset(argBuf, 0xAA, sizeof argBuf);
    assert(rdna4x_v4_pack_stage_push(sp, in, pushBuf, sizeof pushBuf, argBuf, sizeof argBuf) == 0);

    uint64_t u64 = 0ull;
    uint32_t u32 = 0u;
    memcpy(&u64, pushBuf + 0, 8u);  assert(u64 == in->arg_table_addr);
    memcpy(&u32, pushBuf + 40, 4u); assert(u32 == 16u);
    memcpy(&u32, pushBuf + 44, 4u); assert(u32 == 32u);
    memcpy(&u32, pushBuf + 48, 4u); assert(u32 == 48u);
    memcpy(&u32, pushBuf + 52, 4u); assert(u32 == 5u);
    memcpy(&u32, pushBuf + 60, 4u); assert(u32 == 0u);
    for (uint32_t t = 0u; t < 128u; ++t) {
        memcpy(&u64, argBuf + t * 8u, 8u);
        assert(u64 == in->tex_res_id[t]);
    }
    free(in);
    free(json134);

    /* 2. Exact upper bound (256 push fields) succeeds cleanly. */
    size_t len256 = 0u;
    char *json256 = build_push_heavy_meta_json(RDNA4X_V4_MAX_PUSH_FIELDS, &len256);
    assert(rdna4x_v4_bind_plan_parse(json256, len256, plan, err, sizeof err) == 0);
    assert(rdna4x_v4_find_stage(plan, RDNA4X_V4_STAGE_KERNEL)->npush == RDNA4X_V4_MAX_PUSH_FIELDS);
    free(json256);

    /* 3. Overflow boundary (257 push fields) fails closed cleanly. */
    size_t len257 = 0u;
    char *json257 = build_push_heavy_meta_json(RDNA4X_V4_MAX_PUSH_FIELDS + 1u, &len257);
    assert(rdna4x_v4_bind_plan_parse(json257, len257, plan, err, sizeof err) != 0);
    assert(rdna4x_v4_meta_is_compatible(json257, len257, 0) == 0);
    free(json257);
    free(plan);
}

static void test_small_bar_bindless_budget_scaling_and_oom_halving(void) {
    const rdna4x_v4_heap_caps_t full = rdna4x_v4_clamp_heap_caps(
        1048576u, 1048576u, 1048576u, 1048576u, 1048576u);
    assert(full.sampled_images == 65536u && full.storage_images == 131072u &&
           full.samplers_per_array == 4000u && full.tex_slots == 65536u);
    const uint64_t fullBytes = rdna4x_v4_estimate_bindless_pool_bytes(&full);
    assert(fullBytes > (14ull << 20) && fullBytes < (16ull << 20));

    /* 1. Full-BAR (>= 1 GiB) and WindowServer keep full caps unchanged. */
    const rdna4x_v4_heap_caps_t fullBarApp =
        rdna4x_v4_scale_heap_caps_for_budget(full, 16ull << 30, 0);
    assert(fullBarApp.sampled_images == full.sampled_images &&
           fullBarApp.storage_images == full.storage_images &&
           fullBarApp.samplers_per_array == full.samplers_per_array);

    const rdna4x_v4_heap_caps_t smallBarWs =
        rdna4x_v4_scale_heap_caps_for_budget(full, 256ull << 20, 1);
    assert(smallBarWs.sampled_images == full.sampled_images &&
           smallBarWs.storage_images == full.storage_images &&
           smallBarWs.samplers_per_array == full.samplers_per_array);

    const rdna4x_v4_heap_caps_t unknownBar =
        rdna4x_v4_scale_heap_caps_for_budget(full, 0ull, 0);
    assert(unknownBar.sampled_images == full.sampled_images);

    /* 2. Small-BAR (256 MiB) non-WS scales down to <= 1 MiB (host_vis / 256) cleanly. */
    const uint64_t smallBarBytes = 256ull << 20;
    const rdna4x_v4_heap_caps_t sb =
        rdna4x_v4_scale_heap_caps_for_budget(full, smallBarBytes, 0);
    assert(rdna4x_v4_estimate_bindless_pool_bytes(&sb) <= (smallBarBytes / 256ull));
    assert(sb.sampled_images == 4096u && sb.tex_slots == 4096u &&
           sb.storage_images == 8192u && sb.level_run_base == 4096u &&
           sb.level_run_count == 256u && sb.samplers_per_array == 250u);

    /* 3. OOM halving converges monotonically to safe floor (256 images/texels, 64 samplers). */
    rdna4x_v4_heap_caps_t cur = sb;
    uint32_t steps = 0u;
    for (;;) {
        rdna4x_v4_heap_caps_t next;
        int shrunk = rdna4x_v4_halve_heap_caps(cur, &next);
        if (!shrunk) break;
        assert(rdna4x_v4_estimate_bindless_pool_bytes(&next) <
               rdna4x_v4_estimate_bindless_pool_bytes(&cur));
        assert(next.storage_images == next.tex_slots + next.level_run_count * RDNA4X_V4_LEVEL_RUN);
        assert(next.level_run_base == next.tex_slots);
        cur = next;
        steps++;
        assert(steps < 16u);
    }
    assert(cur.sampled_images == 256u && cur.storage_images == 256u &&
           cur.samplers_per_array == 64u && cur.uniform_texel_bufs == 256u &&
           cur.storage_texel_bufs == 256u);
    assert(rdna4x_v4_estimate_bindless_pool_bytes(&cur) < (64ull << 10));

    /* 4. Slot allocator limit clamping drops out-of-range free slots and preserves live next. */
    rdna4x_v4_slot_alloc_t sa;
    assert(rdna4x_v4_slot_alloc_init(&sa, 1024u) == 0);
    uint32_t s1 = rdna4x_v4_slot_alloc_take(&sa);
    uint32_t s2 = rdna4x_v4_slot_alloc_take(&sa);
    assert(s1 == 1u && s2 == 2u);
    rdna4x_v4_slot_alloc_clamp_limit(&sa, 256u);
    assert(sa.limit == 256u);
    /* Attempting to clamp below already-allocated next preserves next (no invalidation). */
    sa.next = 300u;
    sa.limit = 512u;
    rdna4x_v4_slot_alloc_give(&sa, 400u);
    rdna4x_v4_slot_alloc_give(&sa, 100u);
    rdna4x_v4_slot_alloc_clamp_limit(&sa, 256u);
    assert(sa.limit == 300u && sa.free_count == 1u && sa.free_list[0] == 100u);
    rdna4x_v4_slot_alloc_destroy(&sa);
}

int main(void) {
    test_bind_plan_parse_and_pack_compute();
    test_heap_caps_and_slot_allocator();
    test_fail_closed_bad_json();
    test_subgroup_mlas_rt_sidecar_and_vertex_cache();
    test_arg_table_inline_bump_allocator();
    test_bicubic_int_channels_set0_push_retire_and_int_sampler();
    test_128_texture_mps_push_fields_and_limit();
    test_small_bar_bindless_budget_scaling_and_oom_halving();
    puts("test-xlate-v4-bind: PASS");
    return 0;
}
