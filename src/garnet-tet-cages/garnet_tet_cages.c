/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet contributors
 */

#include "garnet_tet_cages.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    double x, y, z;
} vec3d_t;

static inline bool is_finite_v3(garnet_tet_vertex_t v) {
    return isfinite(v.x) && isfinite(v.y) && isfinite(v.z);
}

static inline vec3d_t v3_from(garnet_tet_vertex_t v) {
    return (vec3d_t){ (double)v.x, (double)v.y, (double)v.z };
}

static inline vec3d_t v3_sub(vec3d_t a, vec3d_t b) {
    return (vec3d_t){ a.x - b.x, a.y - b.y, a.z - b.z };
}

static inline vec3d_t v3_cross(vec3d_t a, vec3d_t b) {
    return (vec3d_t){
        a.y * b.z - a.z * b.y,
        a.z * b.x - a.x * b.z,
        a.x * b.y - a.y * b.x,
    };
}

static inline double v3_dot(vec3d_t a, vec3d_t b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

static inline double v3_len(vec3d_t a) {
    return sqrt(v3_dot(a, a));
}

static inline garnet_tet_err_t classify_det(double det, double min_det) {
    if (!isfinite(det)) return GARNET_TET_ERR_NONFINITE;
    if (det < -min_det) return GARNET_TET_ERR_INVERTED;
    if (det <= min_det) return GARNET_TET_ERR_DEGENERATE;
    return GARNET_TET_OK;
}

static inline garnet_tet_err_t normalize_min_det(float min_det, double *out) {
    if (!isfinite(min_det)) return GARNET_TET_ERR_NONFINITE;
    if (min_det < 0.0f) return GARNET_TET_ERR_INVALID_ARG;
    *out = (min_det == 0.0f) ? (double)GARNET_TET_MIN_DET_DEFAULT : (double)min_det;
    return GARNET_TET_OK;
}

const char *garnet_tet_err_str(garnet_tet_err_t err) {
    switch (err) {
    case GARNET_TET_OK:               return "ok";
    case GARNET_TET_ERR_INVALID_ARG:  return "invalid argument";
    case GARNET_TET_ERR_NONFINITE:    return "non-finite floating-point value";
    case GARNET_TET_ERR_OUT_OF_RANGE: return "index out of range";
    case GARNET_TET_ERR_DEGENERATE:   return "degenerate zero-volume tetrahedron";
    case GARNET_TET_ERR_INVERTED:     return "inverted negative-volume tetrahedron";
    case GARNET_TET_ERR_EMPTY:        return "empty mesh or zero occupied cage cells";
    case GARNET_TET_ERR_ALLOC:        return "host memory allocation failed";
    default:                          return "unknown error";
    }
}

const char *garnet_tet_mode_str(garnet_tet_mode_t mode) {
    switch (mode) {
    case GARNET_TET_MODE_FLAT_BLAS_REFIT:  return "flat_blas_refit";
    case GARNET_TET_MODE_CAGE_FLAT_TLAS:   return "cage_flat_tlas";
    case GARNET_TET_MODE_CAGE_MLAS_DEPTH2: return "cage_mlas_depth2";
    default:                               return "unknown";
    }
}

float garnet_tet_cell_volume(garnet_tet_vertex_t p0, garnet_tet_vertex_t p1,
                             garnet_tet_vertex_t p2, garnet_tet_vertex_t p3) {
    if (!is_finite_v3(p0) || !is_finite_v3(p1) || !is_finite_v3(p2) || !is_finite_v3(p3))
        return NAN;
    const vec3d_t v0 = v3_from(p0);
    const vec3d_t e1 = v3_sub(v3_from(p1), v0);
    const vec3d_t e2 = v3_sub(v3_from(p2), v0);
    const vec3d_t e3 = v3_sub(v3_from(p3), v0);
    return (float)(v3_dot(e1, v3_cross(e2, e3)) / 6.0);
}

garnet_tet_err_t garnet_tet_validate_cell(const garnet_tet_vertex_t *verts,
                                          uint32_t vert_count,
                                          garnet_tet_cell_t cell,
                                          float min_det,
                                          float *det_out) {
    if (!verts) return GARNET_TET_ERR_INVALID_ARG;
    double eps_det = 0.0;
    garnet_tet_err_t err = normalize_min_det(min_det, &eps_det);
    if (err != GARNET_TET_OK) return err;

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (cell.v[i] >= vert_count) return GARNET_TET_ERR_OUT_OF_RANGE;
        if (!is_finite_v3(verts[cell.v[i]])) return GARNET_TET_ERR_NONFINITE;
    }

    const vec3d_t v0 = v3_from(verts[cell.v[0]]);
    const vec3d_t e1 = v3_sub(v3_from(verts[cell.v[1]]), v0);
    const vec3d_t e2 = v3_sub(v3_from(verts[cell.v[2]]), v0);
    const vec3d_t e3 = v3_sub(v3_from(verts[cell.v[3]]), v0);
    const double det = v3_dot(e1, v3_cross(e2, e3));
    if (det_out) *det_out = (float)det;
    return classify_det(det, eps_det);
}

/* Compute exact double-precision rest-to-unit-barycentric 3x4 inverse. */
static garnet_tet_err_t compute_rest_inv_d(garnet_tet_vertex_t p0, garnet_tet_vertex_t p1,
                                           garnet_tet_vertex_t p2, garnet_tet_vertex_t p3,
                                           double min_det, double out[3][4]) {
    const vec3d_t v0 = v3_from(p0);
    const vec3d_t e1 = v3_sub(v3_from(p1), v0);
    const vec3d_t e2 = v3_sub(v3_from(p2), v0);
    const vec3d_t e3 = v3_sub(v3_from(p3), v0);

    const vec3d_t row0 = v3_cross(e2, e3);
    const vec3d_t row1 = v3_cross(e3, e1);
    const vec3d_t row2 = v3_cross(e1, e2);
    const double det = v3_dot(e1, row0);

    garnet_tet_err_t err = classify_det(det, min_det);
    if (err != GARNET_TET_OK) return err;

    const double inv_det = 1.0 / det;
    const vec3d_t r0 = { row0.x * inv_det, row0.y * inv_det, row0.z * inv_det };
    const vec3d_t r1 = { row1.x * inv_det, row1.y * inv_det, row1.z * inv_det };
    const vec3d_t r2 = { row2.x * inv_det, row2.y * inv_det, row2.z * inv_det };

    out[0][0] = r0.x; out[0][1] = r0.y; out[0][2] = r0.z; out[0][3] = -v3_dot(r0, v0);
    out[1][0] = r1.x; out[1][1] = r1.y; out[1][2] = r1.z; out[1][3] = -v3_dot(r1, v0);
    out[2][0] = r2.x; out[2][1] = r2.y; out[2][2] = r2.z; out[2][3] = -v3_dot(r2, v0);
    return GARNET_TET_OK;
}

