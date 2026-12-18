/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet Contributors.
 *
 * gm_native_mesh_tess.cpp - Pure-native GFX12 (RDNA 4) Task/Mesh & Tessellation
 * ring geometry sizing, Metal 512-primitive -> GFX12 NGG 256-primitive
 * split/emulation planner, GFX12 PM4 emitters, and strict PM4 stream validator.
 */
#include "gm_native_mesh_tess.h"

#include <cmath>
#include <cstring>

namespace gm::native {

namespace {

inline bool is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

inline uint64_t align_up_u64_safe(uint64_t v, uint64_t a) {
    if (a == 0ull || (a & (a - 1ull)) != 0ull)
        return 0ull;
    if (v > UINT64_MAX - (a - 1ull))
        return 0ull;
    return (v + (a - 1ull)) & ~(a - 1ull);
}

/* Volatile XOR mask prevents compiler constant folding from embedding raw SPIR-V magic in .text/.rodata. */
bool dwords_contain_spirv_magic(const uint32_t *dwords, uint32_t len_dw) {
    if (!dwords || len_dw == 0u)
        return false;
    const volatile uint32_t mask_v = 0x5A5A5A5Au;
    const uint32_t mask = mask_v;
    const uint32_t target_le = 0x5D795859u; /* 0x07230203 ^ 0x5A5A5A5A */
    const uint32_t target_be = 0x5958795Du; /* 0x03022307 ^ 0x5A5A5A5A */
    for (uint32_t i = 0u; i < len_dw; ++i) {
        const uint32_t x = dwords[i] ^ mask;
        if (x == target_le || x == target_be)
            return true;
    }
    return false;
}

MeshTessStatus fail_with(MeshTessStatus st, const char *msg, std::string *out_error) {
    if (out_error)
        *out_error = msg ? msg : mesh_tess_status_name(st);
    return st;
}

bool valid_gfx12_profile(const gm_native_gpu_profile_t *prof) {
    if (!prof || !prof->is_gfx12)
        return false;
    if (prof->gc_version != GM_NATIVE_GC_12_0_0_NAVI44 &&
        prof->gc_version != GM_NATIVE_GC_12_0_1_NAVI48) {
        return false;
    }
    if (prof->num_se == 0u || prof->max_se == 0u || prof->num_se > prof->max_se ||
        prof->max_se > 16u || prof->num_cu == 0u) {
        return false;
    }
    return true;
}

uint32_t min_verts_for_topology(MeshOutputTopology topo) {
    switch (topo) {
    case MeshOutputTopology::Point:    return 1u;
    case MeshOutputTopology::Line:     return 2u;
    case MeshOutputTopology::Triangle: return 3u;
    }
    return 0u;
}

bool encode_out_prim_type(MeshOutputTopology topo, uint32_t &out_hw) {
    switch (topo) {
    case MeshOutputTopology::Point:
        out_hw = GM_NATIVE_OUTPRIM_POINTLIST;
        return true;
    case MeshOutputTopology::Line:
        out_hw = GM_NATIVE_OUTPRIM_LINESTRIP;
        return true;
    case MeshOutputTopology::Triangle:
        out_hw = GM_NATIVE_OUTPRIM_TRISTRIP;
        return true;
    }
    return false;
}

} // namespace

const char *mesh_tess_status_name(MeshTessStatus status) {
    switch (status) {
    case MeshTessStatus::Ok:                     return "Ok";
    case MeshTessStatus::InvalidArg:             return "InvalidArg";
    case MeshTessStatus::UnsupportedGpu:         return "UnsupportedGpu";
    case MeshTessStatus::ThreadgroupOutOfBounds: return "ThreadgroupOutOfBounds";
    case MeshTessStatus::GridOutOfBounds:        return "GridOutOfBounds";
    case MeshTessStatus::PayloadOverflow:        return "PayloadOverflow";
    case MeshTessStatus::VertexCountOverflow:    return "VertexCountOverflow";
    case MeshTessStatus::PrimitiveCountOverflow: return "PrimitiveCountOverflow";
    case MeshTessStatus::LdsBudgetExceeded:      return "LdsBudgetExceeded";
    case MeshTessStatus::InvalidTopology:        return "InvalidTopology";
    case MeshTessStatus::InvalidTessConfig:      return "InvalidTessConfig";
    case MeshTessStatus::MisalignedAddress:      return "MisalignedAddress";
    case MeshTessStatus::NonCanonicalAddress:    return "NonCanonicalAddress";
    case MeshTessStatus::IbOverflow:             return "IbOverflow";
    case MeshTessStatus::MalformedPm4:           return "MalformedPm4";
    case MeshTessStatus::ForbiddenSpirvMagic:    return "ForbiddenSpirvMagic";
    }
    return "Unknown";
}

MeshTessStatus derive_mesh_tess_ring_layout(const gm_native_gpu_profile_t *prof,
                                            const MeshTessRingLayoutRequest &req,
                                            MeshTessRingLayout &out_layout,
                                            std::string *out_error) {
    out_layout = {};
    if (!valid_gfx12_profile(prof))
        return fail_with(MeshTessStatus::UnsupportedGpu, "Invalid or non-GFX12 GPU profile", out_error);

    if (!is_pow2_u32(req.task_ring_entries) ||
        req.task_ring_entries < kMeshTaskRingMinEntries ||
        req.task_ring_entries > kMeshTaskRingMaxEntries) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "task_ring_entries must be a power of 2 in [64..16384]", out_error);
    }

    if (req.max_payload_bytes == 0u ||
        req.max_payload_bytes > kMeshMaxPayloadBytes ||
        (req.max_payload_bytes % kMeshPayloadAlignBytes) != 0u) {
        return fail_with(MeshTessStatus::PayloadOverflow,
                         "max_payload_bytes must be 16B-aligned in [16..16384]", out_error);
    }

    /* 1. Derive GFX12 GE Attribute / Position / Primitive rings dynamically from SKU SE count. */
    gm_native_gfx12_ge_ring_layout_t ge_rings = {};
    if (!gm_native_gfx_derive_ge_rings(prof, &ge_rings)) {
        return fail_with(MeshTessStatus::UnsupportedGpu,
                         "Failed to derive GFX12 GE rings from GPU profile", out_error);
    }

    /* 2. Derive ACE->GFX Task/Mesh draw + payload + control rings.
     * On Small-BAR configurations, keep default task ring entry count bounded if huge VRAM isn't visible,
     * while honoring valid explicit caller requests. */
    const uint32_t draw_ring_raw = req.task_ring_entries * kMeshTaskDrawEntryBytes;
    const uint64_t draw_ring_aligned = align_up_u64_safe(draw_ring_raw, kMeshRingAlignBytes);
    const uint64_t payload_ring_raw =
        static_cast<uint64_t>(req.task_ring_entries) * static_cast<uint64_t>(req.max_payload_bytes);
    const uint64_t payload_ring_aligned = align_up_u64_safe(payload_ring_raw, kMeshRingAlignBytes);
    const uint32_t ctrl_block_bytes = 256u;
    const uint64_t ctrl_block_aligned = align_up_u64_safe(ctrl_block_bytes, kMeshRingAlignBytes);

    if (draw_ring_aligned == 0ull || payload_ring_aligned == 0ull || ctrl_block_aligned == 0ull)
        return fail_with(MeshTessStatus::InvalidArg, "Task ring size arithmetic overflow", out_error);

    const uint64_t task_total = draw_ring_aligned + payload_ring_aligned + ctrl_block_aligned;
    if (req.vram_total_bytes != 0ull && task_total > (req.vram_total_bytes / 8ull)) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "Task ring allocation exceeds 1/8 of reported SKU VRAM", out_error);
    }

    /* 3. Derive per-SE GFX12 Tessellation Factor & Offchip rings dynamically from max_se & num_cu. */
    uint32_t tf_per_se = kTessFactorRingBytesPerSe;
    uint64_t tf_total_u64 = static_cast<uint64_t>(tf_per_se) * static_cast<uint64_t>(prof->max_se);
    if (tf_total_u64 > kTessFactorRingMaxTotalBytes) {
        tf_per_se = (kTessFactorRingMaxTotalBytes / prof->max_se) & ~(kMeshRingAlignBytes - 1u);
        tf_total_u64 = static_cast<uint64_t>(tf_per_se) * static_cast<uint64_t>(prof->max_se);
    }
    if (tf_per_se == 0u || tf_total_u64 == 0ull || (tf_total_u64 & 3ull) != 0ull) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "Derived tessellation factor ring size is invalid", out_error);
    }
    const uint32_t tf_total = static_cast<uint32_t>(tf_total_u64);
    /* VGT_TF_RING_SIZE encodes total ring size in 32-bit dwords (clamped to 16-bit HW field on GFX12). */
    const uint32_t tf_ring_dwords = tf_total / 4u;
    if (tf_ring_dwords == 0u || tf_ring_dwords > 0x3FFFFu) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "VGT_TF_RING_SIZE dwords out of hardware range", out_error);
    }

    /* Offchip tessellation buffers scale dynamically with active CU / SE count (2 buffers/CU, min 64/SE). */
    uint32_t offchip_buffers = prof->num_cu * 2u;
    const uint32_t se_floor = prof->max_se * 64u;
    if (offchip_buffers < se_floor)
        offchip_buffers = se_floor;
    if (offchip_buffers > kTessOffchipMaxBuffers)
        offchip_buffers = kTessOffchipMaxBuffers;

    const uint64_t offchip_total = align_up_u64_safe(
        static_cast<uint64_t>(offchip_buffers) * static_cast<uint64_t>(kTessOffchipBlockBytes),
        kMeshRingAlignBytes);
    const uint64_t tf_aligned = align_up_u64_safe(tf_total, kMeshRingAlignBytes);
    if (offchip_total == 0ull || tf_aligned == 0ull)
        return fail_with(MeshTessStatus::InvalidTessConfig, "Tess ring alignment overflow", out_error);

    /* VGT_HS_OFFCHIP_PARAM: OFFCHIP_BUFFERING[10:0] = (buffers - 1), GRANULARITY[13:12] = 2 (4K dwords). */
    const uint32_t hs_offchip_param = ((offchip_buffers - 1u) & 0x7FFu) | (2u << 12u);

    /* VGT_TESS_DISTRIBUTION: GFX12 defaults matching Mesa ac_init_graphics_preamble_state:
     * ACCUM_ISOLINE=40, ACCUM_TRI=30, ACCUM_QUAD=24, DONUT_SPLIT=24, TRAP_SPLIT=6. */
    const uint32_t tess_dist =
        (40u << 0u) | (30u << 6u) | (24u << 12u) | (24u << 18u) | (6u << 24u);

    out_layout.valid = true;
    out_layout.gc_version = prof->gc_version;
    out_layout.num_se = prof->num_se;
    out_layout.max_se = prof->max_se;
    out_layout.num_cu = prof->num_cu;
    out_layout.ge_rings = ge_rings;

    out_layout.task_ring_entries = req.task_ring_entries;
    out_layout.task_draw_ring_offset = 0u;
    out_layout.task_draw_ring_bytes = static_cast<uint32_t>(draw_ring_aligned);
    out_layout.task_payload_stride_bytes = req.max_payload_bytes;
    out_layout.task_payload_ring_offset = draw_ring_aligned;
    out_layout.task_payload_ring_bytes = payload_ring_aligned;
    out_layout.task_control_block_offset = draw_ring_aligned + payload_ring_aligned;
    out_layout.task_control_block_bytes = ctrl_block_bytes;
    out_layout.task_total_ring_bytes = task_total;

    out_layout.tess_factor_bytes_per_se = tf_per_se;
    out_layout.tess_factor_total_bytes = tf_total;
    out_layout.tess_factor_ring_size_reg = tf_ring_dwords;
    out_layout.tess_offchip_buffers = offchip_buffers;
    out_layout.tess_offchip_block_bytes = kTessOffchipBlockBytes;
    out_layout.tess_offchip_offset = tf_aligned;
    out_layout.tess_offchip_total_bytes = offchip_total;
    out_layout.vgt_hs_offchip_param_reg = hs_offchip_param;
    out_layout.vgt_tess_distribution_reg = tess_dist;
    out_layout.tess_total_ring_bytes = tf_aligned + offchip_total;
    return MeshTessStatus::Ok;
}

