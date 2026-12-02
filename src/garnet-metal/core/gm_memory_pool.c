/*
 * gm_memory_pool.c - Pure C11 implementation of slab sub-allocator, dedicated
 * DEVICE_LOCAL VRAM counter, fence-ordered deferred retirement, logical heap
 * allocator, MTLHeapTypeAutomatic VRAM vs cached-GTT routing, and NoCopy validation.
 */
#include "gm_memory_pool.h"

/* ---- Logical first-fit heap allocator ---- */

void gm_heap_alloc_init(gm_heap_alloc_t *ha, uint64_t size) {
    if (!ha) return;
    memset(ha, 0, sizeof(*ha));
    ha->size = size;
    ha->next_id = 1ull;
}

void gm_heap_alloc_destroy(gm_heap_alloc_t *ha) {
    if (!ha) return;
    free(ha->spans);
    memset(ha, 0, sizeof(*ha));
}

static bool gm_heap_insert_span(gm_heap_alloc_t *ha, size_t idx, gm_heap_span_t sp) {
    if (ha->count == ha->cap) {
        size_t ncap = ha->cap ? ha->cap * 2u : 16u;
        gm_heap_span_t *ns = (gm_heap_span_t *)realloc(ha->spans, ncap * sizeof(*ns));
        if (!ns) return false;
        ha->spans = ns;
        ha->cap = ncap;
    }
    if (idx < ha->count) {
        memmove(&ha->spans[idx + 1u], &ha->spans[idx], (ha->count - idx) * sizeof(*ha->spans));
    }
    ha->spans[idx] = sp;
    ha->count++;
    ha->used += sp.req_size;
    return true;
}

bool gm_heap_alloc_ext(gm_heap_alloc_t *ha, uint64_t req_size, uint64_t extent,
                       uint64_t align, uint64_t *offset_out, uint64_t *id_out) {
    if (!ha || req_size == 0ull || extent == 0ull || !gm_is_pow2_u64(align))
        return false;
    if (extent > ha->size) return false;

    uint64_t cursor = 0ull;
    for (size_t i = 0u; i <= ha->count; ++i) {
        uint64_t limit = (i < ha->count) ? ha->spans[i].offset : ha->size;
        uint64_t cand = gm_align_up_u64(cursor, align);
        if (cand == 0ull && cursor != 0ull) return false;
        if (cand <= limit && extent <= limit - cand) {
            gm_heap_span_t sp = {
                .offset = cand,
                .size = extent,
                .req_size = req_size,
                .id = ha->next_id++,
            };
            if (!gm_heap_insert_span(ha, i, sp)) return false;
            if (offset_out) *offset_out = cand;
            if (id_out) *id_out = sp.id;
            return true;
        }
        if (i < ha->count) {
            uint64_t end = ha->spans[i].offset + ha->spans[i].size;
            if (end > cursor) cursor = end;
        }
    }
    return false;
}

bool gm_heap_alloc_at(gm_heap_alloc_t *ha, uint64_t offset, uint64_t req_size,
                      uint64_t extent, uint64_t align, uint64_t *id_out) {
    if (!ha || req_size == 0ull || extent == 0ull || !gm_is_pow2_u64(align))
        return false;
    if ((offset & (align - 1ull)) != 0ull) return false;
    if (offset > ha->size || extent > ha->size - offset) return false;
    uint64_t end = offset + extent;

    size_t insert_at = 0u;
    for (size_t i = 0u; i < ha->count; ++i) {
        uint64_t s0 = ha->spans[i].offset;
        uint64_t s1 = s0 + ha->spans[i].size;
        if (s1 <= offset) {
            insert_at = i + 1u;
            continue;
        }
        if (s0 < end) return false; /* Overlap with existing live span. */
        break;
    }

    gm_heap_span_t sp = {
        .offset = offset,
        .size = extent,
        .req_size = req_size,
        .id = ha->next_id++,
    };
    if (!gm_heap_insert_span(ha, insert_at, sp)) return false;
    if (id_out) *id_out = sp.id;
    return true;
}

bool gm_heap_alloc_free(gm_heap_alloc_t *ha, uint64_t id) {
    if (!ha || id == 0ull) return false;
    for (size_t i = 0u; i < ha->count; ++i) {
        if (ha->spans[i].id == id) {
            ha->used -= ha->spans[i].req_size;
            if (i + 1u < ha->count) {
                memmove(&ha->spans[i], &ha->spans[i + 1u],
                        (ha->count - i - 1u) * sizeof(*ha->spans));
            }
            ha->count--;
            return true;
        }
    }
    return false;
}

