// garnet_managed_dirty.h - Pure-C dirty-range coalescer and eligibility policy
// for dual-copy MTLStorageModeManaged buffers (DEVICE_LOCAL VRAM GPU copy +
// cached host shadow). No ObjC or Vulkan runtime dependencies; host-tested.
#ifndef GARNET_MANAGED_DIRTY_H
#define GARNET_MANAGED_DIRTY_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define GARNET_MANAGED_MAX_RANGES        16u
#define GARNET_MANAGED_DUALCOPY_MIN      (64ULL << 10)
#define GARNET_MANAGED_DUALCOPY_MAX      (256ULL << 20)
#define GARNET_MANAGED_VRAM_RESERVE_MIN  (2ULL << 30)
#define GARNET_POOL_REC_CAP_MIN          (256ULL << 20)
#define GARNET_POOL_REC_CAP_MAX          (1536ULL << 20)

// Scale the memory pool recycle cache to 1/8 of discovered DEVICE_LOCAL VRAM,
// clamped to [256 MiB, 1.5 GiB] so large working sets avoid eviction thrashing
// while smaller-VRAM GPUs remain bounded.
static inline uint64_t garnet_pool_recycle_cap(uint64_t vram_bytes) {
    const uint64_t scaled = vram_bytes >> 3;
    if (scaled < GARNET_POOL_REC_CAP_MIN) return GARNET_POOL_REC_CAP_MIN;
    if (scaled > GARNET_POOL_REC_CAP_MAX) return GARNET_POOL_REC_CAP_MAX;
    return scaled;
}

// Pick primary and fallback DEVICE_LOCAL memory types for dual-copy Managed VRAM.
// On Full-BAR hosts, prefer HOST_VISIBLE VRAM (PTE.D=0, non-DCC) so linear VkImage
// aliases never share pages with GFX12 DCC-enabled NO_CPU_ACCESS BOs; fall back to
// NO_CPU_ACCESS on OOM. On Small-BAR hosts, keep NO_CPU_ACCESS so BAR0 stays free
// for scanout slots and linear aliasing stays fail-closed.
static inline void garnet_managed_choose_vram_memtypes(int full_bar,
                                                       int vram_visible_mt,
                                                       int vram_only_mt,
                                                       int *primary_out,
                                                       int *fallback_out) {
    int primary = -1, fallback = -1;
    if (full_bar && vram_visible_mt >= 0) {
        primary = vram_visible_mt;
        if (vram_only_mt >= 0 && vram_only_mt != primary) fallback = vram_only_mt;
    } else {
        primary = vram_only_mt >= 0 ? vram_only_mt : (full_bar ? vram_visible_mt : -1);
        if (full_bar && vram_visible_mt >= 0 && vram_visible_mt != primary) fallback = vram_visible_mt;
    }
    if (primary_out) *primary_out = primary;
    if (fallback_out) *fallback_out = fallback;
}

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

// Dynamic single-buffer VRAM cap for dual-copy Managed buffers. Reserves
// max(2 GiB, working_set / 4) for render targets, heaps, and fragmentation,
// and bounds each buffer to half of usable VRAM and the remaining headroom.
static inline uint64_t garnet_managed_dualcopy_headroom_cap(uint64_t working_set,
                                                            uint64_t alloc_total) {
    const uint64_t quarter = working_set >> 2;
    const uint64_t reserve = quarter > GARNET_MANAGED_VRAM_RESERVE_MIN
                                 ? quarter
                                 : GARNET_MANAGED_VRAM_RESERVE_MIN;
    if (working_set <= reserve) return 0ULL;
    const uint64_t usable = working_set - reserve;
    if (alloc_total >= usable) return 0ULL;
    const uint64_t headroom = usable - alloc_total;
    const uint64_t single_cap = usable >> 1;
    return headroom < single_cap ? headroom : single_cap;
}

