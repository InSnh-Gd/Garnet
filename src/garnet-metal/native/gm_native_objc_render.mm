/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_objc_render.mm - Pure-native Objective-C++
 * MTLRenderPipelineState (AIR -> NIR -> ACO GFX12 via gm_mesa_gfx_bridge.h)
 * and MTLRenderCommandEncoder (direct GFX12 PM4 via NativeGfxRunner).
 */
#import "gm_native_objc_render.h"

#include "gm_air_metadata.h"
#include "gm_air_to_nir.h"
#include "gm_bitcode_reader.h"
#include "gm_mesa_aco_bridge.h"
#include "gm_mesa_gfx_bridge.h"
#include "gm_mtlb_parser.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <vector>

namespace {

static constexpr uint64_t kStageTableAllocBytes = 8192ull;
static constexpr uint32_t kStBufVaBase = 0u;
static constexpr uint32_t kStBufLenBase = 512u;
static constexpr uint32_t kStTexBase = 1024u;
static constexpr uint32_t kStSampBase = 5120u;
static constexpr uint32_t kStVtxStrideBase = 5632u;

static NSInteger status_code(gm::native::mtl::MtlStatus st) {
    switch (st) {
    case gm::native::mtl::MtlStatus::Unsupported:
        return 1;
    case gm::native::mtl::MtlStatus::InvalidArgument:
    case gm::native::mtl::MtlStatus::OutOfBounds:
    case gm::native::mtl::MtlStatus::Overlap:
        return 5;
    default:
        return 4;
    }
}

static GmVertexFormat map_mtl_vertex_format(MTLVertexFormat fmt) {
    switch (fmt) {
    case MTLVertexFormatFloat:                  return GM_VTX_FMT_FLOAT;
    case MTLVertexFormatFloat2:                 return GM_VTX_FMT_FLOAT2;
    case MTLVertexFormatFloat3:                 return GM_VTX_FMT_FLOAT3;
    case MTLVertexFormatFloat4:                 return GM_VTX_FMT_FLOAT4;
    case MTLVertexFormatHalf2:                  return GM_VTX_FMT_HALF2;
    case MTLVertexFormatHalf4:                  return GM_VTX_FMT_HALF4;
    case MTLVertexFormatUChar4:                 return GM_VTX_FMT_UCHAR4;
    case MTLVertexFormatUChar4Normalized:       return GM_VTX_FMT_UCHAR4_NORM;
    case MTLVertexFormatChar4:                  return GM_VTX_FMT_CHAR4;
    case MTLVertexFormatChar4Normalized:        return GM_VTX_FMT_CHAR4_NORM;
    case MTLVertexFormatUShort2:                return GM_VTX_FMT_USHORT2;
    case MTLVertexFormatUShort2Normalized:      return GM_VTX_FMT_USHORT2_NORM;
    case MTLVertexFormatUShort4:                return GM_VTX_FMT_USHORT4;
    case MTLVertexFormatUShort4Normalized:      return GM_VTX_FMT_USHORT4_NORM;
    case MTLVertexFormatShort2:                 return GM_VTX_FMT_SHORT2;
    case MTLVertexFormatShort2Normalized:       return GM_VTX_FMT_SHORT2_NORM;
    case MTLVertexFormatShort4:                 return GM_VTX_FMT_SHORT4;
    case MTLVertexFormatShort4Normalized:       return GM_VTX_FMT_SHORT4_NORM;
    case MTLVertexFormatUInt:                   return GM_VTX_FMT_UINT;
    case MTLVertexFormatUInt2:                  return GM_VTX_FMT_UINT2;
    case MTLVertexFormatUInt3:                  return GM_VTX_FMT_UINT3;
    case MTLVertexFormatUInt4:                  return GM_VTX_FMT_UINT4;
    case MTLVertexFormatInt:                    return GM_VTX_FMT_INT;
    case MTLVertexFormatInt2:                   return GM_VTX_FMT_INT2;
    case MTLVertexFormatInt3:                   return GM_VTX_FMT_INT3;
    case MTLVertexFormatInt4:                   return GM_VTX_FMT_INT4;
    case MTLVertexFormatUInt1010102Normalized:  return GM_VTX_FMT_UINT1010102_NORM;
    case MTLVertexFormatInt1010102Normalized:   return GM_VTX_FMT_INT1010102_NORM;
    case MTLVertexFormatUChar4Normalized_BGRA:  return GM_VTX_FMT_BGRA8_NORM;
    default:                                    return GM_VTX_FMT_INVALID;
    }
}

static nir_shader * _Nullable lower_air_func_to_nir(GarnetNativeFunction *fn,
                                                    const struct radeon_info *rad_info,
                                                    const struct nir_shader_compiler_options *nir_opts,
                                                    gm::air::GmAirNirOutput &out,
                                                    std::string &out_error) {
    NSData *bc = [fn gmBitcodeData];
    NSString *entryName = [fn gmEntryName];
    if (!bc || bc.length == 0 || !entryName || entryName.length == 0) {
        out_error = "function missing AIR bitcode or entry name";
        return nullptr;
    }

    const uint8_t *rawBc = nullptr;
    size_t rawSize = 0u;
    if (!gm::air::unwrap_bitcode(static_cast<const uint8_t *>(bc.bytes),
                                 static_cast<size_t>(bc.length),
                                 rawBc, rawSize, out_error)) {
        return nullptr;
    }

    gm::air::AirModule mod;
    if (!gm::air::parse_air_bitcode(rawBc, rawSize, mod, out_error) ||
        !gm::air::parse_air_metadata(mod, out_error)) {
        return nullptr;
    }

    const std::string want(entryName.UTF8String);
    const std::string wantBase = gm::air::extract_itanium_base_name(want);
    const gm::air::AirEntryPointMeta *entry = nullptr;
    for (const auto &ep : mod.entries) {
        if (ep.func_name == want ||
            (!wantBase.empty() && gm::air::extract_itanium_base_name(ep.func_name) == wantBase)) {
            entry = &ep;
            break;
        }
    }
    if (!entry) {
        out_error = "AIR entry point not found: " + want;
        return nullptr;
    }

    gm::air::GmAirCompilerOptions compOpts;
    compOpts.nir_options = nir_opts;
    compOpts.max_shared_memory_bytes = GM_NATIVE_GFX12_MAX_LDS_BYTES;
    compOpts.default_wave_size = 64u;
    compOpts.simdgroup_wave_size = 32u;

    gm::air::GmAirLoweringOptions lowOpts;
    lowOpts.fs_desc_set_1 = (fn.functionType == MTLFunctionTypeFragment);

    out = gm::air::lower_air_to_nir(compOpts, mod, *entry, lowOpts);
    if (out.status != gm::air::GM_AIR_OK || !out.nir) {
        out_error = "lower_air_to_nir failed: " + out.error_detail;
        return nullptr;
    }
    return out.nir;
}

struct StageBindSlot {
    GarnetNativeBuffer *buffer = nil;
    uint64_t baseVA = 0ull;
    uint64_t effectiveVA = 0ull;
    uint64_t length = 0ull;
    bool isTransient = false;
};

struct RecordedColorTarget {
    GarnetNativeTexture *texture = nil;
    NSUInteger level = 0;
    NSUInteger slice = 0;
    MTLLoadAction loadAction = MTLLoadActionDontCare;
    MTLStoreAction storeAction = MTLStoreActionDontCare;
    MTLClearColor clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    bool enabled = false;
};

struct RecordedDraw {
    GarnetNativeRenderPipelineState *pipeline = nil;
    gm::native::NativeGfxDrawCall call;
    gm_native_gfx_viewport_t viewport = {};
    bool hasViewport = false;
    gm_native_gfx_scissor_t scissor = {};
    bool hasScissor = false;
    gm_native_gfx_raster_state_t raster = {};
    bool hasRaster = false;
    gm_native_gfx_depth_stencil_state_t depthStencil = {};
    bool hasDepthStencil = false;
    float blendConstants[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool hasBlendConstants = false;

    uint64_t vsBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t vsBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    uint64_t fsBufVAs[gm::native::mtl::kMaxBufferBindings] = {};
    uint32_t fsBufLens[gm::native::mtl::kMaxBufferBindings] = {};
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> vsTextures;
    std::vector<std::pair<uint32_t, GarnetNativeTexture *>> fsTextures;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> vsSamplers;
    std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> fsSamplers;
    std::vector<GarnetNativeBuffer *> retainedBuffers;
};

static gm_native_gfx_raster_state_t default_metal_raster_state() {
    gm_native_gfx_raster_state_t r = {};
    r.front_face = GM_NATIVE_WINDING_CCW;
    r.cull_mode = GM_NATIVE_CULL_NONE;
    r.fill_mode = GM_NATIVE_FILL_SOLID;
    r.depth_clip_mode = GM_NATIVE_DEPTH_CLIP;
    r.provoking_vertex = GM_NATIVE_PROVOKING_FIRST;
    r.y_flip = true;
    r.point_size_px = 1.0f;
    r.point_size_min_px = 1.0f;
    r.point_size_max_px = 511.0f;
    r.line_width_px = 1.0f;
    r.line_diamond_exit = true;
    return r;
}

static gm_native_gfx_depth_stencil_state_t default_depth_stencil_state() {
    gm_native_gfx_depth_stencil_state_t ds = {};
    ds.depth_compare_func = GM_NATIVE_CMP_ALWAYS;
    ds.front_stencil = {GM_NATIVE_CMP_ALWAYS, GM_NATIVE_STENCIL_KEEP,
                        GM_NATIVE_STENCIL_KEEP, GM_NATIVE_STENCIL_KEEP, 0xFFu, 0xFFu, 0u};
    ds.back_stencil = ds.front_stencil;
    ds.early_z_enable = true;
    return ds;
}

static void populate_stage_table(uint8_t *cpu,
                                 uint64_t zeroPageVA,
                                 const uint64_t bufVAs[gm::native::mtl::kMaxBufferBindings],
                                 const uint32_t bufLens[gm::native::mtl::kMaxBufferBindings],
                                 const std::vector<std::pair<uint32_t, GarnetNativeTexture *>> &textures,
                                 const std::vector<std::pair<uint32_t, GarnetNativeSamplerState *>> &samplers) {
    std::memset(cpu, 0, static_cast<size_t>(kStageTableAllocBytes));
    auto *vaTbl = reinterpret_cast<uint64_t *>(cpu + kStBufVaBase);
    auto *lenTbl = reinterpret_cast<uint32_t *>(cpu + kStBufLenBase);
    for (uint32_t i = 0u; i < 32u; ++i) {
        if (i < gm::native::mtl::kMaxBufferBindings && bufVAs[i] != 0ull) {
            vaTbl[i] = bufVAs[i];
            lenTbl[i] = bufLens[i];
        } else {
            vaTbl[i] = zeroPageVA;
            lenTbl[i] = 0u;
        }
    }
    for (const auto &kv : textures) {
        if (kv.first < gm::native::mtl::kGfx12MaxTexBindings && kv.second) {
            uint32_t desc[8] = {};
            if ([kv.second gmBuildSqImgRsrc:desc error:nil]) {
                std::memcpy(cpu + kStTexBase + static_cast<size_t>(kv.first) * 32u, desc, sizeof(desc));
            }
        }
    }
    for (const auto &kv : samplers) {
        if (kv.first < gm::native::mtl::kGfx12MaxSamplerBindings && kv.second) {
            uint32_t desc[4] = {};
            [kv.second gmCopySqImgSamp:desc];
            std::memcpy(cpu + kStSampBase + static_cast<size_t>(kv.first) * 16u, desc, sizeof(desc));
        }
    }
    (void)kStVtxStrideBase;
}

} // namespace

/* -------------------------------------------------------------------------
 * GarnetNativeRenderPipelineState
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRenderPipelineState {
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    gm_native_gfx_pipeline_state_t _gfxPso;
    gm_native_gfx_blend_state_t _blends[gm::native::mtl::kGfx12MaxColorTargets];
    BOOL _hasFragment;
    BOOL _vsUsesStageTable;
    BOOL _fsUsesStageTable;
    uint8_t _vsInlineCount;
    uint8_t _vsInlineSlots[kGmGfx12MaxVsInlineBuffers];
    uint8_t _fsInlineCount;
    uint8_t _fsInlineSlots[kGmGfx12MaxFsInlineBuffers];
    uint32_t _vsNumVgprs;
    uint32_t _fsNumVgprs;
    uint32_t _vsLdsBytes;
    uint32_t _sampleCount;
    BOOL _alphaToCoverage;
    BOOL _alphaToOne;
    BOOL _fsUsesDiscard;
    BOOL _fsWritesDepth;
}

- (nullable instancetype)initWithCore:(std::shared_ptr<gm::native::mtl::GarnetDeviceCore>)core
                               device:(GarnetDevice *)device
                           descriptor:(id)descriptor
                                error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!core || !descriptor || ![descriptor isKindOfClass:[MTLRenderPipelineDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"newRenderPipelineStateWithDescriptor requires MTLRenderPipelineDescriptor");
        }
        return nil;
    }

    MTLRenderPipelineDescriptor *rpd = static_cast<MTLRenderPipelineDescriptor *>(descriptor);
    id vsObj = rpd.vertexFunction;
    id fsObj = rpd.fragmentFunction;
    if (vsObj && ![vsObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"vertexFunction must be a GarnetNativeFunction");
        }
        return nil;
    }
    if (fsObj && ![fsObj isKindOfClass:[GarnetNativeFunction class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"fragmentFunction must be a GarnetNativeFunction");
        }
        return nil;
    }

    gm::native::mtl::RenderPipelineDescInput in;
    in.has_vertex_function = (vsObj != nil);
    in.vertex_function_type = vsObj ? static_cast<uint64_t>([static_cast<GarnetNativeFunction *>(vsObj) functionType]) : 0ull;
    in.has_fragment_function = (fsObj != nil);
    in.fragment_function_type = fsObj ? static_cast<uint64_t>([static_cast<GarnetNativeFunction *>(fsObj) functionType]) : 0ull;
    in.sample_count = static_cast<uint32_t>(rpd.sampleCount);
    in.alpha_to_coverage = rpd.isAlphaToCoverageEnabled ? true : false;
    in.alpha_to_one = rpd.isAlphaToOneEnabled ? true : false;
    in.depth_format = static_cast<uint32_t>(rpd.depthAttachmentPixelFormat);
    in.stencil_format = static_cast<uint32_t>(rpd.stencilAttachmentPixelFormat);
    in.color_count = gm::native::mtl::kGfx12MaxColorTargets;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        MTLRenderPipelineColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
        if (!ca) continue;
        in.colors[i].pixel_format = static_cast<uint32_t>(ca.pixelFormat);
        in.colors[i].blend_enable = ca.isBlendingEnabled ? true : false;
        in.colors[i].src_rgb = static_cast<uint64_t>(ca.sourceRGBBlendFactor);
        in.colors[i].dst_rgb = static_cast<uint64_t>(ca.destinationRGBBlendFactor);
        in.colors[i].op_rgb = static_cast<uint64_t>(ca.rgbBlendOperation);
        in.colors[i].src_alpha = static_cast<uint64_t>(ca.sourceAlphaBlendFactor);
        in.colors[i].dst_alpha = static_cast<uint64_t>(ca.destinationAlphaBlendFactor);
        in.colors[i].op_alpha = static_cast<uint64_t>(ca.alphaBlendOperation);
        in.colors[i].write_mask = static_cast<uint8_t>(ca.writeMask);
    }

    std::string err;
    const auto vst = gm::native::mtl::validate_render_pipeline_desc(in, _blends, err);
    if (vst != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(vst), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    /* Obtain live radeon_info from compute runner and initialize NativeGfxRunner lazily. */
    const struct radeon_info *radInfo = nullptr;
    {
        std::lock_guard<std::mutex> runLock(core->runnerMutex);
        if (!core->runner || !core->runner->is_initialized()) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(2, @"device runner not initialized");
            }
            return nil;
        }
        radInfo = core->runner->radeon_info();
    }
    if (!radInfo) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(2, @"radeon_info unavailable");
        }
        return nil;
    }

    struct nir_shader_compiler_options nirOpts = {};
    ac_nir_set_options(&radInfo->compiler_info, false, &nirOpts);

    gm::air::GmAirNirOutput vsNirOut, fsNirOut;
    nir_shader *vsNir = lower_air_func_to_nir(
        static_cast<GarnetNativeFunction *>(vsObj), radInfo, &nirOpts, vsNirOut, err);
    if (!vsNir) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"VS AIR->NIR failed: %s", err.c_str()]);
        }
        return nil;
    }

    nir_shader *fsNir = nullptr;
    if (fsObj) {
        fsNir = lower_air_func_to_nir(
            static_cast<GarnetNativeFunction *>(fsObj), radInfo, &nirOpts, fsNirOut, err);
        if (!fsNir) {
            ralloc_free(vsNir);
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    3, [NSString stringWithFormat:@"FS AIR->NIR failed: %s", err.c_str()]);
            }
            return nil;
        }
    }

    GmGfxCompileOptions copts;
    copts.family = radInfo->family;
    copts.raster_sample_count = in.sample_count;
    copts.alpha_to_coverage = in.alpha_to_coverage;
    copts.alpha_to_one = in.alpha_to_one;
    copts.flip_y_in_vs = false; /* Viewport handles Metal Y-flip */
    copts.enable_inline_buffer_sgprs = true;
    copts.record_asm = false;
    copts.record_ir = false;
    copts.vs_requires_simdgroup_32 = vsNirOut.meta.requires_simdgroup_32;
    copts.fs_requires_simdgroup_32 = fsObj ? fsNirOut.meta.requires_simdgroup_32 : false;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        copts.color_formats[i] = static_cast<GmColorAttachmentFormat>(
            gm::native::mtl::mtl_format_to_color_attachment_fmt(in.colors[i].pixel_format));
        copts.color_write_masks[i] = in.colors[i].write_mask & 0xFu;
    }

    if (rpd.vertexDescriptor) {
        MTLVertexDescriptor *vd = rpd.vertexDescriptor;
        const uint32_t maxLayouts = std::min<uint32_t>(kGmGfx12MaxVertexBuffers, 31u);
        for (uint32_t i = 0u; i < maxLayouts; ++i) {
            MTLVertexBufferLayoutDescriptor *ld = vd.layouts[i];
            if (!ld || ld.stride == 0) continue;
            copts.vertex_descriptor.layouts[i].stride = static_cast<uint32_t>(ld.stride);
            copts.vertex_descriptor.layouts[i].step_rate = static_cast<uint32_t>(ld.stepRate);
            switch (ld.stepFunction) {
            case MTLVertexStepFunctionConstant:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_CONSTANT;
                break;
            case MTLVertexStepFunctionPerInstance:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_INSTANCE;
                break;
            default:
                copts.vertex_descriptor.layouts[i].step_function = GM_VERTEX_STEP_PER_VERTEX;
                break;
            }
        }
        const uint32_t maxAttribs = std::min<uint32_t>(kGmGfx12MaxVertexAttribs, 31u);
        for (uint32_t i = 0u; i < maxAttribs; ++i) {
            MTLVertexAttributeDescriptor *ad = vd.attributes[i];
            if (!ad || ad.format == MTLVertexFormatInvalid) continue;
            const GmVertexFormat gvf = map_mtl_vertex_format(ad.format);
            if (gvf == GM_VTX_FMT_INVALID) {
                ralloc_free(vsNir);
                if (fsNir) ralloc_free(fsNir);
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        1, @"UNSUPPORTED: MTLVertexFormat in vertexDescriptor");
                }
                return nil;
            }
            GmVertexAttribute attr;
            attr.attribute_index = i;
            attr.buffer_index = static_cast<uint32_t>(ad.bufferIndex);
            attr.offset = static_cast<uint32_t>(ad.offset);
            attr.format = gvf;
            copts.vertex_descriptor.attributes.push_back(attr);
        }
    }

    GmGfxCompiledPipeline compiled = gm_mesa_compile_graphics_gfx12(vsNir, fsNir, radInfo, copts);
    ralloc_free(vsNir);
    if (fsNir) {
        ralloc_free(fsNir);
    }
    if (!compiled.ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                3, [NSString stringWithFormat:@"GFX12 graphics compile failed: %s",
                                              compiled.error.c_str()]);
        }
        return nil;
    }

    /* Lazily init NativeGfxRunner and upload VS/FS ISA to executable VRAM heap. */
    uint64_t vsCodeVA = 0ull;
    uint64_t fsCodeVA = 0ull;
    {
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    2, [NSString stringWithFormat:@"NativeGfxRunner::init failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (!core->gfxRunner->upload_shader_isa(
                compiled.vs.code.data(), compiled.vs.code.size(), vsCodeVA, err)) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    4, [NSString stringWithFormat:@"VS ISA upload failed: %s", err.c_str()]);
            }
            return nil;
        }
        if (fsObj && compiled.fs.ok && !compiled.fs.code.empty()) {
            if (!core->gfxRunner->upload_shader_isa(
                    compiled.fs.code.data(), compiled.fs.code.size(), fsCodeVA, err)) {
                if (error) {
                    *error = gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"FS ISA upload failed: %s", err.c_str()]);
                }
                return nil;
            }
        }
    }

    gm::native::mtl::Gfx12StageRsrcInput vsRin;
    vsRin.num_vgprs = std::max<uint32_t>(compiled.vs.config.num_vgprs, 1u);
    vsRin.num_sgprs = compiled.vs.config.num_sgprs;
    vsRin.num_user_sgprs = compiled.vs.num_user_sgprs;
    vsRin.float_mode = compiled.vs.config.float_mode;
    vsRin.wave_size = compiled.vs.wave_size ? compiled.vs.wave_size : 64u;
    vsRin.lds_bytes = compiled.vs.config.lds_size;
    vsRin.scratch_bytes_per_wave = compiled.vs.config.scratch_bytes_per_wave;
    vsRin.is_pixel_shader = false;
    vsRin.has_attr_ring = (compiled.io_link.vs_out_count > 0u);
    vsRin.gs_vgpr_comp_cnt = 1u;
    vsRin.es_vgpr_comp_cnt = 1u;
    gm::native::mtl::Gfx12StageRsrcRegs vsRegs;
    gm::native::mtl::encode_gfx12_stage_rsrc(vsRin, vsRegs);

    gm::native::mtl::Gfx12StageRsrcRegs fsRegs = {};
    if (fsCodeVA != 0ull) {
        gm::native::mtl::Gfx12StageRsrcInput fsRin;
        fsRin.num_vgprs = std::max<uint32_t>(compiled.fs.config.num_vgprs, 1u);
        fsRin.num_sgprs = compiled.fs.config.num_sgprs;
        fsRin.num_user_sgprs = compiled.fs.num_user_sgprs;
        fsRin.float_mode = compiled.fs.config.float_mode;
        fsRin.wave_size = compiled.fs.wave_size ? compiled.fs.wave_size : 64u;
        fsRin.scratch_bytes_per_wave = compiled.fs.config.scratch_bytes_per_wave;
        fsRin.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
        fsRin.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
        fsRin.is_pixel_shader = true;
        fsRin.load_provoking_vtx = compiled.io_link.fs_uses_load_provoking_vtx;
        gm::native::mtl::encode_gfx12_stage_rsrc(fsRin, fsRegs);
    }

    _gfxPso = {};
    _gfxPso.gs_code_va = vsCodeVA;
    _gfxPso.gs_rsrc1 = vsRegs.rsrc1;
    _gfxPso.gs_rsrc2 = vsRegs.rsrc2;
    _gfxPso.gs_rsrc3 = vsRegs.rsrc3;
    _gfxPso.gs_rsrc4 = vsRegs.rsrc4;
    _gfxPso.gs_wave32 = (vsRin.wave_size == 32u);

    _gfxPso.ps_code_va = fsCodeVA;
    _gfxPso.ps_rsrc1 = fsRegs.rsrc1;
    _gfxPso.ps_rsrc2 = fsRegs.rsrc2;
    _gfxPso.ps_rsrc3 = fsRegs.rsrc3;
    _gfxPso.ps_rsrc4 = fsRegs.rsrc4;
    _gfxPso.ps_wave32 = (compiled.fs.wave_size == 32u);

    _gfxPso.spi_gs_out_config_ps = compiled.io_link.spi_vs_out_config;
    _gfxPso.spi_shader_idx_format = 1u; /* IDX0 = 1COMP (GFX12 NGG) */
    _gfxPso.spi_shader_pos_format = compiled.io_link.spi_shader_pos_format ? compiled.io_link.spi_shader_pos_format : 4u;
    _gfxPso.spi_shader_z_format = compiled.io_link.spi_shader_z_format;
    _gfxPso.spi_shader_col_format = compiled.io_link.spi_shader_col_format;
    _gfxPso.spi_ps_input_ena = compiled.io_link.spi_ps_input_ena;
    _gfxPso.spi_ps_input_addr = compiled.io_link.spi_ps_input_addr;
    _gfxPso.spi_ps_in_control = compiled.io_link.spi_ps_in_control;
    _gfxPso.num_ps_inputs = std::min<uint32_t>(compiled.io_link.num_ps_inputs, 32u);
    for (uint32_t i = 0u; i < _gfxPso.num_ps_inputs; ++i) {
        _gfxPso.spi_ps_input_cntl[i] = compiled.io_link.ps_input_map[i];
    }
    _gfxPso.vgt_gs_instance_cnt = (1u << 2u);
    _gfxPso.vgt_primitiveid_en = compiled.io_link.vs_exports_prim_id ? 1u : 0u;
    const uint32_t nggWg = compiled.io_link.ngg_max_workgroup_size ? compiled.io_link.ngg_max_workgroup_size : 128u;
    _gfxPso.ge_cntl = (nggWg & 0x1FFu) | (256u << 9u);
    _gfxPso.ge_ngg_subgrp_cntl = 1u;
    _gfxPso.ge_max_output_per_subgroup = 256u;

    _hasFragment = (fsCodeVA != 0ull);
    _vsUsesStageTable = compiled.vs.uses_stage_table ? YES : NO;
    _fsUsesStageTable = compiled.fs.uses_stage_table ? YES : NO;
    _vsInlineCount = compiled.vs.num_inline_buffers;
    for (uint8_t i = 0; i < kGmGfx12MaxVsInlineBuffers; ++i) {
        _vsInlineSlots[i] = compiled.vs.inline_buffer_slots[i];
    }
    _fsInlineCount = compiled.fs.num_inline_buffers;
    for (uint8_t i = 0; i < kGmGfx12MaxFsInlineBuffers; ++i) {
        _fsInlineSlots[i] = compiled.fs.inline_buffer_slots[i];
    }
    _vsNumVgprs = vsRin.num_vgprs;
    _fsNumVgprs = fsCodeVA ? std::max<uint32_t>(compiled.fs.config.num_vgprs, 1u) : 0u;
    _vsLdsBytes = vsRin.lds_bytes;
    _sampleCount = in.sample_count;
    _alphaToCoverage = in.alpha_to_coverage ? YES : NO;
    _alphaToOne = in.alpha_to_one ? YES : NO;
    _fsUsesDiscard = compiled.io_link.fs_uses_discard ? YES : NO;
    _fsWritesDepth = compiled.io_link.fs_writes_depth ? YES : NO;

    _core = std::move(core);
    _device = device;
    _label = [rpd.label copy];
    return self;
}