garnet_tet_err_t garnet_tet_compute_rest_inverse(const garnet_tet_vertex_t *rest_verts,
                                                 uint32_t vert_count,
                                                 garnet_tet_cell_t cell,
                                                 float min_det,
                                                 garnet_tet_mat3x4_t *rest_inv_out) {
    if (!rest_verts || !rest_inv_out) return GARNET_TET_ERR_INVALID_ARG;
    double eps_det = 0.0;
    garnet_tet_err_t err = normalize_min_det(min_det, &eps_det);
    if (err != GARNET_TET_OK) return err;

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (cell.v[i] >= vert_count) return GARNET_TET_ERR_OUT_OF_RANGE;
        if (!is_finite_v3(rest_verts[cell.v[i]])) return GARNET_TET_ERR_NONFINITE;
    }

    double m[3][4];
    err = compute_rest_inv_d(rest_verts[cell.v[0]], rest_verts[cell.v[1]],
                             rest_verts[cell.v[2]], rest_verts[cell.v[3]], eps_det, m);
    if (err != GARNET_TET_OK) return err;

    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            float fv = (float)m[r][c];
            if (!isfinite(fv)) return GARNET_TET_ERR_NONFINITE;
            rest_inv_out->m[r][c] = fv;
        }
    }
    return GARNET_TET_OK;
}

garnet_tet_err_t garnet_tet_embed_point(garnet_tet_vertex_t p0, garnet_tet_vertex_t p1,
                                        garnet_tet_vertex_t p2, garnet_tet_vertex_t p3,
                                        garnet_tet_vertex_t point,
                                        garnet_tet_bary_t *bary_out) {
    if (!bary_out) return GARNET_TET_ERR_INVALID_ARG;
    if (!is_finite_v3(p0) || !is_finite_v3(p1) || !is_finite_v3(p2) ||
        !is_finite_v3(p3) || !is_finite_v3(point)) {
        return GARNET_TET_ERR_NONFINITE;
    }

    double m[3][4];
    garnet_tet_err_t err = compute_rest_inv_d(p0, p1, p2, p3, (double)GARNET_TET_MIN_DET_DEFAULT, m);
    if (err != GARNET_TET_OK) return err;

    const double px = (double)point.x;
    const double py = (double)point.y;
    const double pz = (double)point.z;
    const float u = (float)(m[0][0] * px + m[0][1] * py + m[0][2] * pz + m[0][3]);
    const float v = (float)(m[1][0] * px + m[1][1] * py + m[1][2] * pz + m[1][3]);
    const float w = (float)(m[2][0] * px + m[2][1] * py + m[2][2] * pz + m[2][3]);
    if (!isfinite(u) || !isfinite(v) || !isfinite(w)) return GARNET_TET_ERR_NONFINITE;

    bary_out->u = u;
    bary_out->v = v;
    bary_out->w = w;
    return GARNET_TET_OK;
}

garnet_tet_vertex_t garnet_tet_eval_deformed_point(garnet_tet_vertex_t d0,
                                                   garnet_tet_vertex_t d1,
                                                   garnet_tet_vertex_t d2,
                                                   garnet_tet_vertex_t d3,
                                                   garnet_tet_bary_t bary) {
    const double u = (double)bary.u;
    const double v = (double)bary.v;
    const double w = (double)bary.w;
    const double w0 = 1.0 - u - v - w;
    return (garnet_tet_vertex_t){
        .x = (float)(w0 * d0.x + u * d1.x + v * d2.x + w * d3.x),
        .y = (float)(w0 * d0.y + u * d1.y + v * d2.y + w * d3.y),
        .z = (float)(w0 * d0.z + u * d1.z + v * d2.z + w * d3.z),
    };
}