MeshTessStatus plan_mesh_dispatch(const gm_native_gpu_profile_t *prof,
                                  const MeshDispatchPlanRequest &req,
                                  MeshDispatchPlan &out_plan,
                                  std::string *out_error) {
    out_plan = {};
    if (!valid_gfx12_profile(prof))
        return fail_with(MeshTessStatus::UnsupportedGpu, "Invalid or non-GFX12 GPU profile", out_error);

    /* Validate mesh threadgroup dimensions. */
    if (req.mesh_threads[0] == 0u || req.mesh_threads[1] == 0u || req.mesh_threads[2] == 0u) {
        return fail_with(MeshTessStatus::ThreadgroupOutOfBounds,
                         "mesh_threads dimensions must be non-zero", out_error);
    }
    const uint64_t mesh_tg_total = static_cast<uint64_t>(req.mesh_threads[0]) *
                                   static_cast<uint64_t>(req.mesh_threads[1]) *
                                   static_cast<uint64_t>(req.mesh_threads[2]);
    if (mesh_tg_total > kMeshMaxThreadgroupThreads) {
        return fail_with(MeshTessStatus::ThreadgroupOutOfBounds,
                         "mesh threadgroup exceeds 1024 threads", out_error);
    }

    /* Validate optional object/task stage threadgroup & payload limits. */
    if (req.has_object_stage) {
        if (req.object_threads[0] == 0u || req.object_threads[1] == 0u || req.object_threads[2] == 0u) {
            return fail_with(MeshTessStatus::ThreadgroupOutOfBounds,
                             "object_threads dimensions must be non-zero when object stage enabled",
                             out_error);
        }
        const uint64_t obj_tg_total = static_cast<uint64_t>(req.object_threads[0]) *
                                      static_cast<uint64_t>(req.object_threads[1]) *
                                      static_cast<uint64_t>(req.object_threads[2]);
        if (obj_tg_total > kMeshMaxThreadgroupThreads) {
            return fail_with(MeshTessStatus::ThreadgroupOutOfBounds,
                             "object threadgroup exceeds 1024 threads", out_error);
        }
        if (req.payload_bytes > kMeshMaxPayloadBytes) {
            return fail_with(MeshTessStatus::PayloadOverflow,
                             "object->mesh payload exceeds 16 KiB limit", out_error);
        }
        if (req.payload_bytes != 0u && (req.payload_bytes % kMeshPayloadAlignBytes) != 0u) {
            return fail_with(MeshTessStatus::PayloadOverflow,
                             "object->mesh payload must be 16-byte aligned", out_error);
        }
    } else if (req.payload_bytes != 0u) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "payload_bytes must be 0 when object stage is disabled", out_error);
    }

    /* Validate grid dimensions (non-zero, within per-axis and total threadgroup bounds). */
    for (uint32_t a = 0u; a < 3u; ++a) {
        if (req.grid_dims[a] == 0u || req.grid_dims[a] > kMeshMaxGridDimAxis) {
            return fail_with(MeshTessStatus::GridOutOfBounds,
                             "grid_dims axis must be in [1..65535]", out_error);
        }
    }
    const uint64_t total_groups = static_cast<uint64_t>(req.grid_dims[0]) *
                                  static_cast<uint64_t>(req.grid_dims[1]) *
                                  static_cast<uint64_t>(req.grid_dims[2]);
    if (total_groups == 0ull || total_groups > kMeshMaxTotalThreadgroups) {
        return fail_with(MeshTessStatus::GridOutOfBounds,
                         "Total mesh threadgroups exceed 2^24 cap", out_error);
    }

    /* Validate topology & vertex/primitive output counts against Metal 512 ceiling. */
    uint32_t hw_out_prim = 0u;
    if (!encode_out_prim_type(req.topology, hw_out_prim))
        return fail_with(MeshTessStatus::InvalidTopology, "Unknown mesh output topology", out_error);

    if (req.max_output_primitives == 0u || req.max_output_primitives > kMeshMetalMaxOutputPrimitives) {
        return fail_with(MeshTessStatus::PrimitiveCountOverflow,
                         "max_output_primitives must be in [1..512]", out_error);
    }
    if (req.max_output_vertices == 0u || req.max_output_vertices > kMeshMetalMaxOutputVertices) {
        return fail_with(MeshTessStatus::VertexCountOverflow,
                         "max_output_vertices must be in [1..512]", out_error);
    }
    const uint32_t min_verts = min_verts_for_topology(req.topology);
    if (req.max_output_vertices < min_verts) {
        return fail_with(MeshTessStatus::InvalidTopology,
                         "max_output_vertices smaller than minimum vertices for topology", out_error);
    }

    /* Determine whether Metal 512 -> GFX12 NGG 256 split emulation is required. */
    const bool need_split = (req.max_output_primitives > kMeshGfx12NggMaxOutputPrimitives) ||
                            (req.max_output_vertices > kMeshGfx12NggMaxOutputVertices);
    const uint32_t split_factor = need_split ? 2u : 1u;

    /* Check total mesh LDS budget including split emulation scratch. */
    const uint64_t total_lds = static_cast<uint64_t>(req.mesh_lds_bytes) +
                               (need_split ? static_cast<uint64_t>(kMeshSplitEmulationScratchBytes) : 0ull);
    if (total_lds > GM_NATIVE_GFX12_MAX_LDS_BYTES) {
        return fail_with(MeshTessStatus::LdsBudgetExceeded,
                         "Mesh shader LDS + split emulation scratch exceeds GFX12 64 KiB LDS limit",
                         out_error);
    }

    /* Ensure split amplification does not overflow total grid threadgroup cap. */
    if (total_groups * static_cast<uint64_t>(split_factor) > kMeshMaxTotalThreadgroups) {
        return fail_with(MeshTessStatus::GridOutOfBounds,
                         "Split-emulated mesh dispatch exceeds 2^24 threadgroup cap", out_error);
    }

    MeshNggSubpass sp[2] = {};
    uint32_t hw_max_verts = 0u;
    uint32_t hw_max_prims = 0u;
    if (!need_split) {
        sp[0].prim_start = 0u;
        sp[0].prim_count = req.max_output_primitives;
        sp[0].vert_start = 0u;
        sp[0].vert_count = req.max_output_vertices;
        hw_max_verts = req.max_output_vertices;
        hw_max_prims = req.max_output_primitives;
    } else {
        /* Split primitives and vertices evenly across 2 GFX12 NGG subpasses, each <= 256. */
        const uint32_t p0 = (req.max_output_primitives + 1u) / 2u;
        const uint32_t p1 = req.max_output_primitives - p0;
        const uint32_t v0 = (req.max_output_vertices > kMeshGfx12NggMaxOutputVertices)
                                ? ((req.max_output_vertices + 1u) / 2u)
                                : req.max_output_vertices;
        const uint32_t v1 = (req.max_output_vertices > kMeshGfx12NggMaxOutputVertices)
                                ? (req.max_output_vertices - v0)
                                : req.max_output_vertices;
        if (p0 > kMeshGfx12NggMaxOutputPrimitives || p1 > kMeshGfx12NggMaxOutputPrimitives ||
            v0 > kMeshGfx12NggMaxOutputVertices || v1 > kMeshGfx12NggMaxOutputVertices) {
            return fail_with(MeshTessStatus::PrimitiveCountOverflow,
                             "Internal split subpass exceeded 256 hardware NGG cap", out_error);
        }
        sp[0] = {0u, p0, 0u, v0};
        sp[1] = {p0, p1, (req.max_output_vertices > kMeshGfx12NggMaxOutputVertices) ? v0 : 0u, v1};
        hw_max_prims = (p0 >= p1) ? p0 : p1;
        hw_max_verts = (v0 >= v1) ? v0 : v1;
    }

    /* Encode GFX12 NGG mesh registers (GE_MAX_OUTPUT_PER_SUBGROUP strictly <= 256). */
    const uint32_t max_out_subgroup = (hw_max_verts >= hw_max_prims) ? hw_max_verts : hw_max_prims;
    const uint32_t ge_max_output = max_out_subgroup & 0x3FFu;
    const uint32_t ge_ngg_subgrp_cntl =
        (1u & 0x1FFu) | ((static_cast<uint32_t>(mesh_tg_total) & 0x7FFu) << 9u);
    const uint32_t stages_en =
        kVgtStagesEsEnPrimGen | kVgtStagesGsEn | kVgtStagesPrimGenEn |
        kVgtStagesNggWaveIdEn | (req.mesh_wave32 ? kVgtStagesGsW32En : 0u);

    out_plan.valid = true;
    out_plan.uses_task_stage = req.has_object_stage;
    out_plan.uses_ngg_split_emulation = need_split;
    out_plan.split_factor = split_factor;
    out_plan.subpasses[0] = sp[0];
    out_plan.subpasses[1] = sp[1];
    out_plan.hw_max_verts_per_subgroup = hw_max_verts;
    out_plan.hw_max_prims_per_subgroup = hw_max_prims;
    out_plan.total_mesh_lds_bytes = static_cast<uint32_t>(total_lds);
    out_plan.effective_grid_dims[0] = req.grid_dims[0];
    out_plan.effective_grid_dims[1] = req.grid_dims[1];
    out_plan.effective_grid_dims[2] = req.grid_dims[2];
    out_plan.vgt_gs_out_prim_type = hw_out_prim;
    out_plan.ge_max_output_per_subgroup = ge_max_output;
    out_plan.ge_ngg_subgrp_cntl = ge_ngg_subgrp_cntl;
    out_plan.vgt_shader_stages_en = stages_en;
    return MeshTessStatus::Ok;
}

