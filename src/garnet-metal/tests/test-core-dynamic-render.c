/*
 * test-core-dynamic-render.c - ASan+UBSan host unit tests for gm_dynamic_render.{h,c}:
 * VK_KHR_dynamic_rendering translation, DontCare/memoryless pruning, MSAA resolve,
 * VK_KHR_unified_image_layouts state machine & mid-pass split elimination,
 * VK_KHR_dynamic_rendering_local_read remapping/validation, and gm_memoryless_plan().
 *
 * SPDX-License-Identifier: MIT
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "mock_vk_device.h"
#include "core/gm_dynamic_render.h"

static void test_dynamic_rendering_translation_and_msaa(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_DYNAMIC_RENDERING", "1");
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(gm_dr_is_enabled(&dev));
    assert(gm_dr_unified_layouts_enabled(&dev));
    assert(gm_dr_local_read_enabled(&dev));

    gm_dr_pass_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.render_area = (VkRect2D){ { 0, 0 }, { 1920u, 1080u } };
    desc.layer_count = 1u;
    desc.color_count = 3u;

    /* Color 0: 4x MSAA memoryless attachment resolving into swapchain view. */
    desc.color[0].view = (VkImageView)(uintptr_t)0xA001u;
    desc.color[0].resolve_view = (VkImageView)(uintptr_t)0xA002u;
    desc.color[0].sample_count = 4u;
    desc.color[0].load_action = GM_MTL_LOAD_CLEAR;
    desc.color[0].store_action = GM_MTL_STORE_MS_RESOLVE;
    desc.color[0].clear_color.float32[0] = 0.25f;
    desc.color[0].memoryless = true;

    /* Color 1: sparse unused attachment slot (NULL view). */
    desc.color[1].view = VK_NULL_HANDLE;

    /* Color 2: 4x MSAA STORE_AND_MS_RESOLVE non-memoryless attachment. */
    desc.color[2].view = (VkImageView)(uintptr_t)0xA003u;
    desc.color[2].resolve_view = (VkImageView)(uintptr_t)0xA004u;
    desc.color[2].sample_count = 4u;
    desc.color[2].load_action = GM_MTL_LOAD_LOAD;
    desc.color[2].store_action = GM_MTL_STORE_STORE_AND_MS_RESOLVE;

    /* Depth: memoryless LOAD + STORE must prune both load and store to DONT_CARE. */
    desc.depth.view = (VkImageView)(uintptr_t)0xD001u;
    desc.depth.resolve_view = (VkImageView)(uintptr_t)0xD002u;
    desc.depth.sample_count = 4u;
    desc.depth.load_action = GM_MTL_LOAD_LOAD;
    desc.depth.store_action = GM_MTL_STORE_MS_RESOLVE;
    desc.depth.resolve_filter = GM_MTL_DEPTH_RESOLVE_MIN;
    desc.depth.clear_depth = 1.0f;
    desc.depth.memoryless = true;

    /* Stencil: DONT_CARE store pruning. */
    desc.stencil.view = (VkImageView)(uintptr_t)0x5001u;
    desc.stencil.sample_count = 1u;
    desc.stencil.load_action = GM_MTL_LOAD_CLEAR;
    desc.stencil.store_action = GM_MTL_STORE_DONT_CARE;
    desc.stencil.clear_stencil = 0x7Fu;

    gm_dr_built_pass_t built;
    assert(gm_dr_build_rendering_info(&dev, &desc, &built));
    assert(built.unified_layout_used);
    assert(built.color_count == 3u);
    assert(built.active_color_count == 2u);
    assert(built.has_depth && built.has_stencil);
    assert(built.resolve_count == 3u);
    assert(built.pruned_load_count == 1u);  /* memoryless depth LOAD pruned */
    assert(built.pruned_store_count == 3u); /* color0 MS_RESOLVE + depth MS_RESOLVE + stencil DONT_CARE */

    /* Verify translated Vulkan fields directly. */
    assert(built.color_atts[0].imageLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert(built.color_atts[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
    assert(built.color_atts[0].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(built.color_atts[0].resolveMode == VK_RESOLVE_MODE_AVERAGE_BIT);
    assert(built.color_atts[0].resolveImageView == desc.color[0].resolve_view);
    assert(built.color_atts[0].resolveImageLayout == VK_IMAGE_LAYOUT_GENERAL);

    assert(built.color_atts[1].imageView == VK_NULL_HANDLE);
    assert(built.color_atts[1].loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    assert(built.color_atts[1].storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);

    assert(built.color_atts[2].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(built.color_atts[2].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.color_atts[2].resolveMode == VK_RESOLVE_MODE_AVERAGE_BIT);

    assert(built.depth_att.loadOp == VK_ATTACHMENT_LOAD_OP_DONT_CARE);
    assert(built.depth_att.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(built.depth_att.resolveMode == VK_RESOLVE_MODE_MIN_BIT);
    assert(built.stencil_att.clearValue.depthStencil.stencil == 0x7Fu);
    assert(built.stencil_att.storeOp == VK_ATTACHMENT_STORE_OP_DONT_CARE);

    /* Begin/End emission with zero VkRenderPass/VkFramebuffer created. */
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC001u;
    assert(gm_dr_begin(&dev, cmd, &built));
    assert(gm_dr_end(&dev, cmd));
    assert(mv.begin_rendering_calls == 1u);
    assert(mv.end_rendering_calls == 1u);

    /* Reject invalid descriptors: zero render area, read-only store, 1x MSAA resolve. */
    gm_dr_pass_desc_t bad = desc;
    bad.render_area.extent.width = 0u;
    assert(!gm_dr_build_rendering_info(&dev, &bad, &built));

    bad = desc;
    bad.color[2].is_read_only = true;
    assert(!gm_dr_build_rendering_info(&dev, &bad, &built));

    bad = desc;
    bad.color[0].sample_count = 1u;
    assert(!gm_dr_build_rendering_info(&dev, &bad, &built));

    bad = desc;
    bad.color[0].resolve_view = VK_NULL_HANDLE;
    assert(!gm_dr_build_rendering_info(&dev, &bad, &built));

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_kill_switch_and_unified_layout_state_machine(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_DYNAMIC_RENDERING", "0");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.dynamic_rendering);
    assert(!dev.feats.dynamic_rendering_local_read);
    assert(!gm_dr_is_enabled(&dev));
    assert(!gm_dr_local_read_enabled(&dev));

    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC002u;
    gm_dr_built_pass_t built;
    memset(&built, 0, sizeof(built));
    assert(!gm_dr_begin(&dev, cmd, &built));
    assert(!gm_dr_end(&dev, cmd));
    assert(mv.begin_rendering_calls == 0u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);

    /* Extension present in enumerate_device_ext_properties, but feature bit == VK_FALSE:
     * dev.feats.unified_image_layouts and gm_dr_unified_layouts_enabled() MUST be false! */
    {
        mock_vk_state_t mv2;
        mock_vk_init(&mv2);
        mock_vk_set_env(&mv2, "GARNET_UNIFIED_LAYOUT", "1");
        mv2.disable_unified_layout_feat = true;
        gm_vk_dispatch_t vk2;
        gm_platform_ops_t plat2;
        mock_vk_fill_dispatch(&vk2);
        mock_vk_fill_platform(&mv2, &plat2);

        gm_vk_device_t dev2;
        assert(gm_vk_device_open(&dev2, &vk2, &plat2, false) == VK_SUCCESS);
        assert(!dev2.feats.unified_image_layouts);
        assert(!gm_dr_unified_layouts_enabled(&dev2));
        gm_vk_device_close(&dev2);
        assert(mock_vk_assert_no_leaks(&mv2));
        mock_vk_destroy(&mv2);
    }

    /* Unified layout state machine: ping-pong barrier elision & mid-pass split avoidance. */
    gm_image_layout_tracker_t uni;
    gm_dr_tracker_init(&uni, (VkImage)(uintptr_t)0x9001u, VK_IMAGE_ASPECT_COLOR_BIT, true);
    VkImageMemoryBarrier2 bar;

    /* 1. UNDEFINED -> COLOR_ATT enters GENERAL once. */
    assert(gm_dr_plan_layout_transition(&uni, GM_LAYOUT_USE_COLOR_ATT, false, &bar));
    assert(bar.oldLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    assert(bar.newLayout == VK_IMAGE_LAYOUT_GENERAL);

    /* 2. COLOR_ATT (write) -> SHADER_READ (read): memory barrier in GENERAL, no layout change! */
    assert(gm_dr_plan_layout_transition(&uni, GM_LAYOUT_USE_SHADER_READ, false, &bar));
    assert(bar.oldLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert(bar.newLayout == VK_IMAGE_LAYOUT_GENERAL);

    /* 3. SHADER_READ -> TRANSFER_SRC -> SHADER_READ: pure read-after-read in GENERAL -> ELIDED! */
    assert(!gm_dr_plan_layout_transition(&uni, GM_LAYOUT_USE_TRANSFER_SRC, false, &bar));
    assert(!gm_dr_plan_layout_transition(&uni, GM_LAYOUT_USE_SHADER_READ, false, &bar));
    assert(uni.transitions_elided == 2u);
    assert(uni.transitions_emitted == 2u);

    /* 4. GENERAL -> PRESENT_SRC_KHR emits exact swapchain present layout transition. */
    assert(gm_dr_plan_layout_transition(&uni, GM_LAYOUT_USE_PRESENT, false, &bar));
    assert(bar.oldLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert(bar.newLayout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);

    /* Unified avoids mid-pass splits between attachment & shader/local read; legacy requires split. */
    assert(!gm_dr_requires_midpass_split(true, GM_LAYOUT_USE_COLOR_ATT, GM_LAYOUT_USE_SHADER_READ));
    assert(gm_dr_requires_midpass_split(false, GM_LAYOUT_USE_COLOR_ATT, GM_LAYOUT_USE_SHADER_READ));
    assert(gm_dr_requires_midpass_split(true, GM_LAYOUT_USE_COLOR_ATT, GM_LAYOUT_USE_PRESENT));

    /* Legacy tracker emits ping-pong layout transitions even for read-after-read. */
    gm_image_layout_tracker_t leg;
    gm_dr_tracker_init(&leg, (VkImage)(uintptr_t)0x9002u, VK_IMAGE_ASPECT_COLOR_BIT, false);
    assert(gm_dr_plan_layout_transition(&leg, GM_LAYOUT_USE_SHADER_READ, false, &bar));
    assert(bar.newLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(gm_dr_plan_layout_transition(&leg, GM_LAYOUT_USE_TRANSFER_SRC, false, &bar));
    assert(bar.oldLayout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    assert(bar.newLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    assert(leg.transitions_elided == 0u);
    assert(leg.transitions_emitted == 2u);
}

static void test_local_read_remapping_and_validation(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mock_vk_set_env(&mv, "GARNET_DYNAMIC_RENDERING", "1");
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "1");
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_dr_local_read_map_t map;
    gm_dr_local_read_identity(&map, 3u);
    assert(gm_dr_local_read_validate(&map));

    /* Remap color attachments for programmable blending + depth/stencil tile read. */
    map.color_locations[0] = 2u;
    map.color_locations[1] = GM_DR_ATTACHMENT_UNUSED;
    map.color_locations[2] = 0u;
    map.color_input_indices[0] = 0u;
    map.color_input_indices[1] = 1u;
    map.color_input_indices[2] = GM_DR_ATTACHMENT_UNUSED;
    map.has_depth_input = true;
    map.depth_input_index = 2u;
    map.has_stencil_input = true;
    map.stencil_input_index = 3u;
    assert(gm_dr_local_read_validate(&map));

    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC003u;
    assert(gm_dr_cmd_apply_local_read(&dev, cmd, &map));
    assert(mv.local_read_loc_calls == 1u);
    assert(mv.local_read_inp_calls == 1u);
    assert(mv.last_local_read_color_cnt == 3u);
    assert(mv.last_local_read_locs[0] == 2u);
    assert(mv.last_local_read_locs[1] == GM_DR_ATTACHMENT_UNUSED);
    assert(mv.last_local_read_locs[2] == 0u);
    assert(mv.last_local_read_inps[0] == 0u);
    assert(mv.last_local_read_inps[1] == 1u);

    /* Reject duplicate color output locations. */
    gm_dr_local_read_map_t bad = map;
    bad.color_locations[1] = 2u;
    assert(!gm_dr_local_read_validate(&bad));
    assert(!gm_dr_cmd_apply_local_read(&dev, cmd, &bad));

    /* Reject depth input index colliding with color input index. */
    bad = map;
    bad.depth_input_index = 1u;
    assert(!gm_dr_local_read_validate(&bad));

    /* Reject stencil input index colliding with depth input index. */
    bad = map;
    bad.stencil_input_index = 2u;
    assert(!gm_dr_local_read_validate(&bad));

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_memoryless_planning(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    mv.expose_lazy_mem_type = true;
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* 1. Valid MSAA color memoryless: strips TRANSFER_SRC|DST, adds TRANSIENT, selects LAZY. */
    gm_memoryless_req_t req = {
        .storage_mode = GM_MTL_STORAGE_MEMORYLESS,
        .requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                           VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .memory_type_bits = 0xFu,
        .sample_count = 4u,
        .is_depth_stencil = false,
        .allow_input_attachment = false,
    };
    gm_memoryless_plan_t plan;
    assert(gm_memoryless_plan(&dev.mem_props, &req, &plan));
    assert(plan.valid && plan.is_memoryless && plan.uses_lazy_memory);
    assert(plan.memory_type_index == 3);
    assert((plan.effective_usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) != 0u);
    assert((plan.effective_usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) != 0u);
    assert((plan.effective_usage & (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) == 0u);

    /* 2. Memoryless with INPUT_ATTACHMENT allowed for tile/local read. */
    req.requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    req.allow_input_attachment = true;
    assert(gm_memoryless_plan(&dev.mem_props, &req, &plan));
    assert(plan.valid && (plan.effective_usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT));

    /* 3. Memoryless falls back to DEVICE_LOCAL when LAZILY_ALLOCATED bit is not in type_bits. */
    req.memory_type_bits = 0x3u; /* excludes type 3 (lazy) */
    assert(gm_memoryless_plan(&dev.mem_props, &req, &plan));
    assert(plan.valid && plan.is_memoryless && !plan.uses_lazy_memory);
    assert(plan.memory_type_index == 0);

    /* 4. Reject SAMPLED_BIT, STORAGE_BIT, missing attachment bit, and D/S+COLOR mismatch. */
    req.memory_type_bits = 0xFu;
    req.requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    assert(!gm_memoryless_plan(&dev.mem_props, &req, &plan));
    assert(!plan.valid && plan.reject_reason != NULL);

    req.requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
    assert(!gm_memoryless_plan(&dev.mem_props, &req, &plan));

    req.requested_usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    assert(!gm_memoryless_plan(&dev.mem_props, &req, &plan));

    req.requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    req.is_depth_stencil = true;
    assert(!gm_memoryless_plan(&dev.mem_props, &req, &plan));

    /* 4b. Color memoryless with allow_feedback_loop=true permits SAMPLED_BIT |
     * ATTACHMENT_FEEDBACK_LOOP_BIT_EXT (for PF_FETCHED_COLOR MRTs), strips
     * TRANSIENT_ATTACHMENT_BIT (forbidden with sampled/feedback usage), and selects
     * real DEVICE_LOCAL (non-lazy) memory; depth/stencil still rejects SAMPLED_BIT. */
    req.is_depth_stencil = false;
    req.allow_feedback_loop = true;
    req.memory_type_bits = 0xFu;
    req.requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                          VK_IMAGE_USAGE_SAMPLED_BIT |
                          VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT;
    assert(gm_memoryless_plan(&dev.mem_props, &req, &plan));
    assert(plan.valid && plan.is_memoryless && !plan.uses_lazy_memory);
    assert(plan.memory_type_index == 0);
    assert((plan.effective_usage & VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT) == 0u);
    assert((plan.effective_usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT)) ==
           (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT));

    req.is_depth_stencil = true;
    req.requested_usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    assert(!gm_memoryless_plan(&dev.mem_props, &req, &plan));
    req.allow_feedback_loop = false;

    /* 5. Non-memoryless passes through cleanly. */
    req.storage_mode = GM_MTL_STORAGE_PRIVATE;
    req.is_depth_stencil = false;
    req.requested_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                          VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    assert(gm_memoryless_plan(&dev.mem_props, &req, &plan));
    assert(plan.valid && !plan.is_memoryless);
    assert(plan.effective_usage == req.requested_usage);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_unified_layout_host_write_and_vertex_stage_sync(void) {
    gm_image_layout_tracker_t tr;
    gm_dr_tracker_init(&tr, (VkImage)(uintptr_t)0x9999u, VK_IMAGE_ASPECT_COLOR_BIT, true);

    /* HIC host write updates tracker to GENERAL + HOST_WRITE_BIT -> next SHADER_READ uses
     * oldLayout=GENERAL (never UNDEFINED), flushes HOST_WRITE_BIT, and includes VERTEX_SHADER_BIT. */
    gm_dr_tracker_note_use(&tr, VK_IMAGE_LAYOUT_GENERAL, GM_LAYOUT_USE_HOST_WRITE);
    VkImageMemoryBarrier2 b2;
    assert(gm_dr_plan_layout_transition(&tr, GM_LAYOUT_USE_SHADER_READ, true, &b2));
    assert(b2.oldLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert(b2.newLayout == VK_IMAGE_LAYOUT_GENERAL);
    assert((b2.srcStageMask & VK_PIPELINE_STAGE_2_HOST_BIT) != 0ull);
    assert((b2.srcAccessMask & VK_ACCESS_2_HOST_WRITE_BIT) != 0ull);
    assert((b2.dstStageMask & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT) != 0ull);
    assert((b2.dstStageMask & VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT) != 0ull);
    assert((b2.dstStageMask & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0ull);

    /* Color attachment write recorded by endEncoding must preserve COLOR_ATTACHMENT_OUTPUT_BIT
     * + COLOR_ATTACHMENT_WRITE_BIT so subsequent shader read flushes CB/DCC/L2! */
    gm_dr_tracker_note_use(&tr, VK_IMAGE_LAYOUT_GENERAL, GM_LAYOUT_USE_COLOR_ATT);
    assert(gm_dr_plan_layout_transition(&tr, GM_LAYOUT_USE_STORAGE, false, &b2));
    assert((b2.srcStageMask & VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT) != 0ull);
    assert((b2.srcAccessMask & VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT) != 0ull);
    assert((b2.dstStageMask & VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT) != 0ull);
}

static void test_default_on_non_ws_and_ws_isolation(void) {
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);

    /* Unset env, non-WindowServer: dynamic rendering (+ local read) and unified image layouts
     * are enabled by default. */
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(dev.feats.dynamic_rendering);
    assert(dev.feats.dynamic_rendering_local_read);
    assert(dev.feats.unified_image_layouts);
    assert(gm_dr_is_enabled(&dev));
    assert(gm_dr_local_read_enabled(&dev));
    assert(gm_dr_unified_layouts_enabled(&dev));
    /* Runtime kill-switches must also disable gm_dr_unified_layouts_enabled() directly. */
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "0");
    assert(!gm_dr_unified_layouts_enabled(&dev));
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "1");
    assert(gm_dr_unified_layouts_enabled(&dev));
    mock_vk_set_env(&mv, "GARNET_NO_UNIFIED_LAYOUT", "1");
    assert(!gm_dr_unified_layouts_enabled(&dev));
    gm_vk_device_close(&dev);

    /* Explicit GARNET_UNIFIED_LAYOUT=0 kill-switch disables UIL at device open. */
    mock_vk_set_env(&mv, "GARNET_NO_UNIFIED_LAYOUT", "");
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "0");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.unified_image_layouts);
    assert(!gm_dr_unified_layouts_enabled(&dev));
    gm_vk_device_close(&dev);

    /* Explicit GARNET_NO_UNIFIED_LAYOUT=1 kill-switch overrides GARNET_UNIFIED_LAYOUT=1. */
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "1");
    mock_vk_set_env(&mv, "GARNET_NO_UNIFIED_LAYOUT", "1");
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    assert(!dev.feats.unified_image_layouts);
    assert(!gm_dr_unified_layouts_enabled(&dev));
    gm_vk_device_close(&dev);

    /* WindowServer MUST remain isolated even if GARNET_DYNAMIC_RENDERING=1 and
     * GARNET_UNIFIED_LAYOUT=1 are forced. */
    mock_vk_set_env(&mv, "GARNET_NO_UNIFIED_LAYOUT", "");
    mock_vk_set_env(&mv, "GARNET_DYNAMIC_RENDERING", "1");
    mock_vk_set_env(&mv, "GARNET_UNIFIED_LAYOUT", "1");
    gm_vk_device_t wsdev;
    assert(gm_vk_device_open(&wsdev, &vk, &plat, true) == VK_SUCCESS);
    assert(!wsdev.feats.dynamic_rendering);
    assert(!wsdev.feats.dynamic_rendering_local_read);
    assert(!wsdev.feats.unified_image_layouts);
    assert(!gm_dr_is_enabled(&wsdev));
    assert(!gm_dr_local_read_enabled(&wsdev));
    assert(!gm_dr_unified_layouts_enabled(&wsdev));
    /* Even if unified_image_layouts bit were forced true on a WS device, is_ws guard refuses it. */
    wsdev.feats.unified_image_layouts = true;
    assert(!gm_dr_unified_layouts_enabled(&wsdev));
    gm_vk_device_close(&wsdev);

    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_late_resolve_planning(void) {
    /* Store action cancellation rules: UNKNOWN / MS_RESOLVE / STORE_AND_MS_RESOLVE keep armed;
     * STORE / DONT_CARE / CUSTOM_SAMPLE_DEPTH cancel. */
    assert(!gm_dr_store_action_cancels_late_resolve(GM_MTL_STORE_UNKNOWN));
    assert(!gm_dr_store_action_cancels_late_resolve(GM_MTL_STORE_MS_RESOLVE));
    assert(!gm_dr_store_action_cancels_late_resolve(GM_MTL_STORE_STORE_AND_MS_RESOLVE));
    assert(gm_dr_store_action_cancels_late_resolve(GM_MTL_STORE_STORE));
    assert(gm_dr_store_action_cancels_late_resolve(GM_MTL_STORE_DONT_CARE));
    assert(gm_dr_store_action_cancels_late_resolve(GM_MTL_STORE_CUSTOM_SAMPLE_DEPTH));

    /* MSAA color late resolve: direct vs Y-invert / format-swizzle (RGBA8 <-> BGRA8). */
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, false, true, GM_MTL_STORE_UNKNOWN) ==
           GM_LATE_RESOLVE_COLOR_DIRECT);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, false, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_COLOR_DIRECT);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, false, true, GM_MTL_STORE_STORE_AND_MS_RESOLVE) ==
           GM_LATE_RESOLVE_COLOR_DIRECT);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, true, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_COLOR_YINV);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, false, false, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_COLOR_YINV);

    /* 1x color late resolve falls through to direct or Y-inverted blit. */
    assert(gm_dr_plan_late_resolve(true, true, false, false, 1u, false, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_BLIT_DIRECT);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 1u, true, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_BLIT_YINV);

    /* MSAA depth/stencil late resolve: direct vs tmp+blit on yInvert or format mismatch. */
    assert(gm_dr_plan_late_resolve(true, true, false, true, 4u, false, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_DS_DIRECT);
    assert(gm_dr_plan_late_resolve(true, true, false, true, 4u, true, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_DS_YINV);
    assert(gm_dr_plan_late_resolve(true, true, false, true, 4u, false, false, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_DS_YINV);

    /* Fail-safe rejections: missing src/dst, memoryless src, or explicit non-resolve storeAction. */
    assert(gm_dr_plan_late_resolve(false, true, false, false, 4u, false, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_NONE);
    assert(gm_dr_plan_late_resolve(true, false, false, false, 4u, false, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_NONE);
    assert(gm_dr_plan_late_resolve(true, true, true, false, 4u, false, true, GM_MTL_STORE_MS_RESOLVE) ==
           GM_LATE_RESOLVE_NONE);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, true, true, GM_MTL_STORE_STORE) ==
           GM_LATE_RESOLVE_NONE);
    assert(gm_dr_plan_late_resolve(true, true, false, false, 4u, true, true, GM_MTL_STORE_DONT_CARE) ==
           GM_LATE_RESOLVE_NONE);

    /* Integer vs float/unorm color resolve mode selection. */
    assert(gm_dr_late_color_resolve_mode(false) == VK_RESOLVE_MODE_AVERAGE_BIT);
    assert(gm_dr_late_color_resolve_mode(true) == VK_RESOLVE_MODE_SAMPLE_ZERO_BIT);
}

static void test_mid_pass_fetch_switch_ends_dynamic_rendering_first(void) {
    /* 1. No-op when fetch mode is unchanged. */
    gm_dr_fetch_switch_t sw = gm_dr_plan_fetch_switch(true, true, false, false);
    assert(!sw.changed && !sw.end_active_pass && !sw.end_via_dynamic_rendering);
    assert(!sw.next_fetch && sw.next_use_dynamic_rendering);

    /* 2. Mid-pass switch from dynamic rendering (non-fetch) -> programmable blending (fetch):
     * MUST end the active dynamic rendering pass via vkCmdEndRendering BEFORE clearing
     * use_dynamic_rendering to switch to a legacy VkRenderPass. */
    sw = gm_dr_plan_fetch_switch(true, true, false, true);
    assert(sw.changed);
    assert(sw.end_active_pass);
    assert(sw.end_via_dynamic_rendering);
    assert(sw.next_fetch);
    assert(!sw.next_use_dynamic_rendering);

    /* Drive through mock Vulkan device to verify gm_dr_end() executes cleanly before handoff. */
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    gm_dr_pass_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.render_area = (VkRect2D){ { 0, 0 }, { 256u, 256u } };
    desc.layer_count = 1u;
    desc.color_count = 1u;
    desc.color[0].view = (VkImageView)(uintptr_t)0xA001u;
    desc.color[0].format = VK_FORMAT_B8G8R8A8_UNORM;
    desc.color[0].sample_count = 1u;
    desc.color[0].load_action = GM_MTL_LOAD_LOAD;
    desc.color[0].store_action = GM_MTL_STORE_STORE;

    gm_dr_built_pass_t built;
    assert(gm_dr_build_rendering_info(&dev, &desc, &built));
    VkCommandBuffer fake_cmd = (VkCommandBuffer)(uintptr_t)0xC001u;
    assert(gm_dr_begin(&dev, fake_cmd, &built));
    assert(mv.begin_rendering_calls == 1u && mv.end_rendering_calls == 0u);
    if (sw.end_active_pass) {
        assert(sw.end_via_dynamic_rendering);
        assert(gm_dr_end(&dev, fake_cmd));
    }
    assert(mv.end_rendering_calls == 1u);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);

    /* 3. Pre-pass fetch switch (in_pass == false) does not emit end_active_pass,
     * and disables dynamic rendering before the initial render pass starts. */
    sw = gm_dr_plan_fetch_switch(false, true, false, true);
    assert(sw.changed && !sw.end_active_pass && !sw.end_via_dynamic_rendering);
    assert(sw.next_fetch && !sw.next_use_dynamic_rendering);

    /* 4. Legacy fetch -> non-fetch mid-pass switch ends via legacy VkRenderPass (not DR)
     * and keeps dynamic rendering off for the remainder of the encoder. */
    sw = gm_dr_plan_fetch_switch(true, false, true, false);
    assert(sw.changed && sw.end_active_pass && !sw.end_via_dynamic_rendering);
    assert(!sw.next_fetch && !sw.next_use_dynamic_rendering);

    /* 5. Per-attachment color layout after a fetch toggle: forced-GENERAL attachments
     * (ioaccel_vram / linear) stay in VK_IMAGE_LAYOUT_GENERAL even when unified layouts
     * are disabled (WindowServer) and fetch transitions back to false. */
    assert(gm_dr_fetch_color_layout(true, false, false) == VK_IMAGE_LAYOUT_GENERAL);
    assert(gm_dr_fetch_color_layout(false, true, false) == VK_IMAGE_LAYOUT_GENERAL);
    assert(gm_dr_fetch_color_layout(false, false, true) == VK_IMAGE_LAYOUT_GENERAL);
    assert(gm_dr_fetch_color_layout(false, false, false) == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);

    /* Feedback-loop layout selection when VK_EXT_attachment_feedback_loop_layout is available. */
    assert(gm_dr_fetch_color_layout_ex(true, false, false, true) ==
           VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    assert(gm_dr_fetch_color_layout_ex(true, true, false, true) ==
           VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    assert(gm_dr_fetch_color_layout_ex(true, false, false, false) == VK_IMAGE_LAYOUT_GENERAL);
    assert(gm_dr_fetch_color_layout_ex(false, false, false, true) == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

static uint32_t s_test_rp_created = 0u;
static uint32_t s_test_fb_created = 0u;
static uint32_t s_test_begin_rp_calls = 0u;
static bool s_test_fail_fb = false;
static VkRenderPass s_test_last_begin_rp = VK_NULL_HANDLE;
static VkFramebuffer s_test_last_begin_fb = VK_NULL_HANDLE;

static VkResult VKAPI_CALL test_mock_create_render_pass(VkDevice dev,
                                                        const VkRenderPassCreateInfo *ci,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkRenderPass *out) {
    (void)dev;
    (void)alloc;
    assert(ci != NULL && ci->attachmentCount == 1u && ci->pAttachments != NULL);
    assert(ci->pAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(ci->subpassCount == 1u && ci->pSubpasses != NULL);
    assert(ci->pSubpasses[0].inputAttachmentCount == 1u);
    s_test_rp_created++;
    *out = (VkRenderPass)(uintptr_t)(0xE100u + s_test_rp_created);
    return VK_SUCCESS;
}

static void VKAPI_CALL test_mock_destroy_render_pass(VkDevice dev, VkRenderPass rp,
                                                     const VkAllocationCallbacks *alloc) {
    (void)dev; (void)rp; (void)alloc;
}

static VkResult VKAPI_CALL test_mock_create_framebuffer(VkDevice dev,
                                                        const VkFramebufferCreateInfo *ci,
                                                        const VkAllocationCallbacks *alloc,
                                                        VkFramebuffer *out) {
    (void)dev; (void)alloc;
    assert(ci != NULL && ci->renderPass != VK_NULL_HANDLE && ci->attachmentCount == 1u);
    if (s_test_fail_fb) {
        *out = VK_NULL_HANDLE;
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    s_test_fb_created++;
    *out = (VkFramebuffer)(uintptr_t)(0xF100u + s_test_fb_created);
    return VK_SUCCESS;
}

static void VKAPI_CALL test_mock_destroy_framebuffer(VkDevice dev, VkFramebuffer fb,
                                                     const VkAllocationCallbacks *alloc) {
    (void)dev; (void)fb; (void)alloc;
}

static void VKAPI_CALL test_mock_cmd_begin_render_pass(VkCommandBuffer cmd,
                                                       const VkRenderPassBeginInfo *bi,
                                                       VkSubpassContents contents) {
    (void)cmd; (void)contents;
    assert(bi != NULL && bi->renderPass != VK_NULL_HANDLE && bi->framebuffer != VK_NULL_HANDLE);
    s_test_begin_rp_calls++;
    s_test_last_begin_rp = bi->renderPass;
    s_test_last_begin_fb = bi->framebuffer;
}

static void test_mid_pass_dynamic_to_fetch_continuation_and_draw_guard(void) {
    s_test_rp_created = 0u;
    s_test_fb_created = 0u;
    s_test_begin_rp_calls = 0u;
    s_test_fail_fb = false;
    s_test_last_begin_rp = VK_NULL_HANDLE;
    s_test_last_begin_fb = VK_NULL_HANDLE;

    /* Fail-closed draw guard: never emit vkCmdDraw* outside an active pass. */
    assert(!gm_dr_can_emit_draw(false));
    assert(gm_dr_can_emit_draw(true));

    /* Dynamic rendering starts with _rp == VK_NULL_HANDLE and _fb == VK_NULL_HANDLE.
     * After at least one draw (pass_started_once == true), switching mid-encoder to
     * programmable blending (_fetch = true, _useDynamicRendering = false) MUST take
     * the continuation VkRenderPass path rather than aborting on null initial _rp/_fb. */
    assert(gm_dr_plan_legacy_pass_begin(true, 1u, true, false, false) ==
           GM_LEGACY_PASS_ACTION_BEGIN_CONTINUATION);
    assert(gm_dr_plan_legacy_pass_begin(true, 2u, true, true, false) ==
           GM_LEGACY_PASS_ACTION_BEGIN_CONTINUATION);

    /* Initial legacy pass (pass_started_once == false) requires valid initial _rp and _fb. */
    assert(gm_dr_plan_legacy_pass_begin(false, 1u, true, false, false) ==
           GM_LEGACY_PASS_ACTION_ABORT);
    assert(gm_dr_plan_legacy_pass_begin(false, 1u, true, true, false) ==
           GM_LEGACY_PASS_ACTION_ABORT);
    assert(gm_dr_plan_legacy_pass_begin(false, 1u, true, true, true) ==
           GM_LEGACY_PASS_ACTION_BEGIN_INITIAL);

    /* Missing attachments or pass buffer always abort fail-closed. */
    assert(gm_dr_plan_legacy_pass_begin(true, 0u, true, true, true) ==
           GM_LEGACY_PASS_ACTION_ABORT);
    assert(gm_dr_plan_legacy_pass_begin(true, 1u, false, true, true) ==
           GM_LEGACY_PASS_ACTION_ABORT);

    /* End-to-end mock sequence: DR first draw -> mid-pass fetch switch -> vkCmdEndRendering
     * -> continuation VkRenderPass + VkFramebuffer creation -> vkCmdBeginRenderPass. */
    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);
    dev.vk.create_render_pass = test_mock_create_render_pass;
    dev.vk.destroy_render_pass = test_mock_destroy_render_pass;
    dev.vk.create_framebuffer = test_mock_create_framebuffer;
    dev.vk.destroy_framebuffer = test_mock_destroy_framebuffer;
    dev.vk.cmd_begin_render_pass = test_mock_cmd_begin_render_pass;

    bool in_pass = false;
    bool pass_started_once = false;
    bool use_dr = gm_dr_is_enabled(&dev);
    bool cur_fetch = false;
    VkRenderPass initial_rp = VK_NULL_HANDLE;
    VkFramebuffer initial_fb = VK_NULL_HANDLE;
    VkRenderPass cont_rp = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    assert(use_dr);

    gm_dr_pass_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.render_area = (VkRect2D){ { 0, 0 }, { 512u, 256u } };
    desc.layer_count = 1u;
    desc.color_count = 1u;
    desc.color[0].view = (VkImageView)(uintptr_t)0xA101u;
    desc.color[0].format = VK_FORMAT_B8G8R8A8_UNORM;
    desc.color[0].sample_count = 1u;
    desc.color[0].load_action = GM_MTL_LOAD_CLEAR;
    desc.color[0].store_action = GM_MTL_STORE_STORE;

    gm_dr_built_pass_t built;
    assert(gm_dr_build_rendering_info(&dev, &desc, &built));
    VkCommandBuffer cmd = (VkCommandBuffer)(uintptr_t)0xC101u;
    assert(gm_dr_begin(&dev, cmd, &built));
    in_pass = true;
    pass_started_once = true;
    assert(gm_dr_can_emit_draw(in_pass));

    /* Mid-pass switch to [[color(0)]] fetch PSO. */
    gm_dr_fetch_switch_t sw = gm_dr_plan_fetch_switch(in_pass, use_dr, cur_fetch, true);
    assert(sw.changed && sw.end_active_pass && sw.end_via_dynamic_rendering);
    assert(sw.next_fetch && !sw.next_use_dynamic_rendering);
    assert(gm_dr_end(&dev, cmd));
    in_pass = false;
    cur_fetch = sw.next_fetch;
    use_dr = sw.next_use_dynamic_rendering;
    assert(!gm_dr_can_emit_draw(in_pass));

    /* Continuation path begins legacy VkRenderPass despite null initial_rp/initial_fb. */
    assert(gm_dr_plan_legacy_pass_begin(pass_started_once, 1u, true,
                                        initial_rp != VK_NULL_HANDLE,
                                        initial_fb != VK_NULL_HANDLE) ==
           GM_LEGACY_PASS_ACTION_BEGIN_CONTINUATION);

    VkAttachmentDescription att = {
        .format = VK_FORMAT_B8G8R8A8_UNORM,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_GENERAL,
        .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkAttachmentReference cref = { 0u, VK_IMAGE_LAYOUT_GENERAL };
    VkAttachmentReference iref = { 0u, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sub = {
        .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
        .inputAttachmentCount = 1u,
        .pInputAttachments = &iref,
        .colorAttachmentCount = 1u,
        .pColorAttachments = &cref,
    };
    VkRenderPassCreateInfo rpci = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
        .attachmentCount = 1u,
        .pAttachments = &att,
        .subpassCount = 1u,
        .pSubpasses = &sub,
    };

    /* 1. Framebuffer allocation failure stays fail-closed (in_pass remains false). */
    s_test_fail_fb = true;
    VkRenderPass built_rp = VK_NULL_HANDLE;
    assert(dev.vk.create_render_pass(dev.dev, &rpci, NULL, &built_rp) == VK_SUCCESS);
    VkImageView views[1] = { desc.color[0].view };
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
        .renderPass = built_rp,
        .attachmentCount = 1u,
        .pAttachments = views,
        .width = 512u,
        .height = 256u,
        .layers = 1u,
    };
    VkFramebuffer cont_fb = VK_NULL_HANDLE;
    assert(dev.vk.create_framebuffer(dev.dev, &fbci, NULL, &cont_fb) != VK_SUCCESS);
    assert(cont_fb == VK_NULL_HANDLE && cont_rp == VK_NULL_HANDLE && fb == VK_NULL_HANDLE);
    assert(s_test_begin_rp_calls == 0u && !gm_dr_can_emit_draw(in_pass));
    dev.vk.destroy_render_pass(dev.dev, built_rp, NULL);

    /* 2. Normal continuation build creates cont_rp + cont_fb and enters legacy render pass. */
    s_test_fail_fb = false;
    assert(dev.vk.create_render_pass(dev.dev, &rpci, NULL, &built_rp) == VK_SUCCESS);
    fbci.renderPass = built_rp;
    assert(dev.vk.create_framebuffer(dev.dev, &fbci, NULL, &cont_fb) == VK_SUCCESS);
    cont_rp = built_rp;
    fb = cont_fb;

    VkRenderPassBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
        .renderPass = cont_rp,
        .framebuffer = fb,
        .renderArea = desc.render_area,
    };
    dev.vk.cmd_begin_render_pass(cmd, &bi, VK_SUBPASS_CONTENTS_INLINE);
    in_pass = true;
    assert(s_test_begin_rp_calls == 1u);
    assert(s_test_last_begin_rp == cont_rp && s_test_last_begin_fb == fb);
    assert(gm_dr_can_emit_draw(in_pass));

    dev.vk.destroy_framebuffer(dev.dev, fb, NULL);
    dev.vk.destroy_render_pass(dev.dev, cont_rp, NULL);
    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

static void test_split_safe_memoryless_color_and_stencil_roundtrip(void) {
    assert(gm_dr_split_safe_store_action(GM_MTL_STORE_DONT_CARE, false) == GM_MTL_STORE_STORE);
    assert(gm_dr_split_safe_store_action(GM_MTL_STORE_DONT_CARE, true) == GM_MTL_STORE_STORE);
    assert(gm_dr_split_safe_store_action(GM_MTL_STORE_MS_RESOLVE, true) == GM_MTL_STORE_STORE_AND_MS_RESOLVE);
    assert(gm_dr_split_safe_store_action(GM_MTL_STORE_MS_RESOLVE, false) == GM_MTL_STORE_MS_RESOLVE);
    assert(gm_dr_split_safe_store_action(GM_MTL_STORE_STORE, false) == GM_MTL_STORE_STORE);

    mock_vk_state_t mv;
    mock_vk_init(&mv);
    gm_vk_dispatch_t vk;
    gm_platform_ops_t plat;
    mock_vk_fill_dispatch(&vk);
    mock_vk_fill_platform(&mv, &plat);
    gm_vk_device_t dev;
    assert(gm_vk_device_open(&dev, &vk, &plat, false) == VK_SUCCESS);

    /* Simulate a RenderBox-style MRT pass with memoryless RG16F coverage color[1] +
     * memoryless S8_UINT stencil (both originally MTLStoreActionDontCare). Upgrading
     * store actions via gm_dr_split_safe_store_action and keeping .memoryless = false
     * ensures mid-pass splits round-trip via STORE -> LOAD with zero DONT_CARE pruning. */
    gm_dr_pass_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    desc.render_area = (VkRect2D){ { 0, 0 }, { 744u, 256u } };
    desc.layer_count = 1u;
    desc.color_count = 2u;

    desc.color[0].view = (VkImageView)(uintptr_t)0xB101u;
    desc.color[0].format = VK_FORMAT_R16G16B16A16_SFLOAT;
    desc.color[0].sample_count = 1u;
    desc.color[0].load_action = GM_MTL_LOAD_CLEAR;
    desc.color[0].store_action = gm_dr_split_safe_store_action(GM_MTL_STORE_STORE, false);
    desc.color[0].memoryless = false;

    desc.color[1].view = (VkImageView)(uintptr_t)0xB102u;
    desc.color[1].format = VK_FORMAT_R16G16_SFLOAT;
    desc.color[1].sample_count = 1u;
    desc.color[1].load_action = GM_MTL_LOAD_CLEAR;
    desc.color[1].store_action = gm_dr_split_safe_store_action(GM_MTL_STORE_DONT_CARE, false);
    desc.color[1].memoryless = false;

    desc.depth.view = (VkImageView)(uintptr_t)0xB103u;
    desc.depth.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    desc.depth.sample_count = 1u;
    desc.depth.load_action = GM_MTL_LOAD_CLEAR;
    desc.depth.store_action = gm_dr_split_safe_store_action(GM_MTL_STORE_DONT_CARE, false);
    desc.depth.memoryless = false;

    desc.stencil.view = (VkImageView)(uintptr_t)0xB103u;
    desc.stencil.format = VK_FORMAT_D32_SFLOAT_S8_UINT;
    desc.stencil.sample_count = 1u;
    desc.stencil.load_action = GM_MTL_LOAD_CLEAR;
    desc.stencil.store_action = gm_dr_split_safe_store_action(GM_MTL_STORE_DONT_CARE, false);
    desc.stencil.memoryless = false;

    gm_dr_built_pass_t built;
    assert(gm_dr_build_rendering_info(&dev, &desc, &built));
    assert(built.color_atts[0].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.color_atts[1].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.has_depth && built.depth_att.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.has_stencil && built.stencil_att.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.pruned_load_count == 0u && built.pruned_store_count == 0u);

    /* Mid-pass continuation switches all attachments to LOAD_OP_LOAD; none may revert to DONT_CARE. */
    desc.color[0].load_action = GM_MTL_LOAD_LOAD;
    desc.color[1].load_action = GM_MTL_LOAD_LOAD;
    desc.depth.load_action = GM_MTL_LOAD_LOAD;
    desc.stencil.load_action = GM_MTL_LOAD_LOAD;
    assert(gm_dr_build_rendering_info(&dev, &desc, &built));
    assert(built.color_atts[0].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(built.color_atts[1].loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(built.depth_att.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(built.stencil_att.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD);
    assert(built.color_atts[1].storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.depth_att.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.stencil_att.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(built.pruned_load_count == 0u && built.pruned_store_count == 0u);

    gm_vk_device_close(&dev);
    assert(mock_vk_assert_no_leaks(&mv));
    mock_vk_destroy(&mv);
}

int main(void) {
    test_dynamic_rendering_translation_and_msaa();
    test_default_on_non_ws_and_ws_isolation();
    test_kill_switch_and_unified_layout_state_machine();
    test_local_read_remapping_and_validation();
    test_memoryless_planning();
    test_unified_layout_host_write_and_vertex_stage_sync();
    test_late_resolve_planning();
    test_mid_pass_fetch_switch_ends_dynamic_rendering_first();
    test_mid_pass_dynamic_to_fetch_continuation_and_draw_guard();
    test_split_safe_memoryless_color_and_stencil_roundtrip();
    assert(!gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_STORE, 0u, 0u, 128u, 128u, 128u, 128u));
    assert(!gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_DONT_CARE, 0u, 0u, 128u, 128u, 128u, 128u));
    assert(gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_MS_RESOLVE, 0u, 0u, 128u, 128u, 128u, 128u));
    assert(gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_STORE_AND_MS_RESOLVE, 0u, 0u, 256u, 256u, 128u, 128u));
    assert(!gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_MS_RESOLVE, 1u, 0u, 128u, 128u, 128u, 128u));
    assert(!gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_MS_RESOLVE, 0u, 1u, 128u, 128u, 128u, 128u));
    assert(!gm_dr_is_full_resolve_overwrite(GM_MTL_STORE_MS_RESOLVE, 0u, 0u, 64u, 128u, 128u, 128u));
    puts("PASS test-core-dynamic-render");
    return 0;
}
