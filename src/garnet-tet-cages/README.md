# Garnet Tetrahedral Cages SDK

C11 library and MSL 3.1+ compute shaders for ray tracing deforming triangle meshes via static per-tetrahedron micro-BLAS instancing.

## Layout

| File | Purpose |
| --- | --- |
| `garnet_tet_cages.h`, `garnet_tet_cages.c` | Watertight Freudenthal 6-tet-per-hex cage builder, empty-cell pruning, exact triangle-to-tet clipping, fail-closed determinant checks, affine transform solver with plane-offset stabilization, Metal instance packing, and workload mode advisor. |
| `garnet_tet_cages.metal` | MSL 3.1+ compute kernels (`garnet_tet_update_instances` and `garnet_tet_update_indirect_instances`) that write `MTLAccelerationStructureInstanceDescriptor` or `MTLIndirectAccelerationStructureInstanceDescriptor` directly in device memory without CPU readback. |
| `Makefile`, `tests/test-tet-cages.c` | Builds `libgarnet_tet_cages.a` (plus `.dylib` on macOS) and runs ASan/UBSan host tests. |

The end-to-end macOS Metal 3/4 fixture lives in `src/garnet-metal/tests/test-metal3-rt-tet-cages.m`.

## Usage

1. Build the cage once in rest pose with `garnet_tet_build_grid_cage()`. Each occupied tetrahedron gets a precomputed rest-to-barycentric `rest_inv` matrix and a contiguous slice (`ranges[i]`) inside the packed `embedded_rest_verts` / `embedded_indices` buffers.
2. Build one static `MTLAccelerationStructure` micro-BLAS per occupied cell using `ranges[i].first_vertex`, `ranges[i].first_triangle`, and `ranges[i].triangle_count`.
3. Each frame, deform only `cage_verts[0..cage_vert_count-1]` and dispatch `garnet_tet_update_instances` (or call `garnet_tet_build_metal_instances()` on CPU) with `plane_eps = GARNET_TET_DEFAULT_EPS` (`2.5e-6f`) to expand each deformed tetrahedron's 4 face planes outward and avoid grazing-ray cracks on shared faces.
4. Rebuild the `MTLInstanceAccelerationStructureDescriptor` TLAS over the static micro-BLASes and trace normally.

Deformed tetrahedra with determinant `<= min_det` (degenerate or inverted) fail closed: the C11 API returns `GARNET_TET_ERR_DEGENERATE` or `GARNET_TET_ERR_INVERTED`, and the MSL kernels mask the instance out (`mask = 0`) with a finite zero matrix while incrementing `degenerate_count`.

## Mode Selection (RX 9060 XT Crossover)

`garnet_tet_recommend_mode()` chooses a traversal layout from measured RDNA 4 (RX 9060 XT) crossover characteristics:

| Workload | Recommended Mode | Rationale |
| --- | --- | --- |
| `< 128 tris/tet`, `<= 2` characters, mild deformation | `GARNET_TET_MODE_FLAT_BLAS_REFIT` | Avoids the `+52%` to `+125%` trace overhead of sparse low-density cages when flat BLAS refit keeps good BVH quality. |
| `>= 128 tris/tet`, severe deformation, `1..3` characters, or MLAS unavailable | `GARNET_TET_MODE_CAGE_FLAT_TLAS` | Static micro-BLASes keep full BVH quality under twist/shear and stay on the 48-VGPR flat TLAS trace path. |
| `>= 128 tris/tet`, `>= 4` characters, MLAS available | `GARNET_TET_MODE_CAGE_MLAS_DEPTH2` | Separates per-character instance structures (MDLAS) under a shared root TLAS so moving or animating one character does not flatten the whole world. |

## Build and Verification

Host library and ASan/UBSan tests (Linux or macOS):

```bash
make -C src/garnet-tet-cages BUILD="${TMPDIR:-/tmp}/tet-cages" test
```

End-to-end macOS Metal 3/4 parity and benchmark fixture (requires macOS):

```bash
make -C src/garnet-tet-cages BUILD="${TMPDIR:-/tmp}/tet-cages"
bash src/garnet-metal/tests/run-metal-test.sh \
  --link-archive "${TMPDIR:-/tmp}/tet-cages/libgarnet_tet_cages.a" \
  metal3-rt-tet-cages "${TMPDIR:-/tmp}/tet-out" -- /path/to/GarnetMetal.bundle
```

Pass `--reference` instead of a bundle path to verify against Apple Metal.