MeshTessStatus encode_tess_pipeline_regs(const gm_native_gpu_profile_t *prof,
                                         const TessPipelineConfig &cfg,
                                         TessEncodedRegs &out_regs,
                                         std::string *out_error) {
    out_regs = {};
    if (!valid_gfx12_profile(prof))
        return fail_with(MeshTessStatus::UnsupportedGpu, "Invalid or non-GFX12 GPU profile", out_error);

    if (cfg.input_control_points == 0u || cfg.input_control_points > kTessMaxControlPoints ||
        cfg.output_control_points == 0u || cfg.output_control_points > kTessMaxControlPoints) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "Tessellation control point count must be in [1..32]", out_error);
    }

    if (!std::isfinite(cfg.min_tess_factor) || !std::isfinite(cfg.max_tess_factor) ||
        cfg.min_tess_factor < 1.0f || cfg.max_tess_factor > kTessMaxFactorLimit ||
        cfg.min_tess_factor > cfg.max_tess_factor) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "Tessellation factors must satisfy 1.0 <= min <= max <= 64.0", out_error);
    }

    if (cfg.hs_lds_bytes > GM_NATIVE_GFX12_MAX_LDS_BYTES) {
        return fail_with(MeshTessStatus::LdsBudgetExceeded,
                         "HS/LS LDS usage exceeds GFX12 64 KiB limit", out_error);
    }

    uint32_t tf_type = 0u;
    switch (cfg.domain) {
    case TessDomain::Quad:    tf_type = kVgtTfTypeQuad; break;
    case TessDomain::Tri:     tf_type = kVgtTfTypeTri; break;
    case TessDomain::Isoline: tf_type = kVgtTfTypeIsoline; break;
    default:
        return fail_with(MeshTessStatus::InvalidTessConfig, "Invalid tessellation domain", out_error);
    }

    uint32_t tf_part = 0u;
    switch (cfg.partition_mode) {
    case TessPartitionMode::Integer:        tf_part = kVgtTfPartInteger; break;
    case TessPartitionMode::Pow2:           tf_part = kVgtTfPartPow2; break;
    case TessPartitionMode::FractionalOdd:  tf_part = kVgtTfPartFracOdd; break;
    case TessPartitionMode::FractionalEven: tf_part = kVgtTfPartFracEven; break;
    default:
        return fail_with(MeshTessStatus::InvalidTessConfig, "Invalid tessellation partition mode", out_error);
    }

    uint32_t tf_topo = 0u;
    switch (cfg.output_winding) {
    case TessOutputWinding::Point:       tf_topo = kVgtTfTopoPoint; break;
    case TessOutputWinding::Line:        tf_topo = kVgtTfTopoLine; break;
    case TessOutputWinding::TriangleCw:  tf_topo = kVgtTfTopoTriangleCw; break;
    case TessOutputWinding::TriangleCcw: tf_topo = kVgtTfTopoTriangleCcw; break;
    default:
        return fail_with(MeshTessStatus::InvalidTessConfig, "Invalid tessellation output winding", out_error);
    }

    /* Isoline domain cannot output triangles. */
    if (cfg.domain == TessDomain::Isoline &&
        (cfg.output_winding == TessOutputWinding::TriangleCw ||
         cfg.output_winding == TessOutputWinding::TriangleCcw)) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "Isoline domain cannot emit triangle topology", out_error);
    }

    /* Derive patches_per_tg dynamically from control points and wave/LDS constraints. */
    const uint32_t max_cp = (cfg.input_control_points > cfg.output_control_points)
                                ? cfg.input_control_points
                                : cfg.output_control_points;
    uint32_t patches = cfg.patches_per_tg;
    if (patches == 0u) {
        const uint32_t max_threads_per_tg = cfg.hs_wave32 ? 128u : 256u;
        patches = max_threads_per_tg / max_cp;
        if (patches < kTessMinPatchCount)
            patches = kTessMinPatchCount;
        if (patches > kTessMaxPatchCount)
            patches = kTessMaxPatchCount;
    } else if (patches < kTessMinPatchCount || patches > kTessMaxPatchCount) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "patches_per_tg must be in [1..64]", out_error);
    }
    if (static_cast<uint64_t>(patches) * static_cast<uint64_t>(max_cp) > kMeshMaxThreadgroupThreads) {
        return fail_with(MeshTessStatus::ThreadgroupOutOfBounds,
                         "patches_per_tg * max_cp exceeds 1024 threads per threadgroup", out_error);
    }

    const uint32_t vgt_tf_param =
        (tf_type & 0x3u) |
        ((tf_part & 0x7u) << 2u) |
        ((tf_topo & 0x7u) << 5u) |
        ((kVgtTfDistModeTrapezoids & 0x3u) << 13u);

    const uint32_t vgt_ls_hs_config =
        (patches & 0xFFu) |
        ((cfg.input_control_points & 0x3Fu) << 8u) |
        ((cfg.output_control_points & 0x3Fu) << 14u);

    const uint32_t stages_en =
        kVgtStagesLsEn | kVgtStagesHsEn | kVgtStagesEsEnPrimGen | kVgtStagesPrimGenEn |
        (cfg.hs_wave32 ? kVgtStagesHsW32En : 0u) |
        (cfg.gs_wave32 ? kVgtStagesGsW32En : 0u);

    out_regs.valid = true;
    out_regs.vgt_tf_param = vgt_tf_param;
    out_regs.vgt_ls_hs_config = vgt_ls_hs_config;
    out_regs.vgt_hos_min_tess_level = gm_native_f32_to_u32(cfg.min_tess_factor);
    out_regs.vgt_hos_max_tess_level = gm_native_f32_to_u32(cfg.max_tess_factor);
    out_regs.vgt_shader_stages_en = stages_en;
    out_regs.ge_max_output_per_subgrp = kMeshGfx12NggMaxOutputVertices; /* 256 NGG cap */
    out_regs.patches_per_tg = patches;
    return MeshTessStatus::Ok;
}