uint64_t gm_heap_alloc_max_avail(const gm_heap_alloc_t *ha, uint64_t align) {
    if (!ha || !gm_is_pow2_u64(align)) return 0ull;
    uint64_t best = 0ull;
    uint64_t cursor = 0ull;
    for (size_t i = 0u; i <= ha->count; ++i) {
        uint64_t limit = (i < ha->count) ? ha->spans[i].offset : ha->size;
        uint64_t cand = gm_align_up_u64(cursor, align);
        if ((cand != 0ull || cursor == 0ull) && cand < limit) {
            uint64_t gap = limit - cand;
            if (gap > best) best = gap;
        }
        if (i < ha->count) {
            uint64_t end = ha->spans[i].offset + ha->spans[i].size;
            if (end > cursor) cursor = end;
        }
    }
    return best;
}

bool gm_heap_query_extent(uint64_t mr_size, uint64_t mr_align, uint64_t gran,
                          int host_import, uint64_t host_align,
                          uint64_t *size_out, uint64_t *align_out) {
    if (mr_size == 0ull || !gm_is_pow2_u64(mr_align) || !gm_is_pow2_u64(gran))
        return false;
    uint64_t al = mr_align > gran ? mr_align : gran;
    if (host_import) {
        if (!gm_is_pow2_u64(host_align)) return false;
        if (host_align > al) al = host_align;
    }
    uint64_t sz = gm_align_up_u64(mr_size, al);
    if (sz == 0ull) return false;
    if (size_out) *size_out = sz;
    if (align_out) *align_out = al;
    return true;
}

bool gm_heap_buffer_query_fast(uint64_t length, uint64_t min_align, uint64_t gran,
                               uint64_t *size_out, uint64_t *align_out) {
    if (length == 0ull || !gm_is_pow2_u64(min_align) || !gm_is_pow2_u64(gran))
        return false;
    uint64_t mr_sz = gm_align_up_u64(length, min_align);
    if (mr_sz == 0ull) return false;
    return gm_heap_query_extent(mr_sz, min_align, gran, 0, 1ull, size_out, align_out);
}

/* ---- Memory Pool ---- */

void gm_memory_pool_init(gm_memory_pool_t *p, gm_vk_device_t *vkd, uint64_t recycle_cap) {
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->vkd = vkd;
    p->recycle_cap_bytes = recycle_cap ? recycle_cap : GM_POOL_RECYCLE_CAP_DEFAULT;
    gm_mutex_init(&p->pool_mu, GM_LOCK_RANK_POOL, "pool_mu");
    atomic_init(&p->alloc_total, 0ull);
    atomic_init(&p->vram_alloc_total, 0ull);
    atomic_init(&p->heap_reserved, 0ull);
    atomic_init(&p->submitted_serial, 0ull);
    atomic_init(&p->completed_serial, 0ull);
}

static void gm_pool_destroy_vk_mem(gm_memory_pool_t *p, VkDeviceMemory mem,
                                   uint64_t size, bool is_device_local, void *mapped) {
    if (!p || !p->vkd || mem == VK_NULL_HANDLE) return;
    if (mapped && p->vkd->vk.unmap_memory)
        p->vkd->vk.unmap_memory(p->vkd->dev, mem);
    if (p->vkd->vk.free_memory)
        p->vkd->vk.free_memory(p->vkd->dev, mem, NULL);
    if (is_device_local)
        atomic_fetch_sub_explicit(&p->vram_alloc_total, size, memory_order_acq_rel);
}

void gm_memory_pool_destroy(gm_memory_pool_t *p) {
    if (!p) return;
    gm_mutex_lock(&p->pool_mu);
    for (size_t i = 0u; i < p->nretired; ++i) {
        if (p->retired[i].buf != VK_NULL_HANDLE && p->vkd && p->vkd->vk.destroy_buffer)
            p->vkd->vk.destroy_buffer(p->vkd->dev, p->retired[i].buf, NULL);
        if (p->retired[i].mem != VK_NULL_HANDLE)
            gm_pool_destroy_vk_mem(p, p->retired[i].mem, p->retired[i].size,
                                   p->retired[i].is_device_local, NULL);
    }
    free(p->retired);
    p->retired = NULL;
    p->nretired = 0u;
    p->retire_backlog_bytes = 0ull;

    for (size_t i = 0u; i < p->nrecycled; ++i) {
        gm_pool_destroy_vk_mem(p, p->recycled[i].mem, p->recycled[i].size,
                               p->recycled[i].is_device_local, p->recycled[i].mapped);
    }
    free(p->recycled);
    p->recycled = NULL;
    p->nrecycled = 0u;
    p->recycle_bytes = 0ull;

    for (size_t i = 0u; i < p->nslabs; ++i) {
        if (p->slabs[i].active) {
            gm_pool_destroy_vk_mem(p, p->slabs[i].mem, p->slabs[i].size,
                                   p->slabs[i].is_device_local, p->slabs[i].mapped);
            gm_heap_alloc_destroy(&p->slabs[i].suballoc);
        }
    }
    free(p->slabs);
    p->slabs = NULL;
    p->nslabs = 0u;
    gm_mutex_unlock(&p->pool_mu);
    gm_mutex_destroy(&p->pool_mu);
}

