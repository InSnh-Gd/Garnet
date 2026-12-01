/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet contributors
 *
 * MSL 3.1+ compute kernels updating Metal ray-tracing instance descriptors
 * directly in device memory from deformed tetrahedral cage vertices.
 */

#include <metal_stdlib>
using namespace metal;

struct GarnetTetCell {
    uint v[4];
};

/* Row-major 3x4 affine matrix matching C11 garnet_tet_mat3x4_t. */
struct GarnetTetMat3x4 {
    float m[12];
};

/* 64-byte layout matching MTLAccelerationStructureInstanceDescriptor. */
struct GarnetTetMetalInstance {
    packed_float3 columns[4];
    uint options;
    uint mask;
    uint intersection_function_offset;
    uint accel_struct_index;
};

/* 72-byte layout matching MTLIndirectAccelerationStructureInstanceDescriptor. */
struct GarnetTetMetalIndirectInstance {
    packed_float3 columns[4];
    uint options;
    uint mask;
    uint intersection_function_offset;
    uint user_id;
    uint64_t accel_struct_id;
};

struct GarnetTetUpdateParams {
    uint cell_count;
    uint vert_count;
    uint use_rest_inv;
    uint instance_options;
    uint instance_mask;
    uint ift_offset_base;
    uint ift_offset_stride;
    uint as_index_base;
    float plane_eps;
    float min_det;
    uint user_id_base;
    uint reserved;
};

static_assert(sizeof(GarnetTetCell) == 16, "GarnetTetCell must be 16 bytes");
static_assert(sizeof(GarnetTetMat3x4) == 48, "GarnetTetMat3x4 must be 48 bytes");
static_assert(sizeof(GarnetTetMetalInstance) == 64, "GarnetTetMetalInstance must be 64 bytes");
static_assert(sizeof(GarnetTetMetalIndirectInstance) == 72, "GarnetTetMetalIndirectInstance must be 72 bytes");

static inline bool garnet_tet_all_finite(float3 v) {
    return all(isfinite(v));
}

/* Solve column-major 4x3 affine transform for cell `cell` from deformed cage vertices.
 * Returns false on OOB index, non-finite inputs, or degenerate/inverted tetrahedron. */
static inline bool garnet_tet_solve_affine_cols(
    const device packed_float3 *deformed_verts,
    const device GarnetTetMat3x4 *rest_inv_buf,
    GarnetTetCell cell,
    uint cell_idx,
    constant GarnetTetUpdateParams &params,
    thread float3 out_cols[4])
{
    if (cell.v[0] >= params.vert_count || cell.v[1] >= params.vert_count ||
        cell.v[2] >= params.vert_count || cell.v[3] >= params.vert_count) {
        return false;
    }
    if (!isfinite(params.plane_eps) || params.plane_eps < 0.0f) {
        return false;
    }

    float3 d0 = float3(deformed_verts[cell.v[0]]);
    float3 d1 = float3(deformed_verts[cell.v[1]]);
    float3 d2 = float3(deformed_verts[cell.v[2]]);
    float3 d3 = float3(deformed_verts[cell.v[3]]);
    if (!garnet_tet_all_finite(d0) || !garnet_tet_all_finite(d1) ||
        !garnet_tet_all_finite(d2) || !garnet_tet_all_finite(d3)) {
        return false;
    }

    float3 e1 = d1 - d0;
    float3 e2 = d2 - d0;
    float3 e3 = d3 - d0;

    /* c1 = e3 x e2 is 2x outward face area opposite d1; det = -dot(e1, c1). */
    float3 c1 = cross(e3, e2);
    float det = -dot(e1, c1);
    float min_det = (params.min_det > 0.0f) ? params.min_det : 1e-12f;
    if (!isfinite(det) || !(det > min_det)) {
        return false;
    }

    if (params.plane_eps > 0.0f) {
        float3 c2 = cross(e1, e3);
        float3 c3 = cross(e2, e1);
        float3 c0 = -(c1 + c2 + c3);
        float a0 = length(c0);
        float a1 = length(c1);
        float a2 = length(c2);
        float a3 = length(c3);
        float eps_inv_det = params.plane_eps / det;
        float scale = 1.0f + eps_inv_det * (a0 + a1 + a2 + a3);
        if (!isfinite(scale)) {
            return false;
        }
        d0 -= eps_inv_det * (a1 * e1 + a2 * e2 + a3 * e3);
        e1 *= scale;
        e2 *= scale;
        e3 *= scale;
    }

    if (params.use_rest_inv != 0u) {
        const device float *m = rest_inv_buf[cell_idx].m;
        out_cols[0] = e1 * m[0] + e2 * m[4] + e3 * m[8];
        out_cols[1] = e1 * m[1] + e2 * m[5] + e3 * m[9];
        out_cols[2] = e1 * m[2] + e2 * m[6] + e3 * m[10];
        out_cols[3] = e1 * m[3] + e2 * m[7] + e3 * m[11] + d0;
    } else {
        out_cols[0] = e1;
        out_cols[1] = e2;
        out_cols[2] = e3;
        out_cols[3] = d0;
    }

    return garnet_tet_all_finite(out_cols[0]) &&
           garnet_tet_all_finite(out_cols[1]) &&
           garnet_tet_all_finite(out_cols[2]) &&
           garnet_tet_all_finite(out_cols[3]);
}

