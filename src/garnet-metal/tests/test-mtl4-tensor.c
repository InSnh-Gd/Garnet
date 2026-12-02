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

// Reference model matching global_tensor.rs emit_nibble_addr + read/write over the 272-byte GPU descriptor.
static bool sim_nibble_read(const rdna4_tensor_gpu_descriptor *desc, const uint8_t *mem, uint64_t mem_base,
                            const int32_t *coords, bool is_signed, int8_t *out_val) {
    if (!desc->address || desc->element_bytes != 0u || desc->rank == 0u || desc->rank > RDNA4_TENSOR_MAX_RANK)
        return false;
    uint64_t c0 = (uint64_t)(int64_t)coords[0];
    if (c0 >= desc->extents[0]) return false;
    uint64_t addr = desc->address + (c0 >> 1);
    uint8_t shift = (uint8_t)((c0 & 1u) << 2);
    for (uint32_t d = 1; d < desc->rank; ++d) {
        uint64_t cd = (uint64_t)(int64_t)coords[d];
        if (cd >= desc->extents[d]) return false;
        addr += cd * desc->byte_strides[d];
    }
    uint8_t raw = mem[addr - mem_base];
    uint8_t nib = (uint8_t)((raw >> shift) & 0x0Fu);
    if (is_signed) *out_val = (int8_t)((int8_t)(nib << 4) >> 4);
    else *out_val = (int8_t)nib;
    return true;
}

static bool sim_nibble_write(const rdna4_tensor_gpu_descriptor *desc, uint8_t *mem, uint64_t mem_base,
                             const int32_t *coords, uint8_t val) {
    if (!desc->address || desc->element_bytes != 0u || desc->rank == 0u || desc->rank > RDNA4_TENSOR_MAX_RANK)
        return false;
    uint64_t c0 = (uint64_t)(int64_t)coords[0];
    if (c0 >= desc->extents[0]) return false;
    uint64_t addr = desc->address + (c0 >> 1);
    uint8_t shift = (uint8_t)((c0 & 1u) << 2);
    for (uint32_t d = 1; d < desc->rank; ++d) {
        uint64_t cd = (uint64_t)(int64_t)coords[d];
        if (cd >= desc->extents[d]) return false;
        addr += cd * desc->byte_strides[d];
    }
    uint8_t *slot = &mem[addr - mem_base];
    uint8_t mask = (uint8_t)(0x0Fu << shift);
    *slot = (uint8_t)((*slot & (uint8_t)~mask) | ((val & 0x0Fu) << shift));
    return true;
}

