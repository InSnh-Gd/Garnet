#include "vulkan_mc_audit.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static GarnetMcVkCaps make_radv_rdna4_caps(void) {
    GarnetMcVkCaps c;
    memset(&c, 0, sizeof(c));
    c.instance_api_version = garnet_vk_ver(1, 4, 363);
    c.device_api_version = garnet_vk_ver(1, 4, 368);
    c.vendor_id = 0x1002u;
    c.device_id = 0x7590u;
    c.driver_id = 3u; /* VK_DRIVER_ID_MESA_RADV */
    c.is_discrete = true;

    c.inst_surface = true;
    c.inst_metal_surface = true;
    c.inst_portability_enum = true;
    c.inst_debug_utils = true;

    c.ext_swapchain = true;
    c.ext_dynamic_rendering = true;
    c.ext_synchronization2 = true;
    c.ext_push_descriptor = true;
    c.ext_vertex_attribute_divisor = true;
    c.ext_multi_draw = true;
    c.ext_amd_buffer_marker = true;
    c.ext_calibrated_timestamps = true;
    c.ext_portability_subset = false;
    c.ext_descriptor_indexing = true;
    c.ext_extended_dynamic_state = true;
    c.ext_extended_dynamic_state2 = true;
    c.ext_vertex_input_dynamic_state = true;

    c.feat_sampler_anisotropy = true;
    c.feat_logic_op = true;
    c.feat_multi_draw_indirect = true;
    c.feat_draw_indirect_first_instance = true;
    c.feat_wide_lines = true;
    c.feat_fill_mode_non_solid = true;
    c.feat_independent_blend = true;
    c.feat_depth_clamp = true;
    c.feat_shader_draw_parameters = true;
    c.feat_timeline_semaphore = true;
    c.feat_host_query_reset = true;
    c.feat_sampler_filter_minmax = true;
    c.feat_descriptor_indexing = true;
    c.feat_buffer_device_address = true;
    c.feat_dynamic_rendering = true;
    c.feat_synchronization2 = true;
    c.feat_vertex_attrib_divisor = true;
    c.feat_vertex_attrib_zero_divisor = true;
    c.feat_multi_draw = true;

    c.has_gfx_queue = true;
    c.has_present_queue = true;
    c.has_combined_gfx_compute_present = true;

    c.surf_has_bgra8_or_rgba8_unorm_srgb_nl = true;
    c.surf_has_bgra8_srgb = true;
    c.surf_has_rgba16f = true;
    c.surf_usage_color_attachment = true;
    c.surf_usage_sampled = true;
    c.surf_usage_transfer_dst = true;
    c.surf_usage_transfer_src = true;
    c.surf_composite_opaque = true;
    c.surf_min_image_count = 3;
    c.surf_max_image_count = 3;
    c.surf_present_fifo = true;
    c.surf_present_immediate = true;

    c.fmt_rgba8_unorm_rt = true;
    c.fmt_bgra8_unorm_rt = true;
    c.fmt_bgra8_srgb_rt = true;
    c.fmt_rgba16f_rt = true;
    c.fmt_r11g11b10f_rt = true;
    c.fmt_rgb10a2_unorm_rt = true;
    c.fmt_r16f_rt = true;
    c.fmt_rg16f_rt = true;
    c.fmt_r32f_rt = true;
    c.fmt_r8_unorm_rt = true;
    c.fmt_rg8_unorm_rt = true;
    c.fmt_r32_sint_texel = true;
    c.fmt_d32_sfloat = true;
    c.fmt_d32_sfloat_s8_uint = true;
    c.fmt_d16_unorm = true;
    c.fmt_s8_uint = true;
    c.fmt_d24_unorm_s8_uint = false; /* RADV never exposes D24 */

    c.max_image_dim_2d = 16384;
    c.max_sampler_anisotropy = 16.0f;
    c.min_ubo_offset_alignment = 4;
    c.max_color_attachments = 8;
    c.max_draw_indirect_count = UINT32_MAX;
    c.max_push_constants_size = 256;
    c.max_push_descriptors = 32;
    c.max_vertex_attrib_divisor = UINT32_MAX;
    c.max_multi_draw_count = 2048;
    c.max_memory_allocation_size = 4ull * 1024ull * 1024ull * 1024ull;
    c.timestamp_period = 10.0f;
    return c;
}

