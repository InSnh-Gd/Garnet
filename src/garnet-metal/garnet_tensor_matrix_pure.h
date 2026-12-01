#ifndef GARNET_TENSOR_MATRIX_PURE_H
#define GARNET_TENSOR_MATRIX_PURE_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "garnet_devcaps.h"

// Numeric MTLDataType values from macOS Metal/MTLDataType.h; kept pure-C for host tests.
enum {
    RDNA4_TM_MTL_NONE   = 0u,
    RDNA4_TM_MTL_FLOAT  = 3u,
    RDNA4_TM_MTL_HALF   = 16u,
    RDNA4_TM_MTL_INT    = 29u,
    RDNA4_TM_MTL_UINT   = 33u,
    RDNA4_TM_MTL_CHAR   = 45u,
    RDNA4_TM_MTL_UCHAR  = 49u,
    RDNA4_TM_MTL_BFLOAT = 121u,
};

typedef struct {
    enum rdna4dc_matrix_type in, acc;
    uint32_t mtlIn, mtlOut;
    int needs16, needs8, needsBf16, needsFp8;
} rdna4_tm_type;

static inline int rdna4_tm_parse(const char *tag, rdna4_tm_type *out) {
    if (out) *out = (rdna4_tm_type){0};
    if (!tag || !out) return 0;
    static const struct {
        const char *tag;
        rdna4_tm_type info;
    } table[] = {
        { "f16",       { RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F32,  RDNA4_TM_MTL_HALF,   RDNA4_TM_MTL_FLOAT,  1, 0, 0, 0 } },
        { "bf16",      { RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_F32,  RDNA4_TM_MTL_BFLOAT, RDNA4_TM_MTL_FLOAT,  1, 0, 1, 0 } },
        { "i8",        { RDNA4DC_MATRIX_I8,   RDNA4DC_MATRIX_I32,  RDNA4_TM_MTL_CHAR,   RDNA4_TM_MTL_INT,    0, 1, 0, 0 } },
        // Legacy "u8" matches MPP matmul2d's uint8->int32 destination while using u8x8->u32 coopmat.
        { "u8",        { RDNA4DC_MATRIX_U8,   RDNA4DC_MATRIX_U32,  RDNA4_TM_MTL_UCHAR,  RDNA4_TM_MTL_INT,    0, 1, 0, 0 } },
        { "u8_i32",    { RDNA4DC_MATRIX_U8,   RDNA4DC_MATRIX_U32,  RDNA4_TM_MTL_UCHAR,  RDNA4_TM_MTL_INT,    0, 1, 0, 0 } },
        { "u8_u32",    { RDNA4DC_MATRIX_U8,   RDNA4DC_MATRIX_U32,  RDNA4_TM_MTL_UCHAR,  RDNA4_TM_MTL_UINT,   0, 1, 0, 0 } },
        { "f16_f16",   { RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F16,  RDNA4_TM_MTL_HALF,   RDNA4_TM_MTL_HALF,   1, 0, 0, 0 } },
        { "bf16_bf16", { RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_BF16, RDNA4_TM_MTL_BFLOAT, RDNA4_TM_MTL_BFLOAT, 1, 0, 1, 0 } },
        // Metal SDK exposes no FP8 MTLTensorDataType; mtlIn stays 0 while Vulkan/shared tables still parse tags.
        { "e4m3",      { RDNA4DC_MATRIX_E4M3, RDNA4DC_MATRIX_F32,  RDNA4_TM_MTL_NONE,   RDNA4_TM_MTL_FLOAT,  0, 1, 0, 1 } },
        { "e5m2",      { RDNA4DC_MATRIX_E5M2, RDNA4DC_MATRIX_F32,  RDNA4_TM_MTL_NONE,   RDNA4_TM_MTL_FLOAT,  0, 1, 0, 1 } },
    };
    for (size_t i = 0; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (strcmp(tag, table[i].tag) == 0) {
            *out = table[i].info;
            return 1;
        }
    }
    return 0;
}

static inline int rdna4_tm_local_ok(uint32_t x, uint32_t y, uint32_t z, uint32_t maxInv) {
    if (y != 1u || z != 1u || x > maxInv) return 0;
    return x == 32u || x == 64u || x == 128u || x == 256u;
}

static inline int rdna4_tm_bindings_ok(uint32_t nb, uint32_t tensorSlots, uint32_t writes) {
    return nb >= 3u && writes == 1u && __builtin_popcount(tensorSlots) == 3;
}

static inline int rdna4_tm_caps_ok(const rdna4_tm_type *tm,
                                   const rdna4dc_matrix_caps *matrixCaps,
                                   int wave32,
                                   int storage16,
                                   int storage8,
                                   int bf16Coop,
                                   int fp8Coop) {
    if (!tm || !wave32) return 0;
    if (tm->needs16 && !storage16) return 0;
    if (tm->needs8 && !storage8) return 0;
    if (tm->needsBf16 && !bf16Coop) return 0;
    if (tm->needsFp8 && !fp8Coop) return 0;
    return rdna4dc_tensor_matrix_supported(matrixCaps, tm->in, tm->acc);
}

#endif