- (NSUInteger)maxTotalThreadsPerThreadgroup { return 128; }
- (NSUInteger)threadExecutionWidth { return _gfxPso.ps_wave32 ? 32 : 64; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (const gm_native_gfx_pipeline_state_t &)gmGfxPipelineState { return _gfxPso; }
- (const gm_native_gfx_blend_state_t &)gmBlendForAttachment:(NSUInteger)index {
    static const gm_native_gfx_blend_state_t kDefault = {false, 1, 0, 0, 1, 0, 0, 0xFu};
    return (index < gm::native::mtl::kGfx12MaxColorTargets) ? _blends[index] : kDefault;
}
- (BOOL)gmHasFragmentStage { return _hasFragment; }
- (BOOL)gmVsUsesStageTable { return _vsUsesStageTable; }
- (BOOL)gmFsUsesStageTable { return _fsUsesStageTable; }
- (uint8_t)gmVsInlineCount { return _vsInlineCount; }
- (uint8_t)gmVsInlineSlot:(uint8_t)i { return (i < kGmGfx12MaxVsInlineBuffers) ? _vsInlineSlots[i] : 0xFFu; }
- (uint8_t)gmFsInlineCount { return _fsInlineCount; }
- (uint8_t)gmFsInlineSlot:(uint8_t)i { return (i < kGmGfx12MaxFsInlineBuffers) ? _fsInlineSlots[i] : 0xFFu; }
- (uint32_t)gmVsNumVgprs { return _vsNumVgprs; }
- (uint32_t)gmFsNumVgprs { return _fsNumVgprs; }
- (uint32_t)gmVsLdsBytes { return _vsLdsBytes; }
- (uint32_t)gmSampleCount { return _sampleCount; }
- (BOOL)gmAlphaToCoverage { return _alphaToCoverage; }
- (BOOL)gmAlphaToOne { return _alphaToOne; }
- (BOOL)gmFsUsesDiscard { return _fsUsesDiscard; }
- (BOOL)gmFsWritesDepth { return _fsWritesDepth; }

@end

/* -------------------------------------------------------------------------
 * GarnetNativeRenderCommandEncoder
 * ------------------------------------------------------------------------- */

@implementation GarnetNativeRenderCommandEncoder {
    GarnetNativeCommandBuffer *_cmdBuf;
    std::shared_ptr<gm::native::mtl::GarnetDeviceCore> _core;
    uint32_t _targetW;
    uint32_t _targetH;
    uint32_t _targetSamples;
    std::array<RecordedColorTarget, gm::native::mtl::kGfx12MaxColorTargets> _colors;
    GarnetNativeTexture *_depthTex;
    MTLLoadAction _depthLoad;
    MTLStoreAction _depthStore;
    double _clearDepth;
    uint32_t _clearStencil;

    GarnetNativeRenderPipelineState *_pipeline;
    gm_native_gfx_viewport_t _viewport;
    gm_native_gfx_scissor_t _scissor;
    gm_native_gfx_raster_state_t _raster;
    gm_native_gfx_depth_stencil_state_t _depthStencil;
    float _blendConst[4];
    bool _hasBlendConst;

    StageBindSlot _vsBuffers[gm::native::mtl::kMaxBufferBindings];
    StageBindSlot _fsBuffers[gm::native::mtl::kMaxBufferBindings];
    GarnetNativeTexture *_vsTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeTexture *_fsTextures[gm::native::mtl::kGfx12MaxTexBindings];
    GarnetNativeSamplerState *_vsSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];
    GarnetNativeSamplerState *_fsSamplers[gm::native::mtl::kGfx12MaxSamplerBindings];

    std::vector<RecordedDraw> _draws;
    BOOL _ended;
}

