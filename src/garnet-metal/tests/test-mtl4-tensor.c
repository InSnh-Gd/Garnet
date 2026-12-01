#include "garnet_tensor_pure.h"

#include <assert.h>
#include <stdio.h>

static void test_strided_slice(void) {
    const int64_t shape[] = {3, 4, 2}, strides[] = {1, 5, 22};
    const int64_t origin[] = {1, 2, 0}, extent[] = {2, 2, 2}, host_strides[] = {2, 5, 12};
    rdna4_tensor_layout tensor;
    assert(rdna4_tensor_plan(3, shape, strides, 1, &tensor));
    uint8_t storage[40] = {0};
    uint8_t input[20] = {[0] = 1, [2] = 2, [5] = 3, [7] = 4, [12] = 5, [14] = 6, [17] = 7, [19] = 8};
    uint8_t output[20] = {0};
    assert(rdna4_tensor_copy_slice(3, shape, &tensor, origin, extent, host_strides, storage, input, true));
    assert(storage[11] == 1 && storage[12] == 2 && storage[16] == 3 && storage[17] == 4);
    assert(storage[33] == 5 && storage[34] == 6 && storage[38] == 7 && storage[39] == 8);
    assert(storage[10] == 0 && storage[13] == 0 && storage[18] == 0);
    assert(rdna4_tensor_copy_slice(3, shape, &tensor, origin, extent, host_strides, storage, output, false));
    assert(!memcmp(input, output, sizeof(input)));

    const int64_t outside[] = {2, 2, 0};
    assert(!rdna4_tensor_copy_slice(3, shape, &tensor, outside, extent, host_strides, storage, output, false));
}

static void test_3d_and_wider_matrix_descriptors(void) {
    // 3D strided float32 tensor upload/readback and GPU descriptor.
    const int64_t shape3d[] = {5, 3, 2}, strides3d[] = {1, 8, 32};
    rdna4_tensor_layout layout3d;
    assert(rdna4_tensor_plan(3, shape3d, strides3d, 4, &layout3d));
    assert(layout3d.byte_strides[0] == 4 && layout3d.byte_strides[1] == 32 && layout3d.byte_strides[2] == 128);
    assert(layout3d.bytes == (1u * 32u + 2u * 8u + 4u + 1u) * 4u);
    rdna4_tensor_gpu_descriptor gpu3d;
    assert(rdna4_tensor_gpu_plan(3, shape3d, &layout3d, UINT64_C(0x200000004), &gpu3d));
    assert(gpu3d.rank == 3 && gpu3d.element_bytes == 4 && gpu3d.extents[0] == 5 &&
           gpu3d.extents[1] == 3 && gpu3d.extents[2] == 2 && gpu3d.byte_strides[2] == 128);
    assert(!rdna4_tensor_gpu_plan(3, shape3d, &layout3d, UINT64_C(0x200000002), &gpu3d));

    uint32_t backing3d[64] = {0}, src3d[12], dst3d[12] = {0};
    for (uint32_t i = 0; i < 12; ++i) src3d[i] = 100u + i;
    const int64_t orig3d[] = {1, 1, 0}, ext3d[] = {3, 2, 2}, host3d[] = {1, 3, 6};
    assert(rdna4_tensor_copy_slice(3, shape3d, &layout3d, orig3d, ext3d, host3d, backing3d, src3d, true));
    assert(backing3d[0] == 0 && backing3d[9] == 100 && backing3d[11] == 102 && backing3d[17] == 103 && backing3d[41] == 106);
    assert(rdna4_tensor_copy_slice(3, shape3d, &layout3d, orig3d, ext3d, host3d, backing3d, dst3d, false));
    assert(!memcmp(src3d, dst3d, sizeof(src3d)));

    // Wider 2D matrix shapes (32x48 and prime 33x37) across 1B/2B/4B element widths.
    const int64_t shapes[][2] = {{48, 32}, {37, 33}};
    const int64_t padded2d[] = {1, 64};
    const unsigned widths[] = {1, 2, 4};
    for (size_t s = 0; s < 2; ++s) {
        for (size_t w = 0; w < 3; ++w) {
            rdna4_tensor_layout mat;
            rdna4_tensor_gpu_descriptor mat_gpu;
            assert(rdna4_tensor_plan(2, shapes[s], padded2d, widths[w], &mat));
            const uint64_t expect_bytes = ((uint64_t)(shapes[s][1] - 1) * 64u + (uint64_t)shapes[s][0]) * widths[w];
            assert(mat.bytes == expect_bytes && mat.byte_strides[1] == 64u * widths[w]);
            assert(rdna4_tensor_gpu_plan(2, shapes[s], &mat, UINT64_C(0x300000000), &mat_gpu));
            assert(mat_gpu.rank == 2 && mat_gpu.element_bytes == widths[w] && mat_gpu.extents[0] == (uint64_t)shapes[s][0]);
            assert(!rdna4_tensor_ranges_overlap(UINT64_C(0x300000000), mat.bytes,
                                                UINT64_C(0x300000000) + mat.bytes, mat.bytes));
            assert(rdna4_tensor_ranges_overlap(UINT64_C(0x300000000), mat.bytes,
                                               UINT64_C(0x300000000) + mat.bytes - 1, mat.bytes));
        }
    }
}