static void test_int4_layout_and_descriptor_parity(void) {
    rdna4_tensor_layout lay;

    // 1D packed Int4/UInt4.
    const int64_t shape1d[] = {32};
    assert(rdna4_tensor_plan_bits(1, shape1d, NULL, 4, &lay));
    assert(lay.element_bits == 4u && lay.alignment == 1u && lay.bytes == 16u && lay.byte_strides[0] == 0u);

    // 2D strided with 32-element dim0 (16 B) and 256-element stride1 (128 B).
    const int64_t shape2d[] = {32, 4}, strides2d[] = {1, 256};
    assert(rdna4_tensor_plan_bits(2, shape2d, strides2d, 4, &lay));
    assert(lay.element_bits == 4u && lay.alignment == 1u);
    assert(lay.byte_strides[0] == 0u && lay.byte_strides[1] == 128u);
    assert(lay.bytes == 16u + 3u * 128u);

    // 3D strided Int4 layout & 272-byte GPU descriptor parity.
    const int64_t shape3d[] = {6, 3, 2}, strides3d[] = {1, 8, 32};
    assert(rdna4_tensor_plan_bits(3, shape3d, strides3d, 4, &lay));
    assert(lay.byte_strides[0] == 0u && lay.byte_strides[1] == 4u && lay.byte_strides[2] == 16u);
    assert(lay.bytes == 3u + 2u * 4u + 1u * 16u); // 27 bytes

    rdna4_tensor_gpu_descriptor gpu;
    const uint64_t base = UINT64_C(0x400000100);
    assert(rdna4_tensor_gpu_plan(3, shape3d, &lay, base, &gpu));
    assert(sizeof(gpu) == 272u);
    assert(gpu.address == base && gpu.rank == 3u && gpu.element_bytes == 0u);
    assert(gpu.extents[0] == 6u && gpu.extents[1] == 3u && gpu.extents[2] == 2u && gpu.extents[3] == 0u);
    assert(gpu.byte_strides[0] == 0u && gpu.byte_strides[1] == 4u && gpu.byte_strides[2] == 16u && gpu.byte_strides[3] == 0u);

    // Verify nibble read/write semantics match global_tensor.rs (little-endian low/high nibble + i4 sign extension).
    uint8_t mem[32] = {0};
    for (int32_t z = 0; z < 2; ++z) {
        for (int32_t y = 0; y < 3; ++y) {
            for (int32_t x = 0; x < 6; ++x) {
                const int32_t c[] = {x, y, z};
                const uint8_t raw_nib = (uint8_t)((z * 7 + y * 3 + x) & 0x0Fu);
                assert(sim_nibble_write(&gpu, mem, base, c, raw_nib));
            }
        }
    }
    for (int32_t z = 0; z < 2; ++z) {
        for (int32_t y = 0; y < 3; ++y) {
            for (int32_t x = 0; x < 6; ++x) {
                const int32_t c[] = {x, y, z};
                const uint8_t expect_u4 = (uint8_t)((z * 7 + y * 3 + x) & 0x0Fu);
                const int8_t expect_i4 = (expect_u4 & 0x08u) ? (int8_t)(expect_u4 | 0xF0u) : (int8_t)expect_u4;
                int8_t got_u4 = -1, got_i4 = 0;
                assert(sim_nibble_read(&gpu, mem, base, c, false, &got_u4) && (uint8_t)got_u4 == expect_u4);
                assert(sim_nibble_read(&gpu, mem, base, c, true, &got_i4) && got_i4 == expect_i4);
            }
        }
    }
    // Verify exact byte packing: row (y=0,z=0) has nibbles {0,1,2,3,4,5} -> bytes {0x10, 0x32, 0x54}.
    assert(mem[0] == 0x10u && mem[1] == 0x32u && mem[2] == 0x54u && mem[3] == 0x00u);
    // Out-of-bounds read fails closed.
    const int32_t oob[] = {6, 0, 0};
    int8_t dummy = 0;
    assert(!sim_nibble_read(&gpu, mem, base, oob, false, &dummy));

    // Max rank (16D) packed Int4 succeeds.
    int64_t shape16[RDNA4_TENSOR_MAX_RANK];
    shape16[0] = 4;
    for (size_t d = 1; d < RDNA4_TENSOR_MAX_RANK; ++d) shape16[d] = 1;
    shape16[15] = 2;
    rdna4_tensor_layout lay16;
    assert(rdna4_tensor_plan_bits(16, shape16, NULL, 4, &lay16));
    assert(lay16.bytes == 4u && lay16.byte_strides[0] == 0u && lay16.byte_strides[15] == 2u);

    // Alignment, bounds, and overflow rejections.
    rdna4_tensor_layout bad_lay;
    assert(!rdna4_tensor_plan_bits(0, NULL, NULL, 4, &bad_lay));
    assert(!rdna4_tensor_plan_bits(17, shape16, NULL, 4, &bad_lay));
    assert(!rdna4_tensor_plan_bits(1, shape1d, NULL, 0, &bad_lay));
    assert(!rdna4_tensor_plan_bits(1, shape1d, NULL, 2, &bad_lay));
    assert(!rdna4_tensor_plan_bits(1, shape1d, NULL, 64, &bad_lay));
    assert(!rdna4_tensor_plan(1, shape1d, NULL, 0, &bad_lay));
    const int64_t odd_dim0[] = {7, 4};
    assert(!rdna4_tensor_plan_bits(2, odd_dim0, NULL, 4, &bad_lay));
    const int64_t bad_stride0[] = {2, 16};
    assert(!rdna4_tensor_plan_bits(2, shape2d, bad_stride0, 4, &bad_lay));
    const int64_t odd_stride1[] = {1, 33};
    assert(!rdna4_tensor_plan_bits(2, shape2d, odd_stride1, 4, &bad_lay));
    const int64_t overlap_stride1[] = {1, 30};
    assert(!rdna4_tensor_plan_bits(2, shape2d, overlap_stride1, 4, &bad_lay));
    const int64_t overflow4[] = {INT64_MAX - 1, 5};
    assert(!rdna4_tensor_plan_bits(2, overflow4, NULL, 4, &bad_lay));
    assert(!rdna4_tensor_gpu_plan(3, shape3d, &lay, 0, &gpu));
    assert(rdna4_tensor_gpu_plan(3, shape3d, &lay, UINT64_MAX - (lay.bytes - 1u), &gpu));
    assert(!rdna4_tensor_gpu_plan(3, shape3d, &lay, UINT64_MAX - (lay.bytes - 2u), &gpu));
    assert(!rdna4_tensor_gpu_plan(0, NULL, &lay, base, &gpu));
    assert(!rdna4_tensor_gpu_plan(2, odd_dim0, &lay, base, &gpu));
}

