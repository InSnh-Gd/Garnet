/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * test_native_m5_gfx_state.cpp - Host ASan+UBSan unit tests for pure-native
 * M5 texture / sampler / depth-stencil / render-pipeline / render-pass /
 * draw / blit / GFX12 RSRC encoding state helpers (gm_native_mtl_gfx_state).
 */
#include "native/gm_native_mtl_gfx_state.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace {

int g_tests_run = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            return 1;                                                            \
        }                                                                        \
    } while (0)

using namespace gm::native::mtl;

int test_format_traits_and_mappings() {
    ++g_tests_run;
    const auto *bgra = lookup_mtl_format_traits(80u);
    CHECK(bgra != nullptr && bgra->bpe == 4u && !bgra->is_srgb && !bgra->is_compressed);
    CHECK(mtl_format_to_gfx_format(80u) == GM_NATIVE_FMT_BGRA8_UNORM);
    CHECK(mtl_format_to_color_attachment_fmt(80u) == 1u);
    CHECK(mtl_format_to_gfx_format(70u) == GM_NATIVE_FMT_RGBA8_UNORM);
    CHECK(mtl_format_to_color_attachment_fmt(70u) == 2u);
    CHECK(mtl_format_to_gfx_format(115u) == GM_NATIVE_FMT_RGBA16_FLOAT);
    CHECK(mtl_format_to_gfx_format(125u) == GM_NATIVE_FMT_RGBA32_FLOAT);
    CHECK(mtl_format_to_gfx_format(252u) == GM_NATIVE_FMT_DEPTH32_FLOAT);
    CHECK(mtl_format_to_gfx_format(260u) == GM_NATIVE_FMT_DEPTH32F_S8);
    CHECK(lookup_mtl_format_traits(99999u) == nullptr);
    CHECK(mtl_formats_view_compatible(80u, 81u));
    CHECK(mtl_formats_view_compatible(70u, 71u));
    CHECK(!mtl_formats_view_compatible(80u, 115u));
    CHECK(!mtl_formats_view_compatible(80u, 99999u));
    CHECK(mtl_formats_view_compatible(130u, 131u));
    CHECK(!mtl_formats_view_compatible(130u, 134u));
    return 0;
}

int test_texture_desc_validation_all_types() {
    ++g_tests_run;
    ValidatedTexDesc out;
    std::string err;

    /* 1D */
    TexDescInput d1;
    d1.texture_type = static_cast<uint64_t>(MtlTextureType::Tex1D);
    d1.width = 256; d1.height = 1; d1.depth = 1; d1.mipmap_levels = 9;
    CHECK(validate_texture_desc(d1, 0, out, err) == MtlStatus::Ok);
    CHECK(out.effective_slices == 1u && out.prefer_linear);
    d1.height = 2;
    CHECK(validate_texture_desc(d1, 0, out, err) == MtlStatus::InvalidArgument);

    /* 2D Shared/Private/Managed/Memoryless */
    TexDescInput d2;
    d2.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
    d2.width = 128; d2.height = 64; d2.mipmap_levels = 8;
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Private);
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::Ok);
    CHECK(!out.prefer_linear);
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Managed);
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::Ok);
    CHECK(out.prefer_linear);
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Memoryless);
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::Unsupported);

    /* Excessive mip levels fail closed */
    d2.storage_mode = static_cast<uint64_t>(MtlStorageMode::Shared);
    d2.mipmap_levels = 9;
    CHECK(validate_texture_desc(d2, 0, out, err) == MtlStatus::InvalidArgument);

    /* Cube / CubeArray */
    TexDescInput dc;
    dc.texture_type = static_cast<uint64_t>(MtlTextureType::TexCube);
    dc.width = 64; dc.height = 64; dc.depth = 1; dc.array_length = 1;
    CHECK(validate_texture_desc(dc, 0, out, err) == MtlStatus::Ok);
    CHECK(out.effective_slices == 6u);
    dc.height = 32;
    CHECK(validate_texture_desc(dc, 0, out, err) == MtlStatus::InvalidArgument);

    dc.texture_type = static_cast<uint64_t>(MtlTextureType::TexCubeArray);
    dc.height = 64; dc.array_length = 3;
    CHECK(validate_texture_desc(dc, 0, out, err) == MtlStatus::Ok);
    CHECK(out.effective_slices == 18u);

    /* 3D */
    TexDescInput d3;
    d3.texture_type = static_cast<uint64_t>(MtlTextureType::Tex3D);
    d3.width = 16; d3.height = 16; d3.depth = 8; d3.mipmap_levels = 5;
    CHECK(validate_texture_desc(d3, 0, out, err) == MtlStatus::Ok);
    d3.depth = 4096;
    CHECK(validate_texture_desc(d3, 0, out, err) == MtlStatus::OutOfBounds);

    /* 2DArray + MSAA */
    TexDescInput da;
    da.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2DArray);
    da.width = 32; da.height = 32; da.array_length = 4;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::Ok);
    da.sample_count = 4;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::InvalidArgument);
    da.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2DMultisample);
    da.array_length = 1;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::Ok);
    da.mipmap_levels = 2;
    CHECK(validate_texture_desc(da, 0, out, err) == MtlStatus::InvalidArgument);

    /* IOSurface constraints */
    TexDescInput dio;
    dio.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2D);
    dio.width = 64; dio.height = 64; dio.iosurface_backed = true;
    CHECK(validate_texture_desc(dio, 0, out, err) == MtlStatus::Ok);
    dio.pixel_format = 130u; /* BC1 compressed */
    CHECK(validate_texture_desc(dio, 0, out, err) == MtlStatus::InvalidArgument);
    dio.pixel_format = 80u;
    dio.mipmap_levels = 2;
    CHECK(validate_texture_desc(dio, 0, out, err) == MtlStatus::InvalidArgument);

    /* Working-set limit check */
    TexDescInput dws;
    dws.width = 64; dws.height = 64;
    CHECK(validate_texture_desc(dws, 1024ull, out, err) == MtlStatus::OutOfBounds);
    return 0;
}