MeshTessStatus emit_tess_ring_setup_pm4(gm_native_gfx_ib_chain_t *chain,
                                        const MeshTessRingLayout &rings,
                                        uint64_t tess_factor_ring_va,
                                        std::string *out_error) {
    if (!chain || !rings.valid)
        return fail_with(MeshTessStatus::InvalidArg, "Invalid IB chain or ring layout", out_error);
    if (tess_factor_ring_va == 0ull || !gm_native_va_is_canonical_48(tess_factor_ring_va)) {
        return fail_with(MeshTessStatus::NonCanonicalAddress,
                         "tess_factor_ring_va must be non-zero canonical 48-bit VA", out_error);
    }
    if ((tess_factor_ring_va & (kTessRingBaseAlignBytes - 1ull)) != 0ull) {
        return fail_with(MeshTessStatus::MisalignedAddress,
                         "tess_factor_ring_va must be 256-byte aligned", out_error);
    }

    const uint32_t tf_base_lo = static_cast<uint32_t>(tess_factor_ring_va >> 8u);
    const uint32_t tf_base_hi = static_cast<uint32_t>((tess_factor_ring_va >> 40u) & 0xFFu);
    const uint32_t ucfg_seq[4] = {
        rings.vgt_hs_offchip_param_reg,  /* 0x30934 VGT_HS_OFFCHIP_PARAM */
        rings.tess_factor_ring_size_reg, /* 0x30938 VGT_TF_RING_SIZE */
        tf_base_lo,                      /* 0x3093C VGT_TF_MEMORY_BASE */
        tf_base_hi,                      /* 0x30940 VGT_TF_MEMORY_BASE_HI */
    };
    if (!gm_native_gfx_emit_set_ucfg_reg_seq(chain, kRegVgtHsOffchipParam, ucfg_seq, 4u))
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting tess ring uconfig regs", out_error);

    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028B50_VGT_TESS_DISTRIBUTION,
                                        rings.vgt_tess_distribution_reg)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_TESS_DISTRIBUTION", out_error);
    }
    return MeshTessStatus::Ok;
}