- (nullable instancetype)initWithCommandBuffer:(GarnetNativeCommandBuffer *)cmdBuf
                                        device:(GarnetDevice *)device
                                    descriptor:(id)descriptor
                                         error:(NSError * _Nullable * _Nullable)error {
    self = [super init];
    if (!self) {
        return nil;
    }
    if (!cmdBuf || !descriptor || ![descriptor isKindOfClass:[MTLRenderPassDescriptor class]]) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                5, @"renderCommandEncoderWithDescriptor requires MTLRenderPassDescriptor");
        }
        return nil;
    }

    MTLRenderPassDescriptor *rpd = static_cast<MTLRenderPassDescriptor *>(descriptor);
    gm::native::mtl::RenderPassTargetCheck check;
    check.color_count = gm::native::mtl::kGfx12MaxColorTargets;

    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
        MTLRenderPassColorAttachmentDescriptor *ca = rpd.colorAttachments[i];
        if (!ca || !ca.texture) continue;
        if (![ca.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"colorAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *tex = static_cast<GarnetNativeTexture *>(ca.texture);
        _colors[i].texture = tex;
        _colors[i].level = ca.level;
        _colors[i].slice = ca.slice;
        _colors[i].loadAction = ca.loadAction;
        _colors[i].storeAction = ca.storeAction;
        _colors[i].clearColor = ca.clearColor;
        _colors[i].enabled = true;

        check.color_enabled[i] = true;
        check.color_w[i] = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.width >> ca.level));
        check.color_h[i] = static_cast<uint32_t>(std::max<NSUInteger>(1, tex.height >> ca.level));
        check.color_samples[i] = static_cast<uint32_t>(tex.sampleCount);
        check.color_load_action[i] = static_cast<uint64_t>(ca.loadAction);
        check.color_store_action[i] = static_cast<uint64_t>(ca.storeAction);
    }

    if (rpd.depthAttachment && rpd.depthAttachment.texture) {
        if (![rpd.depthAttachment.texture isKindOfClass:[GarnetNativeTexture class]]) {
            if (error) {
                *error = gm::native::mtl::make_native_objc_error(
                    5, @"depthAttachment texture must be a GarnetNativeTexture");
            }
            return nil;
        }
        GarnetNativeTexture *dt = static_cast<GarnetNativeTexture *>(rpd.depthAttachment.texture);
        _depthTex = dt;
        _depthLoad = rpd.depthAttachment.loadAction;
        _depthStore = rpd.depthAttachment.storeAction;
        _clearDepth = rpd.depthAttachment.clearDepth;
        check.has_depth = true;
        check.depth_w = static_cast<uint32_t>(dt.width);
        check.depth_h = static_cast<uint32_t>(dt.height);
        check.depth_samples = static_cast<uint32_t>(dt.sampleCount);
    }
    if (rpd.stencilAttachment) {
        _clearStencil = rpd.stencilAttachment.clearStencil;
    }

    std::string err;
    const auto st = gm::native::mtl::validate_render_pass_targets(
        check, _targetW, _targetH, _targetSamples, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        if (error) {
            *error = gm::native::mtl::make_native_objc_error(
                status_code(st), [NSString stringWithUTF8String:err.c_str()]);
        }
        return nil;
    }

    _cmdBuf = cmdBuf;
    _core = [cmdBuf gmCore];
    _device = device;
    _viewport = {0.0f, 0.0f, static_cast<float>(_targetW), static_cast<float>(_targetH), 0.0f, 1.0f, true};
    _scissor = {0u, 0u, _targetW, _targetH};
    _raster = default_metal_raster_state();
    _depthStencil = default_depth_stencil_state();
    _hasBlendConst = false;
    _ended = NO;
    return self;
}

