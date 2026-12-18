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

/* Raw single-step result from a recursive VM region probe (e.g. XNU mach_vm_region_recurse). */
typedef struct {
    uint64_t addr;
    uint64_t size;
    bool     readable;
    bool     writable;
    bool     is_submap;
} gm_vm_recurse_entry_t;

typedef bool (*gm_vm_recurse_step_fn)(void *ctx, uint64_t *in_out_addr,
                                      uint32_t *in_out_depth,
                                      gm_vm_recurse_entry_t *out_entry);

/* Resolve the leaf VM region covering query_addr across nested Mach VM submaps
 * (such as dyld_shared_cache). mach_vm_region_recurse overwrites in_out_addr with
 * submap_start whenever is_submap is true, so in_out_addr MUST be reset back to
 * query_addr before every depth++ descent; otherwise depth+1 inspects the first
 * leaf at submap_start instead of query_addr and reports readable == 0. */
static inline bool gm_vm_resolve_leaf_region(uint64_t query_addr,
                                             uint32_t max_depth,
                                             gm_vm_recurse_step_fn step,
                                             void *ctx,
                                             gm_vm_recurse_entry_t *out_leaf) {
    if (!step || !out_leaf) return false;
    uint32_t depth = 0u;
    for (uint32_t iter = 0u; iter <= max_depth; ++iter) {
        uint64_t cur = query_addr;
        gm_vm_recurse_entry_t ent;
        if (!step(ctx, &cur, &depth, &ent)) return false;
        if (ent.size == 0u || ent.addr > query_addr) return false;
        if (ent.addr <= UINT64_MAX - ent.size && (ent.addr + ent.size) <= query_addr) {
            return false;
        }
        if (!ent.is_submap) {
            *out_leaf = ent;
            return true;
        }
        if (depth >= max_depth) return false;
        depth++;
    }
    return false;
}

static inline bool gm_vm_range_is_readonly(uint64_t start_addr,
                                           size_t len,
                                           uint32_t max_depth,
                                           gm_vm_recurse_step_fn step,
                                           void *ctx) {
    if (len == 0u || !step) return false;
    if (start_addr > UINT64_MAX - (uint64_t)len) return false;
    const uint64_t end = start_addr + (uint64_t)len;
    uint64_t addr = start_addr;
    while (addr < end) {
        gm_vm_recurse_entry_t leaf;
        if (!gm_vm_resolve_leaf_region(addr, max_depth, step, ctx, &leaf)) return false;
        if (!leaf.writable) return true;
        if (leaf.addr > UINT64_MAX - leaf.size) break;
        const uint64_t next = leaf.addr + leaf.size;
        if (next <= addr) break;
        addr = next;
    }
    return false;
}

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

/* Trusted internal IOSurfaceLock fast-path bounds plan: used ONLY after
 * IOSurfaceLock + gm_ios_standin_locked_import_ok has already proven the
 * kernel-mapped backing range [lockedSurfBase, lockedSurfBase + allocSz).
 * Never exposed to untrusted app newBufferWithBytesNoCopy: callers (which
 * strip RDNA4_OPT_INTERNAL_MASK and must run gm_host_ptr_readable_extent). */
static inline gm_nocopy_bounds_t gm_nocopy_bounds_plan_trusted_iosurface(size_t requested_len,
                                                                         bool is_writable_nocopy) {
    if (requested_len == 0u) {
        return gm_nocopy_bounds_plan(0u, 0u, is_writable_nocopy);
    }
    return gm_nocopy_bounds_plan(requested_len, requested_len, is_writable_nocopy);
}

static inline bool gm_nocopy_should_probe_vm_region(bool trusted_iosurface_lock) {
    return !trusted_iosurface_lock;
}

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_NOCOPY_BOUNDS_H */