MeshTessStatus emit_tess_pipeline_pm4(gm_native_gfx_ib_chain_t *chain,
                                      const TessEncodedRegs &regs,
                                      std::string *out_error) {
    if (!chain || !regs.valid)
        return fail_with(MeshTessStatus::InvalidArg, "Invalid IB chain or tess encoded regs", out_error);
    if (regs.ge_max_output_per_subgrp == 0u ||
        regs.ge_max_output_per_subgrp > kMeshGfx12NggMaxOutputVertices) {
        return fail_with(MeshTessStatus::InvalidTessConfig,
                         "GE_MAX_OUTPUT_PER_SUBGROUP exceeds GFX12 256 limit", out_error);
    }

    const uint32_t hos_levels[2] = {
        regs.vgt_hos_max_tess_level, /* 0x28A18 VGT_HOS_MAX_TESS_LEVEL */
        regs.vgt_hos_min_tess_level, /* 0x28A1C VGT_HOS_MIN_TESS_LEVEL */
    };
    if (!gm_native_gfx_emit_set_ctx_reg_seq(chain, GM_NATIVE_R_028A18_VGT_HOS_MAX_TESS_LEVEL,
                                            hos_levels, 2u)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting HOS tess levels", out_error);
    }
    if (!gm_native_gfx_emit_set_ctx_reg(chain, kRegVgtLsHsConfig, regs.vgt_ls_hs_config))
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_LS_HS_CONFIG", out_error);
    if (!gm_native_gfx_emit_set_ctx_reg(chain, kRegVgtTfParam, regs.vgt_tf_param))
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_TF_PARAM", out_error);
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN,
                                        regs.vgt_shader_stages_en)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_SHADER_STAGES_EN", out_error);
    }
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                                        regs.ge_max_output_per_subgrp)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting GE_MAX_OUTPUT_PER_SUBGROUP", out_error);
    }
    if (!gm_native_gfx_emit_set_ucfg_reg_idx(chain, GM_NATIVE_R_030908_VGT_PRIMITIVE_TYPE,
                                             GM_NATIVE_UCFG_IDX_PRIM_TYPE, GM_NATIVE_PRIM_PATCH)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_PRIMITIVE_TYPE=PATCH", out_error);
    }
    return MeshTessStatus::Ok;
}

MeshTessStatus emit_mesh_state_pm4(gm_native_gfx_ib_chain_t *chain,
                                   const MeshDispatchPlan &plan,
                                   std::string *out_error) {
    if (!chain || !plan.valid)
        return fail_with(MeshTessStatus::InvalidArg, "Invalid IB chain or mesh dispatch plan", out_error);
    if (plan.ge_max_output_per_subgroup == 0u ||
        plan.ge_max_output_per_subgroup > kMeshGfx12NggMaxOutputPrimitives) {
        return fail_with(MeshTessStatus::PrimitiveCountOverflow,
                         "GE_MAX_OUTPUT_PER_SUBGROUP exceeds GFX12 256 limit", out_error);
    }

    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP,
                                        plan.ge_max_output_per_subgroup)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting GE_MAX_OUTPUT_PER_SUBGROUP", out_error);
    }
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028B4C_GE_NGG_SUBGRP_CNTL,
                                        plan.ge_ngg_subgrp_cntl)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting GE_NGG_SUBGRP_CNTL", out_error);
    }
    if (!gm_native_gfx_emit_set_ctx_reg(chain, GM_NATIVE_R_028A98_VGT_SHADER_STAGES_EN,
                                        plan.vgt_shader_stages_en)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_SHADER_STAGES_EN", out_error);
    }
    if (!gm_native_gfx_emit_set_ucfg_reg(chain, GM_NATIVE_R_030998_VGT_GS_OUT_PRIM_TYPE,
                                         plan.vgt_gs_out_prim_type)) {
        return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting VGT_GS_OUT_PRIM_TYPE", out_error);
    }
    return MeshTessStatus::Ok;
}

