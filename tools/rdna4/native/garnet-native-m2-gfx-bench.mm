/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * garnet-native-m2-gfx-bench.mm - Standalone macOS GFX12 pure-native 3D
 * graphics differential conformance and interleaved A/B GPU + CPU overhead
 * benchmark harness comparing pure-native GFX12 PM4 against live system Metal.
 *
 * Zero system bundle mutation; measures:
 *  - Full Metal 3D graphics conformance checklist (pixel-exact vs system Metal
 *    when compiled GFX12 VS/PS ISA is supplied, plus IB register-state oracle
 *    verification and Garnet,IRQFaults == 0 checks)
 *  - Interleaved A/B 1000-draw-call render pass GPU wall ms (warmup >= 3,
 *    rounds >= 7)
 *  - Dedicated CPU overhead report via getrusage(RUSAGE_SELF): cold shader
 *    compile user+sys ms, per-frame encode+submit user+sys us, and peak RSS MB
 */
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <mach/mach_time.h>
#import <sys/resource.h>

#include "native/gm_native_gfx_pure.h"
#include "native/gm_native_gfx_runner.h"
#include "native/gm_native_gfx_state.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

static uint64_t now_ns() {
    static mach_timebase_info_data_t tb = {};
    if (tb.denom == 0u)
        mach_timebase_info(&tb);
    return (mach_absolute_time() * tb.numer) / tb.denom;
}

struct CpuUsageSample {
    double user_us = 0.0;
    double sys_us = 0.0;
    double peak_rss_mb = 0.0;
};

static CpuUsageSample sample_cpu_usage() {
    struct rusage ru = {};
    getrusage(RUSAGE_SELF, &ru);
    CpuUsageSample s;
    s.user_us = static_cast<double>(ru.ru_utime.tv_sec) * 1e6 +
                static_cast<double>(ru.ru_utime.tv_usec);
    s.sys_us = static_cast<double>(ru.ru_stime.tv_sec) * 1e6 +
               static_cast<double>(ru.ru_stime.tv_usec);
    /* macOS ru_maxrss is reported in bytes. */
    s.peak_rss_mb = static_cast<double>(ru.ru_maxrss) / (1024.0 * 1024.0);
    return s;
}

static double median_of(std::vector<double> vals) {
    if (vals.empty())
        return 0.0;
    std::sort(vals.begin(), vals.end());
    const size_t mid = vals.size() / 2u;
    if ((vals.size() & 1u) == 1u)
        return vals[mid];
    return 0.5 * (vals[mid - 1u] + vals[mid]);
}

static uint64_t query_garnet_irq_faults(bool &out_found) {
    out_found = false;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault,
                                                   IOServiceMatching("GarnetDriver"));
    if (!svc)
        return 0ull;
    uint64_t total_faults = 0ull;
    const char *keys[2] = {"Garnet,IRQFaults", "Garnet,IRQCPErrors"};
    for (int i = 0; i < 2; ++i) {
        CFStringRef k = CFStringCreateWithCString(kCFAllocatorDefault, keys[i], kCFStringEncodingUTF8);
        CFTypeRef prop = IORegistryEntryCreateCFProperty(svc, k, kCFAllocatorDefault, 0);
        CFRelease(k);
        if (prop) {
            if (CFGetTypeID(prop) == CFNumberGetTypeID()) {
                int64_t val = 0;
                if (CFNumberGetValue(static_cast<CFNumberRef>(prop), kCFNumberSInt64Type, &val)) {
                    out_found = true;
                    if (val > 0)
                        total_faults += static_cast<uint64_t>(val);
                }
            }
            CFRelease(prop);
        }
    }
    IOObjectRelease(svc);
    return total_faults;
}

static bool read_binary_words(const std::string &path, std::vector<uint32_t> &out_words) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs)
        return false;
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0 || (sz & 3) != 0)
        return false;
    out_words.resize(static_cast<size_t>(sz / 4));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char *>(out_words.data()), sz));
}

/* ---- Metal Conformance & Benchmark Shader Suite ---- */
static const char *kGfxConformanceMSL = R"MSL(
#include <metal_stdlib>
using namespace metal;

struct VertexIn {
    float4 pos   [[attribute(0)]];
    float4 color [[attribute(1)]];
    float4 inst  [[attribute(2)]];
};

struct VertexOut {
    float4 position  [[position]];
    float4 color;
    float4 flatColor [[flat]];
    float  pointSize [[point_size]];
    float  clipDist  [[clip_distance]][1];
};

struct DualSourceOut {
    float4 color0 [[color(0), index(0)]];
    float4 color1 [[color(0), index(1)]];
};

struct DrawPush {
    float4 offset_scale;
    float4 tint;
};

vertex VertexOut vs_triangle(uint vid [[vertex_id]],
                             constant DrawPush &p [[buffer(0)]]) {
    const float2 pos[3] = {
        float2(-0.6f, -0.5f),
        float2( 0.6f, -0.5f),
        float2( 0.0f,  0.6f)
    };
    const float4 col[3] = {
        float4(1.0f, 0.0f, 0.0f, 1.0f),
        float4(0.0f, 1.0f, 0.0f, 1.0f),
        float4(0.0f, 0.0f, 1.0f, 1.0f)
    };
    VertexOut o;
    float2 xy = pos[vid % 3u] * p.offset_scale.zw + p.offset_scale.xy;
    o.position = float4(xy, 0.25f, 1.0f);
    o.color = col[vid % 3u] * p.tint;
    o.flatColor = col[vid % 3u];
    o.pointSize = 12.0f;
    o.clipDist[0] = xy.x + 0.1f;
    return o;
}

