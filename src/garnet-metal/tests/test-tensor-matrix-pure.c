#include "garnet_tensor_matrix_pure.h"

#include <assert.h>
#include <stdio.h>

static void test_parse_table(void) {
    rdna4_tm_type t = {0};

    assert(rdna4_tm_parse("f16", &t));
    assert(t.in == RDNA4DC_MATRIX_F16 && t.acc == RDNA4DC_MATRIX_F32 &&
           t.mtlIn == RDNA4_TM_MTL_HALF && t.mtlOut == RDNA4_TM_MTL_FLOAT &&
           t.needs16 == 1 && t.needs8 == 0 && t.needsBf16 == 0 && t.needsFp8 == 0);

    assert(rdna4_tm_parse("bf16", &t));
    assert(t.in == RDNA4DC_MATRIX_BF16 && t.acc == RDNA4DC_MATRIX_F32 &&
           t.mtlIn == RDNA4_TM_MTL_BFLOAT && t.mtlOut == RDNA4_TM_MTL_FLOAT &&
           t.needs16 == 1 && t.needs8 == 0 && t.needsBf16 == 1 && t.needsFp8 == 0);

    assert(rdna4_tm_parse("i8", &t));
    assert(t.in == RDNA4DC_MATRIX_I8 && t.acc == RDNA4DC_MATRIX_I32 &&
           t.mtlIn == RDNA4_TM_MTL_CHAR && t.mtlOut == RDNA4_TM_MTL_INT &&
           t.needs16 == 0 && t.needs8 == 1 && t.needsBf16 == 0 && t.needsFp8 == 0);

    // Legacy "u8" must match "u8_i32" with MTLDataTypeInt output (not UInt).
    rdna4_tm_type u8_legacy = {0}, u8_i32 = {0};
    assert(rdna4_tm_parse("u8", &u8_legacy));
    assert(rdna4_tm_parse("u8_i32", &u8_i32));
    assert(memcmp(&u8_legacy, &u8_i32, sizeof(u8_legacy)) == 0);
    assert(u8_legacy.in == RDNA4DC_MATRIX_U8 && u8_legacy.acc == RDNA4DC_MATRIX_U32 &&
           u8_legacy.mtlIn == RDNA4_TM_MTL_UCHAR && u8_legacy.mtlOut == RDNA4_TM_MTL_INT &&
           u8_legacy.needs16 == 0 && u8_legacy.needs8 == 1 &&
           u8_legacy.needsBf16 == 0 && u8_legacy.needsFp8 == 0);

    assert(rdna4_tm_parse("u8_u32", &t));
    assert(t.in == RDNA4DC_MATRIX_U8 && t.acc == RDNA4DC_MATRIX_U32 &&
           t.mtlIn == RDNA4_TM_MTL_UCHAR && t.mtlOut == RDNA4_TM_MTL_UINT &&
           t.needs16 == 0 && t.needs8 == 1 && t.needsBf16 == 0 && t.needsFp8 == 0);

    // 16-bit accumulation variants must still require 16-bit storage access, not 8-bit.
    assert(rdna4_tm_parse("f16_f16", &t));
    assert(t.in == RDNA4DC_MATRIX_F16 && t.acc == RDNA4DC_MATRIX_F16 &&
           t.mtlIn == RDNA4_TM_MTL_HALF && t.mtlOut == RDNA4_TM_MTL_HALF &&
           t.needs16 == 1 && t.needs8 == 0 && t.needsBf16 == 0 && t.needsFp8 == 0);

    assert(rdna4_tm_parse("bf16_bf16", &t));
    assert(t.in == RDNA4DC_MATRIX_BF16 && t.acc == RDNA4DC_MATRIX_BF16 &&
           t.mtlIn == RDNA4_TM_MTL_BFLOAT && t.mtlOut == RDNA4_TM_MTL_BFLOAT &&
           t.needs16 == 1 && t.needs8 == 0 && t.needsBf16 == 1 && t.needsFp8 == 0);

    assert(rdna4_tm_parse("e4m3", &t));
    assert(t.in == RDNA4DC_MATRIX_E4M3 && t.acc == RDNA4DC_MATRIX_F32 &&
           t.mtlIn == RDNA4_TM_MTL_NONE && t.mtlOut == RDNA4_TM_MTL_FLOAT &&
           t.needs16 == 0 && t.needs8 == 1 && t.needsBf16 == 0 && t.needsFp8 == 1);

    assert(rdna4_tm_parse("e5m2", &t));
    assert(t.in == RDNA4DC_MATRIX_E5M2 && t.acc == RDNA4DC_MATRIX_F32 &&
           t.mtlIn == RDNA4_TM_MTL_NONE && t.mtlOut == RDNA4_TM_MTL_FLOAT &&
           t.needs16 == 0 && t.needs8 == 1 && t.needsBf16 == 0 && t.needsFp8 == 1);

    const char *bad[] = { "", "F16", "f32", "fp8", "i8_u32", "u8_f32", "f16_f32", "e4m3_f16", "bf16_" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        t.needs16 = 1;
        assert(!rdna4_tm_parse(bad[i], &t));
        assert(t.in == 0 && t.acc == 0 && t.mtlIn == 0 && t.mtlOut == 0 && t.needs16 == 0);
    }
    assert(!rdna4_tm_parse(NULL, &t));
    assert(!rdna4_tm_parse("f16", NULL));
}

