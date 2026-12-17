/*
 * test-depth.c - C11 behavioral tests for gm_texture_format depth,
 * stencil, MSAA sample validation, compare ops, stencil ops, and store actions.
 */
#include "core/gm_texture_format.h"

#include <assert.h>
#include <stdio.h>

int main(void) {
    /* Depth/stencil classification & aspect masks. */
    assert(gm_fmt_is_depth(250u) && !gm_fmt_is_stencil(250u)); /* Depth16Unorm */
    assert(gm_fmt_is_depth(252u) && !gm_fmt_is_stencil(252u)); /* Depth32Float */
    assert(!gm_fmt_is_depth(253u) && gm_fmt_is_stencil(253u)); /* Stencil8 */
    assert(gm_fmt_is_depth(260u) && gm_fmt_is_stencil(260u) && gm_fmt_is_depth_stencil(260u)); /* D32F_S8 */
    assert(!gm_fmt_is_depth_stencil(80u)); /* BGRA8Unorm */

    /* RDNA4/RADV has no hardware VK_FORMAT_D24_UNORM_S8_UINT. */
    assert(gm_fmt_lookup(GM_PF_Depth24Unorm_Stencil8) == NULL);

    const gm_fmt_info_t *d32s8 = gm_fmt_lookup(260u);
    assert(d32s8 != NULL);
    assert(d32s8->barrier_aspect == (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT));
    assert(d32s8->view_aspect == VK_IMAGE_ASPECT_DEPTH_BIT);
    /* Single-aspect copy mask required by VUID-VkBufferImageCopy-aspectMask-00212. */
    assert(d32s8->copy_aspect == VK_IMAGE_ASPECT_DEPTH_BIT);
    /* X32_Stencil8 (261) stencil-sampling views are permitted on Depth32Float_Stencil8. */
    assert(gm_fmt_view_compatible(GM_PF_Depth32Float_Stencil8, GM_PF_X32_Stencil8));
    assert(!gm_fmt_view_compatible(GM_PF_Depth32Float_Stencil8, GM_PF_Depth32Float));

    /* Aspect resolution and aspect-aware copy bpp for depth/stencil & X32_Stencil8 views. */
    assert(gm_tex_blit_copy_aspect(GM_PF_Depth32Float_Stencil8, d32s8->copy_aspect, GM_BLIT_OPT_NONE) ==
           VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_Depth32Float_Stencil8, d32s8->copy_aspect,
                                   GM_BLIT_OPT_DEPTH_FROM_DEPTH_STENCIL) == VK_IMAGE_ASPECT_DEPTH_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_Depth32Float_Stencil8, d32s8->copy_aspect,
                                   GM_BLIT_OPT_STENCIL_FROM_DEPTH_STENCIL) == VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(gm_tex_blit_copy_aspect(GM_PF_X32_Stencil8, d32s8->copy_aspect, GM_BLIT_OPT_NONE) ==
           VK_IMAGE_ASPECT_STENCIL_BIT);
    assert(gm_tex_copy_bpp(d32s8->vk_fmt, d32s8->bytes_per_block, VK_IMAGE_ASPECT_STENCIL_BIT) == 1u);
    assert(gm_tex_copy_bpp(d32s8->vk_fmt, d32s8->bytes_per_block, VK_IMAGE_ASPECT_DEPTH_BIT) == 4u);
    assert(gm_tex_copy_bpp(VK_FORMAT_S8_UINT, 1u, VK_IMAGE_ASPECT_STENCIL_BIT) == 1u);
    assert(gm_tex_copy_bpp(VK_FORMAT_D16_UNORM, 2u, VK_IMAGE_ASPECT_DEPTH_BIT) == 2u);
    assert(gm_tex_copy_bpp(VK_FORMAT_D32_SFLOAT, 4u, VK_IMAGE_ASPECT_DEPTH_BIT) == 4u);
    assert(gm_tex_copy_bpp(VK_FORMAT_R8G8B8A8_UNORM, 4u, VK_IMAGE_ASPECT_COLOR_BIT) == 4u);

    /* Compare & stencil enum conversions. */
    assert(gm_depth_compare_op(0u) == VK_COMPARE_OP_NEVER);
    assert(gm_depth_compare_op(1u) == VK_COMPARE_OP_LESS);
    assert(gm_depth_compare_op(7u) == VK_COMPARE_OP_ALWAYS);
    assert(gm_stencil_op(0u) == VK_STENCIL_OP_KEEP);
    assert(gm_stencil_op(2u) == VK_STENCIL_OP_REPLACE);
    assert(gm_stencil_op(7u) == VK_STENCIL_OP_DECREMENT_AND_WRAP);

    /* MSAA sample count validation against device sample mask. */
    const uint32_t mask_1248 = 0x1u | 0x2u | 0x4u | 0x8u;
    assert(gm_msaa_sample_count_valid(1u, mask_1248, 2u));
    assert(gm_msaa_sample_count_valid(4u, mask_1248, 4u));
    assert(!gm_msaa_sample_count_valid(4u, mask_1248, 2u)); /* Non-MS type requires 1 */
    assert(!gm_msaa_sample_count_valid(1u, mask_1248, 4u)); /* MS type requires > 1 */
    assert(!gm_msaa_sample_count_valid(16u, mask_1248, 4u)); /* Not in device mask */

    /* Store action mapping (DontCare / Store / MultisampleResolve / StoreAndResolve). */
    assert(gm_store_action_vk(0u, false) == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(gm_store_action_vk(1u, false) == VK_ATTACHMENT_STORE_OP_STORE);
    assert(gm_store_action_vk(2u, true) == VK_ATTACHMENT_STORE_OP_DONT_CARE);
    assert(gm_store_action_vk(3u, true) == VK_ATTACHMENT_STORE_OP_STORE);

    printf("PASS test-depth\n");
    return 0;
}