vertex VertexOut vs_vertex_inst(VertexIn in [[stage_in]],
                                constant DrawPush &p [[buffer(1)]]) {
    VertexOut o;
    o.position = float4(in.pos.xy + in.inst.xy + p.offset_scale.xy, in.pos.z, 1.0f);
    o.color = in.color * in.inst.zzzz * p.tint;
    o.flatColor = in.color;
    o.pointSize = 10.0f;
    o.clipDist[0] = o.position.x + 0.2f;
    return o;
}

fragment float4 fs_color(VertexOut in [[stage_in]]) {
    return in.color;
}

fragment float4 fs_flat(VertexOut in [[stage_in]]) {
    return in.flatColor;
}

fragment float4 fs_point_coord(VertexOut in [[stage_in]],
                               float2 pc [[point_coord]]) {
    return float4(pc.x, pc.y, 0.5f, 1.0f);
}

fragment DualSourceOut fs_dual_source(VertexOut in [[stage_in]]) {
    DualSourceOut out;
    out.color0 = float4(0.8f, 0.2f, 0.1f, 0.75f);
    out.color1 = float4(0.25f, 0.5f, 0.75f, 1.0f);
    return out;
}
)MSL";

struct DrawPushHost {
    float offset_scale[4];
    float tint[4];
};

struct ConformanceCaseSpec {
    const char *name;
    MTLPixelFormat mtl_fmt;
    gm_native_gfx_format_t native_fmt;
    uint32_t prim_type;
    bool indexed;
    bool y_flip;
    gm_native_winding_t winding;
    gm_native_cull_mode_t cull;
    gm_native_provoking_vertex_mode_t provoking;
    gm_native_depth_clip_mode_t depth_clip;
    uint8_t clip_dist_mask;
    bool point_sprite;
    bool depth_stencil;
    bool dual_source_blend;
    bool alpha_to_coverage;
    bool custom_scissor;
    bool instanced_dynamic_stride;
};

static const ConformanceCaseSpec kConformanceCases[] = {
    {"triangle_bgra8",        MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"indexed_quad_rgba8",    MTLPixelFormatRGBA8Unorm,    GM_NATIVE_FMT_RGBA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   true,  true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"yflip_winding_cull",    MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_BACK,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"provoking_first",       MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"provoking_last",        MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_LAST,  GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"clip_distance",         MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x01u, false, false, false, false, false, false},
    {"point_coord",           MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_POINTLIST, false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, true,  false, false, false, false, false},
    {"depth_clip",            MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, true,  false, false, false, false},
    {"depth_clamp",           MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLAMP, 0x00u, false, true,  false, false, false, false},
    {"early_z_stencil_masks", MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, true,  false, false, false, false},
    {"fmt_rgb10a2",           MTLPixelFormatRGB10A2Unorm,  GM_NATIVE_FMT_RGB10A2_UNORM, GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"fmt_rgba16f",           MTLPixelFormatRGBA16Float,   GM_NATIVE_FMT_RGBA16_FLOAT,  GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, false},
    {"dual_source_blend",     MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, true,  false, false, false},
    {"alpha_to_coverage",     MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, true,  false, false},
    {"scissor_rect",          MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, true,  false},
    {"dyn_stride_inst_div",   MTLPixelFormatBGRA8Unorm,    GM_NATIVE_FMT_BGRA8_UNORM,   GM_NATIVE_PRIM_TRILIST,   false, true,  GM_NATIVE_WINDING_CCW, GM_NATIVE_CULL_NONE,  GM_NATIVE_PROVOKING_FIRST, GM_NATIVE_DEPTH_CLIP,  0x00u, false, false, false, false, false, true },
};