garnet_tet_err_t garnet_tet_compute_affine(const garnet_tet_mat3x4_t *rest_inv,
                                           garnet_tet_vertex_t d0,
                                           garnet_tet_vertex_t d1,
                                           garnet_tet_vertex_t d2,
                                           garnet_tet_vertex_t d3,
                                           float plane_eps,
                                           float min_det,
                                           garnet_tet_mat3x4_t *transform_out) {
    if (!transform_out) return GARNET_TET_ERR_INVALID_ARG;
    if (!isfinite(plane_eps)) return GARNET_TET_ERR_NONFINITE;
    if (plane_eps < 0.0f) return GARNET_TET_ERR_INVALID_ARG;
    if (!is_finite_v3(d0) || !is_finite_v3(d1) || !is_finite_v3(d2) || !is_finite_v3(d3))
        return GARNET_TET_ERR_NONFINITE;

    double eps_det = 0.0;
    garnet_tet_err_t err = normalize_min_det(min_det, &eps_det);
    if (err != GARNET_TET_OK) return err;

    if (rest_inv) {
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 4; ++c) {
                if (!isfinite(rest_inv->m[r][c])) return GARNET_TET_ERR_NONFINITE;
            }
        }
    }

    vec3d_t v0 = v3_from(d0);
    vec3d_t e1 = v3_sub(v3_from(d1), v0);
    vec3d_t e2 = v3_sub(v3_from(d2), v0);
    vec3d_t e3 = v3_sub(v3_from(d3), v0);

    /* c1 = e3 x e2 is 2x outward face area opposite d1; det = -dot(e1, c1). */
    const vec3d_t c1 = v3_cross(e3, e2);
    const double det = -v3_dot(e1, c1);
    err = classify_det(det, eps_det);
    if (err != GARNET_TET_OK) return err;

    /* Exact outward shift of all 4 face planes by plane_eps via incenter dilation:
     * s = 1 + plane_eps * (2 * sum(A_k)) / det,
     * d0' = d0 - (plane_eps / det) * (a1*e1 + a2*e2 + a3*e3), e_k' = s * e_k. */
    if (plane_eps > 0.0f) {
        const vec3d_t c2 = v3_cross(e1, e3);
        const vec3d_t c3 = v3_cross(e2, e1);
        const vec3d_t c0 = { -(c1.x + c2.x + c3.x), -(c1.y + c2.y + c3.y), -(c1.z + c2.z + c3.z) };
        const double a0 = v3_len(c0);
        const double a1 = v3_len(c1);
        const double a2 = v3_len(c2);
        const double a3 = v3_len(c3);
        const double eps_inv_det = (double)plane_eps / det;
        const double scale = 1.0 + eps_inv_det * (a0 + a1 + a2 + a3);
        if (!isfinite(scale)) return GARNET_TET_ERR_NONFINITE;

        v0.x -= eps_inv_det * (a1 * e1.x + a2 * e2.x + a3 * e3.x);
        v0.y -= eps_inv_det * (a1 * e1.y + a2 * e2.y + a3 * e3.y);
        v0.z -= eps_inv_det * (a1 * e1.z + a2 * e2.z + a3 * e3.z);
        e1.x *= scale; e1.y *= scale; e1.z *= scale;
        e2.x *= scale; e2.y *= scale; e2.z *= scale;
        e3.x *= scale; e3.y *= scale; e3.z *= scale;
    }

    const double E[3][3] = {
        { e1.x, e2.x, e3.x },
        { e1.y, e2.y, e3.y },
        { e1.z, e2.z, e3.z },
    };
    const double t0[3] = { v0.x, v0.y, v0.z };

    for (int r = 0; r < 3; ++r) {
        if (!rest_inv) {
            for (int c = 0; c < 3; ++c) {
                float fv = (float)E[r][c];
                if (!isfinite(fv)) return GARNET_TET_ERR_NONFINITE;
                transform_out->m[r][c] = fv;
            }
            float tv = (float)t0[r];
            if (!isfinite(tv)) return GARNET_TET_ERR_NONFINITE;
            transform_out->m[r][3] = tv;
        } else {
            for (int c = 0; c < 3; ++c) {
                double acc = E[r][0] * (double)rest_inv->m[0][c] +
                             E[r][1] * (double)rest_inv->m[1][c] +
                             E[r][2] * (double)rest_inv->m[2][c];
                float fv = (float)acc;
                if (!isfinite(fv)) return GARNET_TET_ERR_NONFINITE;
                transform_out->m[r][c] = fv;
            }
            double t = E[r][0] * (double)rest_inv->m[0][3] +
                       E[r][1] * (double)rest_inv->m[1][3] +
                       E[r][2] * (double)rest_inv->m[2][3] + t0[r];
            float tv = (float)t;
            if (!isfinite(tv)) return GARNET_TET_ERR_NONFINITE;
            transform_out->m[r][3] = tv;
        }
    }
    return GARNET_TET_OK;
}

void garnet_tet_mat3x4_to_metal(const garnet_tet_mat3x4_t *row_major,
                                garnet_tet_mtl_packed_float4x3_t *col_major_out) {
    if (!row_major || !col_major_out) return;
    for (int col = 0; col < 4; ++col) {
        col_major_out->columns[col][0] = row_major->m[0][col];
        col_major_out->columns[col][1] = row_major->m[1][col];
        col_major_out->columns[col][2] = row_major->m[2][col];
    }
}

void garnet_tet_metal_to_mat3x4(const garnet_tet_mtl_packed_float4x3_t *col_major,
                                garnet_tet_mat3x4_t *row_major_out) {
    if (!col_major || !row_major_out) return;
    for (int col = 0; col < 4; ++col) {
        row_major_out->m[0][col] = col_major->columns[col][0];
        row_major_out->m[1][col] = col_major->columns[col][1];
        row_major_out->m[2][col] = col_major->columns[col][2];
    }
}

garnet_tet_vertex_t garnet_tet_mat3x4_transform_point(const garnet_tet_mat3x4_t *t,
                                                      garnet_tet_vertex_t p) {
    if (!t) return (garnet_tet_vertex_t){ NAN, NAN, NAN };
    return (garnet_tet_vertex_t){
        .x = t->m[0][0] * p.x + t->m[0][1] * p.y + t->m[0][2] * p.z + t->m[0][3],
        .y = t->m[1][0] * p.x + t->m[1][1] * p.y + t->m[1][2] * p.z + t->m[1][3],
        .z = t->m[2][0] * p.x + t->m[2][1] * p.y + t->m[2][2] * p.z + t->m[2][3],
    };
}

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
                                                  garnet_tet_mtl_instance_t *instances_out) {
    if (cell_count == 0u) return GARNET_TET_OK;
    if (!deformed_verts || !cells || !instances_out) return GARNET_TET_ERR_INVALID_ARG;
    if (!isfinite(plane_eps)) return GARNET_TET_ERR_NONFINITE;
    if (plane_eps < 0.0f) return GARNET_TET_ERR_INVALID_ARG;

    for (uint32_t i = 0u; i < cell_count; ++i) {
        const garnet_tet_cell_t cell = cells[i];
        for (uint32_t k = 0u; k < 4u; ++k) {
            if (cell.v[k] >= vert_count) return GARNET_TET_ERR_OUT_OF_RANGE;
        }
        garnet_tet_mat3x4_t mat;
        garnet_tet_err_t err = garnet_tet_compute_affine(
            rest_inv ? &rest_inv[i] : NULL,
            deformed_verts[cell.v[0]], deformed_verts[cell.v[1]],
            deformed_verts[cell.v[2]], deformed_verts[cell.v[3]],
            plane_eps, 0.0f, &mat);
        if (err != GARNET_TET_OK) return err;

        garnet_tet_mat3x4_to_metal(&mat, &instances_out[i].transform);
        instances_out[i].options = instance_options;
        instances_out[i].mask = instance_mask;
        instances_out[i].intersection_function_offset = ift_offset_base + i * ift_offset_stride;
        instances_out[i].accel_struct_index = as_index_base + i;
    }
    return GARNET_TET_OK;
}