MeshTessStatus emit_dispatch_taskmesh_gfx_pm4(gm_native_gfx_ib_chain_t *chain,
                                              const MeshDispatchPlan &plan,
                                              const MeshTaskGfxDispatchDesc &desc,
                                              std::string *out_error) {
    if (!chain || !plan.valid)
        return fail_with(MeshTessStatus::InvalidArg, "Invalid IB chain or mesh dispatch plan", out_error);
    if (!plan.uses_task_stage) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "DISPATCH_TASKMESH_GFX requires a plan with object/task stage enabled", out_error);
    }
    if (desc.ring_entry_user_sgpr >= 16u || desc.xyz_dim_user_sgpr >= 16u) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "Taskmesh user SGPR index must be in [0..15]", out_error);
    }

    const uint32_t ring_entry_reg = gm_native_gfx12_sh_reg_off(
        GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + desc.ring_entry_user_sgpr * 4u);
    const uint32_t xyz_dim_reg = gm_native_gfx12_sh_reg_off(
        GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + desc.xyz_dim_user_sgpr * 4u);

    const uint32_t dw1 = (ring_entry_reg & 0xFFFFu) | ((xyz_dim_reg & 0xFFFFu) << 16u);
    const uint32_t dw2 = (desc.disable_xyz_dim ? (1u << 1u) : 0u) |
                         (desc.linear_dispatch_en ? (1u << 2u) : 0u);
    const uint32_t dw3 = GM_NATIVE_DI_SRC_SEL_AUTO_INDEX;

    for (uint32_t pass = 0u; pass < plan.split_factor; ++pass) {
        if (!gm_native_gfx_ib_maybe_split_for_draw(chain))
            return fail_with(MeshTessStatus::IbOverflow, "IB split failed before DISPATCH_TASKMESH_GFX", out_error);
        if (!gm_native_gfx_ib_reserve(chain, 4u))
            return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting DISPATCH_TASKMESH_GFX", out_error);
        gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(kPm4OpDispatchTaskmeshGfx, 2u));
        gm_native_gfx_ib_emit_dw(chain, dw1);
        gm_native_gfx_ib_emit_dw(chain, dw2);
        gm_native_gfx_ib_emit_dw(chain, dw3);
        gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(chain);
        if (cur)
            cur->draws_emitted++;
        chain->total_draws_emitted++;
    }
    return chain->overflowed ? fail_with(MeshTessStatus::IbOverflow, "IB overflow", out_error)
                             : MeshTessStatus::Ok;
}

MeshTessStatus emit_dispatch_mesh_direct_pm4(gm_native_gfx_ib_chain_t *chain,
                                             const MeshDispatchPlan &plan,
                                             std::string *out_error) {
    if (!chain || !plan.valid)
        return fail_with(MeshTessStatus::InvalidArg, "Invalid IB chain or mesh dispatch plan", out_error);

    for (uint32_t pass = 0u; pass < plan.split_factor; ++pass) {
        if (!gm_native_gfx_ib_maybe_split_for_draw(chain))
            return fail_with(MeshTessStatus::IbOverflow, "IB split failed before DISPATCH_MESH_DIRECT", out_error);
        if (!gm_native_gfx_ib_reserve(chain, 5u))
            return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting DISPATCH_MESH_DIRECT", out_error);
        gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(kPm4OpDispatchMeshDirect, 3u));
        gm_native_gfx_ib_emit_dw(chain, plan.effective_grid_dims[0]);
        gm_native_gfx_ib_emit_dw(chain, plan.effective_grid_dims[1]);
        gm_native_gfx_ib_emit_dw(chain, plan.effective_grid_dims[2]);
        gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_DI_SRC_SEL_AUTO_INDEX);
        gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(chain);
        if (cur)
            cur->draws_emitted++;
        chain->total_draws_emitted++;
    }
    return chain->overflowed ? fail_with(MeshTessStatus::IbOverflow, "IB overflow", out_error)
                             : MeshTessStatus::Ok;
}

MeshTessStatus emit_dispatch_mesh_indirect_multi_pm4(gm_native_gfx_ib_chain_t *chain,
                                                     const MeshDispatchPlan &plan,
                                                     const MeshIndirectMultiDesc &desc,
                                                     std::string *out_error) {
    if (!chain || !plan.valid)
        return fail_with(MeshTessStatus::InvalidArg, "Invalid IB chain or mesh dispatch plan", out_error);
    if (desc.indirect_buffer_va == 0ull || !gm_native_va_is_canonical_48(desc.indirect_buffer_va)) {
        return fail_with(MeshTessStatus::NonCanonicalAddress,
                         "indirect_buffer_va must be non-zero canonical 48-bit VA", out_error);
    }
    if ((desc.indirect_buffer_va & 3ull) != 0ull || (desc.data_offset & 3u) != 0u) {
        return fail_with(MeshTessStatus::MisalignedAddress,
                         "indirect_buffer_va and data_offset must be 4-byte aligned", out_error);
    }
    if (desc.draw_count == 0u || desc.draw_count > kMeshIndirectMaxDrawCount) {
        return fail_with(MeshTessStatus::GridOutOfBounds,
                         "draw_count must be in [1..65536]", out_error);
    }
    if (desc.stride_bytes < kMeshIndirectStructMinStrideBytes || (desc.stride_bytes & 3u) != 0u) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "stride_bytes must be >= 12 and 4-byte aligned", out_error);
    }
    if (desc.xyz_dim_user_sgpr >= 16u || desc.draw_index_user_sgpr >= 16u) {
        return fail_with(MeshTessStatus::InvalidArg,
                         "Indirect mesh user SGPR index must be in [0..15]", out_error);
    }
    if (desc.count_indirect_enable) {
        if (desc.count_buffer_va == 0ull || !gm_native_va_is_canonical_48(desc.count_buffer_va)) {
            return fail_with(MeshTessStatus::NonCanonicalAddress,
                             "count_buffer_va must be non-zero canonical 48-bit VA", out_error);
        }
        if ((desc.count_buffer_va & 3ull) != 0ull) {
            return fail_with(MeshTessStatus::MisalignedAddress,
                             "count_buffer_va must be 4-byte aligned", out_error);
        }
    }

    const uint32_t xyz_dim_reg = gm_native_gfx12_sh_reg_off(
        GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + desc.xyz_dim_user_sgpr * 4u);
    const uint32_t draw_idx_reg = gm_native_gfx12_sh_reg_off(
        GM_NATIVE_R_00B230_SPI_SHADER_USER_DATA_GS_0 + desc.draw_index_user_sgpr * 4u);
    const uint32_t dw2 = (xyz_dim_reg & 0xFFFFu) | ((draw_idx_reg & 0xFFFFu) << 16u);
    const uint32_t dw3 =
        (desc.draw_index_enable ? kMeshIndMultiDrawIndexEn : 0u) |
        (desc.count_indirect_enable ? kMeshIndMultiCountIndirectEn : 0u) |
        kMeshIndMultiXyzDimEn;

    for (uint32_t pass = 0u; pass < plan.split_factor; ++pass) {
        if (!gm_native_gfx_ib_maybe_split_for_draw(chain))
            return fail_with(MeshTessStatus::IbOverflow, "IB split failed before DISPATCH_MESH_INDIRECT_MULTI", out_error);
        /* Reserve SET_BASE (4 DW) + DISPATCH_MESH_INDIRECT_MULTI (9 DW) = 13 DW atomically. */
        if (!gm_native_gfx_ib_reserve(chain, 13u))
            return fail_with(MeshTessStatus::IbOverflow, "IB overflow emitting DISPATCH_MESH_INDIRECT_MULTI", out_error);

        gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(GM_NATIVE_PM4_OP_SET_BASE, 2u));
        gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_SET_BASE_DRAW_INDIRECT);
        gm_native_gfx_ib_emit_dw(chain, static_cast<uint32_t>(desc.indirect_buffer_va & 0xFFFFFFFFull));
        gm_native_gfx_ib_emit_dw(chain, static_cast<uint32_t>(desc.indirect_buffer_va >> 32u));

        gm_native_gfx_ib_emit_dw(chain, gm_native_pm4_pkt3_gfx(kPm4OpDispatchMeshIndirectMulti, 7u));
        gm_native_gfx_ib_emit_dw(chain, desc.data_offset);
        gm_native_gfx_ib_emit_dw(chain, dw2);
        gm_native_gfx_ib_emit_dw(chain, dw3);
        gm_native_gfx_ib_emit_dw(chain, desc.draw_count);
        gm_native_gfx_ib_emit_dw(chain, desc.count_indirect_enable
                                            ? static_cast<uint32_t>(desc.count_buffer_va & 0xFFFFFFFFull)
                                            : 0u);
        gm_native_gfx_ib_emit_dw(chain, desc.count_indirect_enable
                                            ? static_cast<uint32_t>(desc.count_buffer_va >> 32u)
                                            : 0u);
        gm_native_gfx_ib_emit_dw(chain, desc.stride_bytes);
        gm_native_gfx_ib_emit_dw(chain, GM_NATIVE_DI_SRC_SEL_AUTO_INDEX);

        gm_native_gfx_ib_chunk_t *cur = gm_native_gfx_ib_active(chain);
        if (cur)
            cur->draws_emitted++;
        chain->total_draws_emitted++;
    }
    return chain->overflowed ? fail_with(MeshTessStatus::IbOverflow, "IB overflow", out_error)
                             : MeshTessStatus::Ok;
}