- (void)setRenderPipelineState:(id)pipelineState {
    if (_ended) return;
    if (!pipelineState || ![pipelineState isKindOfClass:[GarnetNativeRenderPipelineState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setRenderPipelineState requires GarnetNativeRenderPipelineState")];
        return;
    }
    _pipeline = static_cast<GarnetNativeRenderPipelineState *>(pipelineState);
}

- (void)setViewport:(MTLViewport)viewport {
    if (_ended) return;
    gm::native::mtl::ViewportInput in{
        viewport.originX, viewport.originY, viewport.width, viewport.height,
        viewport.znear, viewport.zfar
    };
    gm_native_gfx_viewport_t vp;
    std::string err;
    const auto st = gm::native::mtl::validate_viewport(in, true, vp, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _viewport = vp;
}

- (void)setViewports:(const MTLViewport *)viewports count:(NSUInteger)count {
    if (_ended || !viewports || count == 0) return;
    [self setViewport:viewports[0]];
}

- (void)setScissorRect:(MTLScissorRect)rect {
    if (_ended) return;
    gm_native_gfx_scissor_t sc;
    std::string err;
    const auto st = gm::native::mtl::validate_scissor_rect(
        rect.x, rect.y, rect.width, rect.height, _targetW, _targetH, sc, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    _scissor = sc;
}

- (void)setScissorRects:(const MTLScissorRect *)rects count:(NSUInteger)count {
    if (_ended || !rects || count == 0) return;
    [self setScissorRect:rects[0]];
}

- (void)setCullMode:(MTLCullMode)cullMode {
    if (_ended) return;
    _raster.cull_mode = static_cast<gm_native_cull_mode_t>(cullMode);
}

- (void)setFrontFacingWinding:(MTLWinding)frontFacingWinding {
    if (_ended) return;
    _raster.front_face = static_cast<gm_native_winding_t>(frontFacingWinding);
}

- (void)setTriangleFillMode:(MTLTriangleFillMode)fillMode {
    if (_ended) return;
    _raster.fill_mode = static_cast<gm_native_fill_mode_t>(fillMode);
}

- (void)setDepthClipMode:(MTLDepthClipMode)depthClipMode {
    if (_ended) return;
    _raster.depth_clip_mode = static_cast<gm_native_depth_clip_mode_t>(depthClipMode);
}

- (void)setDepthStencilState:(nullable id)depthStencilState {
    if (_ended) return;
    if (!depthStencilState) {
        _depthStencil = default_depth_stencil_state();
        return;
    }
    if (![depthStencilState isKindOfClass:[GarnetNativeDepthStencilState class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setDepthStencilState requires GarnetNativeDepthStencilState")];
        return;
    }
    _depthStencil = [static_cast<GarnetNativeDepthStencilState *>(depthStencilState) gmState];
}

- (void)setStencilReferenceValue:(uint32_t)referenceValue {
    [self setStencilFrontReferenceValue:referenceValue backReferenceValue:referenceValue];
}

- (void)setStencilFrontReferenceValue:(uint32_t)frontReferenceValue
                   backReferenceValue:(uint32_t)backReferenceValue {
    if (_ended) return;
    _depthStencil.front_stencil.ref_value = static_cast<uint8_t>(frontReferenceValue & 0xFFu);
    _depthStencil.back_stencil.ref_value = static_cast<uint8_t>(backReferenceValue & 0xFFu);
}

- (void)setBlendColorRed:(float)red green:(float)green blue:(float)blue alpha:(float)alpha {
    if (_ended) return;
    _blendConst[0] = red;
    _blendConst[1] = green;
    _blendConst[2] = blue;
    _blendConst[3] = alpha;
    _hasBlendConst = true;
}

- (void)gmSetStageBuffer:(StageBindSlot *)table
                  buffer:(nullable id)buffer
                  offset:(NSUInteger)offset
                   index:(NSUInteger)index {
    if (_ended) return;
    if (buffer && ![buffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"setBuffer requires GarnetNativeBuffer or nil")];
        return;
    }
    GarnetNativeBuffer *gbuf = static_cast<GarnetNativeBuffer *>(buffer);
    uint64_t effVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_buffer_binding(
        static_cast<uint32_t>(index), gbuf == nil,
        gbuf ? [gbuf gmBaseGpuVA] : 0ull,
        gbuf ? static_cast<uint64_t>(gbuf.length) : 0ull,
        static_cast<uint64_t>(offset), effVA, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    table[index].buffer = gbuf;
    table[index].baseVA = gbuf ? [gbuf gmBaseGpuVA] : 0ull;
    table[index].effectiveVA = effVA;
    table[index].length = gbuf ? (static_cast<uint64_t>(gbuf.length) - offset) : 0ull;
    table[index].isTransient = false;
}

- (void)gmSetStageBytes:(StageBindSlot *)table
                  bytes:(const void *)bytes
                 length:(NSUInteger)length
                  index:(NSUInteger)index {
    if (_ended) return;
    std::string err;
    const auto st = gm::native::mtl::validate_set_bytes(
        static_cast<uint32_t>(index), bytes != nullptr, static_cast<uint64_t>(length), err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    uint64_t va = 0ull;
    NSError *allocErr = nil;
    if (![_cmdBuf gmAllocateTransientBytes:bytes length:length outGpuVA:va error:&allocErr]) {
        [_cmdBuf gmRecordEncodeError:allocErr ?: gm::native::mtl::make_native_objc_error(
            4, @"render setBytes transient alloc failed")];
        return;
    }
    table[index].buffer = nil;
    table[index].baseVA = va;
    table[index].effectiveVA = va;
    table[index].length = length;
    table[index].isTransient = true;
}

- (void)setVertexBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_vsBuffers buffer:buffer offset:offset index:index];
}
- (void)setVertexBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < gm::native::mtl::kMaxBufferBindings && _vsBuffers[index].buffer) {
        [self setVertexBuffer:_vsBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setVertexBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_vsBuffers bytes:bytes length:length index:index];
}
- (void)setVertexTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended || index >= gm::native::mtl::kGfx12MaxTexBindings) return;
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) return;
    _vsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setVertexSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended || index >= gm::native::mtl::kGfx12MaxSamplerBindings) return;
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) return;
    _vsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)setFragmentBuffer:(nullable id)buffer offset:(NSUInteger)offset atIndex:(NSUInteger)index {
    [self gmSetStageBuffer:_fsBuffers buffer:buffer offset:offset index:index];
}
- (void)setFragmentBufferOffset:(NSUInteger)offset atIndex:(NSUInteger)index {
    if (index < gm::native::mtl::kMaxBufferBindings && _fsBuffers[index].buffer) {
        [self setFragmentBuffer:_fsBuffers[index].buffer offset:offset atIndex:index];
    }
}
- (void)setFragmentBytes:(const void *)bytes length:(NSUInteger)length atIndex:(NSUInteger)index {
    [self gmSetStageBytes:_fsBuffers bytes:bytes length:length index:index];
}
- (void)setFragmentTexture:(nullable id)texture atIndex:(NSUInteger)index {
    if (_ended || index >= gm::native::mtl::kGfx12MaxTexBindings) return;
    if (texture && ![texture isKindOfClass:[GarnetNativeTexture class]]) return;
    _fsTextures[index] = static_cast<GarnetNativeTexture *>(texture);
}
- (void)setFragmentSamplerState:(nullable id)sampler atIndex:(NSUInteger)index {
    if (_ended || index >= gm::native::mtl::kGfx12MaxSamplerBindings) return;
    if (sampler && ![sampler isKindOfClass:[GarnetNativeSamplerState class]]) return;
    _fsSamplers[index] = static_cast<GarnetNativeSamplerState *>(sampler);
}

