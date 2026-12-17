/*
 * garnet_sparse_wmma.h - Portable Metal Shading Language (MSL) helper header for
 * 2:4 structured sparse matrix multiplication (`v_swmmac`) on RDNA 4 (GFX12).
 *
 * Uses only standard MTLBuffer bindings (`buffer(0)=A_compressed`, `buffer(1)=B`,
 * `buffer(2)=C`, `buffer(3)=idx`, `buffer(4)=GarnetSparseGemmParams`) with a
 * complete pure-MSL scalar fallback body so Apple MTLCompiler accepts it cleanly.
 * When RDNA4X_V4_FEAT_GARNET_SWMMAC (bit 38) is present, libgarnet_m2vrt matches
 * `garnet_sparse_gemm_2_4_{f16_f32,bf16_f32,f16_f16,bf16_bf16,i8_i32,u8_i32,e4m3_f32,e5m2_f32}`
 * and emits native SPV_GARNET_rdna4_swmmac ops (0,1,2,3,4(s),4(u),7,10).
 */
#ifndef GARNET_SPARSE_WMMA_H
#define GARNET_SPARSE_WMMA_H

#include <stdint.h>

/* Parameter block bound at buffer(4) for garnet_sparse_gemm_2_4_* kernels. */
typedef struct GarnetSparseGemmParams {
    uint32_t m;
    uint32_t n;
    uint32_t k;     /* Uncompressed K dimension (A_compressed holds k/2 elements per row) */
    uint32_t lda;   /* Leading dimension of A_compressed in elements */
    uint32_t ldb;   /* Leading dimension of B in elements */
    uint32_t ldc;   /* Leading dimension of C in elements */
    uint32_t ldi;   /* Leading dimension of 2:4 index metadata in uint32 words */
    uint32_t flags; /* bit0 = accum (C += A_sparse * B) */
} GarnetSparseGemmParams;

#define GARNET_SPARSE_FLAG_ACCUM (1u << 0)

/* SPV_GARNET_rdna4_swmmac opcode mapping (synchronized with mesa-v27-v021 & m2v-v02-v021). */
enum {
    GARNET_SWMMAC_OP_F16_F32   = 0u,
    GARNET_SWMMAC_OP_BF16_F32  = 1u,
    GARNET_SWMMAC_OP_F16_F16   = 2u,
    GARNET_SWMMAC_OP_BF16_BF16 = 3u,
    GARNET_SWMMAC_OP_IU8_I32   = 4u,
    GARNET_SWMMAC_OP_E4M3_F32  = 7u,
    GARNET_SWMMAC_OP_E5M2_F32  = 10u,
};

#if defined(__METAL_VERSION__)
#include <metal_stdlib>
using namespace metal;

/* Decode 2-bit index nibble for group g (4 dense K elements -> 2 non-zero entries). */
inline uint2 garnet_sparse_2_4_decode_pair(device const uint *idx, uint32_t row,
                                           uint32_t ldi, uint32_t group) {
    uint32_t word = idx[row * ldi + (group >> 3)];
    uint32_t shift = (group & 7u) * 4u;
    uint32_t nib = (word >> shift) & 0xFu;
    return uint2(nib & 0x3u, (nib >> 2) & 0x3u);
}

#define GARNET_DECLARE_SPARSE_2_4_FLOAT_KERNEL(NAME, IN_T, OUT_T, TO_F32, FROM_F32) \
kernel void NAME(                                                                   \
    device const IN_T  *A_compressed [[buffer(0)]],                                 \
    device const IN_T  *B            [[buffer(1)]],                                 \
    device OUT_T       *C            [[buffer(2)]],                                 \
    device const uint  *idx          [[buffer(3)]],                                 \
    constant GarnetSparseGemmParams &p [[buffer(4)]],                               \
    uint2 gid                        [[thread_position_in_grid]]) {                 \
    uint32_t col = gid.x;                                                           \
    uint32_t row = gid.y;                                                           \
    if (row >= p.m || col >= p.n) return;                                           \
    float acc = ((p.flags & GARNET_SPARSE_FLAG_ACCUM) != 0u)                        \
                    ? (float)(C[row * p.ldc + col]) : 0.0f;                         \
    uint32_t groups = p.k >> 2;                                                     \
    for (uint32_t g = 0u; g < groups; ++g) {                                        \
        uint2 pos = garnet_sparse_2_4_decode_pair(idx, row, p.ldi, g);              \
        float a0 = TO_F32(A_compressed[row * p.lda + g * 2u + 0u]);                 \
        float a1 = TO_F32(A_compressed[row * p.lda + g * 2u + 1u]);                 \
        float b0 = TO_F32(B[(g * 4u + pos.x) * p.ldb + col]);                       \
        float b1 = TO_F32(B[(g * 4u + pos.y) * p.ldb + col]);                       \
        acc = fma(a0, b0, fma(a1, b1, acc));                                        \
    }                                                                               \
    C[row * p.ldc + col] = FROM_F32(acc);                                           \
}

#define GARNET_DECLARE_SPARSE_2_4_INT_KERNEL(NAME, IN_T)                            \
kernel void NAME(                                                                   \
    device const IN_T  *A_compressed [[buffer(0)]],                                 \
    device const IN_T  *B            [[buffer(1)]],                                 \
    device int32_t     *C            [[buffer(2)]],                                 \
    device const uint  *idx          [[buffer(3)]],                                 \
    constant GarnetSparseGemmParams &p [[buffer(4)]],                               \
    uint2 gid                        [[thread_position_in_grid]]) {                 \
    uint32_t col = gid.x;                                                           \
    uint32_t row = gid.y;                                                           \
    if (row >= p.m || col >= p.n) return;                                           \
    int32_t acc = ((p.flags & GARNET_SPARSE_FLAG_ACCUM) != 0u)                      \
                      ? C[row * p.ldc + col] : 0;                                   \
    uint32_t groups = p.k >> 2;                                                     \
    for (uint32_t g = 0u; g < groups; ++g) {                                        \
        uint2 pos = garnet_sparse_2_4_decode_pair(idx, row, p.ldi, g);              \
        int32_t a0 = (int32_t)A_compressed[row * p.lda + g * 2u + 0u];              \
        int32_t a1 = (int32_t)A_compressed[row * p.lda + g * 2u + 1u];              \
        int32_t b0 = (int32_t)B[(g * 4u + pos.x) * p.ldb + col];                    \
        int32_t b1 = (int32_t)B[(g * 4u + pos.y) * p.ldb + col];                    \
        acc += a0 * b0 + a1 * b1;                                                   \
    }                                                                               \
    C[row * p.ldc + col] = acc;                                                     \
}

#endif /* __METAL_VERSION__ */

#endif /* GARNET_SPARSE_WMMA_H */
