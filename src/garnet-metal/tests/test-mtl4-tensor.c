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
    puts("Tensor layout and strided slice copies passed");
}