static gm::native::NativeGfxRenderPassSpec build_native_spec_for_case(
    const ConformanceCaseSpec &c,
    uint32_t width,
    uint32_t height,
    uint64_t color_va,
    uint64_t depth_va,
    uint64_t stencil_va,
    uint64_t index_va,
    uint64_t vs_va,
    uint64_t ps_va) {
    gm::native::NativeGfxRenderPassSpec spec;
    spec.screen_scissor = {0u, 0u, width, height};
    spec.initial_viewport = {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height),
                             0.0f, 1.0f, c.y_flip};
    spec.initial_scissor = c.custom_scissor
                               ? gm_native_gfx_scissor_t{width / 4u, height / 4u, width / 2u, height / 2u}
                               : gm_native_gfx_scissor_t{0u, 0u, width, height};

    spec.initial_raster = {};
    spec.initial_raster.front_face = c.winding;
    spec.initial_raster.cull_mode = c.cull;
    spec.initial_raster.fill_mode = GM_NATIVE_FILL_SOLID;
    spec.initial_raster.depth_clip_mode = c.depth_clip;
    spec.initial_raster.provoking_vertex = c.provoking;
    spec.initial_raster.y_flip = c.y_flip;
    spec.initial_raster.point_sprite_enable = c.point_sprite;
    spec.initial_raster.vs_writes_point_size = c.point_sprite;
    spec.initial_raster.clip_distance_mask = c.clip_dist_mask;
    spec.initial_raster.point_size_px = 12.0f;
    spec.initial_raster.point_size_min_px = 1.0f;
    spec.initial_raster.point_size_max_px = 64.0f;
    spec.initial_raster.line_width_px = 1.0f;
    spec.initial_raster.line_diamond_exit = true;

    spec.initial_depth_stencil = {};
    spec.initial_depth_stencil.depth_test_enable = c.depth_stencil;
    spec.initial_depth_stencil.depth_write_enable = c.depth_stencil;
    spec.initial_depth_stencil.depth_compare_func = GM_NATIVE_CMP_LESS;
    spec.initial_depth_stencil.stencil_enable = c.depth_stencil;
    spec.initial_depth_stencil.early_z_enable = c.depth_stencil;
    spec.initial_depth_stencil.alpha_to_coverage = c.alpha_to_coverage;
    spec.initial_depth_stencil.front_stencil = {
        GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP,
        GM_NATIVE_STENCIL_REPLACE, 0xFFu, 0x5Au, 0xA5u
    };
    spec.initial_depth_stencil.back_stencil = spec.initial_depth_stencil.front_stencil;

    gm_native_gfx_color_target_t rt = {};
    rt.enabled = true;
    rt.gpu_va = color_va;
    rt.format = c.native_fmt;
    rt.width = width;
    rt.height = height;
    rt.depth = 1u;
    rt.sample_count = c.alpha_to_coverage ? 4u : 1u;
    rt.swizzle_mode = 3u; /* SW_64KB_2D */
    rt.dcc_enable = true;
    rt.blend.write_mask = 0xFu;
    if (c.dual_source_blend) {
        rt.blend.blend_enable = true;
        rt.blend.src_rgb = GM_NATIVE_BLEND_ONE;
        rt.blend.dst_rgb = GM_NATIVE_BLEND_INV_SRC1_COLOR;
        rt.blend.op_rgb = GM_NATIVE_BLEND_OP_ADD;
        rt.blend.src_alpha = GM_NATIVE_BLEND_ONE;
        rt.blend.dst_alpha = GM_NATIVE_BLEND_INV_SRC1_ALPHA;
        rt.blend.op_alpha = GM_NATIVE_BLEND_OP_ADD;
    }
    spec.color_targets.push_back(rt);

    if (c.depth_stencil) {
        spec.has_depth_target = true;
        spec.depth_target = {};
        spec.depth_target.z_gpu_va = depth_va;
        spec.depth_target.stencil_gpu_va = stencil_va;
        spec.depth_target.format = GM_NATIVE_FMT_DEPTH32F_S8;
        spec.depth_target.width = width;
        spec.depth_target.height = height;
        spec.depth_target.sample_count = 1u;
        spec.depth_target.z_swizzle_mode = 3u;
        spec.depth_target.s_swizzle_mode = 3u;
        spec.depth_target.hiz_enabled = true;
    }

    spec.initial_pipeline = {};
    spec.initial_pipeline.gs_code_va = vs_va;
    spec.initial_pipeline.ps_code_va = ps_va;
    spec.initial_pipeline.gs_wave32 = true;
    spec.initial_pipeline.ps_wave32 = true;
    spec.initial_pipeline.spi_shader_pos_format = 4u;
    spec.initial_pipeline.spi_shader_col_format = c.dual_source_blend ? 0x44u : 0x04u;
    spec.initial_pipeline.spi_ps_input_ena = 0x2u;
    spec.initial_pipeline.spi_ps_input_addr = 0x2u;
    spec.initial_pipeline.ge_cntl = 128u | (256u << 9);
    spec.initial_pipeline.uses_dual_source_blend = c.dual_source_blend;

    gm::native::NativeGfxDrawCall dc;
    dc.prim_type = c.prim_type;
    if (c.indexed) {
        dc.kind = gm::native::NativeGfxDrawKind::Indexed;
        dc.index_count = 6u;
        dc.max_index_count = 6u;
        dc.index_type = GM_NATIVE_INDEX_TYPE_U16;
        dc.index_va = index_va;
    } else {
        dc.kind = gm::native::NativeGfxDrawKind::Auto;
        dc.vertex_count = c.point_sprite ? 4u : 3u;
    }
    dc.instance_count = c.instanced_dynamic_stride ? 4u : 1u;
    spec.draws.push_back(dc);

    spec.validate_with_oracle = true;
    spec.wa = gm_native_gfx12_default_wa_config(2680u);
    return spec;
}