static inline int garnet_managed_dualcopy_eligible_headroom(unsigned storage_mode,
                                                            int is_heap,
                                                            int is_imported,
                                                            uint64_t length,
                                                            int disabled,
                                                            int vram_mt,
                                                            int host_mt,
                                                            uint64_t working_set,
                                                            uint64_t alloc_total) {
    if (storage_mode != 1u) return 0;
    if (is_heap || is_imported || disabled) return 0;
    if (length < GARNET_MANAGED_DUALCOPY_MIN) return 0;
    if (vram_mt < 0 || host_mt < 0 || vram_mt == host_mt) return 0;
    const uint64_t cap = garnet_managed_dualcopy_headroom_cap(working_set, alloc_total);
    if (!cap || length > cap) return 0;
    return 1;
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

// Compute-queue submissions must wait on the device Managed upload timeline semaphore
// whenever GFX has published an upload sequence that has not yet completed. Once
// completed_seq >= published_seq, steady-state compute submits skip the semaphore wait.
static inline int garnet_managed_compute_wait_needed_ex(uint64_t published_seq,
                                                        uint64_t completed_seq) {
    return (published_seq > 0ULL && completed_seq < published_seq) ? 1 : 0;
}

static inline int garnet_managed_compute_wait_needed(uint64_t published_seq) {
    return garnet_managed_compute_wait_needed_ex(published_seq, 0ULL);
}

// Allow a compute-queue submission to record and submit managedInit directly on
// the compute queue ([managedInit, linearInit, vk] in one vkQueueSubmit) when no
// prior GFX ordering dependency, in-flight GFX work, concurrent GFX upload prep,
// or uncompleted GFX managed upload requires cross-queue GFX serialization.
static inline int garnet_managed_compute_single_submit_ok(int submit_compute,
                                                          uint64_t pre_wait,
                                                          uint32_t gfx_inflight,
                                                          uint32_t prep_active,
                                                          uint64_t pub_gfx_managed_seq,
                                                          uint64_t done_managed_seq,
                                                          int has_compute_pool) {
    if (!submit_compute || !has_compute_pool) return 0;
    if (pre_wait > 0ULL || gfx_inflight > 0u || prep_active > 0u) return 0;
    if (garnet_managed_compute_wait_needed_ex(pub_gfx_managed_seq, done_managed_seq)) return 0;
    return 1;
}

// Copy-path-b writeback host visibility policy: host-visible backings (IOSurface, Shared,
// NoCopy) need immediate host visibility; dual-copy Managed buffers write back into
// DEVICE_LOCAL VRAM only and defer VRAM->shadow host sync strictly to synchronizeResource:.
static inline int garnet_ios_writeback_needs_host_sync(int is_managed_dual) {
    return is_managed_dual ? 0 : 1;
}

// Backing eligibility for zero-copy linear image aliasing on -[MTLBuffer newTextureWithDescriptor:...].
// Default ON for writable Managed dual-copy VRAM buffers; imported host-memory buffers
// (newBufferWithBytesNoCopy:) default OFF so they render into pooled OPTIMAL VRAM + DCC via
// copy path (b) and never stall -[RDNA4Buffer dealloc] on a synchronous GPU fence wait.
static inline int garnet_buf_tex_linear_backing_ok(int is_managed_dual,
                                                   int is_imported,
                                                   int host_read_only,
                                                   int allow_imported) {
    if (host_read_only) return 0;
    if (is_managed_dual) return 1;
    return (is_imported && allow_imported) ? 1 : 0;
}

// Zero-copy linear image alias eligibility for -[MTLBuffer newTextureWithDescriptor:offset:bytesPerRow:].
// Supports non-DCC HOST_VISIBLE DEVICE_LOCAL Managed dual-copy buffers and opt-in imported host-memory
// buffers (GTT, PTE.D=0). Fail-closed: rejects NO_CPU_ACCESS BOs (GFX12 PTE.D=1 DCC) and any
// format, layout, memory type, alignment, granularity, or bounds mismatch.
static inline int garnet_buf_tex_linear_eligible_ex(int backing_eligible,
                                                    int no_cpu_access,
                                                    int disabled,
                                                    int is_bc,
                                                    int is_ds,
                                                    int is_2d,
                                                    uint32_t mip_levels,
                                                    uint32_t array_layers,
                                                    uint32_t samples,
                                                    uint64_t bpr,
                                                    uint64_t row_pitch,
                                                    uint64_t subresource_offset,
                                                    int backing_mt,
                                                    uint32_t mem_type_bits,
                                                    uint64_t buf_mem_off,
                                                    uint64_t buf_mem_cap,
                                                    uint64_t tex_offset,
                                                    uint64_t mem_align,
                                                    uint64_t buf_img_gran,
                                                    uint64_t req_size) {
    if (!backing_eligible || no_cpu_access || disabled) return 0;
    if (is_bc || is_ds || !is_2d) return 0;
    if (mip_levels != 1u || array_layers != 1u || samples != 1u) return 0;
    if (!bpr || row_pitch != bpr || subresource_offset != 0ULL) return 0;
    if (backing_mt < 0 || backing_mt >= 32) return 0;
    if ((mem_type_bits & (1u << (unsigned)backing_mt)) == 0u) return 0;
    if (!req_size || tex_offset > buf_mem_cap || req_size > buf_mem_cap - tex_offset) return 0;
    if (tex_offset > UINT64_MAX - buf_mem_off) return 0;
    const uint64_t bind_off = buf_mem_off + tex_offset;
    if (mem_align > 1ULL && (bind_off % mem_align) != 0ULL) return 0;
    if (buf_img_gran > 1ULL && (bind_off % buf_img_gran) != 0ULL) return 0;
    return 1;
}

static inline int garnet_buf_tex_linear_eligible(int is_managed_dual,
                                                 int disabled,
                                                 int is_bc,
                                                 int is_ds,
                                                 int is_2d,
                                                 uint32_t mip_levels,
                                                 uint32_t array_layers,
                                                 uint32_t samples,
                                                 uint64_t bpr,
                                                 uint64_t row_pitch,
                                                 uint64_t subresource_offset,
                                                 int vram_mt,
                                                 uint32_t mem_type_bits,
                                                 uint64_t buf_mem_off,
                                                 uint64_t buf_mem_cap,
                                                 uint64_t tex_offset,
                                                 uint64_t mem_align,
                                                 uint64_t buf_img_gran,
                                                 uint64_t req_size) {
    return garnet_buf_tex_linear_eligible_ex(is_managed_dual, 0, disabled, is_bc, is_ds, is_2d,
                                             mip_levels, array_layers, samples,
                                             bpr, row_pitch, subresource_offset,
                                             vram_mt, mem_type_bits, buf_mem_off, buf_mem_cap,
                                             tex_offset, mem_align, buf_img_gran, req_size);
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