int test_linear_layout_region_cpu_roundtrip() {
    ++g_tests_run;
    TexDescInput in;
    in.texture_type = static_cast<uint64_t>(MtlTextureType::Tex2DArray);
    in.pixel_format = 80u;
    in.width = 33; in.height = 17; in.mipmap_levels = 3; in.array_length = 2;
    ValidatedTexDesc desc;
    std::string err;
    CHECK(validate_texture_desc(in, 0, desc, err) == MtlStatus::Ok);

    LinearTexLayout layout;
    CHECK(compute_linear_texture_layout(desc, kGfx12LinearRowAlign, layout, err) == MtlStatus::Ok);
    CHECK(layout.mips.size() == 3u);
    CHECK((layout.mips[0].pitch_bytes % 256u) == 0u);
    CHECK(layout.mips[0].pitch_bytes >= 33u * 4u);
    CHECK(layout.mips[1].width == 16u && layout.mips[1].height == 8u);
    CHECK(layout.total_bytes >= layout.slice_stride_bytes * 2u);

    std::vector<uint8_t> backing(static_cast<size_t>(layout.total_bytes), 0xAAu);
    std::vector<uint8_t> src(10u * 5u * 4u), dst(10u * 5u * 4u, 0u);
    for (size_t i = 0; i < src.size(); ++i) {
        src[i] = static_cast<uint8_t>((i * 37u + 13u) & 0xFFu);
    }

    TexRegionInput reg;
    reg.origin_x = 3; reg.origin_y = 2; reg.origin_z = 0;
    reg.width = 10; reg.height = 5; reg.depth = 1;
    reg.mip_level = 1; reg.slice = 1;
    reg.bytes_per_row = 10u * 4u;
    ValidatedTexRegion vr;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::Ok);
    CHECK(copy_texture_region_cpu(backing.data(), layout, desc, vr, src.data(), true, err) == MtlStatus::Ok);
    CHECK(copy_texture_region_cpu(backing.data(), layout, desc, vr, dst.data(), false, err) == MtlStatus::Ok);
    CHECK(src == dst);

    /* OOB region & short bytesPerRow rejected */
    reg.origin_x = 12;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::OutOfBounds);
    reg.origin_x = 0;
    reg.bytes_per_row = 16;
    CHECK(validate_texture_region(desc, reg, false, vr, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_texture_view_validation() {
    ++g_tests_run;
    TexDescInput in;
    in.texture_type = static_cast<uint64_t>(MtlTextureType::TexCube);
    in.pixel_format = 80u;
    in.width = 32; in.height = 32; in.mipmap_levels = 4;
    ValidatedTexDesc parent, view;
    std::string err;
    CHECK(validate_texture_desc(in, 0, parent, err) == MtlStatus::Ok);

    TexViewInput vi;
    vi.view_format = 81u; /* BGRA8_sRGB */
    vi.view_type = static_cast<uint64_t>(MtlTextureType::Tex2DArray);
    vi.level_start = 1; vi.level_count = 2;
    vi.slice_start = 2; vi.slice_count = 3;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::Ok);
    CHECK(view.width == 16u && view.height == 16u && view.mipmap_levels == 2u && view.effective_slices == 3u);

    /* Incompatible format & OOB slice count fail */
    vi.view_format = 125u;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::InvalidArgument);
    vi.view_format = 80u;
    vi.slice_start = 4; vi.slice_count = 3;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::OutOfBounds);
    vi.view_type = static_cast<uint64_t>(MtlTextureType::TexCube);
    vi.slice_start = 0; vi.slice_count = 4;
    CHECK(validate_texture_view(parent, vi, view, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_sampler_and_depth_stencil_encoding() {
    ++g_tests_run;
    SamplerDescInput sd;
    std::string err;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::Ok);
    sd.max_anisotropy = 17;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.max_anisotropy = 8;
    sd.lod_min_clamp = 5.0f; sd.lod_max_clamp = 2.0f;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.lod_min_clamp = 0.0f; sd.lod_max_clamp = std::numeric_limits<float>::quiet_NaN();
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.lod_max_clamp = 10.0f;
    sd.normalized_coords = false; sd.mip_filter = 1;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.mip_filter = 0; sd.s_address_mode = 2; /* Repeat invalid for unnormalized */
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::InvalidArgument);
    sd.s_address_mode = 0;
    CHECK(validate_sampler_desc(sd, err) == MtlStatus::Ok);

    DepthStencilDescInput dsi;
    dsi.depth_compare_func = 1u; /* Less */
    dsi.depth_write_enable = true;
    dsi.has_front_stencil = true;
    dsi.front_stencil = {3u, 2u, 0u, 3u, 0xF0u, 0x0Fu};
    gm_native_gfx_depth_stencil_state_t ds;
    CHECK(encode_depth_stencil_state(dsi, ds, err) == MtlStatus::Ok);
    CHECK(ds.depth_test_enable && ds.depth_write_enable && ds.stencil_enable);
    CHECK(ds.front_stencil.fail_op == GM_NATIVE_STENCIL_REPLACE);
    CHECK(ds.front_stencil.pass_op == GM_NATIVE_STENCIL_INCR_SAT);
    CHECK(ds.front_stencil.read_mask == 0xF0u && ds.front_stencil.write_mask == 0x0Fu);
    dsi.depth_compare_func = 9u;
    CHECK(encode_depth_stencil_state(dsi, ds, err) == MtlStatus::InvalidArgument);
    return 0;
}

