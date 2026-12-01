// garnet_managed_dirty.h - Pure-C dirty-range coalescer and eligibility policy
// for dual-copy MTLStorageModeManaged buffers (DEVICE_LOCAL VRAM GPU copy +
// cached host shadow). No ObjC or Vulkan runtime dependencies; host-tested.
#ifndef GARNET_MANAGED_DIRTY_H
#define GARNET_MANAGED_DIRTY_H

#include <stdint.h>

#define GARNET_MANAGED_MAX_RANGES    8u
#define GARNET_MANAGED_DUALCOPY_MIN  (64ULL << 10)
#define GARNET_MANAGED_DUALCOPY_MAX  (256ULL << 20)

typedef struct {
    uint64_t offset;
    uint64_t length;
} garnet_managed_range_t;

typedef struct {
    garnet_managed_range_t ranges[GARNET_MANAGED_MAX_RANGES];
    uint32_t count;
} garnet_managed_dirty_t;

static inline int garnet_managed_dualcopy_eligible(unsigned storage_mode,
                                                   int is_heap,
                                                   int is_imported,
                                                   uint64_t length,
                                                   int disabled,
                                                   int vram_mt,
                                                   int host_mt) {
    if (storage_mode != 1u) return 0;
    if (is_heap || is_imported || disabled) return 0;
    if (length < GARNET_MANAGED_DUALCOPY_MIN || length > GARNET_MANAGED_DUALCOPY_MAX) return 0;
    if (vram_mt < 0 || host_mt < 0 || vram_mt == host_mt) return 0;
    return 1;
}

static inline int garnet_managed_dirty_covers_full(const garnet_managed_dirty_t *d,
                                                   uint64_t buf_len) {
    if (!d || !buf_len || d->count != 1u) return 0;
    return d->ranges[0].offset == 0ULL && d->ranges[0].length >= buf_len ? 1 : 0;
}

static inline int garnet_managed_commit_flush_needed(uint32_t any_dirty_count,
                                                     int has_gpu_segment,
                                                     int host_only) {
    return (any_dirty_count != 0u && has_gpu_segment != 0 && host_only == 0) ? 1 : 0;
}

// Records a CPU-modified byte range [offset, offset + length) clamped to [0, buf_len).
// Coalesces overlapping and adjacent ranges in sorted order, collapsing to the
// enclosing span if distinct fragments would exceed GARNET_MANAGED_MAX_RANGES.
// Returns 1 iff the dirty set transitioned from empty (0) to non-empty (>0).
static inline int garnet_managed_dirty_add(garnet_managed_dirty_t *d,
                                           uint64_t buf_len,
                                           uint64_t offset,
                                           uint64_t length) {
    if (!d || !buf_len || !length || offset >= buf_len) return 0;
    uint64_t max_len = buf_len - offset;
    if (length > max_len) length = max_len;
    uint64_t start = offset;
    uint64_t end = offset + length;
    const int was_empty = (d->count == 0u) ? 1 : 0;

    garnet_managed_range_t merged[GARNET_MANAGED_MAX_RANGES + 1u];
    uint32_t out_n = 0u;
    uint32_t i = 0u;

    while (i < d->count && d->ranges[i].offset + d->ranges[i].length < start) {
        merged[out_n++] = d->ranges[i++];
    }
    while (i < d->count && d->ranges[i].offset <= end) {
        if (d->ranges[i].offset < start) start = d->ranges[i].offset;
        uint64_t r_end = d->ranges[i].offset + d->ranges[i].length;
        if (r_end > end) end = r_end;
        i++;
    }
    merged[out_n++] = (garnet_managed_range_t){ start, end - start };
    while (i < d->count) {
        merged[out_n++] = d->ranges[i++];
    }

    if (out_n <= GARNET_MANAGED_MAX_RANGES) {
        for (uint32_t k = 0u; k < out_n; k++) d->ranges[k] = merged[k];
        d->count = out_n;
    } else {
        uint64_t lo = merged[0].offset;
        uint64_t hi = merged[out_n - 1u].offset + merged[out_n - 1u].length;
        d->ranges[0] = (garnet_managed_range_t){ lo, hi - lo };
        d->count = 1u;
    }
    return was_empty;
}

// Extracts all pending dirty ranges into out[0..ret) and clears the set.
static inline uint32_t garnet_managed_dirty_drain(garnet_managed_dirty_t *d,
                                                  garnet_managed_range_t *out,
                                                  uint32_t max_out) {
    if (!d || !d->count) return 0u;
    const uint32_t n = d->count;
    if (!out || max_out == 0u) {
        d->count = 0u;
        return 0u;
    }
    if (n <= max_out) {
        for (uint32_t i = 0u; i < n; i++) out[i] = d->ranges[i];
        d->count = 0u;
        return n;
    }
    // Defensive fallback if caller supplies a smaller output buffer: collapse to enclosing span.
    uint64_t lo = d->ranges[0].offset;
    uint64_t hi = d->ranges[n - 1u].offset + d->ranges[n - 1u].length;
    out[0] = (garnet_managed_range_t){ lo, hi - lo };
    d->count = 0u;
    return 1u;
}

#endif /* GARNET_MANAGED_DIRTY_H */