uint64_t gm_memory_pool_next_serial(gm_memory_pool_t *p) {
    if (!p) return 0ull;
    return atomic_fetch_add_explicit(&p->submitted_serial, 1ull, memory_order_acq_rel) + 1ull;
}

void gm_memory_pool_complete_serial(gm_memory_pool_t *p, uint64_t completed) {
    if (!p) return;
    uint64_t cur = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    while (completed > cur) {
        if (atomic_compare_exchange_weak_explicit(&p->completed_serial, &cur, completed,
                                                  memory_order_acq_rel, memory_order_acquire))
            break;
    }
}

void gm_memory_pool_account_logical(gm_memory_pool_t *p, int64_t delta_bytes) {
    if (!p || delta_bytes == 0) return;
    if (delta_bytes > 0)
        atomic_fetch_add_explicit(&p->alloc_total, (uint64_t)delta_bytes, memory_order_acq_rel);
    else
        atomic_fetch_sub_explicit(&p->alloc_total, (uint64_t)(-delta_bytes), memory_order_acq_rel);
}

void gm_memory_pool_account_vram(gm_memory_pool_t *p, int64_t delta_bytes) {
    if (!p || delta_bytes == 0) return;
    if (delta_bytes > 0)
        atomic_fetch_add_explicit(&p->vram_alloc_total, (uint64_t)delta_bytes, memory_order_acq_rel);
    else
        atomic_fetch_sub_explicit(&p->vram_alloc_total, (uint64_t)(-delta_bytes), memory_order_acq_rel);
}

static bool gm_mem_type_is_device_local(const gm_vk_device_t *vkd, uint32_t mem_type) {
    if (!vkd || mem_type >= vkd->mem_props.memoryTypeCount) return false;
    return (vkd->mem_props.memoryTypes[mem_type].propertyFlags &
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) != 0u;
}

static void gm_pool_reap_locked(gm_memory_pool_t *p, uint64_t completed, uint64_t now_ns) {
    /* 1. Drain completed deferred buffer/memory retirements. */
    size_t keep = 0u;
    for (size_t i = 0u; i < p->nretired; ++i) {
        if (p->retired[i].retire_serial <= completed) {
            if (p->retired[i].buf != VK_NULL_HANDLE && p->vkd && p->vkd->vk.destroy_buffer)
                p->vkd->vk.destroy_buffer(p->vkd->dev, p->retired[i].buf, NULL);
            if (p->retired[i].mem != VK_NULL_HANDLE)
                gm_pool_destroy_vk_mem(p, p->retired[i].mem, p->retired[i].size,
                                       p->retired[i].is_device_local, NULL);
            if (p->retire_backlog_bytes >= p->retired[i].size)
                p->retire_backlog_bytes -= p->retired[i].size;
            else
                p->retire_backlog_bytes = 0ull;
        } else {
            p->retired[keep++] = p->retired[i];
        }
    }
    p->nretired = keep;

    /* 2. Release idle recycled standalone blocks past GM_POOL_IDLE_RELEASE_NS. */
    keep = 0u;
    for (size_t i = 0u; i < p->nrecycled; ++i) {
        bool expired = (p->recycled[i].ready_serial <= completed &&
                        now_ns > p->recycled[i].freed_ns &&
                        (now_ns - p->recycled[i].freed_ns) >= GM_POOL_IDLE_RELEASE_NS);
        if (expired) {
            if (p->recycle_bytes >= p->recycled[i].size)
                p->recycle_bytes -= p->recycled[i].size;
            else
                p->recycle_bytes = 0ull;
            gm_pool_destroy_vk_mem(p, p->recycled[i].mem, p->recycled[i].size,
                                   p->recycled[i].is_device_local, p->recycled[i].mapped);
        } else {
            p->recycled[keep++] = p->recycled[i];
        }
    }
    p->nrecycled = keep;

    /* 3. Release completely empty slabs past GM_POOL_IDLE_RELEASE_NS. */
    for (size_t i = 0u; i < p->nslabs; ++i) {
        gm_slab_t *s = &p->slabs[i];
        if (!s->active || s->live_subs != 0u) continue;
        if (s->ready_serial <= completed &&
            now_ns > s->last_used_ns &&
            (now_ns - s->last_used_ns) >= GM_POOL_IDLE_RELEASE_NS) {
            gm_pool_destroy_vk_mem(p, s->mem, s->size, s->is_device_local, s->mapped);
            gm_heap_alloc_destroy(&s->suballoc);
            memset(s, 0, sizeof(*s));
        }
    }
}

