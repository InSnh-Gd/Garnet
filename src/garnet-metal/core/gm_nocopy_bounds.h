/*
 * gm_nocopy_bounds.h - Readable-extent walk and bounds plan for NoCopy host
 * pointer mappings so over-length callers fail closed on writable NoCopy and
 * clamp copy + zero-tail safely on read-only fallback / tile-pool paths.
 */
#ifndef GARNET_METAL_CORE_GM_NOCOPY_BOUNDS_H
#define GARNET_METAL_CORE_GM_NOCOPY_BOUNDS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool   fully_mapped;
    bool   allow_host_import;
    bool   fail_closed;
    size_t copy_bytes;
    size_t zero_tail_bytes;
} gm_nocopy_bounds_t;

typedef struct {
    uint64_t addr;
    uint64_t size;
    bool     readable;
} gm_vm_region_span_t;

typedef bool (*gm_vm_region_query_fn)(void *ctx, uint64_t query_addr,
                                      gm_vm_region_span_t *out_span);

static inline size_t gm_vm_readable_extent_walk(uint64_t start_addr,
                                                size_t requested_len,
                                                gm_vm_region_query_fn query,
                                                void *ctx) {
    if (requested_len == 0u || !query) return 0u;
    if (start_addr > UINT64_MAX - (uint64_t)requested_len) return 0u;
    const uint64_t end = start_addr + (uint64_t)requested_len;
    uint64_t cur = start_addr;
    while (cur < end) {
        gm_vm_region_span_t span;
        if (!query(ctx, cur, &span)) break;
        if (span.size == 0u || span.addr > cur || !span.readable) break;
        if (span.addr > UINT64_MAX - span.size) {
            cur = end;
            break;
        }
        const uint64_t region_end = span.addr + span.size;
        if (region_end <= cur) break;
        cur = (region_end < end) ? region_end : end;
    }
    return (size_t)(cur - start_addr);
}

static inline gm_nocopy_bounds_t gm_nocopy_bounds_plan(size_t requested_len,
                                                       size_t readable_bytes,
                                                       bool is_writable_nocopy) {
    gm_nocopy_bounds_t plan;
    const bool full = (readable_bytes >= requested_len);
    const size_t clamped = full ? requested_len : readable_bytes;
    plan.fully_mapped = full;
    plan.allow_host_import = full;
    plan.fail_closed = is_writable_nocopy && !full;
    plan.copy_bytes = clamped;
    plan.zero_tail_bytes = requested_len - clamped;
    return plan;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_NOCOPY_BOUNDS_H */