static bool run_system_metal_case(id<MTLDevice> dev,
                                  id<MTLCommandQueue> q,
                                  id<MTLLibrary> lib,
                                  const ConformanceCaseSpec &c,
                                  uint32_t width,
                                  uint32_t height,
                                  std::vector<uint8_t> &out_pixels,
                                  std::string &out_err) {
    @autoreleasepool {
        NSError *err = nil;
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = [lib newFunctionWithName:c.instanced_dynamic_stride
                                                           ? @"vs_vertex_inst"
                                                           : @"vs_triangle"];
        NSString *fsName = @"fs_color";
        if (c.point_sprite)
            fsName = @"fs_point_coord";
        else if (c.dual_source_blend)
            fsName = @"fs_dual_source";
        else if (c.provoking == GM_NATIVE_PROVOKING_LAST)
            fsName = @"fs_flat";
        desc.fragmentFunction = [lib newFunctionWithName:fsName];
        desc.rasterSampleCount = c.alpha_to_coverage ? 4u : 1u;
        desc.alphaToCoverageEnabled = c.alpha_to_coverage ? YES : NO;

        desc.colorAttachments[0].pixelFormat = c.mtl_fmt;
        if (c.dual_source_blend) {
            desc.colorAttachments[0].blendingEnabled = YES;
            desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
            desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSource1Color;
            desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
            desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
            desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSource1Alpha;
            desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        }
        if (c.depth_stencil) {
            desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
            desc.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        }
        if (c.instanced_dynamic_stride) {
            MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
            vd.attributes[0].format = MTLVertexFormatFloat4;
            vd.attributes[0].offset = 0;
            vd.attributes[0].bufferIndex = 0;
            vd.attributes[1].format = MTLVertexFormatFloat4;
            vd.attributes[1].offset = 16;
            vd.attributes[1].bufferIndex = 0;
            vd.layouts[0].stride = 32;
            vd.layouts[0].stepFunction = MTLVertexStepFunctionPerVertex;

            vd.attributes[2].format = MTLVertexFormatFloat4;
            vd.attributes[2].offset = 0;
            vd.attributes[2].bufferIndex = 2;
            vd.layouts[2].stride = 16;
            vd.layouts[2].stepFunction = MTLVertexStepFunctionPerInstance;
            vd.layouts[2].stepRate = 2;
            desc.vertexDescriptor = vd;
        }

        id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:desc error:&err];
        if (!pso) {
            out_err = err ? std::string([[err localizedDescription] UTF8String])
                          : "newRenderPipelineStateWithDescriptor failed";
            return false;
        }

        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.mtl_fmt
                                                               width:width
                                                              height:height
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModeManaged;
        id<MTLTexture> resolveTex = [dev newTextureWithDescriptor:td];

        id<MTLTexture> colorTex = resolveTex;
        if (c.alpha_to_coverage) {
            MTLTextureDescriptor *msaaTd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:c.mtl_fmt
                                                                   width:width
                                                                  height:height
                                                               mipmapped:NO];
            msaaTd.textureType = MTLTextureType2DMultisample;
            msaaTd.sampleCount = 4;
            msaaTd.usage = MTLTextureUsageRenderTarget;
            msaaTd.storageMode = MTLStorageModePrivate;
            colorTex = [dev newTextureWithDescriptor:msaaTd];
        }

        id<MTLTexture> dsTex = nil;
        id<MTLDepthStencilState> dsState = nil;
        if (c.depth_stencil) {
            MTLTextureDescriptor *dsd =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                   width:width
                                                                  height:height
                                                               mipmapped:NO];
            dsd.usage = MTLTextureUsageRenderTarget;
            dsd.storageMode = MTLStorageModePrivate;
            dsTex = [dev newTextureWithDescriptor:dsd];

            MTLDepthStencilDescriptor *dsDesc = [[MTLDepthStencilDescriptor alloc] init];
            dsDesc.depthCompareFunction = MTLCompareFunctionLess;
            dsDesc.depthWriteEnabled = YES;
            MTLStencilDescriptor *sd = [[MTLStencilDescriptor alloc] init];
            sd.stencilCompareFunction = MTLCompareFunctionAlways;
            sd.stencilFailureOperation = MTLStencilOperationKeep;
            sd.depthFailureOperation = MTLStencilOperationKeep;
            sd.depthStencilPassOperation = MTLStencilOperationReplace;
            sd.readMask = 0xFFu;
            sd.writeMask = 0x5Au;
            dsDesc.frontFaceStencil = sd;
            dsDesc.backFaceStencil = sd;
            dsState = [dev newDepthStencilStateWithDescriptor:dsDesc];
        }

        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
        rpd.colorAttachments[0].texture = colorTex;
        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
        rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.05, 0.05, 0.05, 1.0);
        if (c.alpha_to_coverage) {
            rpd.colorAttachments[0].resolveTexture = resolveTex;
            rpd.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        } else {
            rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
        }
        if (dsTex) {
            rpd.depthAttachment.texture = dsTex;
            rpd.depthAttachment.loadAction = MTLLoadActionClear;
            rpd.depthAttachment.clearDepth = 1.0;
            rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
            rpd.stencilAttachment.texture = dsTex;
            rpd.stencilAttachment.loadAction = MTLLoadActionClear;
            rpd.stencilAttachment.clearStencil = 0;
            rpd.stencilAttachment.storeAction = MTLStoreActionDontCare;
        }

        id<MTLCommandBuffer> cb = [q commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
        [enc setRenderPipelineState:pso];
        MTLViewport vp = {0.0, 0.0, static_cast<double>(width), static_cast<double>(height), 0.0, 1.0};
        [enc setViewport:vp];
        if (c.custom_scissor) {
            MTLScissorRect sr = {width / 4u, height / 4u, width / 2u, height / 2u};
            [enc setScissorRect:sr];
        }
        [enc setFrontFacingWinding:(c.winding == GM_NATIVE_WINDING_CW)
                                       ? MTLWindingClockwise
                                       : MTLWindingCounterClockwise];
        [enc setCullMode:(c.cull == GM_NATIVE_CULL_FRONT)
                             ? MTLCullModeFront
                             : (c.cull == GM_NATIVE_CULL_BACK ? MTLCullModeBack : MTLCullModeNone)];
        [enc setDepthClipMode:(c.depth_clip == GM_NATIVE_DEPTH_CLAMP)
                                  ? MTLDepthClipModeClamp
                                  : MTLDepthClipModeClip];
        if (dsState) {
            [enc setDepthStencilState:dsState];
            [enc setStencilReferenceValue:0xA5u];
        }

        DrawPushHost push = {{0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
        if (c.instanced_dynamic_stride) {
            const float verts[3 * 8] = {
                -0.4f, -0.4f, 0.2f, 1.0f, 1.0f, 0.2f, 0.2f, 1.0f,
                 0.4f, -0.4f, 0.2f, 1.0f, 0.2f, 1.0f, 0.2f, 1.0f,
                 0.0f,  0.4f, 0.2f, 1.0f, 0.2f, 0.2f, 1.0f, 1.0f,
            };
            const float insts[2 * 4] = {
                -0.25f, 0.0f, 1.0f, 1.0f,
                 0.25f, 0.0f, 0.8f, 1.0f,
            };
            [enc setVertexBytes:verts length:sizeof(verts) atIndex:0];
            [enc setVertexBytes:&push length:sizeof(push) atIndex:1];
            [enc setVertexBytes:insts length:sizeof(insts) atIndex:2];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:4];
        } else if (c.indexed) {
            const uint16_t idx[6] = {0, 1, 2, 0, 2, 1};
            id<MTLBuffer> ib = [dev newBufferWithBytes:idx length:sizeof(idx) options:MTLResourceStorageModeShared];
            [enc setVertexBytes:&push length:sizeof(push) atIndex:0];
            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                            indexCount:6
                             indexType:MTLIndexTypeUInt16
                           indexBuffer:ib
                     indexBufferOffset:0];
        } else {
            [enc setVertexBytes:&push length:sizeof(push) atIndex:0];
            [enc drawPrimitives:c.point_sprite ? MTLPrimitiveTypePoint : MTLPrimitiveTypeTriangle
                    vertexStart:0
                    vertexCount:c.point_sprite ? 4u : 3u];
        }
        [enc endEncoding];

        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit synchronizeResource:resolveTex];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.error) {
            out_err = std::string([[cb.error localizedDescription] UTF8String]);
            return false;
        }

        const size_t bpp = (c.mtl_fmt == MTLPixelFormatRGBA16Float) ? 8u : 4u;
        const size_t row_bytes = static_cast<size_t>(width) * bpp;
        out_pixels.assign(row_bytes * height, 0u);
        [resolveTex getBytes:out_pixels.data()
                 bytesPerRow:row_bytes
                  fromRegion:MTLRegionMake2D(0, 0, width, height)
                 mipmapLevel:0];
        return true;
    }
}