- (void)gmSnapshotDraw:(RecordedDraw &)d {
    d.pipeline = _pipeline;
    d.viewport = _viewport;
    d.hasViewport = true;
    d.scissor = _scissor;
    d.hasScissor = true;
    d.raster = _raster;
    d.hasRaster = true;
    d.depthStencil = _depthStencil;
    d.depthStencil.ps_uses_discard = [_pipeline gmFsUsesDiscard] ? true : false;
    d.depthStencil.ps_exports_depth = [_pipeline gmFsWritesDepth] ? true : false;
    d.depthStencil.alpha_to_coverage = [_pipeline gmAlphaToCoverage] ? true : false;
    d.depthStencil.alpha_to_one = [_pipeline gmAlphaToOne] ? true : false;
    d.hasDepthStencil = true;
    if (_hasBlendConst) {
        std::memcpy(d.blendConstants, _blendConst, sizeof(_blendConst));
        d.hasBlendConstants = true;
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kMaxBufferBindings; ++i) {
        d.vsBufVAs[i] = _vsBuffers[i].effectiveVA;
        d.vsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_vsBuffers[i].length, UINT32_MAX));
        if (_vsBuffers[i].buffer) d.retainedBuffers.push_back(_vsBuffers[i].buffer);
        d.fsBufVAs[i] = _fsBuffers[i].effectiveVA;
        d.fsBufLens[i] = static_cast<uint32_t>(std::min<uint64_t>(_fsBuffers[i].length, UINT32_MAX));
        if (_fsBuffers[i].buffer) d.retainedBuffers.push_back(_fsBuffers[i].buffer);
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxTexBindings; ++i) {
        if (_vsTextures[i]) d.vsTextures.emplace_back(i, _vsTextures[i]);
        if (_fsTextures[i]) d.fsTextures.emplace_back(i, _fsTextures[i]);
    }
    for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxSamplerBindings; ++i) {
        if (_vsSamplers[i]) d.vsSamplers.emplace_back(i, _vsSamplers[i]);
        if (_fsSamplers[i]) d.fsSamplers.emplace_back(i, _fsSamplers[i]);
    }
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:1
            baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount {
    [self drawPrimitives:primitiveType
             vertexStart:vertexStart
             vertexCount:vertexCount
           instanceCount:instanceCount
            baseInstance:0];
}