static void test_local_and_bindings_gates(void) {
    const uint32_t validX[] = { 32u, 64u, 128u, 256u };
    for (size_t i = 0; i < sizeof(validX) / sizeof(validX[0]); ++i) {
        assert(rdna4_tm_local_ok(validX[i], 1u, 1u, 256u));
        assert(rdna4_tm_local_ok(validX[i], 1u, 1u, validX[i]));
        assert(!rdna4_tm_local_ok(validX[i], 1u, 1u, validX[i] - 1u));
        assert(!rdna4_tm_local_ok(validX[i], 2u, 1u, 1024u));
        assert(!rdna4_tm_local_ok(validX[i], 1u, 2u, 1024u));
        assert(!rdna4_tm_local_ok(validX[i], 0u, 1u, 1024u));
    }
    const uint32_t invalidX[] = { 0u, 1u, 16u, 31u, 33u, 48u, 96u, 192u, 384u, 512u, 1024u };
    for (size_t i = 0; i < sizeof(invalidX) / sizeof(invalidX[0]); ++i)
        assert(!rdna4_tm_local_ok(invalidX[i], 1u, 1u, 1024u));

    assert(rdna4_tm_bindings_ok(3u, 0x7u, 1u));
    assert(rdna4_tm_bindings_ok(4u, (1u << 0) | (1u << 5) | (1u << 30), 1u));
    assert(!rdna4_tm_bindings_ok(2u, 0x7u, 1u));
    assert(!rdna4_tm_bindings_ok(3u, 0x3u, 1u));
    assert(!rdna4_tm_bindings_ok(3u, 0xfu, 1u));
    assert(!rdna4_tm_bindings_ok(3u, 0x7u, 0u));
    assert(!rdna4_tm_bindings_ok(3u, 0x7u, 2u));
}

static void test_storage_and_coop_caps(void) {
    const rdna4dc_matrix_row rows[] = {
        { 16, 16, 16, 1, RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F32,  RDNA4DC_MATRIX_F32,  0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F16,  RDNA4DC_MATRIX_F16,  0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_F32,  RDNA4DC_MATRIX_F32,  0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_BF16, RDNA4DC_MATRIX_BF16, 0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_I8,   RDNA4DC_MATRIX_I8,   RDNA4DC_MATRIX_I32,  RDNA4DC_MATRIX_I32,  0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_U8,   RDNA4DC_MATRIX_U8,   RDNA4DC_MATRIX_U32,  RDNA4DC_MATRIX_U32,  0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_E4M3, RDNA4DC_MATRIX_E4M3, RDNA4DC_MATRIX_F32,  RDNA4DC_MATRIX_F32,  0 },
        { 16, 16, 16, 1, RDNA4DC_MATRIX_E5M2, RDNA4DC_MATRIX_E5M2, RDNA4DC_MATRIX_F32,  RDNA4DC_MATRIX_F32,  0 },
    };
    const rdna4dc_matrix_probe probe = {
        .extension = 1, .feature = 1, .compute_stage = 1, .memory_model = 1,
        .float16 = 1, .int8 = 1,
        .float8_extension = 1, .float8_type = 1, .float8_matrix = 1,
        .bfloat16_extension = 1, .bfloat16_type = 1, .bfloat16_matrix = 1,
        .query_complete = 1, .rows = rows, .count = sizeof(rows) / sizeof(rows[0]),
    };
    const rdna4dc_matrix_caps caps = rdna4dc_matrix_from_probe(&probe);
    const char *tags[] = { "f16", "f16_f16", "bf16", "bf16_bf16", "i8", "u8", "u8_i32", "u8_u32", "e4m3", "e5m2" };
    for (size_t i = 0; i < sizeof(tags) / sizeof(tags[0]); ++i) {
        rdna4_tm_type tm;
        assert(rdna4_tm_parse(tags[i], &tm));
        assert(rdna4_tm_caps_ok(&tm, &caps, 1, 1, 1, 1, 1));
        assert(!rdna4_tm_caps_ok(&tm, &caps, 0, 1, 1, 1, 1));
        assert(!rdna4_tm_caps_ok(&tm, NULL, 1, 1, 1, 1, 1));
        assert(rdna4_tm_caps_ok(&tm, &caps, 1, 0, 1, 1, 1) == !tm.needs16);
        assert(rdna4_tm_caps_ok(&tm, &caps, 1, 1, 0, 1, 1) == !tm.needs8);
        assert(rdna4_tm_caps_ok(&tm, &caps, 1, 1, 1, 0, 1) == !tm.needsBf16);
        assert(rdna4_tm_caps_ok(&tm, &caps, 1, 1, 1, 1, 0) == !tm.needsFp8);
    }
}

int main(void) {
    test_parse_table();
    test_local_and_bindings_gates();
    test_storage_and_coop_caps();
    puts("Tensor matrix tag table, local size, binding, and capability gates passed");
    return 0;
}
