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
    puts("Tensor layout, 3D descriptors, wider matrices, and strided slice copies passed");
}