void gm_memory_pool_reap(gm_memory_pool_t *p, uint64_t completed_serial, uint64_t now_ns) {
    if (!p) return;
    gm_memory_pool_complete_serial(p, completed_serial);
    gm_mutex_lock(&p->pool_mu);
    gm_pool_reap_locked(p, atomic_load_explicit(&p->completed_serial, memory_order_acquire), now_ns);
    gm_mutex_unlock(&p->pool_mu);
}

VkResult gm_memory_pool_alloc(gm_memory_pool_t *p,
                              uint32_t mem_type,
                              uint64_t size,
                              uint64_t align,
                              bool map_host,
                              bool zero_fill,
                              bool allow_suballoc,
                              gm_mem_alloc_t *out) {
    if (!p || !p->vkd || !p->vkd->vk.allocate_memory || !out || size == 0ull)
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    memset(out, 0, sizeof(*out));
    if (!gm_is_pow2_u64(align)) align = 256ull;

    const bool is_dev_local = gm_mem_type_is_device_local(p->vkd, mem_type);
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    const uint64_t now_ns = p->vkd->plat.now_ns_fn
        ? p->vkd->plat.now_ns_fn(p->vkd->plat.ctx) : gm_posix_now_ns(NULL);

    gm_mutex_lock(&p->pool_mu);
    gm_pool_reap_locked(p, completed, now_ns);

    /* 1. Try slab sub-allocation for small allocations (<= 256 KiB). */
    if (allow_suballoc && size <= GM_POOL_SUBALLOC_MAX_BYTES) {
        for (size_t i = 0u; i < p->nslabs; ++i) {
            gm_slab_t *s = &p->slabs[i];
            if (!s->active || s->mem_type != mem_type) continue;
            if (map_host && !s->mapped) continue;
            if (s->ready_serial > completed) continue;
            uint64_t off = 0ull, span_id = 0ull;
            if (gm_heap_alloc_ext(&s->suballoc, size, size, align, &off, &span_id)) {
                s->live_subs++;
                s->last_used_ns = now_ns;
                out->mem = s->mem;
                out->offset = off;
                out->size = size;
                out->mem_type = mem_type;
                out->is_device_local = s->is_device_local;
                out->pooled = true;
                out->slab_idx = (uint32_t)i;
                out->mapped = s->mapped ? ((uint8_t *)s->mapped + off) : NULL;
                if (zero_fill && out->mapped) memset(out->mapped, 0, (size_t)size);
                gm_mutex_unlock(&p->pool_mu);
                return VK_SUCCESS;
            }
        }

        /* Grow a new slab unless this memory type is in growth failure backoff. */
        uint32_t key_idx = mem_type % GM_POOL_MAX_KEYS;
        bool in_backoff = (p->last_grow_fail_ns[key_idx] != 0ull &&
                           now_ns >= p->last_grow_fail_ns[key_idx] &&
                           (now_ns - p->last_grow_fail_ns[key_idx]) < GM_POOL_GROW_BACKOFF_NS);
        if (!in_backoff) {
            uint64_t slab_sz = is_dev_local ? GM_POOL_VRAM_SLAB_BYTES : GM_POOL_GTT_SLAB_BYTES;
            if (slab_sz < GM_POOL_MIN_SLAB_BYTES) slab_sz = GM_POOL_MIN_SLAB_BYTES;
            VkMemoryAllocateInfo mai = {
                .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                .allocationSize = slab_sz,
                .memoryTypeIndex = mem_type,
            };
            VkDeviceMemory slab_mem = VK_NULL_HANDLE;
            VkResult r = p->vkd->vk.allocate_memory(p->vkd->dev, &mai, NULL, &slab_mem);
            if (r == VK_SUCCESS) {
                void *mapped = NULL;
                if (map_host && p->vkd->vk.map_memory) {
                    if (p->vkd->vk.map_memory(p->vkd->dev, slab_mem, 0u, slab_sz, 0u, &mapped) != VK_SUCCESS)
                        mapped = NULL;
                }
                if (is_dev_local)
                    atomic_fetch_add_explicit(&p->vram_alloc_total, slab_sz, memory_order_acq_rel);

                size_t slot = p->nslabs;
                for (size_t i = 0u; i < p->nslabs; ++i) {
                    if (!p->slabs[i].active) { slot = i; break; }
                }
                if (slot == p->nslabs) {
                    if (p->nslabs == p->slab_cap) {
                        size_t nc = p->slab_cap ? p->slab_cap * 2u : 16u;
                        gm_slab_t *ns = (gm_slab_t *)realloc(p->slabs, nc * sizeof(*ns));
                        if (!ns) {
                            gm_pool_destroy_vk_mem(p, slab_mem, slab_sz, is_dev_local, mapped);
                            gm_mutex_unlock(&p->pool_mu);
                            return VK_ERROR_OUT_OF_HOST_MEMORY;
                        }
                        p->slabs = ns;
                        p->slab_cap = nc;
                    }
                    p->nslabs++;
                }
                gm_slab_t *s = &p->slabs[slot];
                memset(s, 0, sizeof(*s));
                s->mem = slab_mem;
                s->mapped = mapped;
                s->size = slab_sz;
                s->mem_type = mem_type;
                s->is_device_local = is_dev_local;
                s->last_used_ns = now_ns;
                s->active = true;
                gm_heap_alloc_init(&s->suballoc, slab_sz);

                uint64_t off = 0ull, span_id = 0ull;
                if (gm_heap_alloc_ext(&s->suballoc, size, size, align, &off, &span_id)) {
                    s->live_subs = 1u;
                    out->mem = s->mem;
                    out->offset = off;
                    out->size = size;
                    out->mem_type = mem_type;
                    out->is_device_local = is_dev_local;
                    out->pooled = true;
                    out->slab_idx = (uint32_t)slot;
                    out->mapped = s->mapped ? ((uint8_t *)s->mapped + off) : NULL;
                    if (zero_fill && out->mapped) memset(out->mapped, 0, (size_t)size);
                    gm_mutex_unlock(&p->pool_mu);
                    return VK_SUCCESS;
                }
            } else {
                p->last_grow_fail_ns[key_idx] = now_ns;
            }
        }
    }

    /* 2. Try recycling a matching standalone block (ready_serial <= completed). */
    for (size_t i = 0u; i < p->nrecycled; ++i) {
        gm_recycle_block_t *rb = &p->recycled[i];
        if (rb->mem_type != mem_type || rb->ready_serial > completed) continue;
        if (rb->size < size || rb->size > size * 2ull) continue;
        if (map_host && !rb->mapped) continue;

        out->mem = rb->mem;
        out->offset = 0ull;
        out->size = rb->size;
        out->mem_type = mem_type;
        out->is_device_local = rb->is_device_local;
        out->pooled = false;
        out->mapped = rb->mapped;
        if (p->recycle_bytes >= rb->size) p->recycle_bytes -= rb->size;
        else p->recycle_bytes = 0ull;
        p->recycled[i] = p->recycled[p->nrecycled - 1u];
        p->nrecycled--;
        if (zero_fill && out->mapped) memset(out->mapped, 0, (size_t)size);
        gm_mutex_unlock(&p->pool_mu);
        return VK_SUCCESS;
    }

    gm_mutex_unlock(&p->pool_mu);

    /* 3. Direct standalone Vulkan allocation. */
    VkMemoryAllocateFlagsInfo flags_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = p->vkd->feats.buffer_device_address ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0u,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = flags_info.flags ? &flags_info : NULL,
        .allocationSize = size,
        .memoryTypeIndex = mem_type,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = p->vkd->vk.allocate_memory(p->vkd->dev, &mai, NULL, &mem);
    if (r != VK_SUCCESS) return r;

    void *mapped = NULL;
    if (map_host && p->vkd->vk.map_memory) {
        if (p->vkd->vk.map_memory(p->vkd->dev, mem, 0u, size, 0u, &mapped) != VK_SUCCESS)
            mapped = NULL;
        if (zero_fill && mapped) memset(mapped, 0, (size_t)size);
    }
    if (is_dev_local)
        atomic_fetch_add_explicit(&p->vram_alloc_total, size, memory_order_acq_rel);

    out->mem = mem;
    out->offset = 0ull;
    out->size = size;
    out->mem_type = mem_type;
    out->is_device_local = is_dev_local;
    out->pooled = false;
    out->mapped = mapped;
    return VK_SUCCESS;
}