garnet_tet_mode_t garnet_tet_recommend_mode(garnet_tet_workload_t workload) {
    if (workload.tris_per_tet < 128u && workload.char_count <= 2u && !workload.severe_deformation)
        return GARNET_TET_MODE_FLAT_BLAS_REFIT;
    if (workload.tris_per_tet >= 128u && workload.char_count >= 4u && workload.mlas_supported)
        return GARNET_TET_MODE_CAGE_MLAS_DEPTH2;
    return GARNET_TET_MODE_CAGE_FLAT_TLAS;
}

/* ---- Watertight Freudenthal 6-tet-per-hex Grid Cage Builder ---- */

/* Positive-determinant Kuhn/Freudenthal 6-simplex decomposition of [0,1]^3.
 * Corner bitmask: bit 0 = +X, bit 1 = +Y, bit 2 = +Z.
 * All 6 simplices share diagonal (0,0,0)-(1,1,1) and match opposite hex face diagonals. */
static const uint8_t k_freudenthal_tets[6][4] = {
    { 0u, 1u, 3u, 7u },
    { 0u, 1u, 7u, 5u },
    { 0u, 2u, 6u, 7u },
    { 0u, 2u, 7u, 3u },
    { 0u, 4u, 5u, 7u },
    { 0u, 4u, 7u, 6u },
};

typedef struct {
    double b[4]; /* (w0, u, v, w) */
} bary4d_t;

typedef struct {
    uint32_t grid_cell_id;
    uint32_t src_tri;
    garnet_tet_vertex_t rest[3];
    garnet_tet_vertex_t unit[3];
} clip_tri_t;

static inline uint32_t grid_vert_index(uint32_t ix, uint32_t iy, uint32_t iz,
                                       uint32_t vx, uint32_t vy) {
    return (iz * vy + iy) * vx + ix;
}

static inline garnet_tet_vertex_t grid_vert_pos(uint32_t ix, uint32_t iy, uint32_t iz,
                                                garnet_tet_vertex_t origin,
                                                double dx, double dy, double dz) {
    return (garnet_tet_vertex_t){
        .x = (float)((double)origin.x + (double)ix * dx),
        .y = (float)((double)origin.y + (double)iy * dy),
        .z = (float)((double)origin.z + (double)iz * dz),
    };
}

static inline bool lex_positive(vec3d_t n) {
    if (fabs(n.x) > 1e-12) return n.x > 0.0;
    if (fabs(n.y) > 1e-12) return n.y > 0.0;
    return n.z > 0.0;
}

/* Clip a triangle in barycentric space against the 4 half-spaces b[k] >= 0.
 * Returns number of output polygon vertices (0 if outside, 3..7 if inside). */
static uint32_t clip_tri_to_unit_tet(const bary4d_t tri[3], bary4d_t out[8]) {
    bary4d_t buf_a[8];
    bary4d_t buf_b[8];
    for (uint32_t i = 0u; i < 3u; ++i) buf_a[i] = tri[i];
    uint32_t n = 3u;

    bary4d_t *src = buf_a;
    bary4d_t *dst = buf_b;

    for (uint32_t plane = 0u; plane < 4u && n >= 3u; ++plane) {
        uint32_t out_n = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            const bary4d_t p = src[i];
            const bary4d_t q = src[(i + 1u) % n];
            const double dp = p.b[plane];
            const double dq = q.b[plane];

            if (dp >= 0.0) {
                dst[out_n++] = p;
                if (dp > 0.0 && dq < 0.0) {
                    const double t = dp / (dp - dq);
                    bary4d_t r;
                    for (uint32_t k = 0u; k < 4u; ++k) r.b[k] = p.b[k] + t * (q.b[k] - p.b[k]);
                    r.b[plane] = 0.0;
                    dst[out_n++] = r;
                }
            } else if (dq > 0.0) {
                const double t = dp / (dp - dq);
                bary4d_t r;
                for (uint32_t k = 0u; k < 4u; ++k) r.b[k] = p.b[k] + t * (q.b[k] - p.b[k]);
                r.b[plane] = 0.0;
                dst[out_n++] = r;
            }
        }
        bary4d_t *tmp = src;
        src = dst;
        dst = tmp;
        n = out_n;
    }

    if (n < 3u) return 0u;
    for (uint32_t i = 0u; i < n; ++i) out[i] = src[i];
    return n;
}

static inline uint32_t clamp_grid_idx(double coord, double origin, double inv_step, uint32_t n) {
    double f = floor((coord - origin) * inv_step);
    if (f <= 0.0) return 0u;
    if (f >= (double)(n - 1u)) return n - 1u;
    return (uint32_t)f;
}

