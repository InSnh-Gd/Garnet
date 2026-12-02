#ifndef GARNET_TENSOR_PURE_H
#define GARNET_TENSOR_PURE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { RDNA4_TENSOR_MAX_RANK = 16 };

typedef struct {
    uint64_t byte_strides[RDNA4_TENSOR_MAX_RANK];
    uint64_t bytes;
    unsigned alignment;
    unsigned element_bits;
} rdna4_tensor_layout;

typedef struct {
    uint64_t address;
    uint64_t extents[RDNA4_TENSOR_MAX_RANK];
    uint64_t byte_strides[RDNA4_TENSOR_MAX_RANK];
    uint32_t rank, element_bytes;
} rdna4_tensor_gpu_descriptor;

_Static_assert(sizeof(rdna4_tensor_gpu_descriptor) == 272, "tensor descriptor size");
_Static_assert(offsetof(rdna4_tensor_gpu_descriptor, byte_strides) == 136, "tensor descriptor strides");
_Static_assert(offsetof(rdna4_tensor_gpu_descriptor, rank) == 264, "tensor descriptor rank");
_Static_assert(offsetof(rdna4_tensor_gpu_descriptor, element_bytes) == 268, "tensor descriptor element_bytes");

static inline bool rdna4_tensor_bits_valid(unsigned element_bits) {
    return element_bits == 4u || element_bits == 8u || element_bits == 16u || element_bits == 32u;
}

static inline unsigned rdna4_tensor_min_alignment(unsigned element_bits) {
    return element_bits == 4u ? 1u : (element_bits / 8u);
}

static inline bool rdna4_tensor_ranges_overlap(uint64_t left, uint64_t left_size, uint64_t right, uint64_t right_size) {
    return left_size && right_size && (left <= right ? right - left < left_size : left - right < right_size);
}

static inline bool rdna4_tensor_gpu_plan(size_t rank, const int64_t *extents,
    const rdna4_tensor_layout *layout, uint64_t address, rdna4_tensor_gpu_descriptor *out) {
    if (!layout || !out || rank > RDNA4_TENSOR_MAX_RANK || (rank && !extents) ||
        !rdna4_tensor_bits_valid(layout->element_bits) ||
        layout->alignment != rdna4_tensor_min_alignment(layout->element_bits) ||
        (layout->element_bits == 4u && rank == 0) ||
        !layout->bytes || !address || address % layout->alignment ||
        layout->bytes - 1u > UINT64_MAX - address) return false;
    // Packed 4-bit nibbles encode element_bytes = 0 (2 nibbles/byte along dim 0, byte_strides[d] in bytes for d >= 1).
    rdna4_tensor_gpu_descriptor descriptor = {
        .address = address,
        .rank = (uint32_t)rank,
        .element_bytes = layout->element_bits == 4u ? 0u : (layout->element_bits / 8u),
    };
    for (size_t dimension = 0; dimension < rank; ++dimension) {
        if (extents[dimension] <= 0) return false;
        if (layout->element_bits == 4u && dimension == 0 && (extents[0] & 1) != 0) return false;
        descriptor.extents[dimension] = (uint64_t)extents[dimension];
        descriptor.byte_strides[dimension] = layout->byte_strides[dimension];
    }
    *out = descriptor;
    return true;
}