typedef struct {
    const uint8_t *src_mem;
    uint8_t *dst_mem;
    size_t span_count;
    uint64_t total_bytes;
} test_tensor_copy_ctx;

static bool test_tensor_copy_apply(uint64_t src_off, uint64_t dst_off, uint64_t size, void *vctx) {
    test_tensor_copy_ctx *ctx = (test_tensor_copy_ctx *)vctx;
    if (ctx->src_mem && ctx->dst_mem) memcpy(ctx->dst_mem + dst_off, ctx->src_mem + src_off, (size_t)size);
    ++ctx->span_count;
    ctx->total_bytes += size;
    return true;
}

static void test_tensor_gpu_copy_plan(void) {
    // Rank 0 scalar copy emits one exact element-sized span.
    rdna4_tensor_layout scalar;
    assert(rdna4_tensor_plan(0, NULL, NULL, 4, &scalar));
    uint32_t s0 = 0x12345678u, d0 = 0u;
    test_tensor_copy_ctx ctx = {(const uint8_t *)&s0, (uint8_t *)&d0, 0, 0};
    assert(rdna4_tensor_copy_plan(0, 4, 4, NULL, &scalar, 0, NULL, NULL, NULL, &scalar, 0, NULL, NULL,
                                  false, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 1u && ctx.total_bytes == 4u && d0 == s0);

    // Contiguous 3D tensor copy coalesces into a single vkCmdCopyBuffer span.
    const int64_t shape3[] = {4, 3, 2};
    const int64_t zero3[] = {0, 0, 0};
    rdna4_tensor_layout pack3;
    assert(rdna4_tensor_plan(3, shape3, NULL, 2, &pack3));
    uint16_t src3[24], dst3[24] = {0};
    for (uint16_t i = 0; i < 24; ++i) src3[i] = (uint16_t)(1000u + i);
    ctx = (test_tensor_copy_ctx){(const uint8_t *)src3, (uint8_t *)dst3, 0, 0};
    assert(rdna4_tensor_copy_plan(3, 2, 2, shape3, &pack3, 0, zero3, shape3, shape3, &pack3, 0, zero3, shape3,
                                  false, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 1u && ctx.total_bytes == 48u && !memcmp(src3, dst3, sizeof(src3)));

    // Strided 3D subslice -> packed 3D subslice matches exact element coordinates.
    const int64_t strided3[] = {1, 6, 24};
    rdna4_tensor_layout lay_s;
    assert(rdna4_tensor_plan(3, shape3, strided3, 2, &lay_s));
    uint16_t sbuf[64] = {0}, dbuf[64] = {0};
    for (int64_t z = 0; z < 2; ++z)
        for (int64_t y = 0; y < 3; ++y)
            for (int64_t x = 0; x < 4; ++x)
                sbuf[z * 24 + y * 6 + x] = (uint16_t)(z * 100 + y * 10 + x);
    const int64_t sorig[] = {1, 1, 0}, dorig[] = {0, 0, 0}, ext[] = {2, 2, 2};
    ctx = (test_tensor_copy_ctx){(const uint8_t *)sbuf, (uint8_t *)dbuf, 0, 0};
    assert(rdna4_tensor_copy_plan(3, 2, 2, shape3, &lay_s, 0, sorig, ext, shape3, &pack3, 0, dorig, ext,
                                  false, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 4u && ctx.total_bytes == 16u);
    for (int64_t z = 0; z < 2; ++z)
        for (int64_t y = 0; y < 2; ++y)
            for (int64_t x = 0; x < 2; ++x)
                assert(dbuf[z * 12 + y * 4 + x] == (uint16_t)(z * 100 + (y + 1) * 10 + (x + 1)));

    // Fail-closed checks: mismatched element size, mismatched extent, OOB, overlap on same backing.
    const int64_t bad_ext[] = {2, 3, 2};
    const int64_t oob_orig[] = {3, 1, 0};
    assert(!rdna4_tensor_copy_plan(3, 2, 4, shape3, &pack3, 0, zero3, shape3, shape3, &pack3, 0, zero3, shape3,
                                   false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan(3, 2, 2, shape3, &pack3, 0, zero3, ext, shape3, &pack3, 0, zero3, bad_ext,
                                   false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan(3, 2, 2, shape3, &pack3, 0, oob_orig, ext, shape3, &pack3, 0, zero3, ext,
                                   false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan(3, 2, 2, shape3, &pack3, 0, zero3, shape3, shape3, &pack3, 16, zero3, shape3,
                                   true, test_tensor_copy_apply, &ctx));
    // Non-overlapping regions in the same backing buffer succeed.
    ctx = (test_tensor_copy_ctx){NULL, NULL, 0, 0};
    assert(rdna4_tensor_copy_plan(3, 2, 2, shape3, &pack3, 0, zero3, shape3, shape3, &pack3, 48, zero3, shape3,
                                  true, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 1u && ctx.total_bytes == 48u);
}

int main(void) {
    rdna4_tensor_layout layout;
    assert(rdna4_tensor_plan(0, NULL, NULL, 4, &layout));
    assert(layout.bytes == 4 && layout.alignment == 4);

    const int64_t shape[] = {7, 11, 13};
    assert(rdna4_tensor_plan(3, shape, NULL, 2, &layout));
    assert(layout.byte_strides[0] == 2 && layout.byte_strides[1] == 14 && layout.byte_strides[2] == 154);
    assert(layout.bytes == 2002 && layout.alignment == 2);

    const int64_t padded[] = {1, 16, 192};
    assert(rdna4_tensor_plan(3, shape, padded, 2, &layout));
    assert(layout.byte_strides[1] == 32 && layout.byte_strides[2] == 384 && layout.bytes == 4942);
    rdna4_tensor_gpu_descriptor gpu;
    assert(rdna4_tensor_gpu_plan(3, shape, &layout, UINT64_C(0x100000002), &gpu));
    assert(gpu.address == UINT64_C(0x100000002) && gpu.rank == 3 && gpu.element_bytes == 2);
    assert(gpu.extents[2] == 13 && gpu.byte_strides[2] == 384 && gpu.extents[3] == 0);
    assert(!rdna4_tensor_gpu_plan(3, shape, &layout, UINT64_MAX - 3, &gpu));
    assert(rdna4_tensor_ranges_overlap(100, 20, 119, 4));
    assert(rdna4_tensor_ranges_overlap(UINT64_MAX, 1, UINT64_MAX - 3, 4));
    assert(!rdna4_tensor_ranges_overlap(100, 20, 120, 4));
    assert(!rdna4_tensor_ranges_overlap(120, 4, 100, 20));
    const int64_t overlap[] = {1, 6, 192};
    assert(!rdna4_tensor_plan(3, shape, overlap, 2, &layout));
    const int64_t invalid[] = {7, -1, 13};
    assert(!rdna4_tensor_plan(3, invalid, NULL, 2, &layout));
    const int64_t overflow[] = {INT64_MAX, 3};
    assert(!rdna4_tensor_plan(2, overflow, NULL, 2, &layout));
    assert(!rdna4_tensor_plan(17, shape, NULL, 1, &layout));
    test_strided_slice();
    test_3d_and_wider_matrix_descriptors();
    test_tensor_gpu_copy_plan();
    puts("Tensor layout, 3D descriptors, wider matrices, strided slices, and GPU tensor copy spans passed");
}