void gm_memory_pool_free(gm_memory_pool_t *p, gm_mem_alloc_t *alloc, uint64_t retire_serial) {
    if (!p || !alloc || alloc->mem == VK_NULL_HANDLE) return;
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    const uint64_t now_ns = (p->vkd && p->vkd->plat.now_ns_fn)
        ? p->vkd->plat.now_ns_fn(p->vkd->plat.ctx) : gm_posix_now_ns(NULL);

    gm_mutex_lock(&p->pool_mu);
    if (alloc->pooled && alloc->slab_idx < p->nslabs && p->slabs[alloc->slab_idx].active) {
        gm_slab_t *s = &p->slabs[alloc->slab_idx];
        for (size_t i = 0u; i < s->suballoc.count; ++i) {
            if (s->suballoc.spans[i].offset == alloc->offset &&
                s->suballoc.spans[i].size == alloc->size) {
                gm_heap_alloc_free(&s->suballoc, s->suballoc.spans[i].id);
                break;
            }
        }
        if (s->live_subs > 0u) s->live_subs--;
        if (retire_serial > s->ready_serial) s->ready_serial = retire_serial;
        s->last_used_ns = now_ns;
        gm_mutex_unlock(&p->pool_mu);
        memset(alloc, 0, sizeof(*alloc));
        return;
    }

    /* Standalone block: recycle if within limits, otherwise defer or destroy immediately. */
    if (!alloc->is_host_imported &&
        alloc->size <= GM_POOL_RECYCLE_BLOCK_MAX &&
        p->recycle_bytes + alloc->size <= p->recycle_cap_bytes) {
        if (p->nrecycled == p->recycle_arr_cap) {
            size_t nc = p->recycle_arr_cap ? p->recycle_arr_cap * 2u : 16u;
            gm_recycle_block_t *nr = (gm_recycle_block_t *)realloc(p->recycled, nc * sizeof(*nr));
            if (nr) {
                p->recycled = nr;
                p->recycle_arr_cap = nc;
            }
        }
        if (p->nrecycled < p->recycle_arr_cap) {
            p->recycled[p->nrecycled++] = (gm_recycle_block_t){
                .mem = alloc->mem,
                .mapped = alloc->mapped,
                .size = alloc->size,
                .mem_type = alloc->mem_type,
                .is_device_local = alloc->is_device_local,
                .freed_ns = now_ns,
                .ready_serial = retire_serial,
            };
            p->recycle_bytes += alloc->size;
            gm_mutex_unlock(&p->pool_mu);
            memset(alloc, 0, sizeof(*alloc));
            return;
        }
    }

    if (retire_serial > completed) {
        if (alloc->mapped && p->vkd && p->vkd->vk.unmap_memory)
            p->vkd->vk.unmap_memory(p->vkd->dev, alloc->mem);
        gm_mutex_unlock(&p->pool_mu);
        gm_memory_pool_defer_buffer(p, VK_NULL_HANDLE, alloc->mem, alloc->size,
                                    alloc->mem_type, alloc->is_device_local, retire_serial);
        memset(alloc, 0, sizeof(*alloc));
        return;
    }

    gm_pool_destroy_vk_mem(p, alloc->mem, alloc->size, alloc->is_device_local, alloc->mapped);
    gm_mutex_unlock(&p->pool_mu);
    memset(alloc, 0, sizeof(*alloc));
}