static inline bool rdna4_tensor_plan_bits(size_t rank, const int64_t *extents, const int64_t *strides,
                                          unsigned element_bits, rdna4_tensor_layout *out) {
    if (!out || rank > RDNA4_TENSOR_MAX_RANK || !rdna4_tensor_bits_valid(element_bits) ||
        (rank && !extents) || (rank && strides && strides[0] != 1)) return false;
    if (element_bits == 4u) {
        if (rank == 0 || extents[0] <= 0 || (extents[0] & 1) != 0) return false;
        const uint64_t row_bytes = (uint64_t)extents[0] / 2u;
        rdna4_tensor_layout layout = {.bytes = row_bytes, .alignment = 1u, .element_bits = 4u};
        layout.byte_strides[0] = 0u;
        uint64_t next_stride = row_bytes;
        for (size_t dimension = 1; dimension < rank; ++dimension) {
            if (extents[dimension] <= 0) return false;
            uint64_t stride = next_stride;
            if (strides) {
                if (strides[dimension] <= 0 || (strides[dimension] & 1) != 0) return false;
                stride = (uint64_t)strides[dimension] / 2u;
                if (stride < next_stride) return false;
            } else if (stride > (uint64_t)INT64_MAX / 2u) {
                return false;
            }
            const uint64_t steps = (uint64_t)extents[dimension] - 1u;
            if (steps > (UINT64_MAX - layout.bytes) / stride) return false;
            layout.bytes += steps * stride;
            layout.byte_strides[dimension] = stride;
            if (dimension + 1 < rank) {
                if ((uint64_t)extents[dimension] > UINT64_MAX / stride) return false;
                next_stride = (uint64_t)extents[dimension] * stride;
            }
        }
        *out = layout;
        return true;
    }

    const unsigned element_bytes = element_bits / 8u;
    rdna4_tensor_layout layout = {.bytes = element_bytes, .alignment = element_bytes, .element_bits = element_bits};
    uint64_t next_stride = element_bytes;
    for (size_t dimension = 0; dimension < rank; ++dimension) {
        if (extents[dimension] <= 0) return false;
        uint64_t stride = next_stride;
        if (strides) {
            if (strides[dimension] <= 0 || (uint64_t)strides[dimension] > UINT64_MAX / element_bytes) return false;
            stride = (uint64_t)strides[dimension] * element_bytes;
            if (stride < next_stride) return false;
        }
        const uint64_t steps = (uint64_t)extents[dimension] - 1u;
        if (steps > (UINT64_MAX - layout.bytes) / stride) return false;
        layout.bytes += steps * stride;
        layout.byte_strides[dimension] = stride;
        if (dimension + 1 < rank) {
            if ((uint64_t)extents[dimension] > UINT64_MAX / stride) return false;
            next_stride = (uint64_t)extents[dimension] * stride;
        }
    }
    *out = layout;
    return true;
}

static inline bool rdna4_tensor_plan(size_t rank, const int64_t *extents, const int64_t *strides,
                                     unsigned element_bytes, rdna4_tensor_layout *out) {
    if (element_bytes != 1u && element_bytes != 2u && element_bytes != 4u) return false;
    return rdna4_tensor_plan_bits(rank, extents, strides, element_bytes * 8u, out);
}