/* Populate MTLAccelerationStructureInstanceDescriptor array in device memory. */
kernel void garnet_tet_update_instances(
    const device packed_float3 *deformed_verts  [[buffer(0)]],
    const device GarnetTetCell *cells           [[buffer(1)]],
    const device GarnetTetMat3x4 *rest_inv      [[buffer(2)]],
    device GarnetTetMetalInstance *instances    [[buffer(3)]],
    constant GarnetTetUpdateParams &params      [[buffer(4)]],
    device atomic_uint *degenerate_count        [[buffer(5)]],
    uint gid [[thread_position_in_grid]])
{
    if (gid >= params.cell_count) {
        return;
    }

    float3 cols[4];
    bool ok = garnet_tet_solve_affine_cols(deformed_verts, rest_inv, cells[gid], gid, params, cols);

    GarnetTetMetalInstance inst;
    if (ok) {
        inst.columns[0] = packed_float3(cols[0]);
        inst.columns[1] = packed_float3(cols[1]);
        inst.columns[2] = packed_float3(cols[2]);
        inst.columns[3] = packed_float3(cols[3]);
        inst.options = params.instance_options;
        inst.mask = params.instance_mask;
    } else {
        /* Fail closed: deactivate collapsed/inverted instance with finite zero matrix. */
        inst.columns[0] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.columns[1] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.columns[2] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.columns[3] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.options = params.instance_options;
        inst.mask = 0u;
        atomic_fetch_add_explicit(degenerate_count, 1u, memory_order_relaxed);
    }
    inst.intersection_function_offset = params.ift_offset_base + gid * params.ift_offset_stride;
    inst.accel_struct_index = params.as_index_base + gid;
    instances[gid] = inst;
}

/* Populate MTLIndirectAccelerationStructureInstanceDescriptor array in device memory. */
kernel void garnet_tet_update_indirect_instances(
    const device packed_float3 *deformed_verts          [[buffer(0)]],
    const device GarnetTetCell *cells                   [[buffer(1)]],
    const device GarnetTetMat3x4 *rest_inv              [[buffer(2)]],
    const device uint64_t *as_resource_ids              [[buffer(3)]],
    device GarnetTetMetalIndirectInstance *instances    [[buffer(4)]],
    constant GarnetTetUpdateParams &params              [[buffer(5)]],
    device atomic_uint *degenerate_count                [[buffer(6)]],
    uint gid [[thread_position_in_grid]])
{
    if (gid >= params.cell_count) {
        return;
    }

    float3 cols[4];
    bool ok = garnet_tet_solve_affine_cols(deformed_verts, rest_inv, cells[gid], gid, params, cols);

    GarnetTetMetalIndirectInstance inst;
    if (ok) {
        inst.columns[0] = packed_float3(cols[0]);
        inst.columns[1] = packed_float3(cols[1]);
        inst.columns[2] = packed_float3(cols[2]);
        inst.columns[3] = packed_float3(cols[3]);
        inst.options = params.instance_options;
        inst.mask = params.instance_mask;
        inst.accel_struct_id = as_resource_ids[gid];
    } else {
        inst.columns[0] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.columns[1] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.columns[2] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.columns[3] = packed_float3(0.0f, 0.0f, 0.0f);
        inst.options = params.instance_options;
        inst.mask = 0u;
        inst.accel_struct_id = 0ull;
        atomic_fetch_add_explicit(degenerate_count, 1u, memory_order_relaxed);
    }
    inst.intersection_function_offset = params.ift_offset_base + gid * params.ift_offset_stride;
    inst.user_id = params.user_id_base + gid;
    instances[gid] = inst;
}
