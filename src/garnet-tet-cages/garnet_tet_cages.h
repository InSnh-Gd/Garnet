/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet contributors
 *
 * Tetrahedral Cages SDK for deforming ray-tracing geometry.
 * Embeds a triangle mesh in a watertight Freudenthal tetrahedral grid,
 * prunes empty cells, and solves per-cell affine transforms for GPU
 * instancing (Metal 3/4 MTLAccelerationStructureInstanceDescriptor and
 * row-major 3x4 VkTransformMatrixKHR layouts).
 */

#ifndef GARNET_TET_CAGES_H
#define GARNET_TET_CAGES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Default plane-offset stabilization distance (world units) preventing
 * floating-point micro-cracks on rays grazing shared tetrahedral faces. */
#define GARNET_TET_DEFAULT_EPS 2.5e-6f

/* Default determinant floor below which a tetrahedron is rejected as degenerate. */
#define GARNET_TET_MIN_DET_DEFAULT 1e-12f

/* Maximum grid resolution per axis for Freudenthal cage generation. */
#define GARNET_TET_MAX_GRID_DIM 128u

typedef enum {
    GARNET_TET_OK = 0,
    GARNET_TET_ERR_INVALID_ARG,
    GARNET_TET_ERR_NONFINITE,
    GARNET_TET_ERR_OUT_OF_RANGE,
    GARNET_TET_ERR_DEGENERATE,
    GARNET_TET_ERR_INVERTED,
    GARNET_TET_ERR_EMPTY,
    GARNET_TET_ERR_ALLOC,
} garnet_tet_err_t;

typedef struct {
    float x;
    float y;
    float z;
} garnet_tet_vertex_t;

/* Tetrahedron cell indexing 4 vertices in positive orientation:
 * det([v1 - v0, v2 - v0, v3 - v0]) > 0. */
typedef struct {
    uint32_t v[4];
} garnet_tet_cell_t;

/* Barycentric weights (u, v, w) for vertices (v1, v2, v3); w0 = 1 - u - v - w. */
typedef struct {
    float u;
    float v;
    float w;
} garnet_tet_bary_t;

/* Row-major 3x4 affine transform matching VkTransformMatrixKHR (48 bytes). */
typedef struct {
    float m[3][4];
} garnet_tet_mat3x4_t;

/* Column-major 4x3 packed transform matching Metal MTLPackedFloat4x3 (48 bytes). */
typedef struct {
    float columns[4][3];
} garnet_tet_mtl_packed_float4x3_t;

/* 64-byte layout matching Metal MTLAccelerationStructureInstanceDescriptor. */
typedef struct {
    garnet_tet_mtl_packed_float4x3_t transform;
    uint32_t options;
    uint32_t mask;
    uint32_t intersection_function_offset;
    uint32_t accel_struct_index;
} garnet_tet_mtl_instance_t;

#if defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(garnet_tet_vertex_t) == 12u, "garnet_tet_vertex_t must be 12 bytes");
_Static_assert(sizeof(garnet_tet_cell_t) == 16u, "garnet_tet_cell_t must be 16 bytes");
_Static_assert(sizeof(garnet_tet_mat3x4_t) == 48u, "garnet_tet_mat3x4_t must be 48 bytes");
_Static_assert(sizeof(garnet_tet_mtl_packed_float4x3_t) == 48u, "MTLPackedFloat4x3 must be 48 bytes");
_Static_assert(sizeof(garnet_tet_mtl_instance_t) == 64u, "MTLAccelerationStructureInstanceDescriptor must be 64 bytes");
_Static_assert(offsetof(garnet_tet_mtl_instance_t, options) == 48u, "options offset must be 48");
_Static_assert(offsetof(garnet_tet_mtl_instance_t, mask) == 52u, "mask offset must be 52");
_Static_assert(offsetof(garnet_tet_mtl_instance_t, intersection_function_offset) == 56u, "ift offset must be 56");
_Static_assert(offsetof(garnet_tet_mtl_instance_t, accel_struct_index) == 60u, "asIndex offset must be 60");
#endif

/* Per-cell slice inside the cage's packed micro-BLAS vertex and index buffers.
 * Triangle indices for a cell are cell-local in [0, vertex_count). */
typedef struct {
    uint32_t first_triangle;
    uint32_t triangle_count;
    uint32_t first_vertex;
    uint32_t vertex_count;
} garnet_tet_cell_range_t;

typedef struct {
    uint32_t nx;
    uint32_t ny;
    uint32_t nz;
    uint32_t target_tris_per_tet; /* Used when nx==ny==nz==0; 0 defaults to 128. */
    float padding_ratio;          /* AABB pad fraction of max extent; <=0 defaults to 0.02f. */
} garnet_tet_grid_opts_t;

typedef struct {
    uint32_t grid_nx;
    uint32_t grid_ny;
    uint32_t grid_nz;
    garnet_tet_vertex_t aabb_min;
    garnet_tet_vertex_t aabb_max;

    /* Compacted rest-pose cage vertices referenced by occupied cells. */
    garnet_tet_vertex_t *cage_verts;
    uint32_t cage_vert_count;

    /* Occupied (non-empty) tetrahedra after empty-cell pruning. */
    garnet_tet_cell_t *cells;
    garnet_tet_mat3x4_t *rest_inv;   /* Rest-space -> unit barycentric (u, v, w) */
    garnet_tet_cell_range_t *ranges; /* Per-cell micro-BLAS vertex/triangle range */
    uint32_t cell_count;
    uint32_t total_grid_cells;       /* 6 * grid_nx * grid_ny * grid_nz before pruning */

    /* Clipped watertight micro-BLAS triangles packed contiguously by cell. */
    garnet_tet_vertex_t *embedded_rest_verts;
    garnet_tet_vertex_t *embedded_unit_verts; /* (u, v, w) in unit tetrahedron */
    uint32_t *embedded_indices;               /* 3 * embedded_tri_count (cell-local) */
    uint32_t *embedded_src_tri;               /* Source input triangle index per sub-tri */
    uint32_t embedded_vert_count;
    uint32_t embedded_tri_count;
} garnet_tet_cage_t;

