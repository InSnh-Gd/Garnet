/*
 * test-texdesc.c - C11 behavioral tests for gm_texture_format:
 * texture descriptor bounds, mip caps, MSAA sample validation, pixel format
 * view compatibility classes, view slice/mip bounds, swizzle rules, and
 * linear-over-buffer eligibility.
 */
#include "core/gm_texture_format.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;

    const uint32_t sample_mask = 0x1u | 0x2u | 0x4u | 0x8u; /* 1,2,4,8 */

    /* Valid 2D descriptor & mip levels. */
    gm_tex_desc_t d = {
        .texture_type = 2u, /* 2D */
        .pixel_format = 80u, /* BGRA8Unorm */
        .width = 512u, .height = 256u, .depth = 1u,
        .mipmap_level_count = 10u, .sample_count = 1u, .array_length = 1u,
        .usage = 0x05u, /* ShaderRead | RenderTarget */
    };
    assert(gm_tex_max_mip_levels(512u, 256u, 1u) == 10u);
    assert(gm_tex_validate_desc(&d, 16384u, 2048u, 2048u, sample_mask));

    /* Excess mip count rejected. */
    d.mipmap_level_count = 11u;
    assert(!gm_tex_validate_desc(&d, 16384u, 2048u, 2048u, sample_mask));
    d.mipmap_level_count = 10u;

    /* Zero dimension rejected. */
    d.width = 0u;
    assert(!gm_tex_validate_desc(&d, 16384u, 2048u, 2048u, sample_mask));
    d.width = 512u;

    /* 2D MSAA requires sample_count > 1 and mip == 1. */
    gm_tex_desc_t ms = d;
    ms.texture_type = 4u; /* 2DMultisample */
    ms.mipmap_level_count = 1u;
    ms.sample_count = 4u;
    assert(gm_tex_validate_desc(&ms, 16384u, 2048u, 2048u, sample_mask));
    ms.mipmap_level_count = 2u;
    assert(!gm_tex_validate_desc(&ms, 16384u, 2048u, 2048u, sample_mask));
    ms.mipmap_level_count = 1u;
    ms.sample_count = 3u;
    assert(!gm_tex_validate_desc(&ms, 16384u, 2048u, 2048u, sample_mask));

    /* Cube requires square dimensions and array_length == 1. */
    gm_tex_desc_t cube = d;
    cube.texture_type = 5u; /* Cube */
    cube.width = 128u; cube.height = 128u; cube.mipmap_level_count = 1u;
    assert(gm_tex_validate_desc(&cube, 16384u, 2048u, 2048u, sample_mask));
    cube.height = 64u;
    assert(!gm_tex_validate_desc(&cube, 16384u, 2048u, 2048u, sample_mask));

    /* Pixel format view compatibility: BGRA8Unorm (80) <-> BGRA8Unorm_sRGB (81) <-> RGBA8Uint (73). */
    assert(gm_fmt_view_compatible(80u, 81u));
    assert(gm_fmt_view_compatible(70u, 71u));
    assert(!gm_fmt_view_compatible(80u, 115u)); /* 4B vs 8B */
    assert(!gm_fmt_view_compatible(80u, 252u)); /* Color vs Depth32Float */

    /* Native A8 has a separate Vulkan compatibility class. Mutable Metal A8
     * must use R8 storage so its one-byte views can share the original image. */
    const gm_fmt_info_t *a8 = gm_fmt_image_lookup(GM_PF_A8Unorm, true, false);
    assert(a8 && a8->vk_fmt == VK_FORMAT_A8_UNORM_KHR);
    assert(!gm_fmt_color_view_lookup(GM_PF_A8Unorm, a8->vk_fmt, GM_PF_R8Unorm));
    const gm_fmt_info_t *sameView = gm_fmt_color_view_lookup(GM_PF_A8Unorm, a8->vk_fmt, GM_PF_A8Unorm);
    assert(sameView && sameView->vk_fmt == VK_FORMAT_A8_UNORM_KHR);
    const gm_fmt_info_t *mutableA8 = gm_fmt_image_lookup(GM_PF_A8Unorm, true, true);
    assert(mutableA8 && mutableA8->vk_fmt == VK_FORMAT_R8_UNORM);
    const gm_fmt_info_t *red = gm_fmt_color_view_lookup(GM_PF_A8Unorm, mutableA8->vk_fmt, GM_PF_R8Unorm);
    assert(red && red->vk_fmt == VK_FORMAT_R8_UNORM);
    const gm_fmt_info_t *alpha = gm_fmt_color_view_lookup(GM_PF_R8Unorm, red->vk_fmt, GM_PF_A8Unorm);
    assert(alpha && alpha->vk_fmt == VK_FORMAT_R8_UNORM && alpha->mtl_fmt == GM_PF_A8Unorm);

    /* View bounds & restricted usage subset checks. */
    assert(gm_tex_validate_view(&d, 81u, 2u, 2u, 4u, 0u, 1u, 0x01u));
    assert(!gm_tex_validate_view(&d, 81u, 2u, 8u, 4u, 0u, 1u, 0x01u)); /* mip overflow */
    assert(!gm_tex_validate_view(&d, 81u, 2u, 0u, 1u, 1u, 1u, 0x01u)); /* slice overflow */
    assert(!gm_tex_validate_view(&d, 81u, 2u, 0u, 1u, 0u, 1u, 0x02u)); /* usage not subset */

    /* Swizzle channel bounds (0..5 valid, >=6 rejected). */
    assert(gm_tex_swizzle_valid(2u, 3u, 4u, 5u));
    assert(!gm_tex_swizzle_valid(6u, 3u, 4u, 5u));

    /* Linear-over-buffer validation. */
    assert(gm_tex_linear_over_buffer_ok(2u, 80u, 1u, 1u, 256u, 64u, false, false, false));
    assert(!gm_tex_linear_over_buffer_ok(2u, 80u, 1u, 1u, 256u, 64u, true, false, false)); /* disabled */
    assert(!gm_tex_linear_over_buffer_ok(2u, 80u, 2u, 1u, 256u, 64u, false, false, false)); /* mips>1 */
    assert(!gm_tex_linear_over_buffer_ok(2u, 80u, 1u, 1u, 256u, 64u, false, false, true)); /* imported off by default */
    assert(gm_tex_linear_over_buffer_ok(2u, 80u, 1u, 1u, 256u, 64u, false, true, true));

    /* Linear pitch alignment & IOSurface FourCC mapping SPIs. */
    assert(gm_min_linear_texture_pitch_alignment(GM_PF_BGRA8Unorm, 256ull, true) == 256u);
    assert(gm_min_linear_texture_pitch_alignment(GM_PF_RGBA16Float, 256ull, false) == 256u);
    assert(gm_min_linear_texture_pitch_alignment(GM_PF_RGBA32Float, 64ull, true) == 256u);
    assert(gm_min_linear_texture_pitch_alignment(GM_PF_R8Unorm, 256ull, true) == 256u);
    assert(gm_min_linear_texture_pitch_alignment(GM_PF_INVALID, 0ull, false) == 256u);

    assert(gm_mtl_fmt_for_iosurface_fourcc(0x42475241u, 4u) == GM_PF_BGRA8Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x52474241u, 4u) == GM_PF_RGBA8Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x52476841u, 8u) == GM_PF_RGBA16Float);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x6C313072u, 4u) == GM_PF_BGR10A2Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x5231306Bu, 4u) == GM_PF_RGB10A2Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x4C303038u, 1u) == GM_PF_R8Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x32433038u, 2u) == GM_PF_RG8Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0u, 8u) == GM_PF_RGBA16Float);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0u, 4u) == GM_PF_BGRA8Unorm);
    assert(gm_mtl_fmt_for_iosurface_fourcc(0x58595A5Au, 4u) == GM_PF_INVALID);

    printf("PASS test-texdesc\n");
    return 0;
}