void gm_memory_pool_defer_buffer(gm_memory_pool_t *p, VkBuffer buf, VkDeviceMemory mem,
                                 uint64_t size, uint32_t mem_type, bool is_device_local,
                                 uint64_t retire_serial) {
    if (!p || (buf == VK_NULL_HANDLE && mem == VK_NULL_HANDLE)) return;
    const uint64_t completed = atomic_load_explicit(&p->completed_serial, memory_order_acquire);
    gm_mutex_lock(&p->pool_mu);
    if (retire_serial <= completed) {
        if (buf != VK_NULL_HANDLE && p->vkd && p->vkd->vk.destroy_buffer)
            p->vkd->vk.destroy_buffer(p->vkd->dev, buf, NULL);
        if (mem != VK_NULL_HANDLE)
            gm_pool_destroy_vk_mem(p, mem, size, is_device_local, NULL);
        gm_mutex_unlock(&p->pool_mu);
        return;
    }
    if (p->nretired == p->retire_cap) {
        size_t nc = p->retire_cap ? p->retire_cap * 2u : 32u;
        gm_retire_item_t *nr = (gm_retire_item_t *)realloc(p->retired, nc * sizeof(*nr));
        if (!nr) {
            /* Emergency fallback: cannot grow ring; leave un-pushed only if OOM. */
            gm_mutex_unlock(&p->pool_mu);
            return;
        }
        p->retired = nr;
        p->retire_cap = nc;
    }
    p->retired[p->nretired++] = (gm_retire_item_t){
        .buf = buf,
        .mem = mem,
        .size = size,
        .mem_type = mem_type,
        .is_device_local = is_device_local,
        .retire_serial = retire_serial,
    };
    p->retire_backlog_bytes += size;
    gm_mutex_unlock(&p->pool_mu);
}