static inline bool rdna4_tensor_copy_slice(size_t rank, const int64_t *shape,
    const rdna4_tensor_layout *layout, const int64_t *origin, const int64_t *extent,
    const int64_t *host_strides, void *storage, void *host, bool upload) {
    if (!layout || !storage || !host || rank > RDNA4_TENSOR_MAX_RANK ||
        !rdna4_tensor_bits_valid(layout->element_bits) ||
        layout->alignment != rdna4_tensor_min_alignment(layout->element_bits)) return false;
    if (rank && (!shape || !origin || !extent || !host_strides)) return false;

    size_t storage_offset = 0;
    size_t byte_strides[RDNA4_TENSOR_MAX_RANK] = {0};
    size_t first = 0;
    size_t bytes = 0;

    if (layout->element_bits == 4u) {
        if (rank == 0 || shape[0] <= 0 || (shape[0] & 1) != 0 ||
            origin[0] < 0 || origin[0] >= shape[0] || (origin[0] & 1) != 0 ||
            extent[0] <= 0 || extent[0] > shape[0] - origin[0] || (extent[0] & 1) != 0 ||
            host_strides[0] != 1 || layout->byte_strides[0] != 0u) return false;
        const uint64_t orig0_bytes = (uint64_t)origin[0] / 2u;
        const uint64_t row_bytes64 = (uint64_t)extent[0] / 2u;
        if (orig0_bytes > SIZE_MAX || row_bytes64 > SIZE_MAX) return false;
        storage_offset = (size_t)orig0_bytes;
        size_t host_size = (size_t)row_bytes64;
        size_t host_step = (size_t)row_bytes64;
        for (size_t dimension = 1; dimension < rank; ++dimension) {
            if (origin[dimension] < 0 || origin[dimension] >= shape[dimension] || extent[dimension] <= 0 ||
                extent[dimension] > shape[dimension] - origin[dimension] || host_strides[dimension] <= 0 ||
                (host_strides[dimension] & 1) != 0 || !layout->byte_strides[dimension]) return false;
            const uint64_t step64 = (uint64_t)host_strides[dimension] / 2u;
            if (step64 > SIZE_MAX) return false;
            const size_t step = (size_t)step64;
            if (step < host_step || (uint64_t)extent[dimension] > SIZE_MAX / step ||
                (uint64_t)(extent[dimension] - 1) > (SIZE_MAX - host_size) / step) return false;
            host_size += (size_t)(extent[dimension] - 1) * step;
            host_step = (size_t)extent[dimension] * step;
            byte_strides[dimension] = step;
            if ((uint64_t)origin[dimension] > (SIZE_MAX - storage_offset) / layout->byte_strides[dimension])
                return false;
            storage_offset += (size_t)((uint64_t)origin[dimension] * layout->byte_strides[dimension]);
        }
        first = 1;
        bytes = (size_t)row_bytes64;
    } else {
        const size_t element_bytes = layout->element_bits / 8u;
        size_t host_size = element_bytes, host_step = element_bytes;
        for (size_t dimension = 0; dimension < rank; ++dimension) {
            if (origin[dimension] < 0 || origin[dimension] >= shape[dimension] || extent[dimension] <= 0 ||
                extent[dimension] > shape[dimension] - origin[dimension] || host_strides[dimension] <= 0 ||
                (uint64_t)host_strides[dimension] > SIZE_MAX / element_bytes ||
                !layout->byte_strides[dimension]) return false;
            const size_t step = (size_t)host_strides[dimension] * element_bytes;
            if (step < host_step || (uint64_t)extent[dimension] > SIZE_MAX / step ||
                (uint64_t)(extent[dimension] - 1) > (SIZE_MAX - host_size) / step) return false;
            host_size += (size_t)(extent[dimension] - 1) * step;
            host_step = (size_t)extent[dimension] * step;
            byte_strides[dimension] = step;
            if ((uint64_t)origin[dimension] > (SIZE_MAX - storage_offset) / layout->byte_strides[dimension])
                return false;
            storage_offset += (size_t)((uint64_t)origin[dimension] * layout->byte_strides[dimension]);
        }
        const bool contiguous = rank && byte_strides[0] == element_bytes;
        first = contiguous ? 1 : 0;
        bytes = contiguous ? (size_t)extent[0] * element_bytes : element_bytes;
    }

    uint8_t *tensor_bytes = (uint8_t *)storage + storage_offset;
    uint8_t *host_bytes = (uint8_t *)host;
    int64_t index[RDNA4_TENSOR_MAX_RANK] = {0};
    for (;;) {
        memmove(upload ? tensor_bytes : host_bytes, upload ? host_bytes : tensor_bytes, bytes);
        size_t dimension = first;
        for (; dimension < rank; ++dimension) {
            if (++index[dimension] < extent[dimension]) {
                tensor_bytes += layout->byte_strides[dimension];
                host_bytes += byte_strides[dimension];
                break;
            }
            index[dimension] = 0;
            tensor_bytes -= (uint64_t)(extent[dimension] - 1) * layout->byte_strides[dimension];
            host_bytes -= (uint64_t)(extent[dimension] - 1) * byte_strides[dimension];
        }
        if (dimension == rank) return true;
    }
}