int test_render_pipeline_pass_viewport_draw_and_rsrc() {
    ++g_tests_run;
    RenderPipelineDescInput rpd;
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Vertex);
    rpd.has_fragment_function = true;
    rpd.fragment_function_type = static_cast<uint64_t>(MtlFunctionType::Fragment);
    rpd.color_count = 1;
    rpd.colors[0].pixel_format = 80u;
    rpd.colors[0].blend_enable = true;
    rpd.colors[0].src_rgb = static_cast<uint64_t>(MtlBlendFactor::SourceAlpha);
    rpd.colors[0].dst_rgb = static_cast<uint64_t>(MtlBlendFactor::OneMinusSourceAlpha);
    rpd.colors[0].write_mask = 0xFu;

    gm_native_gfx_blend_state_t blends[kGfx12MaxColorTargets];
    std::string err;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::Ok);
    CHECK(blends[0].blend_enable && blends[0].src_rgb == 4u && blends[0].dst_rgb == 5u);

    rpd.has_vertex_function = false;
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);
    rpd.has_vertex_function = true;
    rpd.vertex_function_type = static_cast<uint64_t>(MtlFunctionType::Kernel);
    CHECK(validate_render_pipeline_desc(rpd, blends, err) == MtlStatus::InvalidArgument);

    /* Viewport & scissor */
    gm_native_gfx_viewport_t vp;
    CHECK(validate_viewport({0, 0, 640, 480, 0.0, 1.0}, true, vp, err) == MtlStatus::Ok);
    CHECK(vp.y_flip && vp.width == 640.0f && vp.height == 480.0f);
    CHECK(validate_viewport({0, 0, 0, 480, 0.0, 1.0}, true, vp, err) == MtlStatus::InvalidArgument);
    CHECK(validate_viewport({0, 0, 640, 480, 0.0, 1.5}, true, vp, err) == MtlStatus::InvalidArgument);
    gm_native_gfx_scissor_t sc;
    CHECK(validate_scissor_rect(10, 20, 100, 50, 640, 480, sc, err) == MtlStatus::Ok);
    CHECK(validate_scissor_rect(600, 20, 100, 50, 640, 480, sc, err) == MtlStatus::OutOfBounds);

    /* Clear color encoding */
    uint8_t px[16] = {};
    uint32_t bpe = 0u;
    CHECK(encode_clear_color_pixel(80u, 1.0, 0.0, 0.5, 1.0, px, bpe) && bpe == 4u);
    CHECK(px[0] == 128u && px[1] == 0u && px[2] == 255u && px[3] == 255u); /* BGRA */
    CHECK(encode_clear_color_pixel(70u, 1.0, 0.0, 0.5, 1.0, px, bpe) && bpe == 4u);
    CHECK(px[0] == 255u && px[1] == 0u && px[2] == 128u && px[3] == 255u); /* RGBA */
    CHECK(encode_clear_color_pixel(115u, 1.0, 2.0, 0.0, 1.0, px, bpe) && bpe == 8u);
    CHECK(encode_clear_color_pixel(125u, 0.25, 0.5, 0.75, 1.0, px, bpe) && bpe == 16u);

    /* Render pass target consistency */
    RenderPassTargetCheck rpc;
    rpc.color_count = 2;
    rpc.color_enabled[0] = true; rpc.color_w[0] = 64; rpc.color_h[0] = 64; rpc.color_samples[0] = 1;
    rpc.color_enabled[1] = true; rpc.color_w[1] = 64; rpc.color_h[1] = 64; rpc.color_samples[1] = 1;
    uint32_t tw = 0, th = 0, ts = 0;
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::Ok);
    CHECK(tw == 64u && th == 64u && ts == 1u);
    rpc.color_w[1] = 32;
    CHECK(validate_render_pass_targets(rpc, tw, th, ts, err) == MtlStatus::InvalidArgument);

    /* Draw validation */
    uint32_t prim = 0, idxType = 0, maxIdx = 0;
    uint64_t effVA = 0;
    CHECK(validate_draw_auto(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 0, 3, 1, 0, prim, err) == MtlStatus::Ok);
    CHECK(prim == GM_NATIVE_PRIM_TRILIST);
    CHECK(validate_draw_indexed(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 6,
                                static_cast<uint64_t>(MtlIndexType::UInt16),
                                0x100000ull, 64, 0, 1, prim, idxType, effVA, maxIdx, err) == MtlStatus::Ok);
    CHECK(maxIdx == 32u && effVA == 0x100000ull);
    CHECK(validate_draw_indexed(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 6,
                                static_cast<uint64_t>(MtlIndexType::UInt16),
                                0x100000ull, 64, 1, 1, prim, idxType, effVA, maxIdx, err) == MtlStatus::InvalidArgument);
    CHECK(validate_draw_indexed(static_cast<uint64_t>(MtlPrimitiveType::Triangle), 60,
                                static_cast<uint64_t>(MtlIndexType::UInt16),
                                0x100000ull, 64, 0, 1, prim, idxType, effVA, maxIdx, err) == MtlStatus::OutOfBounds);

    /* Exact GFX12 RSRC1/RSRC2/RSRC4 encoding against gfx12.json */
    Gfx12StageRsrcInput vsIn;
    vsIn.num_vgprs = 20u; vsIn.num_user_sgprs = 10u; vsIn.wave_size = 64u;
    vsIn.lds_bytes = 1024u; vsIn.is_pixel_shader = false; vsIn.has_attr_ring = true;
    vsIn.gs_vgpr_comp_cnt = 1u; vsIn.es_vgpr_comp_cnt = 1u;
    Gfx12StageRsrcRegs vsRegs;
    encode_gfx12_stage_rsrc(vsIn, vsRegs);
    CHECK((vsRegs.rsrc1 & 0x3Fu) == 4u);              /* 20/4 - 1 = 4 */
    CHECK((vsRegs.rsrc1 & (1u << 23u)) == 0u);        /* DISABLE_PERF must be 0 */
    CHECK((vsRegs.rsrc1 & (1u << 26u)) != 0u);        /* FWD_PROGRESS = bit 26 */
    CHECK((vsRegs.rsrc1 & (1u << 27u)) == 0u);        /* WGP_MODE must be 0 on NGG */
    CHECK(((vsRegs.rsrc1 >> 29u) & 0x3u) == 1u);      /* GS_VGPR_COMP_CNT = 1 */
    CHECK(((vsRegs.rsrc2 >> 1u) & 0x1Fu) == 10u);     /* USER_SGPR = 10 */
    CHECK(((vsRegs.rsrc2 >> 16u) & 0x3u) == 1u);      /* ES_VGPR_COMP_CNT = 1 */
    CHECK(((vsRegs.rsrc2 >> 19u) & 0xFFu) == 2u);     /* 1024B / 512B = 2 */
    CHECK(((vsRegs.rsrc4 >> 16u) & 0x7Fu) == 127u);   /* LATE_ALLOC_GS = 127 */

    Gfx12StageRsrcInput psIn;
    psIn.num_vgprs = 16u; psIn.num_user_sgprs = 4u; psIn.wave_size = 32u;
    psIn.is_pixel_shader = true; psIn.load_provoking_vtx = true;
    Gfx12StageRsrcRegs psRegs;
    encode_gfx12_stage_rsrc(psIn, psRegs);
    CHECK((psRegs.rsrc1 & 0x3Fu) == 1u);              /* 16/8 - 1 = 1 (wave32) */
    CHECK((psRegs.rsrc1 & (1u << 26u)) != 0u);        /* FWD_PROGRESS */
    CHECK((psRegs.rsrc1 & (1u << 27u)) != 0u);        /* LOAD_PROVOKING_VTX */
    CHECK(((psRegs.rsrc2 >> 1u) & 0x1Fu) == 4u);
    return 0;
}