/* ---- MTLHeapTypeAutomatic VRAM vs Cached-GTT Separation & Placement Validation ---- */

gm_heap_placement_t gm_heap_plan_placement(const gm_vk_device_t *vkd,
                                           uint32_t storage_mode,
                                           uint32_t heap_type,
                                           uint64_t requested_size) {
    gm_heap_placement_t out;
    memset(&out, 0, sizeof(out));
    out.mem_type = -1;

    if (!vkd || requested_size == 0ull) return out;
    if (storage_mode == GM_STORAGE_MEMORYLESS || storage_mode > GM_STORAGE_PRIVATE)
        return out;
    if (heap_type > GM_HEAP_PLACEMENT) return out;

    uint64_t rounded = gm_align_up_u64(requested_size, GM_HEAP_SIZE_QUANTUM);
    if (rounded == 0ull) return out;

    if (storage_mode == GM_STORAGE_PRIVATE) {
        /* GPU-only Private heaps strictly route to DEVICE_LOCAL VRAM (never GTT). */
        int mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                     0u,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
        if (mt < 0) {
            mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, 0u);
        }
        if (mt < 0) return out;
        out.valid = true;
        out.use_device_local_vram = true;
        out.use_single_slab = true;
        out.host_visible = false;
        out.mem_type = mt;
        out.rounded_size = rounded;
        return out;
    }

    /* Shared / Managed automatic heaps: route strictly to cached host-coherent GTT
     * (avoiding DEVICE_LOCAL WC BAR0 VRAM so CPU readbacks never suffer 20-60x slowdown). */
    int mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                 VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt < 0) {
        mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                 0u, 0u);
    }
    if (mt < 0) return out;
    out.valid = true;
    out.use_device_local_vram = gm_mem_type_is_device_local(vkd, (uint32_t)mt);
    out.use_single_slab = (heap_type == GM_HEAP_PLACEMENT);
    out.host_visible = true;
    out.mem_type = mt;
    out.rounded_size = rounded;
    return out;
}

bool gm_heap_validate_subresource(uint32_t heap_type, uint32_t heap_storage,
                                  uint32_t res_storage, bool has_explicit_offset,
                                  bool is_optimal_texture) {
    (void)is_optimal_texture;
    if (res_storage == GM_STORAGE_MEMORYLESS || heap_storage == GM_STORAGE_MEMORYLESS)
        return false;
    if (res_storage != heap_storage) return false;
    if (heap_type == GM_HEAP_PLACEMENT && !has_explicit_offset) return false;
    if (heap_type == GM_HEAP_AUTOMATIC && has_explicit_offset) return false;
    return true;
}

uint32_t gm_heap_set_purgeable(uint32_t *cur_state, uint32_t req_state) {
    if (!cur_state) return GM_PURGEABLE_NON_VOLATILE;
    uint32_t prev = *cur_state ? *cur_state : GM_PURGEABLE_NON_VOLATILE;
    if (req_state == GM_PURGEABLE_NON_VOLATILE ||
        req_state == GM_PURGEABLE_VOLATILE ||
        req_state == GM_PURGEABLE_EMPTY) {
        *cur_state = req_state;
    } else {
        *cur_state = prev;
    }
    return prev;
}

bool gm_nocopy_validate_import(const void *host_ptr, uint64_t length,
                               uint64_t min_host_align, bool read_only,
                               uint64_t *aligned_bytes_out) {
    (void)read_only;
    if (!host_ptr || length == 0ull) return false;
    uint64_t al = gm_is_pow2_u64(min_host_align) ? min_host_align : 4096ull;
    if ((((uintptr_t)host_ptr) & (uintptr_t)(al - 1ull)) != 0u) return false;
    uint64_t aligned = gm_align_up_u64(length, al);
    if (aligned == 0ull) return false;
    if (aligned_bytes_out) *aligned_bytes_out = aligned;
    return true;
}

