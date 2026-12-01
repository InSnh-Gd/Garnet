// garnet_managed_dirty.h - Pure-C dirty-range coalescer and eligibility policy
// for dual-copy MTLStorageModeManaged buffers (DEVICE_LOCAL VRAM GPU copy +
// cached host shadow). No ObjC or Vulkan runtime dependencies; host-tested.
#ifndef GARNET_MANAGED_DIRTY_H
#define GARNET_MANAGED_DIRTY_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define GARNET_MANAGED_MAX_RANGES    16u
#define GARNET_MANAGED_DUALCOPY_MIN  (64ULL << 10)
#define GARNET_MANAGED_DUALCOPY_MAX  (256ULL << 20)

typedef struct {
    uint64_t offset;
    uint64_t length;
} garnet_managed_range_t;

typedef struct {
    garnet_managed_range_t ranges[GARNET_MANAGED_MAX_RANGES];
    garnet_managed_range_t *heap_ranges;
    uint32_t heap_cap;
    uint32_t count;
} garnet_managed_dirty_t;

static inline const garnet_managed_range_t *garnet_managed_dirty_data(const garnet_managed_dirty_t *d) {
    if (!d) return NULL;
    return d->heap_ranges ? d->heap_ranges : d->ranges;
}

static inline void garnet_managed_dirty_destroy(garnet_managed_dirty_t *d) {
    if (!d) return;
    free(d->heap_ranges);
    d->heap_ranges = NULL;
    d->heap_cap = 0u;
    d->count = 0u;
}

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
    const garnet_managed_range_t *cur = garnet_managed_dirty_data(d);
    return cur[0].offset == 0ULL && cur[0].length >= buf_len ? 1 : 0;
}

// Submit-time Managed upload policy: only drain dirty buffers when a real GPU segment
// is actually ready to submit under its queue lock (never during early commit/prepare
// while another queue can reorder ahead or the CB is parked on an event/fence wait).
static inline int garnet_managed_submit_flush_needed(uint32_t any_dirty_count,
                                                     uint32_t prep_active_count,
                                                     int has_gpu_segment,
                                                     int host_only) {
    return ((any_dirty_count != 0u || prep_active_count != 0u) &&
            has_gpu_segment != 0 && host_only == 0) ? 1 : 0;
}

static inline int garnet_managed_commit_flush_needed(uint32_t any_dirty_count,
                                                     int has_gpu_segment,
                                                     int host_only) {
    return garnet_managed_submit_flush_needed(any_dirty_count, 0u, has_gpu_segment, host_only);
}

// Compute-queue submissions must always wait on the device Managed upload timeline
// semaphore whenever GFX has published any upload sequence (in Vulkan, a semaphore wait
// on an earlier compute submission does not order later submissions on the same queue).
static inline int garnet_managed_compute_wait_needed(uint64_t published_seq) {
    return (published_seq > 0ULL) ? 1 : 0;
}

// Records a CPU-modified byte range [offset, offset + length) clamped to [0, buf_len).
// Coalesces overlapping and adjacent ranges in sorted order, spilling to an exact
// growable heap array when distinct fragments exceed GARNET_MANAGED_MAX_RANGES so
// unmodified middle gaps are never synthesized or overwritten.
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

    const garnet_managed_range_t *cur = garnet_managed_dirty_data(d);
    const uint32_t n = d->count;
    uint32_t lo = 0u;
    while (lo < n && cur[lo].offset + cur[lo].length < start) lo++;
    uint32_t hi = lo;
    while (hi < n && cur[hi].offset <= end) {
        if (cur[hi].offset < start) start = cur[hi].offset;
        const uint64_t r_end = cur[hi].offset + cur[hi].length;
        if (r_end > end) end = r_end;
        hi++;
    }
    const uint32_t removed = hi - lo;
    const uint32_t tail = n - hi;
    const uint32_t out_n = n - removed + 1u;

    garnet_managed_range_t *dst = d->heap_ranges ? d->heap_ranges : d->ranges;
    if (out_n > GARNET_MANAGED_MAX_RANGES && out_n > d->heap_cap) {
        uint32_t new_cap = d->heap_cap ? d->heap_cap : (GARNET_MANAGED_MAX_RANGES * 2u);
        while (new_cap < out_n) {
            if (new_cap > UINT32_MAX / 2u) { new_cap = out_n; break; }
            new_cap *= 2u;
        }
        garnet_managed_range_t *grown = NULL;
        const size_t cap_sz = (size_t)new_cap;
        if (cap_sz <= SIZE_MAX / sizeof(*grown)) {
            if (d->heap_ranges) {
                grown = (garnet_managed_range_t *)realloc(d->heap_ranges, cap_sz * sizeof(*grown));
            } else {
                grown = (garnet_managed_range_t *)malloc(cap_sz * sizeof(*grown));
                if (grown && n > 0u) memcpy(grown, d->ranges, (size_t)n * sizeof(*grown));
            }
        }
        if (grown) {
            d->heap_ranges = grown;
            d->heap_cap = new_cap;
            dst = grown;
        } else {
            // OOM-only last-resort fallback: preserve correctness without crashing.
            uint64_t span_lo = (n > 0u && cur[0].offset < start) ? cur[0].offset : start;
            uint64_t span_hi = end;
            if (n > 0u) {
                const uint64_t last_end = cur[n - 1u].offset + cur[n - 1u].length;
                if (last_end > span_hi) span_hi = last_end;
            }
            dst[0] = (garnet_managed_range_t){ span_lo, span_hi - span_lo };
            d->count = 1u;
            return was_empty;
        }
    }

    if (tail > 0u && removed != 1u) {
        memmove(&dst[lo + 1u], &dst[hi], (size_t)tail * sizeof(*dst));
    }
    dst[lo] = (garnet_managed_range_t){ start, end - start };
    d->count = out_n;
    return was_empty;
}

