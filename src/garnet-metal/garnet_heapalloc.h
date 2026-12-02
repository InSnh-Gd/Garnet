/*
 * garnet_heapalloc.h - Clean-room compatibility shim delegating to core/gm_memory_pool.h.
 */
#ifndef GARNET_HEAPALLOC_H
#define GARNET_HEAPALLOC_H

#include "core/gm_memory_pool.h"

typedef gm_heap_alloc_t RDNA4HeapAlloc;

static inline uint64_t rdna4ha_alup(uint64_t val, uint64_t align) {
    return gm_align_up_u64(val, align);
}
static inline void rdna4ha_init(RDNA4HeapAlloc *ha, uint64_t size) {
    gm_heap_alloc_init(ha, size);
}
static inline void rdna4ha_destroy(RDNA4HeapAlloc *ha) {
    gm_heap_alloc_destroy(ha);
}
static inline int rdna4ha_alloc_ext(RDNA4HeapAlloc *ha, uint64_t req, uint64_t ext,
                                    uint64_t align, uint64_t *off_out, uint64_t *id_out) {
    return gm_heap_alloc_ext(ha, req, ext, align, off_out, id_out) ? 1 : 0;
}
static inline int rdna4ha_free(RDNA4HeapAlloc *ha, uint64_t id) {
    return gm_heap_alloc_free(ha, id) ? 1 : 0;
}
static inline uint64_t rdna4ha_max_avail(const RDNA4HeapAlloc *ha, uint64_t align) {
    return gm_heap_alloc_max_avail(ha, align);
}
static inline int rdna4ha_query_extent(uint64_t mr_size, uint64_t mr_align, uint64_t gran,
                                       int host_import, uint64_t host_align,
                                       uint64_t *size_out, uint64_t *align_out) {
    return gm_heap_query_extent(mr_size, mr_align, gran, host_import, host_align, size_out, align_out) ? 1 : 0;
}
static inline int rdna4ha_buffer_query_fast(uint64_t length, uint64_t min_align, uint64_t gran,
                                            uint64_t *size_out, uint64_t *align_out) {
    return gm_heap_buffer_query_fast(length, min_align, gran, size_out, align_out) ? 1 : 0;
}

#endif /* GARNET_HEAPALLOC_H */