- (void)drawPrimitives:(MTLPrimitiveType)primitiveType
           vertexStart:(NSUInteger)vertexStart
           vertexCount:(NSUInteger)vertexCount
         instanceCount:(NSUInteger)instanceCount
          baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawPrimitives called without render pipeline state")];
        return;
    }
    uint32_t primGfx12 = 0u;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_auto(
        static_cast<uint64_t>(primitiveType), vertexStart, vertexCount,
        instanceCount, baseInstance, primGfx12, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (vertexCount == 0 || instanceCount == 0) return;

    RecordedDraw d;
    d.call.kind = gm::native::NativeGfxDrawKind::Auto;
    d.call.prim_type = primGfx12;
    d.call.vertex_count = static_cast<uint32_t>(vertexCount);
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(vertexStart);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    [self gmSnapshotDraw:d];
    _draws.push_back(std::move(d));
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:1
                     baseVertex:0
                   baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount {
    [self drawIndexedPrimitives:primitiveType
                     indexCount:indexCount
                      indexType:indexType
                    indexBuffer:indexBuffer
              indexBufferOffset:indexBufferOffset
                  instanceCount:instanceCount
                     baseVertex:0
                   baseInstance:0];
}

- (void)drawIndexedPrimitives:(MTLPrimitiveType)primitiveType
                   indexCount:(NSUInteger)indexCount
                    indexType:(MTLIndexType)indexType
                  indexBuffer:(id)indexBuffer
            indexBufferOffset:(NSUInteger)indexBufferOffset
                instanceCount:(NSUInteger)instanceCount
                   baseVertex:(NSInteger)baseVertex
                 baseInstance:(NSUInteger)baseInstance {
    if (_ended) return;
    if (!_pipeline) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            4, @"drawIndexedPrimitives called without render pipeline state")];
        return;
    }
    if (!indexBuffer || ![indexBuffer isKindOfClass:[GarnetNativeBuffer class]]) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            5, @"drawIndexedPrimitives requires valid GarnetNativeBuffer indexBuffer")];
        return;
    }
    GarnetNativeBuffer *ib = static_cast<GarnetNativeBuffer *>(indexBuffer);
    uint32_t primGfx12 = 0u, idxGfx12 = 0u, maxIdx = 0u;
    uint64_t effIdxVA = 0ull;
    std::string err;
    const auto st = gm::native::mtl::validate_draw_indexed(
        static_cast<uint64_t>(primitiveType), indexCount, static_cast<uint64_t>(indexType),
        [ib gmBaseGpuVA], static_cast<uint64_t>(ib.length), indexBufferOffset, instanceCount,
        primGfx12, idxGfx12, effIdxVA, maxIdx, err);
    if (st != gm::native::mtl::MtlStatus::Ok) {
        [_cmdBuf gmRecordEncodeError:gm::native::mtl::make_native_objc_error(
            status_code(st), [NSString stringWithUTF8String:err.c_str()])];
        return;
    }
    if (indexCount == 0 || instanceCount == 0) return;

    RecordedDraw d;
    d.call.kind = gm::native::NativeGfxDrawKind::Indexed;
    d.call.prim_type = primGfx12;
    d.call.index_count = static_cast<uint32_t>(indexCount);
    d.call.index_type = idxGfx12;
    d.call.index_va = effIdxVA;
    d.call.max_index_count = maxIdx;
    d.call.instance_count = static_cast<uint32_t>(instanceCount);
    d.call.base_vertex = static_cast<int32_t>(baseVertex);
    d.call.base_instance = static_cast<uint32_t>(baseInstance);
    d.retainedBuffers.push_back(ib);
    [self gmSnapshotDraw:d];
    _draws.push_back(std::move(d));
}