// Extracts all exact pending dirty ranges with zero gap synthesis.
// When count <= inline_cap, copies into inline_out (*out_heap_owned = 0).
// When count > inline_cap, transfers ownership of the heap array (*out_heap_owned = 1;
// caller must free(*out_ptr)).
static inline uint32_t garnet_managed_dirty_drain_exact(garnet_managed_dirty_t *d,
                                                        garnet_managed_range_t *inline_out,
                                                        uint32_t inline_cap,
                                                        garnet_managed_range_t **out_ptr,
                                                        int *out_heap_owned) {
    if (out_ptr) *out_ptr = NULL;
    if (out_heap_owned) *out_heap_owned = 0;
    if (!d || !d->count) return 0u;
    const uint32_t n = d->count;
    const garnet_managed_range_t *cur = garnet_managed_dirty_data(d);
    if (inline_out && n <= inline_cap) {
        memcpy(inline_out, cur, (size_t)n * sizeof(*cur));
        if (d->heap_ranges) {
            free(d->heap_ranges);
            d->heap_ranges = NULL;
            d->heap_cap = 0u;
        }
        d->count = 0u;
        if (out_ptr) *out_ptr = inline_out;
        return n;
    }
    if (d->heap_ranges) {
        garnet_managed_range_t *stolen = d->heap_ranges;
        d->heap_ranges = NULL;
        d->heap_cap = 0u;
        d->count = 0u;
        if (out_ptr) *out_ptr = stolen;
        if (out_heap_owned) *out_heap_owned = 1;
        return n;
    }
    garnet_managed_range_t *copy = (garnet_managed_range_t *)malloc((size_t)n * sizeof(*copy));
    if (copy) {
        memcpy(copy, cur, (size_t)n * sizeof(*copy));
        d->count = 0u;
        if (out_ptr) *out_ptr = copy;
        if (out_heap_owned) *out_heap_owned = 1;
        return n;
    }
    if (inline_out && inline_cap > 0u) {
        uint64_t lo = cur[0].offset;
        uint64_t hi = cur[n - 1u].offset + cur[n - 1u].length;
        inline_out[0] = (garnet_managed_range_t){ lo, hi - lo };
        d->count = 0u;
        if (out_ptr) *out_ptr = inline_out;
        return 1u;
    }
    d->count = 0u;
    return 0u;
}

// Extracts all pending dirty ranges into fixed out[0..ret) and clears the set.
static inline uint32_t garnet_managed_dirty_drain(garnet_managed_dirty_t *d,
                                                  garnet_managed_range_t *out,
                                                  uint32_t max_out) {
    if (!d || !d->count) return 0u;
    const uint32_t n = d->count;
    const garnet_managed_range_t *cur = garnet_managed_dirty_data(d);
    if (!out || max_out == 0u) {
        garnet_managed_dirty_destroy(d);
        return 0u;
    }
    if (n <= max_out) {
        memcpy(out, cur, (size_t)n * sizeof(*cur));
        garnet_managed_dirty_destroy(d);
        return n;
    }
    // Fixed-buffer caller supplied a smaller output array: collapse to enclosing span.
    uint64_t lo = cur[0].offset;
    uint64_t hi = cur[n - 1u].offset + cur[n - 1u].length;
    out[0] = (garnet_managed_range_t){ lo, hi - lo };
    garnet_managed_dirty_destroy(d);
    return 1u;
}

#endif /* GARNET_MANAGED_DIRTY_H */
