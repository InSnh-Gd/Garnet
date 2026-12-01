/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Garnet contributors
 *
 * Host C11 verification suite for garnet_tet_cages:
 *   1. Determinant / signed-volume fail-closed validation (degenerate, inverted, NaN, OOB)
 *   2. Watertight Freudenthal grid cage generation, area conservation, empty-tet pruning
 *   3. Exact round-trip parity: eval_deformed_point vs T_i * rest_vertex (< 1e-5)
 *      under mild bend and severe 90-degree twist + shear
 *   4. Plane-offset stabilization (eps = 0 vs GARNET_TET_DEFAULT_EPS & explicit geometric shift)
 *      and Metal 4x3 column-major MTLAccelerationStructureInstanceDescriptor packing
 *   5. Hardware-calibrated mode advisor crossover tests across detail, chars, and MLAS
 */

#include "garnet_tet_cages.h"

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static float v3_dist(garnet_tet_vertex_t a, garnet_tet_vertex_t b) {
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    float dz = a.z - b.z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

static double tri_area(garnet_tet_vertex_t a, garnet_tet_vertex_t b, garnet_tet_vertex_t c) {
    double abx = (double)b.x - (double)a.x;
    double aby = (double)b.y - (double)a.y;
    double abz = (double)b.z - (double)a.z;
    double acx = (double)c.x - (double)a.x;
    double acy = (double)c.y - (double)a.y;
    double acz = (double)c.z - (double)a.z;
    double cx = aby * acz - abz * acy;
    double cy = abz * acx - abx * acz;
    double cz = abx * acy - aby * acx;
    return 0.5 * sqrt(cx * cx + cy * cy + cz * cz);
}

/* Procedurally generate a non-convex rippled torus mesh so empty-tet pruning is heavily exercised. */
static void make_rippled_torus(uint32_t seg_u, uint32_t seg_v,
                               garnet_tet_vertex_t **verts_out, uint32_t *vcount_out,
                               uint32_t **indices_out, uint32_t *tcount_out) {
    const uint32_t vcount = seg_u * seg_v;
    const uint32_t tcount = seg_u * seg_v * 2u;
    garnet_tet_vertex_t *verts = (garnet_tet_vertex_t *)malloc(vcount * sizeof(*verts));
    uint32_t *idx = (uint32_t *)malloc((size_t)tcount * 3u * sizeof(*idx));
    assert(verts && idx);

    for (uint32_t iu = 0u; iu < seg_u; ++iu) {
        double u = (2.0 * M_PI * (double)iu) / (double)seg_u;
        for (uint32_t iv = 0u; iv < seg_v; ++iv) {
            double v = (2.0 * M_PI * (double)iv) / (double)seg_v;
            double R = 1.0 + 0.08 * sin(3.0 * u);
            double r = 0.28 + 0.04 * cos(5.0 * u + 2.0 * v);
            double x = (R + r * cos(v)) * cos(u);
            double y = r * sin(v) + 0.12 * sin(2.0 * u);
            double z = (R + r * cos(v)) * sin(u);
            verts[iu * seg_v + iv] = (garnet_tet_vertex_t){ (float)x, (float)y, (float)z };
        }
    }

    uint32_t ti = 0u;
    for (uint32_t iu = 0u; iu < seg_u; ++iu) {
        uint32_t iu1 = (iu + 1u) % seg_u;
        for (uint32_t iv = 0u; iv < seg_v; ++iv) {
            uint32_t iv1 = (iv + 1u) % seg_v;
            uint32_t i00 = iu * seg_v + iv;
            uint32_t i10 = iu1 * seg_v + iv;
            uint32_t i11 = iu1 * seg_v + iv1;
            uint32_t i01 = iu * seg_v + iv1;
            idx[ti * 3u + 0u] = i00;
            idx[ti * 3u + 1u] = i10;
            idx[ti * 3u + 2u] = i11;
            ti++;
            idx[ti * 3u + 0u] = i00;
            idx[ti * 3u + 1u] = i11;
            idx[ti * 3u + 2u] = i01;
            ti++;
        }
    }
    assert(ti == tcount);

    *verts_out = verts;
    *vcount_out = vcount;
    *indices_out = idx;
    *tcount_out = tcount;
}

static garnet_tet_vertex_t deform_mild_bend(garnet_tet_vertex_t p) {
    /* Smooth quadratic arch bend + slight squash, preserves positive Jacobian everywhere. */
    float bx = p.x;
    float by = p.y + 0.18f * p.x * p.x - 0.08f * p.z;
    float bz = p.z * 1.05f + 0.06f * p.y;
    return (garnet_tet_vertex_t){ bx, by, bz };
}

static garnet_tet_vertex_t deform_severe_twist_shear(garnet_tet_vertex_t p) {
    /* 90-degree axial twist across X in [-1.5, 1.5] + non-uniform shear + translation.
     * Note: pure twist around X preserves det(J) == 1 identically, while linear shear
     * with positive diagonal keeps det(J) strictly positive for every tet. */
    float theta = (float)(M_PI * 0.5) * (p.x / 1.5f);
    float ct = cosf(theta);
    float st = sinf(theta);
    float ry = ct * p.y - st * p.z;
    float rz = st * p.y + ct * p.z;
    float sx = 1.15f * p.x + 0.18f * ry + 0.42f;
    float sy = 0.92f * ry + 0.12f * rz - 0.25f;
    float sz = 1.08f * rz + 0.31f;
    return (garnet_tet_vertex_t){ sx, sy, sz };
}

static void test_validation_fail_closed(void) {
    const garnet_tet_vertex_t unit[5] = {
        { 0.0f, 0.0f, 0.0f },
        { 1.0f, 0.0f, 0.0f },
        { 0.0f, 1.0f, 0.0f },
        { 0.0f, 0.0f, 1.0f },
        { 0.5f, 0.5f, 0.0f }, /* coplanar with v0,v1,v2 */
    };

    float vol = garnet_tet_cell_volume(unit[0], unit[1], unit[2], unit[3]);
    assert(fabsf(vol - (1.0f / 6.0f)) < 1e-6f);

    /* Positive valid cell. */
    float det = 0.0f;
    garnet_tet_cell_t ok_cell = { { 0u, 1u, 2u, 3u } };
    assert(garnet_tet_validate_cell(unit, 5u, ok_cell, 0.0f, &det) == GARNET_TET_OK);
    assert(fabsf(det - 1.0f) < 1e-6f);

    /* Coplanar / degenerate cell (det == 0). */
    garnet_tet_cell_t flat_cell = { { 0u, 1u, 2u, 4u } };
    assert(garnet_tet_validate_cell(unit, 5u, flat_cell, 0.0f, &det) == GARNET_TET_ERR_DEGENERATE);
    assert(fabsf(det) < 1e-7f);

    /* Inverted cell (swap v2 and v3 -> det == -1). */
    garnet_tet_cell_t inv_cell = { { 0u, 1u, 3u, 2u } };
    assert(garnet_tet_validate_cell(unit, 5u, inv_cell, 0.0f, &det) == GARNET_TET_ERR_INVERTED);
    assert(fabsf(det + 1.0f) < 1e-6f);

    /* Near-degenerate sliver rejected by explicit min_det. */
    garnet_tet_vertex_t sliver[4] = {
        { 0.0f, 0.0f, 0.0f },
        { 1.0f, 0.0f, 0.0f },
        { 0.0f, 1.0f, 0.0f },
        { 0.0f, 0.0f, 1e-6f },
    };
    assert(garnet_tet_validate_cell(sliver, 4u, ok_cell, 1e-5f, &det) == GARNET_TET_ERR_DEGENERATE);
    assert(garnet_tet_validate_cell(sliver, 4u, ok_cell, 1e-7f, &det) == GARNET_TET_OK);

    /* Out-of-range index and non-finite coordinates. */
    garnet_tet_cell_t oob_cell = { { 0u, 1u, 2u, 99u } };
    assert(garnet_tet_validate_cell(unit, 5u, oob_cell, 0.0f, NULL) == GARNET_TET_ERR_OUT_OF_RANGE);

    garnet_tet_vertex_t nan_verts[4] = {
        { 0.0f, 0.0f, 0.0f },
        { 1.0f, 0.0f, 0.0f },
        { 0.0f, NAN, 0.0f },
        { 0.0f, 0.0f, 1.0f },
    };
    assert(isnan(garnet_tet_cell_volume(nan_verts[0], nan_verts[1], nan_verts[2], nan_verts[3])));
    assert(garnet_tet_validate_cell(nan_verts, 4u, ok_cell, 0.0f, NULL) == GARNET_TET_ERR_NONFINITE);

    /* Affine solver fail-closed checks: inverted, degenerate, negative eps, NaN. */
    garnet_tet_mat3x4_t xf;
    assert(garnet_tet_compute_affine(NULL, unit[0], unit[1], unit[3], unit[2], 0.0f, 0.0f, &xf) ==
           GARNET_TET_ERR_INVERTED);
    assert(garnet_tet_compute_affine(NULL, unit[0], unit[1], unit[2], unit[4], 0.0f, 0.0f, &xf) ==
           GARNET_TET_ERR_DEGENERATE);
    assert(garnet_tet_compute_affine(NULL, unit[0], unit[1], unit[2], unit[3], -1e-6f, 0.0f, &xf) ==
           GARNET_TET_ERR_INVALID_ARG);
    assert(garnet_tet_compute_affine(NULL, unit[0], unit[1], unit[2], unit[3], NAN, 0.0f, &xf) ==
           GARNET_TET_ERR_NONFINITE);
    assert(garnet_tet_compute_affine(NULL, unit[0], unit[1], unit[2], unit[3], 0.0f, 0.0f, NULL) ==
           GARNET_TET_ERR_INVALID_ARG);

    /* Embed point fail-closed on degenerate tet and exact round-trip on valid tet. */
    garnet_tet_bary_t bary;
    assert(garnet_tet_embed_point(unit[0], unit[1], unit[2], unit[4],
                                  (garnet_tet_vertex_t){ 0.2f, 0.2f, 0.0f }, &bary) ==
           GARNET_TET_ERR_DEGENERATE);
    garnet_tet_vertex_t probe = { 0.21f, 0.34f, 0.19f };
    assert(garnet_tet_embed_point(unit[0], unit[1], unit[2], unit[3], probe, &bary) == GARNET_TET_OK);
    assert(fabsf(bary.u - probe.x) < 1e-6f && fabsf(bary.v - probe.y) < 1e-6f && fabsf(bary.w - probe.z) < 1e-6f);

    printf("PASS validation_fail_closed\n");
}

static void test_freudenthal_cage_and_deformations(void) {
    garnet_tet_vertex_t *mesh_verts = NULL;
    uint32_t *mesh_idx = NULL;
    uint32_t vcount = 0u, tcount = 0u;
    make_rippled_torus(40u, 24u, &mesh_verts, &vcount, &mesh_idx, &tcount);
    assert(tcount == 1920u);

    double input_area = 0.0;
    for (uint32_t t = 0u; t < tcount; ++t) {
        input_area += tri_area(mesh_verts[mesh_idx[t * 3u + 0u]],
                               mesh_verts[mesh_idx[t * 3u + 1u]],
                               mesh_verts[mesh_idx[t * 3u + 2u]]);
    }

    garnet_tet_grid_opts_t opts = {
        .nx = 8u, .ny = 6u, .nz = 8u,
        .target_tris_per_tet = 0u,
        .padding_ratio = 0.02f,
    };
    garnet_tet_cage_t cage;
    garnet_tet_err_t err = garnet_tet_build_grid_cage(mesh_verts, vcount, mesh_idx, tcount, &opts, &cage);
    assert(err == GARNET_TET_OK);
    assert(cage.total_grid_cells == 6u * 8u * 6u * 8u);
    /* Rippled torus has a central hole and empty corners -> significant empty-tet pruning. */
    assert(cage.cell_count > 0u && cage.cell_count < cage.total_grid_cells / 2u);
    assert(cage.cage_vert_count < (opts.nx + 1u) * (opts.ny + 1u) * (opts.nz + 1u));
    assert(cage.embedded_tri_count >= tcount);

    /* Verify watertight area conservation and strict barycentric containment. */
    double clipped_area = 0.0;
    uint32_t sum_tris = 0u;
    for (uint32_t ci = 0u; ci < cage.cell_count; ++ci) {
        float det = 0.0f;
        assert(garnet_tet_validate_cell(cage.cage_verts, cage.cage_vert_count, cage.cells[ci], 0.0f, &det) ==
               GARNET_TET_OK);
        assert(det > 0.0f);

        garnet_tet_cell_range_t r = cage.ranges[ci];
        assert(r.triangle_count > 0u);
        assert(r.first_triangle == sum_tris);
        sum_tris += r.triangle_count;

        for (uint32_t lt = 0u; lt < r.triangle_count; ++lt) {
            uint32_t gtri = r.first_triangle + lt;
            assert(cage.embedded_src_tri[gtri] < tcount);
            uint32_t i0 = cage.embedded_indices[gtri * 3u + 0u];
            uint32_t i1 = cage.embedded_indices[gtri * 3u + 1u];
            uint32_t i2 = cage.embedded_indices[gtri * 3u + 2u];
            assert(i0 < r.vertex_count && i1 < r.vertex_count && i2 < r.vertex_count);

            garnet_tet_vertex_t p0 = cage.embedded_rest_verts[r.first_vertex + i0];
            garnet_tet_vertex_t p1 = cage.embedded_rest_verts[r.first_vertex + i1];
            garnet_tet_vertex_t p2 = cage.embedded_rest_verts[r.first_vertex + i2];
            clipped_area += tri_area(p0, p1, p2);

            for (uint32_t k = 0u; k < 3u; ++k) {
                uint32_t lv = cage.embedded_indices[gtri * 3u + k];
                garnet_tet_vertex_t uv = cage.embedded_unit_verts[r.first_vertex + lv];
                float w0 = 1.0f - uv.x - uv.y - uv.z;
                assert(uv.x >= -1e-5f && uv.x <= 1.0f + 1e-5f);
                assert(uv.y >= -1e-5f && uv.y <= 1.0f + 1e-5f);
                assert(uv.z >= -1e-5f && uv.z <= 1.0f + 1e-5f);
                assert(w0   >= -1e-5f && w0   <= 1.0f + 1e-5f);
            }
        }
    }
    assert(sum_tris == cage.embedded_tri_count);
    double rel_area_err = fabs(clipped_area - input_area) / input_area;
    assert(rel_area_err < 1e-4);

    /* Round-trip identity under BOTH mild bend and severe 90-degree twist + shear. */
    garnet_tet_vertex_t *def_verts = (garnet_tet_vertex_t *)malloc(cage.cage_vert_count * sizeof(*def_verts));
    assert(def_verts);

    for (int mode = 0; mode < 2; ++mode) {
        for (uint32_t vi = 0u; vi < cage.cage_vert_count; ++vi) {
            def_verts[vi] = (mode == 0) ? deform_mild_bend(cage.cage_verts[vi])
                                        : deform_severe_twist_shear(cage.cage_verts[vi]);
        }

        float max_err_rest = 0.0f;
        float max_err_unit = 0.0f;
        for (uint32_t ci = 0u; ci < cage.cell_count; ++ci) {
            const garnet_tet_cell_t cell = cage.cells[ci];
            const garnet_tet_vertex_t d0 = def_verts[cell.v[0]];
            const garnet_tet_vertex_t d1 = def_verts[cell.v[1]];
            const garnet_tet_vertex_t d2 = def_verts[cell.v[2]];
            const garnet_tet_vertex_t d3 = def_verts[cell.v[3]];

            garnet_tet_mat3x4_t t_rest, t_unit;
            assert(garnet_tet_compute_affine(&cage.rest_inv[ci], d0, d1, d2, d3, 0.0f, 0.0f, &t_rest) ==
                   GARNET_TET_OK);
            assert(garnet_tet_compute_affine(NULL, d0, d1, d2, d3, 0.0f, 0.0f, &t_unit) == GARNET_TET_OK);

            const garnet_tet_cell_range_t r = cage.ranges[ci];
            for (uint32_t lv = 0u; lv < r.vertex_count; ++lv) {
                garnet_tet_vertex_t pr = cage.embedded_rest_verts[r.first_vertex + lv];
                garnet_tet_vertex_t pu = cage.embedded_unit_verts[r.first_vertex + lv];
                garnet_tet_bary_t bary = { pu.x, pu.y, pu.z };

                garnet_tet_vertex_t gt = garnet_tet_eval_deformed_point(d0, d1, d2, d3, bary);
                garnet_tet_vertex_t got_rest = garnet_tet_mat3x4_transform_point(&t_rest, pr);
                garnet_tet_vertex_t got_unit = garnet_tet_mat3x4_transform_point(&t_unit, pu);

                float er = v3_dist(gt, got_rest);
                float eu = v3_dist(gt, got_unit);
                if (er > max_err_rest) max_err_rest = er;
                if (eu > max_err_unit) max_err_unit = eu;
            }
        }
        assert(max_err_rest < 1e-5f);
        assert(max_err_unit < 1e-5f);
        printf("PASS deform_mode_%d max_err_rest=%.2e max_err_unit=%.2e\n",
               mode, (double)max_err_rest, (double)max_err_unit);
    }

    /* Auto-sized grid mode and flat 2D planar mesh padding safety. */
    garnet_tet_cage_t auto_cage;
    assert(garnet_tet_build_grid_cage(mesh_verts, vcount, mesh_idx, tcount, NULL, &auto_cage) == GARNET_TET_OK);
    assert(auto_cage.cell_count > 0u && auto_cage.embedded_tri_count >= tcount);
    garnet_tet_cage_free(&auto_cage);

    const garnet_tet_vertex_t quad_v[4] = {
        { -1.0f, -1.0f, 0.0f }, { 1.0f, -1.0f, 0.0f }, { 1.0f, 1.0f, 0.0f }, { -1.0f, 1.0f, 0.0f }
    };
    const uint32_t quad_i[6] = { 0u, 1u, 2u, 0u, 2u, 3u };
    garnet_tet_cage_t flat_cage;
    assert(garnet_tet_build_grid_cage(quad_v, 4u, quad_i, 2u, NULL, &flat_cage) == GARNET_TET_OK);
    assert(flat_cage.cell_count > 0u);
    garnet_tet_cage_free(&flat_cage);

    /* Shared-face watertightness: any clipped vertex lying on a shared tet face must map
     * to the exact same deformed world position across both owning tetrahedra under twist+shear. */
    const garnet_tet_vertex_t span_v[3] = {
        { -0.9f, -0.3f, -0.2f }, { 0.9f, 0.4f, 0.3f }, { 0.0f, 0.8f, -0.5f }
    };
    const uint32_t span_i[3] = { 0u, 1u, 2u };
    garnet_tet_grid_opts_t span_opts = { .nx = 2u, .ny = 2u, .nz = 2u, .padding_ratio = 0.05f };
    garnet_tet_cage_t span_cage;
    assert(garnet_tet_build_grid_cage(span_v, 3u, span_i, 1u, &span_opts, &span_cage) == GARNET_TET_OK);
    assert(span_cage.cell_count >= 2u);

    garnet_tet_vertex_t *span_def = (garnet_tet_vertex_t *)malloc(span_cage.cage_vert_count * sizeof(*span_def));
    garnet_tet_mat3x4_t *span_xf = (garnet_tet_mat3x4_t *)malloc(span_cage.cell_count * sizeof(*span_xf));
    assert(span_def && span_xf);
    for (uint32_t vi = 0u; vi < span_cage.cage_vert_count; ++vi)
        span_def[vi] = deform_severe_twist_shear(span_cage.cage_verts[vi]);
    for (uint32_t ci = 0u; ci < span_cage.cell_count; ++ci) {
        const garnet_tet_cell_t c = span_cage.cells[ci];
        assert(garnet_tet_compute_affine(&span_cage.rest_inv[ci],
                                         span_def[c.v[0]], span_def[c.v[1]],
                                         span_def[c.v[2]], span_def[c.v[3]],
                                         0.0f, 0.0f, &span_xf[ci]) == GARNET_TET_OK);
    }
    uint32_t matched_seam_verts = 0u;
    for (uint32_t ca = 0u; ca < span_cage.cell_count; ++ca) {
        for (uint32_t cb = ca + 1u; cb < span_cage.cell_count; ++cb) {
            garnet_tet_cell_range_t ra = span_cage.ranges[ca];
            garnet_tet_cell_range_t rb = span_cage.ranges[cb];
            for (uint32_t va = 0u; va < ra.vertex_count; ++va) {
                garnet_tet_vertex_t pa = span_cage.embedded_rest_verts[ra.first_vertex + va];
                for (uint32_t vb = 0u; vb < rb.vertex_count; ++vb) {
                    garnet_tet_vertex_t pb = span_cage.embedded_rest_verts[rb.first_vertex + vb];
                    if (v3_dist(pa, pb) < 1e-5f) {
                        garnet_tet_vertex_t da = garnet_tet_mat3x4_transform_point(&span_xf[ca], pa);
                        garnet_tet_vertex_t db = garnet_tet_mat3x4_transform_point(&span_xf[cb], pb);
                        assert(v3_dist(da, db) < 1e-5f);
                        matched_seam_verts++;
                    }
                }
            }
        }
    }
    assert(matched_seam_verts > 0u);
    free(span_xf);
    free(span_def);
    garnet_tet_cage_free(&span_cage);

    /* Reject malformed grid options fail-closed. */
    garnet_tet_grid_opts_t bad_opts = { .nx = 4u, .ny = 0u, .nz = 4u };
    garnet_tet_cage_t bad_cage;
    assert(garnet_tet_build_grid_cage(quad_v, 4u, quad_i, 2u, &bad_opts, &bad_cage) ==
           GARNET_TET_ERR_INVALID_ARG);

    printf("PASS freudenthal_cage cells=%u/%u verts=%u area_err=%.2e\n",
           cage.cell_count, cage.total_grid_cells, cage.cage_vert_count, rel_area_err);

    free(def_verts);
    garnet_tet_cage_free(&cage);
    free(mesh_verts);
    free(mesh_idx);
}

static void test_plane_offset_and_metal_packing(void) {
    /* Asymmetric rest and deformed tetrahedron to test exact outward plane shift. */
    const garnet_tet_vertex_t rest[4] = {
        { -0.4f, 0.2f, -0.1f },
        {  0.9f, 0.3f,  0.1f },
        { -0.2f, 1.5f,  0.2f },
        {  0.1f, 0.4f,  1.2f },
    };
    const garnet_tet_vertex_t def[4] = {
        {  0.1f, -0.2f,  0.3f },
        {  1.6f,  0.4f,  0.1f },
        {  0.3f,  1.7f,  0.8f },
        {  0.2f,  0.1f,  1.9f },
    };
    const garnet_tet_cell_t cell = { { 0u, 1u, 2u, 3u } };
    garnet_tet_mat3x4_t rinv;
    assert(garnet_tet_compute_rest_inverse(rest, 4u, cell, 0.0f, &rinv) == GARNET_TET_OK);

    /* eps = 0 reproduces deformed vertices identically. */
    garnet_tet_mat3x4_t t0;
    assert(garnet_tet_compute_affine(&rinv, def[0], def[1], def[2], def[3], 0.0f, 0.0f, &t0) == GARNET_TET_OK);
    for (int k = 0; k < 4; ++k) {
        assert(v3_dist(garnet_tet_mat3x4_transform_point(&t0, rest[k]), def[k]) < 1e-6f);
    }

    /* Check exact perpendicular shift of all 4 face planes for BOTH GARNET_TET_DEFAULT_EPS and 1e-3f. */
    const float eps_cases[2] = { GARNET_TET_DEFAULT_EPS, 1e-3f };
    const int face_verts[4][3] = {
        { 1, 2, 3 }, /* face 0 opposite d0 */
        { 0, 3, 2 }, /* face 1 opposite d1 */
        { 0, 1, 3 }, /* face 2 opposite d2 */
        { 0, 2, 1 }, /* face 3 opposite d3 */
    };

    for (int ec = 0; ec < 2; ++ec) {
        const float eps = eps_cases[ec];
        garnet_tet_mat3x4_t te;
        assert(garnet_tet_compute_affine(&rinv, def[0], def[1], def[2], def[3], eps, 0.0f, &te) == GARNET_TET_OK);

        garnet_tet_vertex_t exp_d[4];
        for (int k = 0; k < 4; ++k) exp_d[k] = garnet_tet_mat3x4_transform_point(&te, rest[k]);

        for (int f = 0; f < 4; ++f) {
            const garnet_tet_vertex_t a = def[face_verts[f][0]];
            const garnet_tet_vertex_t b = def[face_verts[f][1]];
            const garnet_tet_vertex_t c = def[face_verts[f][2]];
            const garnet_tet_vertex_t opp = def[f];

            /* Compute outward unit normal of face f (away from opp). */
            double abx = b.x - a.x, aby = b.y - a.y, abz = b.z - a.z;
            double acx = c.x - a.x, acy = c.y - a.y, acz = c.z - a.z;
            double nx = aby * acz - abz * acy;
            double ny = abz * acx - abx * acz;
            double nz = abx * acy - aby * acx;
            double len = sqrt(nx * nx + ny * ny + nz * nz);
            nx /= len; ny /= len; nz /= len;
            double sign = nx * (a.x - opp.x) + ny * (a.y - opp.y) + nz * (a.z - opp.z);
            if (sign < 0.0) { nx = -nx; ny = -ny; nz = -nz; }

            for (int v = 0; v < 3; ++v) {
                int idx = face_verts[f][v];
                double shift = nx * (exp_d[idx].x - def[idx].x) +
                               ny * (exp_d[idx].y - def[idx].y) +
                               nz * (exp_d[idx].z - def[idx].z);
                assert(fabs(shift - (double)eps) < 1e-6);
            }
        }
    }

    /* Verify batch Metal instance descriptor packing and column-major layout. */
    garnet_tet_mtl_instance_t insts[2];
    const garnet_tet_cell_t cells[2] = { cell, cell };
    const garnet_tet_mat3x4_t rinvs[2] = { rinv, rinv };
    assert(garnet_tet_build_metal_instances(
               def, 4u, cells, rinvs, 2u, GARNET_TET_DEFAULT_EPS,
               0x4u /* opaque */, 0xFFu, 10u, 2u, 100u, insts) == GARNET_TET_OK);

    for (uint32_t i = 0u; i < 2u; ++i) {
        assert(insts[i].options == 0x4u);
        assert(insts[i].mask == 0xFFu);
        assert(insts[i].intersection_function_offset == 10u + i * 2u);
        assert(insts[i].accel_struct_index == 100u + i);

        garnet_tet_mat3x4_t roundtrip;
        garnet_tet_metal_to_mat3x4(&insts[i].transform, &roundtrip);

        garnet_tet_mat3x4_t ref;
        assert(garnet_tet_compute_affine(&rinv, def[0], def[1], def[2], def[3],
                                         GARNET_TET_DEFAULT_EPS, 0.0f, &ref) == GARNET_TET_OK);
        assert(memcmp(&roundtrip, &ref, sizeof(ref)) == 0);

        /* Multiply point directly via column-major Metal columns[0..3] and verify parity. */
        garnet_tet_vertex_t p = { 0.12f, 0.57f, 0.29f };
        garnet_tet_vertex_t col_res = {
            insts[i].transform.columns[0][0] * p.x + insts[i].transform.columns[1][0] * p.y +
                insts[i].transform.columns[2][0] * p.z + insts[i].transform.columns[3][0],
            insts[i].transform.columns[0][1] * p.x + insts[i].transform.columns[1][1] * p.y +
                insts[i].transform.columns[2][1] * p.z + insts[i].transform.columns[3][1],
            insts[i].transform.columns[0][2] * p.x + insts[i].transform.columns[1][2] * p.y +
                insts[i].transform.columns[2][2] * p.z + insts[i].transform.columns[3][2],
        };
        assert(v3_dist(col_res, garnet_tet_mat3x4_transform_point(&ref, p)) < 1e-6f);
    }

    /* Fail closed when any cell in a batch is inverted. */
    const garnet_tet_cell_t bad_cells[2] = { cell, { { 0u, 1u, 3u, 2u } } };
    assert(garnet_tet_build_metal_instances(
               def, 4u, bad_cells, rinvs, 2u, 0.0f, 0u, 0xFFu, 0u, 0u, 0u, insts) ==
           GARNET_TET_ERR_INVERTED);

    printf("PASS plane_offset_and_metal_packing\n");
}

static void test_mode_advisor(void) {
    /* Low detail + <=2 chars + mild deformation -> FLAT_BLAS_REFIT. */
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 32u, .char_count = 1u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_FLAT_BLAS_REFIT);
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 127u, .char_count = 2u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_FLAT_BLAS_REFIT);

    /* Severe deformation overrides flat BLAS refit even at low density. */
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 64u, .char_count = 1u, .severe_deformation = true, .mlas_supported = false }) ==
           GARNET_TET_MODE_CAGE_FLAT_TLAS);

    /* Low detail + many characters -> CAGE_FLAT_TLAS (avoids per-char BLAS refit overhead). */
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 64u, .char_count = 16u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_CAGE_FLAT_TLAS);

    /* High detail (>= 128 tris/tet) + single char or MLAS unavailable -> CAGE_FLAT_TLAS. */
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 128u, .char_count = 1u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_CAGE_FLAT_TLAS);
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 256u, .char_count = 3u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_CAGE_FLAT_TLAS);
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 256u, .char_count = 16u, .severe_deformation = false, .mlas_supported = false }) ==
           GARNET_TET_MODE_CAGE_FLAT_TLAS);
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 512u, .char_count = 64u, .severe_deformation = true, .mlas_supported = false }) ==
           GARNET_TET_MODE_CAGE_FLAT_TLAS);

    /* High detail + >= 4 characters + MLAS supported -> CAGE_MLAS_DEPTH2. */
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 128u, .char_count = 4u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_CAGE_MLAS_DEPTH2);
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 256u, .char_count = 16u, .severe_deformation = false, .mlas_supported = true }) ==
           GARNET_TET_MODE_CAGE_MLAS_DEPTH2);
    assert(garnet_tet_recommend_mode((garnet_tet_workload_t){
               .tris_per_tet = 512u, .char_count = 64u, .severe_deformation = true, .mlas_supported = true }) ==
           GARNET_TET_MODE_CAGE_MLAS_DEPTH2);

    printf("PASS mode_advisor\n");
}

int main(void) {
    test_validation_fail_closed();
    test_freudenthal_cage_and_deformations();
    test_plane_offset_and_metal_packing();
    test_mode_advisor();
    printf("ALL TET_CAGES_TESTS_PASSED\n");
    return 0;
}