- (void)endEncoding {
    if (_ended) return;
    _ended = YES;

    auto core = _core;
    auto colors = _colors;
    auto depthTex = _depthTex;
    const uint32_t targetW = _targetW;
    const uint32_t targetH = _targetH;
    const uint32_t targetSamples = _targetSamples;
    auto draws = std::move(_draws);

    [_cmdBuf gmAppendExternalBatch:^NSError * _Nullable {
        /* 1. Perform CPU clears for linear targets with MTLLoadActionClear. */
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            const auto &ct = colors[i];
            if (!ct.enabled || !ct.texture) continue;
            if (ct.loadAction == MTLLoadActionClear) {
                void *cpu = [ct.texture gmCpuPointer];
                if (!cpu || ![ct.texture gmIsLinear]) {
                    return gm::native::mtl::make_native_objc_error(
                        1, @"UNSUPPORTED: MTLLoadActionClear on Private tiled render target requires clear meta shader");
                }
                const auto &ll = [ct.texture gmLinearLayout];
                if (ct.level >= ll.mips.size()) {
                    return gm::native::mtl::make_native_objc_error(5, @"color attachment mip level out of bounds");
                }
                uint8_t px[16] = {};
                uint32_t bpe = 0u;
                if (!gm::native::mtl::encode_clear_color_pixel(
                        static_cast<uint32_t>(ct.texture.pixelFormat),
                        ct.clearColor.red, ct.clearColor.green,
                        ct.clearColor.blue, ct.clearColor.alpha, px, bpe)) {
                    return gm::native::mtl::make_native_objc_error(
                        1, @"UNSUPPORTED: clear color pixel format encoding");
                }
                gm::native::mtl::clear_linear_surface_cpu(
                    cpu, ll.mips[ct.level], static_cast<uint32_t>(ct.slice),
                    ll.slice_stride_bytes, px, bpe);
            }
        }
        __atomic_thread_fence(__ATOMIC_RELEASE);

        /* 2. If there are no draw calls, sync IOSurface outputs and finish cleanly. */
        if (draws.empty()) {
            for (const auto &ct : colors) {
                if (ct.enabled && ct.texture && [ct.texture gmHasIoSurface]) {
                    [ct.texture gmSyncToIoSurfaceWithError:nil];
                }
            }
            return nil;
        }

        /* 3. Ensure NativeGfxRunner is live and execute the GFX12 render pass. */
        std::lock_guard<std::mutex> gfxLock(core->gfxMutex);
        std::string err;
        if (!gm::native::mtl::ensure_gfx_runner(*core, err)) {
            return gm::native::mtl::make_native_objc_error(
                2, [NSString stringWithFormat:@"NativeGfxRunner init failed: %s", err.c_str()]);
        }

        gm::native::NativeGfxRenderPassSpec spec;
        spec.screen_scissor = {0u, 0u, targetW, targetH};
        spec.initial_viewport = {0.0f, 0.0f, static_cast<float>(targetW), static_cast<float>(targetH), 0.0f, 1.0f, true};
        spec.initial_scissor = {0u, 0u, targetW, targetH};
        spec.initial_raster = default_metal_raster_state();
        spec.initial_depth_stencil = default_depth_stencil_state();
        spec.emit_preamble = true;
        spec.emit_host_end_barrier = true;

        GarnetNativeRenderPipelineState *firstPso = draws[0].pipeline;
        if (![firstPso gmHasFragmentStage]) {
            return gm::native::mtl::make_native_objc_error(
                1, @"UNSUPPORTED: depth-only render pass without fragment shader");
        }
        spec.initial_pipeline = [firstPso gmGfxPipelineState];

        spec.color_targets.resize(gm::native::mtl::kGfx12MaxColorTargets);
        for (uint32_t i = 0u; i < gm::native::mtl::kGfx12MaxColorTargets; ++i) {
            const auto &ct = colors[i];
            if (!ct.enabled || !ct.texture) continue;
            auto &rt = spec.color_targets[i];
            rt.enabled = true;
            rt.gpu_va = [ct.texture gmBaseGpuVA];
            rt.format = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(ct.texture.pixelFormat));
            rt.width = targetW;
            rt.height = targetH;
            rt.depth = 1u;
            rt.mip_level = static_cast<uint32_t>(ct.level);
            rt.max_mip = static_cast<uint32_t>(ct.texture.mipmapLevelCount > 0 ? ct.texture.mipmapLevelCount - 1 : 0);
            rt.slice_start = static_cast<uint32_t>(ct.slice);
            rt.slice_max = static_cast<uint32_t>(ct.slice);
            rt.sample_count = targetSamples;
            rt.swizzle_mode = [ct.texture gmIsLinear] ? 0u : 3u;
            rt.dcc_enable = (![ct.texture gmIsLinear] && [ct.texture gmSurfaceLayout].gfx12_dcc_enabled);
            rt.blend = [firstPso gmBlendForAttachment:i];
        }

        if (depthTex) {
            const auto dfmt = gm::native::mtl::mtl_format_to_gfx_format(
                static_cast<uint32_t>(depthTex.pixelFormat));
            if (dfmt != GM_NATIVE_FMT_INVALID) {
                spec.has_depth_target = true;
                spec.depth_target.z_gpu_va = [depthTex gmBaseGpuVA];
                spec.depth_target.format = dfmt;
                spec.depth_target.width = targetW;
                spec.depth_target.height = targetH;
                spec.depth_target.sample_count = targetSamples;
                spec.depth_target.z_swizzle_mode = [depthTex gmIsLinear] ? 0u : 3u;
                spec.depth_target.s_swizzle_mode = [depthTex gmIsLinear] ? 0u : 3u;
            }
        }

        /* Allocate transient Stage Binding Tables for draws that use them. */
        std::vector<gm::native::NativeBo> tempStageTables;
        auto cleanupTables = [&]() {
            for (auto &bo : tempStageTables) {
                core->gfxRunner->free_buffer(bo);
            }
        };

        const uint64_t zeroPageVA = core->gfxRunner->zero_page_va();
        for (size_t di = 0; di < draws.size(); ++di) {
            const auto &rd = draws[di];
            if (![rd.pipeline gmHasFragmentStage]) {
                cleanupTables();
                return gm::native::mtl::make_native_objc_error(
                    1, @"UNSUPPORTED: depth-only render pipeline draw without fragment shader");
            }

            gm::native::NativeGfxDrawCall call = rd.call;
            call.viewport = rd.viewport;
            call.has_viewport = rd.hasViewport;
            call.scissor = rd.scissor;
            call.has_scissor = rd.hasScissor;
            call.raster = rd.raster;
            call.has_raster = rd.hasRaster;
            call.depth_stencil = rd.depthStencil;
            call.has_depth_stencil = rd.hasDepthStencil;
            call.has_blend_constants = rd.hasBlendConstants;
            if (rd.hasBlendConstants) {
                std::memcpy(call.blend_constants, rd.blendConstants, sizeof(rd.blendConstants));
            }
            if (di > 0) {
                call.has_pipeline = true;
                call.pipeline = [rd.pipeline gmGfxPipelineState];
            }

            /* VS user SGPRs (s[8..23] at SPI_SHADER_USER_DATA_GS_0). */
            uint64_t vsStVA = zeroPageVA;
            if ([rd.pipeline gmVsUsesStageTable]) {
                gm::native::NativeBo stBo = {};
                if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, stBo, err) ||
                    !stBo.cpu) {
                    cleanupTables();
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"VS stage table alloc failed: %s", err.c_str()]);
                }
                populate_stage_table(static_cast<uint8_t *>(stBo.cpu), zeroPageVA,
                                     rd.vsBufVAs, rd.vsBufLens, rd.vsTextures, rd.vsSamplers);
                vsStVA = stBo.gpu_va;
                tempStageTables.push_back(stBo);
            }
            call.gs_user_start = 0u;
            call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA & 0xFFFFFFFFull));
            call.gs_user_data.push_back(static_cast<uint32_t>(vsStVA >> 32));
            call.gs_user_data.push_back(0u); /* tier2_heap_va lo */
            call.gs_user_data.push_back(0u); /* tier2_heap_va hi */
            call.gs_user_data.push_back(static_cast<uint32_t>(call.base_vertex));
            call.gs_user_data.push_back(call.base_instance);
            call.gs_user_data.push_back(static_cast<uint32_t>(di)); /* draw_id */
            call.gs_user_data.push_back(0u); /* ngg_state (provoking first) */
            const uint8_t vsInCnt = [rd.pipeline gmVsInlineCount];
            for (uint8_t k = 0; k < vsInCnt; ++k) {
                const uint8_t slot = [rd.pipeline gmVsInlineSlot:k];
                const uint64_t va = (slot < gm::native::mtl::kMaxBufferBindings && rd.vsBufVAs[slot])
                                        ? rd.vsBufVAs[slot]
                                        : zeroPageVA;
                call.gs_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                call.gs_user_data.push_back(static_cast<uint32_t>(va >> 32));
            }

            /* FS user SGPRs (s[0..15] at SPI_SHADER_USER_DATA_PS_0). */
            uint64_t fsStVA = zeroPageVA;
            if ([rd.pipeline gmFsUsesStageTable]) {
                gm::native::NativeBo stBo = {};
                if (!core->gfxRunner->alloc_buffer(kStageTableAllocBytes, gm::native::StorageMode::Shared, stBo, err) ||
                    !stBo.cpu) {
                    cleanupTables();
                    return gm::native::mtl::make_native_objc_error(
                        4, [NSString stringWithFormat:@"FS stage table alloc failed: %s", err.c_str()]);
                }
                populate_stage_table(static_cast<uint8_t *>(stBo.cpu), zeroPageVA,
                                     rd.fsBufVAs, rd.fsBufLens, rd.fsTextures, rd.fsSamplers);
                fsStVA = stBo.gpu_va;
                tempStageTables.push_back(stBo);
            }
            call.ps_user_start = 0u;
            call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA & 0xFFFFFFFFull));
            call.ps_user_data.push_back(static_cast<uint32_t>(fsStVA >> 32));
            call.ps_user_data.push_back(0u);
            call.ps_user_data.push_back(0u);
            const uint8_t fsInCnt = [rd.pipeline gmFsInlineCount];
            for (uint8_t k = 0; k < fsInCnt; ++k) {
                const uint8_t slot = [rd.pipeline gmFsInlineSlot:k];
                const uint64_t va = (slot < gm::native::mtl::kMaxBufferBindings && rd.fsBufVAs[slot])
                                        ? rd.fsBufVAs[slot]
                                        : zeroPageVA;
                call.ps_user_data.push_back(static_cast<uint32_t>(va & 0xFFFFFFFFull));
                call.ps_user_data.push_back(static_cast<uint32_t>(va >> 32));
            }

            spec.draws.push_back(std::move(call));
        }

        __atomic_thread_fence(__ATOMIC_RELEASE);
        const gm::native::NativeGfxSubmitResult res = core->gfxRunner->run_render_pass(spec);
        cleanupTables();
        if (!res.ok) {
            return gm::native::mtl::make_native_objc_error(
                4, [NSString stringWithFormat:@"GFX12 render pass failed: %s", res.error.c_str()]);
        }

        /* 4. Sync IOSurface-backed render targets back to host IOSurface storage. */
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (const auto &ct : colors) {
            if (ct.enabled && ct.texture && [ct.texture gmHasIoSurface]) {
                [ct.texture gmSyncToIoSurfaceWithError:nil];
            }
        }
        return nil;
    }];

    [_cmdBuf gmEndActiveEncoder:self];
}

@end