static void test_int4_cpu_slice_and_gpu_copy_plan(void) {
    // 3D strided Int4 CPU slice upload & readback with untouched guard bytes.
    const int64_t shape[] = {8, 4, 2}, strides[] = {1, 12, 56};
    rdna4_tensor_layout lay;
    assert(rdna4_tensor_plan_bits(3, shape, strides, 4, &lay));
    assert(lay.byte_strides[0] == 0u && lay.byte_strides[1] == 6u && lay.byte_strides[2] == 28u);
    assert(lay.bytes == 4u + 3u * 6u + 1u * 28u); // 50 bytes

    uint8_t storage[64];
    memset(storage, 0xA5, sizeof(storage));
    const int64_t origin[] = {2, 1, 0}, extent[] = {4, 2, 2}, host_strides[] = {1, 6, 16};
    // Host buffer: row = 2 bytes, row stride = 3 bytes, slice stride = 8 bytes -> 16 bytes total.
    uint8_t input[16] = {
        [0] = 0x10u, [1] = 0x32u,
        [3] = 0x54u, [4] = 0x76u,
        [8] = 0x98u, [9] = 0xBAu,
        [11] = 0xDCu, [12] = 0xFEu,
    };
    uint8_t output[16] = {0};
    assert(rdna4_tensor_copy_slice(3, shape, &lay, origin, extent, host_strides, storage, input, true));
    // Expected tensor byte offsets: base = origin[0]/2 + origin[1]*6 + origin[2]*28 = 1 + 6 = 7.
    assert(storage[6] == 0xA5u && storage[7] == 0x10u && storage[8] == 0x32u && storage[9] == 0xA5u);
    assert(storage[13] == 0x54u && storage[14] == 0x76u && storage[15] == 0xA5u);
    assert(storage[35] == 0x98u && storage[36] == 0xBAu && storage[41] == 0xDCu && storage[42] == 0xFEu);
    assert(rdna4_tensor_copy_slice(3, shape, &lay, origin, extent, host_strides, storage, output, false));
    assert(!memcmp(input, output, sizeof(input)));

    // Fail-closed CPU slice rejections (odd dim0 origin/extent, bad host strides, OOB).
    const int64_t odd_orig[] = {1, 1, 0}, odd_ext[] = {3, 2, 2};
    const int64_t bad_hstride0[] = {2, 6, 16}, odd_hstride1[] = {1, 5, 16}, tight_hstride1[] = {1, 2, 16};
    const int64_t oob_orig[] = {6, 1, 0};
    assert(!rdna4_tensor_copy_slice(3, shape, &lay, odd_orig, extent, host_strides, storage, output, false));
    assert(!rdna4_tensor_copy_slice(3, shape, &lay, origin, odd_ext, host_strides, storage, output, false));
    assert(!rdna4_tensor_copy_slice(3, shape, &lay, origin, extent, bad_hstride0, storage, output, false));
    assert(!rdna4_tensor_copy_slice(3, shape, &lay, origin, extent, odd_hstride1, storage, output, false));
    assert(!rdna4_tensor_copy_slice(3, shape, &lay, origin, extent, tight_hstride1, storage, output, false));
    assert(!rdna4_tensor_copy_slice(3, shape, &lay, oob_orig, extent, host_strides, storage, output, false));

    // GPU copyFromTensor: packed 3D Int4 coalesces to a single 32-byte span.
    const int64_t zero3[] = {0, 0, 0};
    rdna4_tensor_layout pack;
    assert(rdna4_tensor_plan_bits(3, shape, NULL, 4, &pack));
    assert(pack.bytes == 32u);
    uint8_t psrc[32], pdst[32] = {0};
    for (size_t i = 0; i < sizeof(psrc); ++i) psrc[i] = (uint8_t)(0x20u + i);
    test_tensor_copy_ctx ctx = {psrc, pdst, 0, 0};
    assert(rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, zero3, shape, shape, &pack, 0, zero3, shape,
                                       false, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 1u && ctx.total_bytes == 32u && !memcmp(psrc, pdst, sizeof(psrc)));

    // Strided 3D Int4 subslice -> packed 3D Int4 subslice emits 4 spans of 2 bytes and matches exact nibbles.
    uint8_t dst_packed[32] = {0};
    const int64_t dst_orig[] = {2, 0, 0};
    ctx = (test_tensor_copy_ctx){storage, dst_packed, 0, 0};
    assert(rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &lay, 0, origin, extent, shape, &pack, 0, dst_orig, extent,
                                       false, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 4u && ctx.total_bytes == 8u);
    // Packed dst layout has byte_strides {0, 4, 16}; dst_orig={2,0,0} starts at byte 1.
    assert(dst_packed[1] == 0x10u && dst_packed[2] == 0x32u);
    assert(dst_packed[5] == 0x54u && dst_packed[6] == 0x76u);
    assert(dst_packed[17] == 0x98u && dst_packed[18] == 0xBAu);
    assert(dst_packed[21] == 0xDCu && dst_packed[22] == 0xFEu);

    // Same-backing overlap rejection vs non-overlapping acceptance.
    ctx = (test_tensor_copy_ctx){NULL, NULL, 0, 0};
    assert(!rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, zero3, shape, shape, &pack, 16, zero3, shape,
                                        true, test_tensor_copy_apply, &ctx));
    assert(rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, zero3, shape, shape, &pack, 32, zero3, shape,
                                       true, test_tensor_copy_apply, &ctx));
    assert(ctx.span_count == 1u && ctx.total_bytes == 32u);

    // Fail-closed GPU copy rejections for 4-bit (odd origin/extent, bit-width mismatch, OOB).
    rdna4_tensor_layout lay8;
    assert(rdna4_tensor_plan_bits(3, shape, NULL, 8, &lay8));
    assert(!rdna4_tensor_copy_plan_bits(3, 4, 8, shape, &pack, 0, zero3, shape, shape, &lay8, 0, zero3, shape,
                                        false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, odd_orig, extent, shape, &pack, 0, zero3, extent,
                                        false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, zero3, extent, shape, &pack, 0, odd_orig, extent,
                                        false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, zero3, odd_ext, shape, &pack, 0, zero3, odd_ext,
                                        false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan_bits(3, 4, 4, shape, &pack, 0, oob_orig, extent, shape, &pack, 0, zero3, extent,
                                        false, test_tensor_copy_apply, &ctx));
    assert(!rdna4_tensor_copy_plan_bits(0, 4, 4, NULL, &pack, 0, NULL, NULL, NULL, &pack, 0, NULL, NULL,
                                        false, test_tensor_copy_apply, &ctx));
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
    test_int4_layout_and_descriptor_parity();
    test_int4_cpu_slice_and_gpu_copy_plan();
    puts("Tensor layout, 3D descriptors, wider matrices, Int4/UInt4 nibbles, strided slices, and GPU tensor copy spans passed");
}