typedef bool (*rdna4_tensor_copy_span_fn)(uint64_t src_offset, uint64_t dst_offset, uint64_t size, void *ctx);

// Plan GPU buffer copy spans for MTL4ComputeCommandEncoder copyFromTensor:toTensor:.
// Coalesces innermost contiguous dimensions where both source and destination strides are unit-packed,
// validates rank/type/extents/bounds/overflow, and rejects overlapping ranges on the same backing buffer.
static inline bool rdna4_tensor_copy_plan_bits(
    size_t rank, unsigned src_element_bits, unsigned dst_element_bits,
    const int64_t *src_shape, const rdna4_tensor_layout *src_layout, uint64_t src_base_offset,
    const int64_t *src_origin, const int64_t *src_extent,
    const int64_t *dst_shape, const rdna4_tensor_layout *dst_layout, uint64_t dst_base_offset,
    const int64_t *dst_origin, const int64_t *dst_extent,
    bool same_backing, rdna4_tensor_copy_span_fn emit, void *ctx) {
    if (rank > RDNA4_TENSOR_MAX_RANK || !src_layout || !dst_layout || !emit) return false;
    if (src_element_bits != dst_element_bits || !rdna4_tensor_bits_valid(src_element_bits)) return false;
    const unsigned expect_align = rdna4_tensor_min_alignment(src_element_bits);
    if (src_layout->element_bits != src_element_bits || dst_layout->element_bits != dst_element_bits ||
        src_layout->alignment != expect_align || dst_layout->alignment != expect_align)
        return false;
    if (src_element_bits == 4u && rank == 0) return false;
    if (rank && (!src_shape || !src_origin || !src_extent || !dst_shape || !dst_origin || !dst_extent))
        return false;

    uint64_t src_off = src_base_offset;
    uint64_t dst_off = dst_base_offset;
    uint64_t src_span = 0;
    uint64_t dst_span = 0;
    size_t dim_start = 0;

    if (src_element_bits == 4u) {
        if (src_shape[0] <= 0 || (src_shape[0] & 1) != 0 || dst_shape[0] <= 0 || (dst_shape[0] & 1) != 0)
            return false;
        if (src_extent[0] <= 0 || dst_extent[0] != src_extent[0] || (src_extent[0] & 1) != 0)
            return false;
        if (src_origin[0] < 0 || src_origin[0] >= src_shape[0] || (src_origin[0] & 1) != 0 ||
            src_extent[0] > src_shape[0] - src_origin[0])
            return false;
        if (dst_origin[0] < 0 || dst_origin[0] >= dst_shape[0] || (dst_origin[0] & 1) != 0 ||
            dst_extent[0] > dst_shape[0] - dst_origin[0])
            return false;
        if (src_layout->byte_strides[0] != 0u || dst_layout->byte_strides[0] != 0u) return false;
        const uint64_t s_off0 = (uint64_t)src_origin[0] / 2u;
        const uint64_t d_off0 = (uint64_t)dst_origin[0] / 2u;
        if (s_off0 > UINT64_MAX - src_off || d_off0 > UINT64_MAX - dst_off) return false;
        src_off += s_off0;
        dst_off += d_off0;
        src_span = (uint64_t)src_extent[0] / 2u;
        dst_span = src_span;
        dim_start = 1;
    } else {
        src_span = src_element_bits / 8u;
        dst_span = src_span;
        dim_start = 0;
    }

    for (size_t d = dim_start; d < rank; ++d) {
        if (src_extent[d] <= 0 || dst_extent[d] != src_extent[d]) return false;
        if (src_origin[d] < 0 || src_origin[d] >= src_shape[d] ||
            src_extent[d] > src_shape[d] - src_origin[d])
            return false;
        if (dst_origin[d] < 0 || dst_origin[d] >= dst_shape[d] ||
            dst_extent[d] > dst_shape[d] - dst_origin[d])
            return false;
        const uint64_t s_stride = src_layout->byte_strides[d];
        const uint64_t d_stride = dst_layout->byte_strides[d];
        if (!s_stride || !d_stride) return false;
        if ((uint64_t)src_origin[d] > (UINT64_MAX - src_off) / s_stride) return false;
        src_off += (uint64_t)src_origin[d] * s_stride;
        if ((uint64_t)dst_origin[d] > (UINT64_MAX - dst_off) / d_stride) return false;
        dst_off += (uint64_t)dst_origin[d] * d_stride;
        const uint64_t steps = (uint64_t)src_extent[d] - 1u;
        if (steps > (UINT64_MAX - src_span) / s_stride) return false;
        src_span += steps * s_stride;
        if (steps > (UINT64_MAX - dst_span) / d_stride) return false;
        dst_span += steps * d_stride;
    }
    if (src_span - 1u > UINT64_MAX - src_off || dst_span - 1u > UINT64_MAX - dst_off)
        return false;
    if (same_backing && rdna4_tensor_ranges_overlap(src_off, src_span, dst_off, dst_span))
        return false;

    // Coalesce innermost dimensions whose byte strides form a single contiguous run on both sides.
    size_t first_loop_dim = dim_start;
    uint64_t run_bytes = src_element_bits == 4u ? ((uint64_t)src_extent[0] / 2u) : (uint64_t)(src_element_bits / 8u);
    while (first_loop_dim < rank) {
        if (src_layout->byte_strides[first_loop_dim] != run_bytes ||
            dst_layout->byte_strides[first_loop_dim] != run_bytes)
            break;
        if ((uint64_t)src_extent[first_loop_dim] > UINT64_MAX / run_bytes) return false;
        run_bytes *= (uint64_t)src_extent[first_loop_dim];
        ++first_loop_dim;
    }

    int64_t index[RDNA4_TENSOR_MAX_RANK] = {0};
    uint64_t cur_src = src_off;
    uint64_t cur_dst = dst_off;
    for (;;) {
        if (!emit(cur_src, cur_dst, run_bytes, ctx)) return false;
        size_t d = first_loop_dim;
        for (; d < rank; ++d) {
            if (++index[d] < src_extent[d]) {
                cur_src += src_layout->byte_strides[d];
                cur_dst += dst_layout->byte_strides[d];
                break;
            }
            index[d] = 0;
            cur_src -= (uint64_t)(src_extent[d] - 1) * src_layout->byte_strides[d];
            cur_dst -= (uint64_t)(src_extent[d] - 1) * dst_layout->byte_strides[d];
        }
        if (d == rank) return true;
    }
}

static inline bool rdna4_tensor_copy_plan(
    size_t rank, unsigned src_element_bytes, unsigned dst_element_bytes,
    const int64_t *src_shape, const rdna4_tensor_layout *src_layout, uint64_t src_base_offset,
    const int64_t *src_origin, const int64_t *src_extent,
    const int64_t *dst_shape, const rdna4_tensor_layout *dst_layout, uint64_t dst_base_offset,
    const int64_t *dst_origin, const int64_t *dst_extent,
    bool same_backing, rdna4_tensor_copy_span_fn emit, void *ctx) {
    if ((src_element_bytes != 1u && src_element_bytes != 2u && src_element_bytes != 4u) ||
        (dst_element_bytes != 1u && dst_element_bytes != 2u && dst_element_bytes != 4u))
        return false;
    return rdna4_tensor_copy_plan_bits(
        rank, src_element_bytes * 8u, dst_element_bytes * 8u,
        src_shape, src_layout, src_base_offset, src_origin, src_extent,
        dst_shape, dst_layout, dst_base_offset, dst_origin, dst_extent,
        same_backing, emit, ctx);
}

#endif