typedef enum {
    GARNET_TET_MODE_FLAT_BLAS_REFIT  = 0,
    GARNET_TET_MODE_CAGE_FLAT_TLAS   = 1,
    GARNET_TET_MODE_CAGE_MLAS_DEPTH2 = 2,
} garnet_tet_mode_t;

typedef struct {
    uint32_t tris_per_tet;
    uint32_t char_count;
    bool severe_deformation;
    bool mlas_supported;
} garnet_tet_workload_t;

const char *garnet_tet_err_str(garnet_tet_err_t err);
const char *garnet_tet_mode_str(garnet_tet_mode_t mode);

/* Signed volume det([p1 - p0, p2 - p0, p3 - p0]) / 6. Returns NAN on non-finite input. */
float garnet_tet_cell_volume(garnet_tet_vertex_t p0, garnet_tet_vertex_t p1,
                             garnet_tet_vertex_t p2, garnet_tet_vertex_t p3);

/* Validate cell indices, finite vertices, positive orientation, and det > min_det. */
garnet_tet_err_t garnet_tet_validate_cell(const garnet_tet_vertex_t *verts,
                                          uint32_t vert_count,
                                          garnet_tet_cell_t cell,
                                          float min_det,
                                          float *det_out);

/* Precompute rest-space -> unit barycentric (u, v, w) 3x4 affine matrix. */
garnet_tet_err_t garnet_tet_compute_rest_inverse(const garnet_tet_vertex_t *rest_verts,
                                                 uint32_t vert_count,
                                                 garnet_tet_cell_t cell,
                                                 float min_det,
                                                 garnet_tet_mat3x4_t *rest_inv_out);

/* Solve exact barycentric coordinates of point in rest tetrahedron (p0..p3). */
garnet_tet_err_t garnet_tet_embed_point(garnet_tet_vertex_t p0, garnet_tet_vertex_t p1,
                                        garnet_tet_vertex_t p2, garnet_tet_vertex_t p3,
                                        garnet_tet_vertex_t point,
                                        garnet_tet_bary_t *bary_out);

/* Ground-truth CPU barycentric deformation: (1-u-v-w)*d0 + u*d1 + v*d2 + w*d3. */
garnet_tet_vertex_t garnet_tet_eval_deformed_point(garnet_tet_vertex_t d0,
                                                   garnet_tet_vertex_t d1,
                                                   garnet_tet_vertex_t d2,
                                                   garnet_tet_vertex_t d3,
                                                   garnet_tet_bary_t bary);

/* Build a watertight Freudenthal 6-tet-per-hex cage covering the input triangle mesh,
 * clip triangles cleanly to owning cells, and prune empty tetrahedra and unused cage vertices. */
garnet_tet_err_t garnet_tet_build_grid_cage(const garnet_tet_vertex_t *positions,
                                            uint32_t pos_count,
                                            const uint32_t *indices,
                                            uint32_t tri_count,
                                            const garnet_tet_grid_opts_t *opts,
                                            garnet_tet_cage_t *cage_out);

void garnet_tet_cage_free(garnet_tet_cage_t *cage);

/* Solve exact affine transform T_i = A_i * M_i^-1 mapping rest-space (if rest_inv != NULL)
 * or unit barycentric space (if rest_inv == NULL) to deformed world space.
 * plane_eps >= 0 shifts all 4 deformed face planes outward by plane_eps. */
garnet_tet_err_t garnet_tet_compute_affine(const garnet_tet_mat3x4_t *rest_inv,
                                           garnet_tet_vertex_t d0,
                                           garnet_tet_vertex_t d1,
                                           garnet_tet_vertex_t d2,
                                           garnet_tet_vertex_t d3,
                                           float plane_eps,
                                           float min_det,
                                           garnet_tet_mat3x4_t *transform_out);

/* Matrix layout conversion and transform evaluation helpers. */
void garnet_tet_mat3x4_to_metal(const garnet_tet_mat3x4_t *row_major,
                                garnet_tet_mtl_packed_float4x3_t *col_major_out);
void garnet_tet_metal_to_mat3x4(const garnet_tet_mtl_packed_float4x3_t *col_major,
                                garnet_tet_mat3x4_t *row_major_out);
garnet_tet_vertex_t garnet_tet_mat3x4_transform_point(const garnet_tet_mat3x4_t *t,
                                                      garnet_tet_vertex_t p);

/* Batch-solve affine transforms and pack Metal MTLAccelerationStructureInstanceDescriptor structs. */
garnet_tet_err_t garnet_tet_build_metal_instances(const garnet_tet_vertex_t *deformed_verts,
                                                  uint32_t vert_count,
                                                  const garnet_tet_cell_t *cells,
                                                  const garnet_tet_mat3x4_t *rest_inv,
                                                  uint32_t cell_count,
                                                  float plane_eps,
                                                  uint32_t instance_options,
                                                  uint32_t instance_mask,
                                                  uint32_t ift_offset_base,
                                                  uint32_t ift_offset_stride,
                                                  uint32_t as_index_base,
                                                  garnet_tet_mtl_instance_t *instances_out);

/* Recommend traversal topology from mesh density, character count, deformation severity, and MLAS. */
garnet_tet_mode_t garnet_tet_recommend_mode(garnet_tet_workload_t workload);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_TET_CAGES_H */