static void print_usage(const char *argv0) {
    std::fprintf(stderr,
                 "Usage: %s [--warmup N] [--rounds N] [--draws N] "
                 "[--vs-isa PATH --ps-isa PATH] [--pm4-encode-only]\n",
                 argv0);
}

} // namespace

int main(int argc, char **argv) {
    uint32_t warmup = 3u;
    uint32_t rounds = 7u;
    uint32_t bench_draws = 1000u;
    bool pm4_encode_only = false;
    std::string vs_isa_path;
    std::string ps_isa_path;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
            warmup = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--rounds") == 0 && i + 1 < argc) {
            rounds = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--draws") == 0 && i + 1 < argc) {
            bench_draws = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "--vs-isa") == 0 && i + 1 < argc) {
            vs_isa_path = argv[++i];
        } else if (std::strcmp(argv[i], "--ps-isa") == 0 && i + 1 < argc) {
            ps_isa_path = argv[++i];
        } else if (std::strcmp(argv[i], "--pm4-encode-only") == 0) {
            pm4_encode_only = true;
        } else {
            print_usage(argv[0]);
            return 2;
        }
    }
    if (warmup < 3u)
        warmup = 3u;
    if (rounds < 7u)
        rounds = 7u;

    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            std::fprintf(stderr, "ERROR: MTLCreateSystemDefaultDevice() returned nil\n");
            return 1;
        }
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!q) {
            std::fprintf(stderr, "ERROR: newCommandQueue returned nil\n");
            return 1;
        }

        bool irq_found = false;
        const uint64_t irq_before = query_garnet_irq_faults(irq_found);

        std::printf("=== Garnet Native GFX12 3D Graphics Differential & CPU Overhead Harness ===\n");
        std::printf("System Metal device: %s\n", [[dev name] UTF8String]);
        std::printf("Config: warmup=%u rounds=%u bench_draws=%u mode=%s\n",
                    warmup, rounds, bench_draws,
                    pm4_encode_only ? "pm4-encode-only" : "live-gfx-umq");

        /* ---- 1. Cold shader compile CPU overhead (system Metal baseline) ---- */
        const CpuUsageSample compile_cpu0 = sample_cpu_usage();
        const uint64_t compile_t0 = now_ns();
        NSError *libErr = nil;
        NSString *src = [NSString stringWithUTF8String:kGfxConformanceMSL];
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&libErr];
        const uint64_t compile_t1 = now_ns();
        const CpuUsageSample compile_cpu1 = sample_cpu_usage();
        if (!lib) {
            std::fprintf(stderr, "ERROR: system Metal shader compile failed: %s\n",
                         libErr ? [[libErr localizedDescription] UTF8String] : "unknown");
            return 1;
        }
        const double sys_compile_wall_ms = static_cast<double>(compile_t1 - compile_t0) * 1e-6;
        const double sys_compile_cpu_ms =
            ((compile_cpu1.user_us - compile_cpu0.user_us) +
             (compile_cpu1.sys_us - compile_cpu0.sys_us)) * 1e-3;
        std::printf("[CPU-COLD-COMPILE] system_metal: wall=%.3f ms cpu(user+sys)=%.3f ms rss=%.2f MB\n",
                    sys_compile_wall_ms, sys_compile_cpu_ms, compile_cpu1.peak_rss_mb);

        /* ---- 2. Initialize NativeGfxRunner (live GFX UMQ when not pm4-encode-only) ---- */
        gm::native::NativeGfxRunner native_runner;
        bool native_hw_ready = false;
        uint64_t vs_code_va = 0x0000000100100000ull;
        uint64_t ps_code_va = 0x0000000100110000ull;
        bool has_compiled_isa = false;

        if (!pm4_encode_only) {
            std::string init_err;
            if (!native_runner.init(init_err)) {
                std::fprintf(stderr, "ERROR: NativeGfxRunner::init failed: %s\n", init_err.c_str());
                return 1;
            }
            native_hw_ready = true;
            std::printf("Native GFX12 device: %s (SE=%u CU=%u attr_ring=%u KiB total_ge_rings=%u KiB)\n",
                        native_runner.marketing_name().c_str(),
                        native_runner.gpu_profile().num_se,
                        native_runner.gpu_profile().num_cu,
                        native_runner.ge_rings().attribute_ring_total_bytes / 1024u,
                        native_runner.ge_rings().total_ring_bytes / 1024u);

            if (!vs_isa_path.empty() && !ps_isa_path.empty()) {
                std::vector<uint32_t> vs_words;
                std::vector<uint32_t> ps_words;
                std::string up_err;
                if (!read_binary_words(vs_isa_path, vs_words) ||
                    !read_binary_words(ps_isa_path, ps_words) ||
                    !native_runner.upload_shader_isa(vs_words.data(), vs_words.size(), vs_code_va, up_err) ||
                    !native_runner.upload_shader_isa(ps_words.data(), ps_words.size(), ps_code_va, up_err)) {
                    std::fprintf(stderr, "ERROR: failed loading/uploading VS/PS ISA: %s\n", up_err.c_str());
                    return 1;
                }
                has_compiled_isa = true;
            }
        }

        /* ---- 3. Metal Graphics Conformance Checklist ---- */
        const uint32_t kWidth = 64u;
        const uint32_t kHeight = 64u;
        uint32_t cases_oracle_pass = 0u;
        uint32_t cases_sys_pass = 0u;
        uint32_t cases_live_pixel_pass = 0u;

        std::vector<uint32_t> scratch_ib(16384u, 0u);
        gm_native_gpu_profile_t fallback_prof = {};
        gm_native_gpu_profile_from_geometry(&fallback_prof, GM_NATIVE_GC_12_0_0_NAVI44, 2u, 32u);
        gm_native_gfx12_preamble_config_t synth_pre = {};
        synth_pre.gpu_profile = native_hw_ready ? native_runner.gpu_profile() : fallback_prof;
        synth_pre.attr_ring_va = 0x0000000200000000ull;
        synth_pre.address32_hi = 0x00000002u;
        synth_pre.border_color_va = 0x0000000201000000ull;
        synth_pre.max_render_backends = synth_pre.gpu_profile.num_se * 4u;
        synth_pre.wa = gm_native_gfx12_default_wa_config(2680u);

        const size_t num_cases = sizeof(kConformanceCases) / sizeof(kConformanceCases[0]);
        for (size_t i = 0; i < num_cases; ++i) {
            const auto &c = kConformanceCases[i];
            std::vector<uint8_t> sys_pixels;
            std::string sys_err;
            const bool sys_ok = run_system_metal_case(dev, q, lib, c, kWidth, kHeight, sys_pixels, sys_err);
            if (!sys_ok) {
                std::fprintf(stderr, "FAIL [sys-metal] %s: %s\n", c.name, sys_err.c_str());
                return 1;
            }
            cases_sys_pass++;

            auto spec = build_native_spec_for_case(
                c, kWidth, kHeight,
                0x0000000202000000ull, 0x0000000203000000ull,
                0x0000000204000000ull, 0x0000000205000000ull,
                vs_code_va, ps_code_va);

            gm_native_gfx_ib_chain_t chain;
            gm_native_gfx_ib_chain_init(&chain, 512u);
            gm_native_gfx_ib_chain_add_chunk(&chain, scratch_ib.data(), 0x0000000206000000ull,
                                             static_cast<uint32_t>(scratch_ib.size()));

            gm::native::NativeGfxSubmitResult enc_res;
            if (!gm::native::encode_gfx_render_pass(spec, &synth_pre, chain, enc_res)) {
                std::fprintf(stderr, "FAIL [native-pm4] %s: %s\n", c.name, enc_res.error.c_str());
                return 1;
            }
            const auto inv = gm_native_oracle_check_metal_invariants(&enc_res.oracle);
            if (!inv.passed) {
                std::fprintf(stderr, "FAIL [oracle-invariants] %s\n", c.name);
                return 1;
            }
            cases_oracle_pass++;

            const char *live_status = "UNVERIFIED_NO_GFX_ISA";
            if (native_hw_ready && has_compiled_isa) {
                gm::native::NativeGfxSurface rt_surf;
                gm::native::NativeTextureDesc td;
                td.pixel_format = static_cast<gm::native::PixelFormat>(c.native_fmt);
                td.width = kWidth;
                td.height = kHeight;
                td.linear = true;
                std::string s_err;
                if (!native_runner.alloc_surface(td, gm::native::StorageMode::Shared, rt_surf, s_err)) {
                    std::fprintf(stderr, "FAIL [native-alloc] %s: %s\n", c.name, s_err.c_str());
                    return 1;
                }
                spec.color_targets[0].gpu_va = rt_surf.bo.gpu_va;
                spec.color_targets[0].swizzle_mode = 0u;
                spec.color_targets[0].dcc_enable = false;
                auto run_res = native_runner.run_render_pass(spec);
                if (!run_res.ok) {
                    native_runner.free_surface(rt_surf);
                    std::fprintf(stderr, "FAIL [native-umq] %s: %s\n", c.name, run_res.error.c_str());
                    return 1;
                }
                const bool exact = (rt_surf.bo.cpu != nullptr) &&
                                   (std::memcmp(rt_surf.bo.cpu, sys_pixels.data(), sys_pixels.size()) == 0);
                native_runner.free_surface(rt_surf);
                if (!exact) {
                    std::fprintf(stderr, "FAIL [pixel-diff] %s: native != system Metal\n", c.name);
                    return 1;
                }
                cases_live_pixel_pass++;
                live_status = "PIXEL_EXACT_PASS";
            }

            std::printf("  [CASE %2zu/%2zu] %-22s sys=PASS pm4_oracle=PASS live=%s\n",
                        i + 1u, num_cases, c.name, live_status);
        }

        /* ---- 4. Interleaved A/B 1000-Draw-Call GPU + Dedicated CPU Overhead Benchmark ---- */
        NSError *psoErr = nil;
        MTLRenderPipelineDescriptor *bdesc = [[MTLRenderPipelineDescriptor alloc] init];
        bdesc.vertexFunction = [lib newFunctionWithName:@"vs_triangle"];
        bdesc.fragmentFunction = [lib newFunctionWithName:@"fs_color"];
        bdesc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<MTLRenderPipelineState> benchPso = [dev newRenderPipelineStateWithDescriptor:bdesc error:&psoErr];
        if (!benchPso) {
            std::fprintf(stderr, "ERROR: benchmark PSO failed\n");
            return 1;
        }
        MTLTextureDescriptor *btd =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:256
                                                              height:256
                                                           mipmapped:NO];
        btd.usage = MTLTextureUsageRenderTarget;
        btd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> benchRt = [dev newTextureWithDescriptor:btd];

        /* Build reusable 1000-draw-call pure-native pass spec (shared state for dirty-state elision). */
        auto benchSpec = build_native_spec_for_case(
            kConformanceCases[0], 256u, 256u,
            0x0000000202000000ull, 0ull, 0ull, 0ull, vs_code_va, ps_code_va);
        benchSpec.validate_with_oracle = false;
        benchSpec.max_draws_per_ib = 512u;
        benchSpec.draws.clear();
        benchSpec.draws.reserve(bench_draws);
        for (uint32_t d = 0u; d < bench_draws; ++d) {
            gm::native::NativeGfxDrawCall dc;
            dc.kind = gm::native::NativeGfxDrawKind::Auto;
            dc.prim_type = GM_NATIVE_PRIM_TRILIST;
            dc.vertex_count = 3u;
            dc.instance_count = 1u;
            dc.has_viewport = true;
            dc.viewport = benchSpec.initial_viewport; /* Unchanged => elided by dirty shadow */
            dc.has_scissor = true;
            dc.scissor = benchSpec.initial_scissor;   /* Unchanged => elided by dirty shadow */
            dc.has_raster = true;
            dc.raster = benchSpec.initial_raster;     /* Unchanged => elided by dirty shadow */
            benchSpec.draws.push_back(dc);
        }

        std::vector<std::vector<uint32_t>> bench_chunks(4u, std::vector<uint32_t>(16384u, 0u));

        std::vector<double> sys_wall_ms;
        std::vector<double> sys_cpu_us;
        std::vector<double> nat_wall_ms;
        std::vector<double> nat_cpu_us;
        gm::native::NativeGfxSubmitResult last_nat_res;

        const uint32_t total_iters = warmup + rounds;
        for (uint32_t iter = 0u; iter < total_iters; ++iter) {
            /* Interleaved order: alternate A->B and B->A every round to cancel thermal drift. */
            for (int leg = 0; leg < 2; ++leg) {
                const bool run_sys = ((iter + static_cast<uint32_t>(leg)) & 1u) == 0u;
                if (run_sys) {
                    const CpuUsageSample c0 = sample_cpu_usage();
                    const uint64_t t0 = now_ns();
                    @autoreleasepool {
                        MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
                        rpd.colorAttachments[0].texture = benchRt;
                        rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
                        rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
                        id<MTLCommandBuffer> cb = [q commandBuffer];
                        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
                        [enc setRenderPipelineState:benchPso];
                        MTLViewport vp = {0.0, 0.0, 256.0, 256.0, 0.0, 1.0};
                        MTLScissorRect sr = {0, 0, 256, 256};
                        DrawPushHost push = {{0.0f, 0.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
                        [enc setVertexBytes:&push length:sizeof(push) atIndex:0];
                        for (uint32_t d = 0u; d < bench_draws; ++d) {
                            [enc setViewport:vp];
                            [enc setScissorRect:sr];
                            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                        }
                        [enc endEncoding];
                        [cb commit];
                        [cb waitUntilCompleted];
                    }
                    const uint64_t t1 = now_ns();
                    const CpuUsageSample c1 = sample_cpu_usage();
                    if (iter >= warmup) {
                        sys_wall_ms.push_back(static_cast<double>(t1 - t0) * 1e-6);
                        sys_cpu_us.push_back((c1.user_us - c0.user_us) + (c1.sys_us - c0.sys_us));
                    }
                } else {
                    const CpuUsageSample c0 = sample_cpu_usage();
                    const uint64_t t0 = now_ns();
                    if (native_hw_ready && has_compiled_isa) {
                        last_nat_res = native_runner.run_render_pass(benchSpec);
                    } else {
                        gm_native_gfx_ib_chain_t chain;
                        gm_native_gfx_ib_chain_init(&chain, benchSpec.max_draws_per_ib);
                        for (size_t ci = 0; ci < bench_chunks.size(); ++ci) {
                            gm_native_gfx_ib_chain_add_chunk(
                                &chain, bench_chunks[ci].data(),
                                0x0000000208000000ull + static_cast<uint64_t>(ci) * 0x10000ull,
                                static_cast<uint32_t>(bench_chunks[ci].size()));
                        }
                        gm::native::encode_gfx_render_pass(benchSpec, &synth_pre, chain, last_nat_res);
                    }
                    const uint64_t t1 = now_ns();
                    const CpuUsageSample c1 = sample_cpu_usage();
                    if (!last_nat_res.ok) {
                        std::fprintf(stderr, "ERROR: native %u-draw pass failed: %s\n",
                                     bench_draws, last_nat_res.error.c_str());
                        return 1;
                    }
                    if (iter >= warmup) {
                        nat_wall_ms.push_back(static_cast<double>(t1 - t0) * 1e-6);
                        nat_cpu_us.push_back((c1.user_us - c0.user_us) + (c1.sys_us - c0.sys_us));
                    }
                }
            }
        }

        const CpuUsageSample end_cpu = sample_cpu_usage();
        const uint64_t irq_after = query_garnet_irq_faults(irq_found);
        const uint64_t irq_delta = (irq_after >= irq_before) ? (irq_after - irq_before) : 0ull;

        std::printf("\n=== Interleaved A/B %u-Draw Render Pass Results (warmup=%u rounds=%u) ===\n",
                    bench_draws, warmup, rounds);
        std::printf("  system_metal : median_wall=%.3f ms  median_cpu(user+sys)=%.1f us\n",
                    median_of(sys_wall_ms), median_of(sys_cpu_us));
        std::printf("  native_gfx12 : median_wall=%.3f ms  median_cpu(user+sys)=%.1f us (%s)\n",
                    median_of(nat_wall_ms), median_of(nat_cpu_us),
                    (native_hw_ready && has_compiled_isa) ? "live-umq" : "pm4-encode-only");
        std::printf("  native_stats : chunks=%u ib_dwords=%u draws=%u "
                    "elisions=(ctx=%u sh=%u ucfg=%u) wa_bop=%u\n",
                    last_nat_res.chunks_used, last_nat_res.total_ib_dwords,
                    last_nat_res.draws_emitted, last_nat_res.ctx_reg_elisions,
                    last_nat_res.sh_reg_elisions, last_nat_res.ucfg_reg_elisions,
                    last_nat_res.wa_bop_emitted);
        std::printf("  process_rss  : peak=%.2f MB\n", end_cpu.peak_rss_mb);
        std::printf("  irq_faults   : before=%llu after=%llu delta=%llu (found=%d)\n",
                    (unsigned long long)irq_before, (unsigned long long)irq_after,
                    (unsigned long long)irq_delta, irq_found ? 1 : 0);
        std::printf("  conformance  : sys=%u/%zu pm4_oracle=%u/%zu live_pixel=%u/%zu\n",
                    cases_sys_pass, num_cases, cases_oracle_pass, num_cases,
                    cases_live_pixel_pass, num_cases);

        if (irq_delta != 0ull) {
            std::fprintf(stderr, "FAIL: Garnet IRQFaults/IRQCPErrors incremented by %llu\n",
                         (unsigned long long)irq_delta);
            return 1;
        }
        if (!pm4_encode_only && !has_compiled_isa) {
            std::fprintf(stderr,
                         "NOTE: live GFX12 pixel parity requires --vs-isa and --ps-isa "
                         "(pass --pm4-encode-only for PM4/CPU overhead only).\n");
            return 3;
        }
        return 0;
    }
}