int test_texture_blit_validation() {
    ++g_tests_run;
    TexDescInput in;
    in.width = 64; in.height = 64; in.pixel_format = 80u;
    ValidatedTexDesc texA, texB;
    std::string err;
    CHECK(validate_texture_desc(in, 0, texA, err) == MtlStatus::Ok);
    in.pixel_format = 70u; /* RGBA8 (same 4 BPP) */
    CHECK(validate_texture_desc(in, 0, texB, err) == MtlStatus::Ok);

    BufTexCopyValidation bt;
    CHECK(validate_buf_tex_copy(true, 64 * 64 * 4, 0, 64 * 4, 0,
                                texA, 0, 0, 0, 0, 0, 64, 64, 1, bt, err) == MtlStatus::Ok);
    CHECK(!bt.is_noop && bt.min_buf_bytes == 64ull * 64ull * 4ull);
    CHECK(validate_buf_tex_copy(true, 100, 0, 64 * 4, 0,
                                texA, 0, 0, 0, 0, 0, 64, 64, 1, bt, err) == MtlStatus::OutOfBounds);

    bool isNoop = false;
    CHECK(validate_tex_tex_copy(texA, 0, 0, 0, 0, 0, texB, 0, 0, 0, 0, 0, 32, 32, 1, isNoop, err) == MtlStatus::Ok);
    CHECK(!isNoop);
    CHECK(validate_tex_tex_copy(texA, 0, 0, 48, 0, 0, texB, 0, 0, 0, 0, 0, 32, 32, 1, isNoop, err) == MtlStatus::OutOfBounds);
    in.pixel_format = 115u; /* 8 BPP */
    ValidatedTexDesc texC;
    CHECK(validate_texture_desc(in, 0, texC, err) == MtlStatus::Ok);
    CHECK(validate_tex_tex_copy(texA, 0, 0, 0, 0, 0, texC, 0, 0, 0, 0, 0, 16, 16, 1, isNoop, err) == MtlStatus::InvalidArgument);
    return 0;
}

} // namespace

int main() {
    int rc = 0;
    rc |= test_format_traits_and_mappings();
    rc |= test_texture_desc_validation_all_types();
    rc |= test_linear_layout_region_cpu_roundtrip();
    rc |= test_texture_view_validation();
    rc |= test_sampler_and_depth_stencil_encoding();
    rc |= test_render_pipeline_pass_viewport_draw_and_rsrc();
    rc |= test_texture_blit_validation();
    if (rc == 0) {
        std::printf("test_native_m5_gfx_state: PASS (%d tests)\n", g_tests_run);
    }
    return rc;
}