static uint32_t clamp_u32(uint32_t v, uint32_t lo, uint32_t hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

garnet_tet_err_t garnet_tet_build_grid_cage(const garnet_tet_vertex_t *positions,
                                            uint32_t pos_count,
                                            const uint32_t *indices,
                                            uint32_t tri_count,
                                            const garnet_tet_grid_opts_t *opts,
                                            garnet_tet_cage_t *cage_out) {
    if (!cage_out) return GARNET_TET_ERR_INVALID_ARG;
    memset(cage_out, 0, sizeof(*cage_out));
    if (!positions || !indices) return GARNET_TET_ERR_INVALID_ARG;
    if (pos_count == 0u || tri_count == 0u) return GARNET_TET_ERR_EMPTY;

    uint32_t nx = opts ? opts->nx : 0u;
    uint32_t ny = opts ? opts->ny : 0u;
    uint32_t nz = opts ? opts->nz : 0u;
    const bool auto_grid = (nx == 0u && ny == 0u && nz == 0u);
    if (!auto_grid) {
        if (nx == 0u || ny == 0u || nz == 0u ||
            nx > GARNET_TET_MAX_GRID_DIM ||
            ny > GARNET_TET_MAX_GRID_DIM ||
            nz > GARNET_TET_MAX_GRID_DIM) {
            return GARNET_TET_ERR_INVALID_ARG;
        }
    }

    float pad_ratio = (opts && opts->padding_ratio > 0.0f) ? opts->padding_ratio : 0.02f;
    if (!isfinite(pad_ratio) || pad_ratio > 10.0f) return GARNET_TET_ERR_INVALID_ARG;

    /* Validate triangle indices and compute tight mesh AABB. */
    double min_x = DBL_MAX, min_y = DBL_MAX, min_z = DBL_MAX;
    double max_x = -DBL_MAX, max_y = -DBL_MAX, max_z = -DBL_MAX;
    for (uint32_t t = 0u; t < tri_count; ++t) {
        for (uint32_t k = 0u; k < 3u; ++k) {
            uint32_t idx = indices[t * 3u + k];
            if (idx >= pos_count) return GARNET_TET_ERR_OUT_OF_RANGE;
            garnet_tet_vertex_t p = positions[idx];
            if (!is_finite_v3(p)) return GARNET_TET_ERR_NONFINITE;
            if (p.x < min_x) min_x = p.x;
            if (p.y < min_y) min_y = p.y;
            if (p.z < min_z) min_z = p.z;
            if (p.x > max_x) max_x = p.x;
            if (p.y > max_y) max_y = p.y;
            if (p.z > max_z) max_z = p.z;
        }
    }

    const double ext_x = max_x - min_x;
    const double ext_y = max_y - min_y;
    const double ext_z = max_z - min_z;
    double max_ext = ext_x;
    if (ext_y > max_ext) max_ext = ext_y;
    if (ext_z > max_ext) max_ext = ext_z;
    if (!(max_ext > 1e-7) || !isfinite(max_ext)) return GARNET_TET_ERR_DEGENERATE;

    /* Safe padding ensures flat/planar meshes still yield well-conditioned tetrahedra. */
    const double pad = max_ext * (double)pad_ratio;
    const double min_axis = max_ext * 0.05;
    const double pad_x = (ext_x < min_axis) ? 0.5 * (min_axis - ext_x) + pad : pad;
    const double pad_y = (ext_y < min_axis) ? 0.5 * (min_axis - ext_y) + pad : pad;
    const double pad_z = (ext_z < min_axis) ? 0.5 * (min_axis - ext_z) + pad : pad;

    const garnet_tet_vertex_t aabb_min = {
        (float)(min_x - pad_x), (float)(min_y - pad_y), (float)(min_z - pad_z)
    };
    const garnet_tet_vertex_t aabb_max = {
        (float)(max_x + pad_x), (float)(max_y + pad_y), (float)(max_z + pad_z)
    };

    const double span_x = (double)aabb_max.x - (double)aabb_min.x;
    const double span_y = (double)aabb_max.y - (double)aabb_min.y;
    const double span_z = (double)aabb_max.z - (double)aabb_min.z;
    double max_span = span_x;
    if (span_y > max_span) max_span = span_y;
    if (span_z > max_span) max_span = span_z;

    if (auto_grid) {
        const uint32_t target = (opts && opts->target_tris_per_tet > 0u) ? opts->target_tris_per_tet : 128u;
        const double desired_tets = (double)tri_count / (double)target;
        const uint32_t n_max = clamp_u32((uint32_t)llround(sqrt(desired_tets > 1.0 ? desired_tets / 4.0 : 1.0)), 2u, 32u);
        nx = clamp_u32((uint32_t)llround((double)n_max * (span_x / max_span)), 1u, 32u);
        ny = clamp_u32((uint32_t)llround((double)n_max * (span_y / max_span)), 1u, 32u);
        nz = clamp_u32((uint32_t)llround((double)n_max * (span_z / max_span)), 1u, 32u);
    }

    const uint32_t vx = nx + 1u;
    const uint32_t vy = ny + 1u;
    const uint32_t vz = nz + 1u;
    const uint32_t total_grid_verts = vx * vy * vz;
    const uint32_t total_grid_cells = 6u * nx * ny * nz;

    const double dx = span_x / (double)nx;
    const double dy = span_y / (double)ny;
    const double dz = span_z / (double)nz;
    const double inv_dx = 1.0 / dx;
    const double inv_dy = 1.0 / dy;
    const double inv_dz = 1.0 / dz;
    const double area_eps = 1e-14 * max_span * max_span;

    uint32_t *cell_tri_counts = (uint32_t *)calloc(total_grid_cells, sizeof(uint32_t));
    uint32_t *cell_remap = (uint32_t *)malloc(total_grid_cells * sizeof(uint32_t));
    uint32_t *vert_remap = (uint32_t *)malloc(total_grid_verts * sizeof(uint32_t));
    size_t clip_cap = (size_t)tri_count * 2u;
    if (clip_cap < 64u) clip_cap = 64u;
    clip_tri_t *clips = (clip_tri_t *)malloc(clip_cap * sizeof(clip_tri_t));
    size_t clip_count = 0u;

    if (!cell_tri_counts || !cell_remap || !vert_remap || !clips) {
        free(cell_tri_counts);
        free(cell_remap);
        free(vert_remap);
        free(clips);
        return GARNET_TET_ERR_ALLOC;
    }

    /* Precompute local-cell rest inverse matrices for the 6 Freudenthal simplices in a
     * unit hex cell scaled by (dx, dy, dz) — every grid hex has identical shape up to translation. */
    double local_inv[6][3][4];
    vec3d_t face_outward[6][4];
    const garnet_tet_vertex_t unit_corners[8] = {
        { 0.0f, 0.0f, 0.0f }, { (float)dx, 0.0f, 0.0f },
        { 0.0f, (float)dy, 0.0f }, { (float)dx, (float)dy, 0.0f },
        { 0.0f, 0.0f, (float)dz }, { (float)dx, 0.0f, (float)dz },
        { 0.0f, (float)dy, (float)dz }, { (float)dx, (float)dy, (float)dz },
    };
    for (uint32_t t = 0u; t < 6u; ++t) {
        const vec3d_t p0 = v3_from(unit_corners[k_freudenthal_tets[t][0]]);
        const vec3d_t p1 = v3_from(unit_corners[k_freudenthal_tets[t][1]]);
        const vec3d_t p2 = v3_from(unit_corners[k_freudenthal_tets[t][2]]);
        const vec3d_t p3 = v3_from(unit_corners[k_freudenthal_tets[t][3]]);
        const vec3d_t e1 = v3_sub(p1, p0);
        const vec3d_t e2 = v3_sub(p2, p0);
        const vec3d_t e3 = v3_sub(p3, p0);
        const vec3d_t c1 = v3_cross(e3, e2);
        const vec3d_t c2 = v3_cross(e1, e3);
        const vec3d_t c3 = v3_cross(e2, e1);
        face_outward[t][0] = (vec3d_t){ -(c1.x + c2.x + c3.x), -(c1.y + c2.y + c3.y), -(c1.z + c2.z + c3.z) };
        face_outward[t][1] = c1;
        face_outward[t][2] = c2;
        face_outward[t][3] = c3;
        garnet_tet_err_t linv_err = compute_rest_inv_d(
            unit_corners[k_freudenthal_tets[t][0]], unit_corners[k_freudenthal_tets[t][1]],
            unit_corners[k_freudenthal_tets[t][2]], unit_corners[k_freudenthal_tets[t][3]],
            (double)GARNET_TET_MIN_DET_DEFAULT, local_inv[t]);
        if (linv_err != GARNET_TET_OK) {
            free(cell_tri_counts);
            free(cell_remap);
            free(vert_remap);
            free(clips);
            return linv_err;
        }
    }

    /* Pass 1: Clip each mesh triangle against every overlapping Freudenthal tetrahedron. */
    garnet_tet_err_t build_err = GARNET_TET_OK;
    for (uint32_t ti = 0u; ti < tri_count && build_err == GARNET_TET_OK; ++ti) {
        const garnet_tet_vertex_t tri_p[3] = {
            positions[indices[ti * 3u + 0u]],
            positions[indices[ti * 3u + 1u]],
            positions[indices[ti * 3u + 2u]],
        };
        double tmin_x = tri_p[0].x, tmax_x = tri_p[0].x;
        double tmin_y = tri_p[0].y, tmax_y = tri_p[0].y;
        double tmin_z = tri_p[0].z, tmax_z = tri_p[0].z;
        for (uint32_t k = 1u; k < 3u; ++k) {
            if (tri_p[k].x < tmin_x) tmin_x = tri_p[k].x;
            if (tri_p[k].x > tmax_x) tmax_x = tri_p[k].x;
            if (tri_p[k].y < tmin_y) tmin_y = tri_p[k].y;
            if (tri_p[k].y > tmax_y) tmax_y = tri_p[k].y;
            if (tri_p[k].z < tmin_z) tmin_z = tri_p[k].z;
            if (tri_p[k].z > tmax_z) tmax_z = tri_p[k].z;
        }

        const uint32_t ix0 = clamp_grid_idx(tmin_x, aabb_min.x, inv_dx, nx);
        const uint32_t ix1 = clamp_grid_idx(tmax_x, aabb_min.x, inv_dx, nx);
        const uint32_t iy0 = clamp_grid_idx(tmin_y, aabb_min.y, inv_dy, ny);
        const uint32_t iy1 = clamp_grid_idx(tmax_y, aabb_min.y, inv_dy, ny);
        const uint32_t iz0 = clamp_grid_idx(tmin_z, aabb_min.z, inv_dz, nz);
        const uint32_t iz1 = clamp_grid_idx(tmax_z, aabb_min.z, inv_dz, nz);

        for (uint32_t iz = iz0; iz <= iz1 && build_err == GARNET_TET_OK; ++iz) {
            const double cell_oz = (double)aabb_min.z + (double)iz * dz;
            for (uint32_t iy = iy0; iy <= iy1 && build_err == GARNET_TET_OK; ++iy) {
                const double cell_oy = (double)aabb_min.y + (double)iy * dy;
                for (uint32_t ix = ix0; ix <= ix1 && build_err == GARNET_TET_OK; ++ix) {
                    const double cell_ox = (double)aabb_min.x + (double)ix * dx;
                    const uint32_t hex_idx = (iz * ny + iy) * nx + ix;

                    double lp[3][3];
                    for (uint32_t k = 0u; k < 3u; ++k) {
                        lp[k][0] = (double)tri_p[k].x - cell_ox;
                        lp[k][1] = (double)tri_p[k].y - cell_oy;
                        lp[k][2] = (double)tri_p[k].z - cell_oz;
                    }

                    for (uint32_t lt = 0u; lt < 6u; ++lt) {
                        bary4d_t tri_bary[3];
                        for (uint32_t k = 0u; k < 3u; ++k) {
                            const double u = local_inv[lt][0][0] * lp[k][0] + local_inv[lt][0][1] * lp[k][1] +
                                             local_inv[lt][0][2] * lp[k][2] + local_inv[lt][0][3];
                            const double v = local_inv[lt][1][0] * lp[k][0] + local_inv[lt][1][1] * lp[k][1] +
                                             local_inv[lt][1][2] * lp[k][2] + local_inv[lt][1][3];
                            const double w = local_inv[lt][2][0] * lp[k][0] + local_inv[lt][2][1] * lp[k][1] +
                                             local_inv[lt][2][2] * lp[k][2] + local_inv[lt][2][3];
                            tri_bary[k].b[0] = 1.0 - u - v - w;
                            tri_bary[k].b[1] = u;
                            tri_bary[k].b[2] = v;
                            tri_bary[k].b[3] = w;
                        }

                        bary4d_t poly[8];
                        const uint32_t poly_n = clip_tri_to_unit_tet(tri_bary, poly);
                        if (poly_n < 3u) continue;

                        /* Deterministic tie-break for triangles coplanar with a shared tet face. */
                        bool skip_coplanar = false;
                        for (uint32_t plane = 0u; plane < 4u; ++plane) {
                            bool all_on = true;
                            for (uint32_t k = 0u; k < poly_n; ++k) {
                                if (poly[k].b[plane] > 1e-9) { all_on = false; break; }
                            }
                            if (all_on && !lex_positive(face_outward[lt][plane])) {
                                skip_coplanar = true;
                                break;
                            }
                        }
                        if (skip_coplanar) continue;

                        /* Reconstruct rest positions from clipped barycentric coordinates. */
                        vec3d_t tet_r[4];
                        for (uint32_t c = 0u; c < 4u; ++c) {
                            const uint8_t mask = k_freudenthal_tets[lt][c];
                            tet_r[c] = (vec3d_t){
                                cell_ox + ((mask & 1u) ? dx : 0.0),
                                cell_oy + ((mask & 2u) ? dy : 0.0),
                                cell_oz + ((mask & 4u) ? dz : 0.0),
                            };
                        }

                        vec3d_t poly_rest[8];
                        for (uint32_t k = 0u; k < poly_n; ++k) {
                            poly_rest[k] = (vec3d_t){
                                poly[k].b[0] * tet_r[0].x + poly[k].b[1] * tet_r[1].x +
                                poly[k].b[2] * tet_r[2].x + poly[k].b[3] * tet_r[3].x,
                                poly[k].b[0] * tet_r[0].y + poly[k].b[1] * tet_r[1].y +
                                poly[k].b[2] * tet_r[2].y + poly[k].b[3] * tet_r[3].y,
                                poly[k].b[0] * tet_r[0].z + poly[k].b[1] * tet_r[1].z +
                                poly[k].b[2] * tet_r[2].z + poly[k].b[3] * tet_r[3].z,
                            };
                        }

                        const uint32_t gcell = hex_idx * 6u + lt;
                        for (uint32_t f = 1u; f + 1u < poly_n; ++f) {
                            const vec3d_t a = poly_rest[0];
                            const vec3d_t b = poly_rest[f];
                            const vec3d_t c = poly_rest[f + 1u];
                            const double area2 = v3_len(v3_cross(v3_sub(b, a), v3_sub(c, a)));
                            if (!(area2 > area_eps)) continue;

                            if (clip_count == clip_cap) {
                                size_t new_cap = clip_cap * 2u;
                                clip_tri_t *grown = (clip_tri_t *)realloc(clips, new_cap * sizeof(clip_tri_t));
                                if (!grown) { build_err = GARNET_TET_ERR_ALLOC; break; }
                                clips = grown;
                                clip_cap = new_cap;
                            }

                            clip_tri_t *dst_tri = &clips[clip_count++];
                            dst_tri->grid_cell_id = gcell;
                            dst_tri->src_tri = ti;
                            const uint32_t fi[3] = { 0u, f, f + 1u };
                            for (uint32_t k = 0u; k < 3u; ++k) {
                                const uint32_t pk = fi[k];
                                dst_tri->rest[k] = (garnet_tet_vertex_t){
                                    (float)poly_rest[pk].x, (float)poly_rest[pk].y, (float)poly_rest[pk].z
                                };
                                dst_tri->unit[k] = (garnet_tet_vertex_t){
                                    (float)poly[pk].b[1], (float)poly[pk].b[2], (float)poly[pk].b[3]
                                };
                            }
                            cell_tri_counts[gcell]++;
                        }
                    }
                }
            }
        }
    }

    if (build_err != GARNET_TET_OK || clip_count == 0u || clip_count > (size_t)(UINT32_MAX / 3u)) {
        free(cell_tri_counts);
        free(cell_remap);
        free(vert_remap);
        free(clips);
        if (build_err != GARNET_TET_OK) return build_err;
        return clip_count == 0u ? GARNET_TET_ERR_EMPTY : GARNET_TET_ERR_OUT_OF_RANGE;
    }

    /* Pass 2: Prune empty tetrahedra and compact active cage vertices. */
    memset(cell_remap, 0xff, total_grid_cells * sizeof(uint32_t));
    memset(vert_remap, 0xff, total_grid_verts * sizeof(uint32_t));

    uint32_t occ_cells = 0u;
    uint32_t occ_verts = 0u;
    for (uint32_t iz = 0u; iz < nz; ++iz) {
        for (uint32_t iy = 0u; iy < ny; ++iy) {
            for (uint32_t ix = 0u; ix < nx; ++ix) {
                const uint32_t hex_idx = (iz * ny + iy) * nx + ix;
                for (uint32_t lt = 0u; lt < 6u; ++lt) {
                    const uint32_t gcell = hex_idx * 6u + lt;
                    if (cell_tri_counts[gcell] == 0u) continue;
                    cell_remap[gcell] = occ_cells++;
                    for (uint32_t c = 0u; c < 4u; ++c) {
                        const uint8_t mask = k_freudenthal_tets[lt][c];
                        const uint32_t gv = grid_vert_index(
                            ix + (mask & 1u), iy + ((mask >> 1u) & 1u), iz + ((mask >> 2u) & 1u), vx, vy);
                        if (vert_remap[gv] == UINT32_MAX) vert_remap[gv] = occ_verts++;
                    }
                }
            }
        }
    }

    const uint32_t emb_tris = (uint32_t)clip_count;
    const uint32_t emb_verts = emb_tris * 3u;

    cage_out->grid_nx = nx;
    cage_out->grid_ny = ny;
    cage_out->grid_nz = nz;
    cage_out->aabb_min = aabb_min;
    cage_out->aabb_max = aabb_max;
    cage_out->cage_vert_count = occ_verts;
    cage_out->cell_count = occ_cells;
    cage_out->total_grid_cells = total_grid_cells;
    cage_out->embedded_vert_count = emb_verts;
    cage_out->embedded_tri_count = emb_tris;

    cage_out->cage_verts = (garnet_tet_vertex_t *)malloc(occ_verts * sizeof(garnet_tet_vertex_t));
    cage_out->cells = (garnet_tet_cell_t *)malloc(occ_cells * sizeof(garnet_tet_cell_t));
    cage_out->rest_inv = (garnet_tet_mat3x4_t *)malloc(occ_cells * sizeof(garnet_tet_mat3x4_t));
    cage_out->ranges = (garnet_tet_cell_range_t *)malloc(occ_cells * sizeof(garnet_tet_cell_range_t));
    cage_out->embedded_rest_verts = (garnet_tet_vertex_t *)malloc(emb_verts * sizeof(garnet_tet_vertex_t));
    cage_out->embedded_unit_verts = (garnet_tet_vertex_t *)malloc(emb_verts * sizeof(garnet_tet_vertex_t));
    cage_out->embedded_indices = (uint32_t *)malloc((size_t)emb_tris * 3u * sizeof(uint32_t));
    cage_out->embedded_src_tri = (uint32_t *)malloc(emb_tris * sizeof(uint32_t));
    uint32_t *write_cursor = (uint32_t *)calloc(occ_cells, sizeof(uint32_t));

    if (!cage_out->cage_verts || !cage_out->cells || !cage_out->rest_inv || !cage_out->ranges ||
        !cage_out->embedded_rest_verts || !cage_out->embedded_unit_verts ||
        !cage_out->embedded_indices || !cage_out->embedded_src_tri || !write_cursor) {
        free(write_cursor);
        free(cell_tri_counts);
        free(cell_remap);
        free(vert_remap);
        free(clips);
        garnet_tet_cage_free(cage_out);
        return GARNET_TET_ERR_ALLOC;
    }

    for (uint32_t iz = 0u; iz < vz; ++iz) {
        for (uint32_t iy = 0u; iy < vy; ++iy) {
            for (uint32_t ix = 0u; ix < vx; ++ix) {
                const uint32_t gv = grid_vert_index(ix, iy, iz, vx, vy);
                const uint32_t cv = vert_remap[gv];
                if (cv != UINT32_MAX) {
                    cage_out->cage_verts[cv] = grid_vert_pos(ix, iy, iz, aabb_min, dx, dy, dz);
                }
            }
        }
    }

    uint32_t tri_offset = 0u;
    for (uint32_t iz = 0u; iz < nz; ++iz) {
        for (uint32_t iy = 0u; iy < ny; ++iy) {
            for (uint32_t ix = 0u; ix < nx; ++ix) {
                const uint32_t hex_idx = (iz * ny + iy) * nx + ix;
                for (uint32_t lt = 0u; lt < 6u; ++lt) {
                    const uint32_t gcell = hex_idx * 6u + lt;
                    const uint32_t oc = cell_remap[gcell];
                    if (oc == UINT32_MAX) continue;

                    garnet_tet_cell_t cell;
                    for (uint32_t c = 0u; c < 4u; ++c) {
                        const uint8_t mask = k_freudenthal_tets[lt][c];
                        const uint32_t gv = grid_vert_index(
                            ix + (mask & 1u), iy + ((mask >> 1u) & 1u), iz + ((mask >> 2u) & 1u), vx, vy);
                        cell.v[c] = vert_remap[gv];
                    }
                    cage_out->cells[oc] = cell;
                    garnet_tet_err_t inv_err = garnet_tet_compute_rest_inverse(
                        cage_out->cage_verts, occ_verts, cell, 0.0f, &cage_out->rest_inv[oc]);
                    if (inv_err != GARNET_TET_OK) {
                        free(write_cursor);
                        free(cell_tri_counts);
                        free(cell_remap);
                        free(vert_remap);
                        free(clips);
                        garnet_tet_cage_free(cage_out);
                        return inv_err;
                    }

                    const uint32_t tc = cell_tri_counts[gcell];
                    cage_out->ranges[oc] = (garnet_tet_cell_range_t){
                        .first_triangle = tri_offset,
                        .triangle_count = tc,
                        .first_vertex = tri_offset * 3u,
                        .vertex_count = tc * 3u,
                    };
                    tri_offset += tc;
                }
            }
        }
    }

    /* Pass 3: Scatter clipped triangles contiguously per occupied cell with cell-local indices. */
    for (size_t i = 0u; i < clip_count; ++i) {
        const uint32_t oc = cell_remap[clips[i].grid_cell_id];
        const uint32_t local_tri = write_cursor[oc]++;
        const uint32_t global_tri = cage_out->ranges[oc].first_triangle + local_tri;
        const uint32_t global_vbase = global_tri * 3u;
        const uint32_t local_vbase = local_tri * 3u;

        cage_out->embedded_src_tri[global_tri] = clips[i].src_tri;
        for (uint32_t k = 0u; k < 3u; ++k) {
            cage_out->embedded_rest_verts[global_vbase + k] = clips[i].rest[k];
            cage_out->embedded_unit_verts[global_vbase + k] = clips[i].unit[k];
            cage_out->embedded_indices[global_vbase + k] = local_vbase + k;
        }
    }

    free(write_cursor);
    free(cell_tri_counts);
    free(cell_remap);
    free(vert_remap);
    free(clips);
    return GARNET_TET_OK;
}

void garnet_tet_cage_free(garnet_tet_cage_t *cage) {
    if (!cage) return;
    free(cage->cage_verts);
    free(cage->cells);
    free(cage->rest_inv);
    free(cage->ranges);
    free(cage->embedded_rest_verts);
    free(cage->embedded_unit_verts);
    free(cage->embedded_indices);
    free(cage->embedded_src_tri);
    memset(cage, 0, sizeof(*cage));
}