int main(void) {
    GarnetMcProfile prof = GARNET_MC_PROFILE_ALL;
    assert(garnet_mc_parse_profile("all", &prof) && prof == GARNET_MC_PROFILE_ALL);
    assert(garnet_mc_parse_profile("vulkanmod", &prof) && prof == GARNET_MC_PROFILE_VULKANMOD);
    assert(garnet_mc_parse_profile("mc26-official", &prof) && prof == GARNET_MC_PROFILE_MC26_OFFICIAL);
    assert(!garnet_mc_parse_profile("opengl", &prof));
    assert(!garnet_mc_parse_profile(NULL, &prof));

    char miss[512];
    GarnetMcVkCaps base = make_radv_rdna4_caps();
    assert(garnet_mc_eval_vulkanmod(&base, miss, sizeof(miss)));
    assert(miss[0] == '\0');
    assert(garnet_mc_eval_mc26_official(&base, miss, sizeof(miss)));
    assert(miss[0] == '\0');

    /* MC 26 official requires push_descriptor, vertex_attribute_divisor, timelineSemaphore,
     * drawIndirectFirstInstance, combined GFX+COMPUTE+PRESENT queue, and TRANSFER_DST swapchain. */
    GarnetMcVkCaps no_mc26 = base;
    no_mc26.ext_push_descriptor = false;
    no_mc26.ext_vertex_attribute_divisor = false;
    no_mc26.feat_timeline_semaphore = false;
    no_mc26.feat_draw_indirect_first_instance = false;
    no_mc26.has_combined_gfx_compute_present = false;
    no_mc26.surf_usage_transfer_dst = false;
    assert(garnet_mc_eval_vulkanmod(&no_mc26, miss, sizeof(miss)));
    assert(!garnet_mc_eval_mc26_official(&no_mc26, miss, sizeof(miss)));
    assert(strstr(miss, "VK_KHR_push_descriptor") != NULL);
    assert(strstr(miss, "VK_EXT_vertex_attribute_divisor") != NULL);
    assert(strstr(miss, "timelineSemaphore") != NULL);
    assert(strstr(miss, "drawIndirectFirstInstance") != NULL);
    assert(strstr(miss, "COMBINED_GRAPHICS_COMPUTE_PRESENT_QUEUE") != NULL);
    assert(strstr(miss, "SWAPCHAIN_TRANSFER_DST") != NULL);

    /* VulkanMod-only features (logicOp, wideLines, samplerFilterMinmax) must not block MC 26 official. */
    GarnetMcVkCaps mc26_only = base;
    mc26_only.feat_logic_op = false;
    mc26_only.feat_wide_lines = false;
    mc26_only.feat_sampler_filter_minmax = false;
    mc26_only.feat_fill_mode_non_solid = false; /* optional in MC 26.3+ (MC-307996) */
    assert(!garnet_mc_eval_vulkanmod(&mc26_only, miss, sizeof(miss)));
    assert(strstr(miss, "logicOp") != NULL);
    assert(garnet_mc_eval_mc26_official(&mc26_only, miss, sizeof(miss)));

    /* Swapchain maxImageCount == 2 fails MC 26 (requests Math.max(3, minImageCount)); 0 (unlimited) passes. */
    GarnetMcVkCaps sw2 = base;
    sw2.surf_max_image_count = 2;
    assert(!garnet_mc_eval_mc26_official(&sw2, miss, sizeof(miss)));
    assert(strstr(miss, "SWAPCHAIN_MAX_IMAGES_LT_3") != NULL);
    sw2.surf_max_image_count = 0;
    assert(garnet_mc_eval_mc26_official(&sw2, miss, sizeof(miss)));

    /* Blocklist check: legacy Intel on MoltenVK rejected, AMD RADV never blocked. */
    assert(garnet_mc26_is_known_problematic_device(14u, 0x8086u, 1042u));
    assert(!garnet_mc26_is_known_problematic_device(3u, 0x1002u, 1042u));
    GarnetMcVkCaps blocked = base;
    blocked.driver_id = 14u;
    blocked.vendor_id = 0x8086u;
    blocked.device_id = 1042u;
    assert(!garnet_mc_eval_mc26_official(&blocked, miss, sizeof(miss)));
    assert(strstr(miss, "VULKAN_KNOWN_PROBLEMATIC") != NULL);

    puts("test-vulkan-mc-audit: PASS");
    return 0;
}