gm_shared_buf_plan_t gm_buffer_plan_shared_placement(const gm_vk_device_t *vkd,
                                                     uint64_t vram_used_bytes,
                                                     bool in_heap,
                                                     uint32_t storage_mode,
                                                     uint64_t length,
                                                     bool force_shared_vram) {
    gm_shared_buf_plan_t out = {
        .strategy = (length > GM_SHARED_HOST_IMPORT_THRESHOLD)
            ? GM_BUF_PLACE_HOST_IMPORT_GTT : GM_BUF_PLACE_POOL_GTT,
        .vram_host_mem_type = -1,
        .fallback_gtt_mem_type = -1,
        .allow_oom_fallback = false,
    };
    if (!vkd || length == 0ull) return out;

    int gtt_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                     VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                     VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (gtt_mt < 0) {
        gtt_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, 0u, 0u);
    }
    out.fallback_gtt_mem_type = gtt_mt;

    /* Default GARNET_SHARED_VRAM=0, Small-BAR, heaps, or non-Shared modes keep cached GTT
     * (never enabling global WC ReBAR CPU reads by default). */
    if (in_heap || storage_mode != GM_STORAGE_SHARED || !force_shared_vram ||
        !vkd->bar.full_bar) {
        return out;
    }

    /* Opt-in GARNET_SHARED_VRAM=1 on Full-BAR: allow >64 MiB single buffers up to 4 GiB
     * (bounded by VRAM headroom) to try DEVICE_LOCAL|HOST_VISIBLE BAR0 VRAM first,
     * falling back to host-imported cached GTT only on VK_ERROR_OUT_OF_DEVICE_MEMORY. */
    if (length > GM_SHARED_VRAM_SINGLE_BUF_CAP) return out;
    uint64_t vram_budget = vkd->bar.vram_bytes ? (vkd->bar.vram_bytes * 9ull) / 10ull : 0ull;
    if (vram_budget > 0ull) {
        if (vram_used_bytes >= vram_budget ||
            length > vram_budget - vram_used_bytes) {
            return out;
        }
    }

    int vram_host_mt = gm_vk_find_mem_type(&vkd->mem_props, UINT32_MAX,
                                           VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                           0u);
    if (vram_host_mt < 0) return out;

    out.strategy = GM_BUF_PLACE_VRAM_HOST_FIRST;
    out.vram_host_mem_type = vram_host_mt;
    out.allow_oom_fallback = true;
    return out;
}

VkResult gm_memory_pool_alloc_shared_buffer(gm_memory_pool_t *p,
                                            bool in_heap,
                                            uint32_t storage_mode,
                                            uint64_t length,
                                            uint64_t align,
                                            bool force_shared_vram,
                                            gm_mem_alloc_t *out,
                                            bool *fell_back_to_gtt_out) {
    if (fell_back_to_gtt_out) *fell_back_to_gtt_out = false;
    if (!p || !p->vkd || !out || length == 0ull) return VK_ERROR_OUT_OF_HOST_MEMORY;

    uint64_t vram_used = atomic_load_explicit(&p->vram_alloc_total, memory_order_acquire);
    gm_shared_buf_plan_t plan = gm_buffer_plan_shared_placement(
        p->vkd, vram_used, in_heap, storage_mode, length, force_shared_vram);

    if (plan.strategy == GM_BUF_PLACE_VRAM_HOST_FIRST && plan.vram_host_mem_type >= 0) {
        VkResult r = gm_memory_pool_alloc(p, (uint32_t)plan.vram_host_mem_type, length, align,
                                          true, false, length <= GM_POOL_SUBALLOC_MAX_BYTES, out);
        if (r == VK_SUCCESS) return VK_SUCCESS;
        if (r != VK_ERROR_OUT_OF_DEVICE_MEMORY || !plan.allow_oom_fallback ||
            plan.fallback_gtt_mem_type < 0) {
            return r;
        }
        if (fell_back_to_gtt_out) *fell_back_to_gtt_out = true;
    }

    if (plan.fallback_gtt_mem_type < 0) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    return gm_memory_pool_alloc(p, (uint32_t)plan.fallback_gtt_mem_type, length, align,
                                true, false, length <= GM_POOL_SUBALLOC_MAX_BYTES, out);
}