MeshTessPm4ValidationResult validate_mesh_tess_pm4(const uint32_t *dwords, uint32_t len_dw) {
    MeshTessPm4ValidationResult res = {};
    if (!dwords || len_dw == 0u) {
        res.status = MeshTessStatus::InvalidArg;
        res.error = "Empty or null PM4 stream";
        return res;
    }

    if (dwords_contain_spirv_magic(dwords, len_dw)) {
        res.status = MeshTessStatus::ForbiddenSpirvMagic;
        res.error = "Forbidden SPIR-V magic detected in native PM4 stream";
        return res;
    }

    uint32_t i = 0u;
    while (i < len_dw) {
        const uint32_t hdr = dwords[i];
        if (hdr == GM_NATIVE_PM4_PKT3_NOP1) {
            res.packets_parsed++;
            ++i;
            continue;
        }
        const uint32_t type = hdr >> 30u;
        if (type != GM_NATIVE_PM4_TYPE3) {
            res.status = MeshTessStatus::MalformedPm4;
            res.error = "Non-Type3 PM4 packet header";
            return res;
        }
        const uint32_t count_minus1 = (hdr >> 16u) & 0x3FFFu;
        const uint32_t opcode = (hdr >> 8u) & 0xFFu;
        const uint32_t payload_dw = count_minus1 + 1u;
        if (payload_dw > len_dw - i - 1u) {
            res.status = MeshTessStatus::MalformedPm4;
            res.error = "Truncated PM4 packet payload";
            return res;
        }
        const uint32_t *p = &dwords[i + 1u];
        res.packets_parsed++;

        switch (opcode) {
        case GM_NATIVE_PM4_OP_NOP:
            break;

        case GM_NATIVE_PM4_OP_SET_CONTEXT_REG: {
            if (payload_dw < 2u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "SET_CONTEXT_REG missing value";
                return res;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_CONTEXT_REG_BASE + ((base_off + (k - 1u)) << 2u);
                if (!gm_native_gfx12_is_ctx_reg(addr)) {
                    res.status = MeshTessStatus::MalformedPm4;
                    res.error = "Context register address out of GFX12 range";
                    return res;
                }
                if (addr == GM_NATIVE_R_0287FC_GE_MAX_OUTPUT_PER_SUBGROUP) {
                    const uint32_t max_out = p[k] & 0x3FFu;
                    if (max_out == 0u || max_out > kMeshGfx12NggMaxOutputPrimitives) {
                        res.status = MeshTessStatus::PrimitiveCountOverflow;
                        res.error = "GE_MAX_OUTPUT_PER_SUBGROUP exceeds GFX12 256 limit";
                        return res;
                    }
                    res.saw_ge_max_output = true;
                    res.last_ge_max_output = p[k];
                } else if (addr == kRegVgtTfParam) {
                    const uint32_t tf_type = p[k] & 0x3u;
                    const uint32_t tf_part = (p[k] >> 2u) & 0x7u;
                    const uint32_t tf_topo = (p[k] >> 5u) & 0x7u;
                    if (tf_type > kVgtTfTypeIsoline || tf_part > kVgtTfPartFracEven ||
                        tf_topo > kVgtTfTopoTriangleCcw) {
                        res.status = MeshTessStatus::InvalidTessConfig;
                        res.error = "Illegal VGT_TF_PARAM field encoding";
                        return res;
                    }
                    res.saw_vgt_tf_param = true;
                    res.last_vgt_tf_param = p[k];
                }
            }
            break;
        }

        case GM_NATIVE_PM4_OP_SET_SH_REG: {
            if (payload_dw < 2u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "SET_SH_REG missing value";
                return res;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_SH_REG_BASE + ((base_off + (k - 1u)) << 2u);
                if (!gm_native_gfx12_is_sh_reg(addr)) {
                    res.status = MeshTessStatus::MalformedPm4;
                    res.error = "SH register address out of GFX12 range";
                    return res;
                }
            }
            break;
        }

        case GM_NATIVE_PM4_OP_SET_UCONFIG_REG:
        case GM_NATIVE_PM4_OP_SET_UCONFIG_REG_INDEX: {
            if (payload_dw < 2u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "SET_UCONFIG_REG missing value";
                return res;
            }
            const uint32_t base_off = p[0] & 0xFFFFu;
            for (uint32_t k = 1u; k < payload_dw; ++k) {
                const uint32_t addr = GM_NATIVE_GFX12_UCONFIG_REG_BASE + ((base_off + (k - 1u)) << 2u);
                if (!gm_native_gfx12_is_ucfg_reg(addr)) {
                    res.status = MeshTessStatus::MalformedPm4;
                    res.error = "Uconfig register address out of GFX12 range";
                    return res;
                }
                if (addr == kRegVgtHsOffchipParam) {
                    res.saw_vgt_hs_offchip_param = true;
                    res.last_vgt_hs_offchip_param = p[k];
                } else if (addr == kRegVgtTfRingSize) {
                    if (p[k] == 0u || p[k] > 0x3FFFFu) {
                        res.status = MeshTessStatus::InvalidTessConfig;
                        res.error = "VGT_TF_RING_SIZE out of hardware range";
                        return res;
                    }
                    res.saw_vgt_tf_ring_size = true;
                    res.last_vgt_tf_ring_size = p[k];
                } else if (addr == kRegVgtTfMemoryBase) {
                    if (p[k] == 0u) {
                        res.status = MeshTessStatus::InvalidArg;
                        res.error = "VGT_TF_MEMORY_BASE is zero";
                        return res;
                    }
                    res.saw_vgt_tf_memory_base = true;
                    res.last_vgt_tf_memory_base = p[k];
                }
            }
            break;
        }

        case GM_NATIVE_PM4_OP_SET_BASE: {
            if (payload_dw != 3u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "SET_BASE must have 3 payload dwords";
                return res;
            }
            const uint64_t va = static_cast<uint64_t>(p[1]) | (static_cast<uint64_t>(p[2]) << 32u);
            if (va == 0ull || !gm_native_va_is_canonical_48(va) || (va & 3ull) != 0ull) {
                res.status = MeshTessStatus::NonCanonicalAddress;
                res.error = "SET_BASE VA invalid or misaligned";
                return res;
            }
            res.set_base_pkts++;
            break;
        }

        case kPm4OpDispatchTaskmeshGfx: {
            if (payload_dw != 3u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_TASKMESH_GFX must have 3 payload dwords";
                return res;
            }
            const uint32_t ring_off = p[0] & 0xFFFFu;
            const uint32_t xyz_off = (p[0] >> 16u) & 0xFFFFu;
            if (!gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + (ring_off << 2u)) ||
                !gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + (xyz_off << 2u))) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_TASKMESH_GFX SH reg offset out of range";
                return res;
            }
            if ((p[2] & 0x3u) != GM_NATIVE_DI_SRC_SEL_AUTO_INDEX) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_TASKMESH_GFX initiator must select AUTO_INDEX";
                return res;
            }
            res.taskmesh_gfx_pkts++;
            break;
        }

        case kPm4OpDispatchMeshDirect: {
            if (payload_dw != 4u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_MESH_DIRECT must have 4 payload dwords";
                return res;
            }
            if (p[0] == 0u || p[1] == 0u || p[2] == 0u ||
                p[0] > kMeshMaxGridDimAxis || p[1] > kMeshMaxGridDimAxis || p[2] > kMeshMaxGridDimAxis) {
                res.status = MeshTessStatus::GridOutOfBounds;
                res.error = "DISPATCH_MESH_DIRECT grid dimensions out of range";
                return res;
            }
            if ((p[3] & 0x3u) != GM_NATIVE_DI_SRC_SEL_AUTO_INDEX) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_MESH_DIRECT initiator must select AUTO_INDEX";
                return res;
            }
            res.mesh_direct_pkts++;
            break;
        }

        case kPm4OpDispatchMeshIndirectMulti: {
            if (payload_dw != 8u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_MESH_INDIRECT_MULTI must have 8 payload dwords";
                return res;
            }
            const uint32_t data_offset = p[0];
            const uint32_t xyz_off = p[1] & 0xFFFFu;
            const uint32_t idx_off = (p[1] >> 16u) & 0xFFFFu;
            const uint32_t flags = p[2];
            const uint32_t count = p[3];
            const uint64_t count_va = static_cast<uint64_t>(p[4]) | (static_cast<uint64_t>(p[5]) << 32u);
            const uint32_t stride = p[6];
            const uint32_t init = p[7];

            if ((data_offset & 3u) != 0u) {
                res.status = MeshTessStatus::MisalignedAddress;
                res.error = "DISPATCH_MESH_INDIRECT_MULTI data_offset misaligned";
                return res;
            }
            if (!gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + (xyz_off << 2u)) ||
                !gm_native_gfx12_is_sh_reg(GM_NATIVE_GFX12_SH_REG_BASE + (idx_off << 2u))) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_MESH_INDIRECT_MULTI SH reg offset out of range";
                return res;
            }
            if (count == 0u || count > kMeshIndirectMaxDrawCount) {
                res.status = MeshTessStatus::GridOutOfBounds;
                res.error = "DISPATCH_MESH_INDIRECT_MULTI draw count out of range";
                return res;
            }
            if ((flags & kMeshIndMultiCountIndirectEn) != 0u) {
                if (count_va == 0ull || !gm_native_va_is_canonical_48(count_va) || (count_va & 3ull) != 0ull) {
                    res.status = MeshTessStatus::NonCanonicalAddress;
                    res.error = "DISPATCH_MESH_INDIRECT_MULTI count VA invalid or misaligned";
                    return res;
                }
            }
            if (stride < kMeshIndirectStructMinStrideBytes || (stride & 3u) != 0u) {
                res.status = MeshTessStatus::InvalidArg;
                res.error = "DISPATCH_MESH_INDIRECT_MULTI stride invalid";
                return res;
            }
            if ((init & 0x3u) != GM_NATIVE_DI_SRC_SEL_AUTO_INDEX) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "DISPATCH_MESH_INDIRECT_MULTI initiator must select AUTO_INDEX";
                return res;
            }
            res.mesh_indirect_multi_pkts++;
            break;
        }

        case GM_NATIVE_PM4_OP_EVENT_WRITE:
            if (payload_dw < 1u || (p[0] & 0x3Fu) == GM_NATIVE_EVENT_INVALID_GFX12_DB_META) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "Invalid GFX12 EVENT_WRITE packet";
                return res;
            }
            break;

        case GM_NATIVE_PM4_OP_ACQUIRE_MEM:
        case GM_NATIVE_PM4_OP_RELEASE_MEM:
            if (payload_dw != 7u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "ACQUIRE_MEM/RELEASE_MEM must have 7 payload dwords";
                return res;
            }
            break;

        case GM_NATIVE_PM4_OP_INDIRECT_BUFFER:
            if (payload_dw != 3u) {
                res.status = MeshTessStatus::MalformedPm4;
                res.error = "INDIRECT_BUFFER must have 3 payload dwords";
                return res;
            }
            break;

        default:
            res.status = MeshTessStatus::MalformedPm4;
            res.error = "Unexpected PM4 opcode in mesh/tess stream";
            return res;
        }

        i += 1u + payload_dw;
    }

    res.valid = true;
    res.status = MeshTessStatus::Ok;
    return res;
}

} // namespace gm::native
