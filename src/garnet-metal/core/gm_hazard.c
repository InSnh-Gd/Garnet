/*
 * gm_hazard.c - Per-command-buffer resource hazard tracker implementation.
 */
#include "gm_hazard.h"

static inline uint64_t gm_hazard_mix64(uint64_t k) {
    k ^= k >> 33;
    k *= UINT64_C(0xff51afd7ed558ccd);
    k ^= k >> 33;
    k *= UINT64_C(0xc4ceb9fe1a85ec53);
    k ^= k >> 33;
    return k;
}

bool gm_hazard_env_enabled(const char *env_val) {
    if (!env_val || !env_val[0]) return true;
    return strcmp(env_val, "0") != 0;
}

bool gm_hazard_is_tracked(uint8_t res_mode, bool has_heap, uint8_t heap_mode) {
    if (res_mode == GM_HAZARD_UNTRACKED) return false;
    if (res_mode == GM_HAZARD_TRACKED) return true;
    if (has_heap) return heap_mode == GM_HAZARD_TRACKED;
    return true;
}

bool gm_hazard_ranges_overlap(uint64_t off_a, uint64_t size_a, uint64_t off_b, uint64_t size_b) {
    if (size_a == 0ull || size_b == 0ull) return true;
    const uint64_t end_a = (size_a > UINT64_MAX - off_a) ? UINT64_MAX : (off_a + size_a);
    const uint64_t end_b = (size_b > UINT64_MAX - off_b) ? UINT64_MAX : (off_b + size_b);
    return (off_a < end_b) && (off_b < end_a);
}

static inline bool gm_hazard_res_entry_live(const gm_hazard_res_mark_t *e, uint64_t gen, uint64_t ind_gen) {
    return e->read_gen == gen || e->write_gen == gen || e->indirect_write_gen == ind_gen;
}

static inline bool gm_hazard_heap_entry_live(const gm_hazard_heap_mark_t *e, uint64_t gen, uint64_t ind_gen) {
    return e->any_read_gen == gen || e->any_write_gen == gen ||
           e->wild_read_gen == gen || e->wild_write_gen == gen ||
           e->indirect_any_write_gen == ind_gen || e->indirect_wild_write_gen == ind_gen;
}

void gm_hazard_init(gm_hazard_tracker_t *t, bool enabled) {
    if (!t) return;
    memset(t, 0, sizeof(*t));
    t->gen = 1ull;
    t->indirect_gen = 1ull;
    t->enabled = enabled;
    t->res_table = t->res_inline;
    t->res_cap = GM_HAZARD_INLINE_RES_CAP;
    t->heap_table = t->heap_inline;
    t->heap_cap = GM_HAZARD_INLINE_HEAP_CAP;
    t->mem_ranges = t->mem_ranges_inline;
    t->mem_range_cap = GM_HAZARD_INLINE_RANGE_CAP;
    t->heap_ranges = t->heap_ranges_inline;
    t->heap_range_cap = GM_HAZARD_INLINE_RANGE_CAP;
    t->indirect_mem_ranges = t->indirect_mem_ranges_inline;
    t->indirect_mem_range_cap = GM_HAZARD_INLINE_RANGE_CAP;
    t->indirect_heap_ranges = t->indirect_heap_ranges_inline;
    t->indirect_heap_range_cap = GM_HAZARD_INLINE_RANGE_CAP;
}

void gm_hazard_destroy(gm_hazard_tracker_t *t) {
    if (!t) return;
    if (t->res_table && t->res_table != t->res_inline) {
        free(t->res_table);
    }
    if (t->heap_table && t->heap_table != t->heap_inline) {
        free(t->heap_table);
    }
    if (t->mem_ranges && t->mem_ranges != t->mem_ranges_inline) {
        free(t->mem_ranges);
    }
    if (t->heap_ranges && t->heap_ranges != t->heap_ranges_inline) {
        free(t->heap_ranges);
    }
    if (t->indirect_mem_ranges && t->indirect_mem_ranges != t->indirect_mem_ranges_inline) {
        free(t->indirect_mem_ranges);
    }
    if (t->indirect_heap_ranges && t->indirect_heap_ranges != t->indirect_heap_ranges_inline) {
        free(t->indirect_heap_ranges);
    }
    memset(t, 0, sizeof(*t));
}

void gm_hazard_mark_indirect_saturated(gm_hazard_tracker_t *t) {
    if (!t || !t->res_table) return;
    t->indirect_saturated = true;
}

void gm_hazard_on_barrier(gm_hazard_tracker_t *t, bool covers_indirect) {
    if (!t || !t->res_table) return;
    t->gen++;
    t->mem_range_count = 0u;
    t->heap_range_count = 0u;
    if (covers_indirect) {
        t->indirect_gen++;
        t->indirect_saturated = false;
        t->indirect_mem_range_count = 0u;
        t->indirect_heap_range_count = 0u;
        t->res_live = 0u;
        t->indirect_res_live = 0u;
        t->heap_live = 0u;
        t->indirect_heap_live = 0u;
    } else {
        t->res_live = t->indirect_res_live;
        t->heap_live = t->indirect_heap_live;
    }
    if (t->gen == 0ull) {
        for (uint32_t i = 0u; i < t->res_cap; ++i) {
            t->res_table[i].read_gen = 0ull;
            t->res_table[i].write_gen = 0ull;
        }
        for (uint32_t i = 0u; i < t->heap_cap; ++i) {
            t->heap_table[i].any_read_gen = 0ull;
            t->heap_table[i].any_write_gen = 0ull;
            t->heap_table[i].wild_read_gen = 0ull;
            t->heap_table[i].wild_write_gen = 0ull;
        }
        t->any_dispatch_gen = 0ull;
        t->any_read_gen = 0ull;
        t->any_write_gen = 0ull;
        t->wild_read_gen = 0ull;
        t->wild_write_gen = 0ull;
        t->gen = 1ull;
    }
    if (covers_indirect && t->indirect_gen == 0ull) {
        for (uint32_t i = 0u; i < t->res_cap; ++i) {
            t->res_table[i].indirect_write_gen = 0ull;
        }
        for (uint32_t i = 0u; i < t->heap_cap; ++i) {
            t->heap_table[i].indirect_any_write_gen = 0ull;
            t->heap_table[i].indirect_wild_write_gen = 0ull;
        }
        t->indirect_any_dispatch_gen = 0ull;
        t->indirect_any_write_gen = 0ull;
        t->indirect_gen = 1ull;
    }
}

static const gm_hazard_res_mark_t *gm_hazard_res_find(const gm_hazard_tracker_t *t, uint64_t res_id) {
    if (!res_id || !t->res_table || t->res_cap == 0u) return NULL;
    const uint32_t mask = t->res_cap - 1u;
    uint32_t idx = (uint32_t)gm_hazard_mix64(res_id) & mask;
    for (uint32_t step = 0u; step < t->res_cap; ++step) {
        const gm_hazard_res_mark_t *e = &t->res_table[idx];
        if (e->res_id == 0ull) return NULL;
        if (e->res_id == res_id) return e;
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static const gm_hazard_heap_mark_t *gm_hazard_heap_find(const gm_hazard_tracker_t *t, uint64_t heap_id) {
    if (!heap_id || !t->heap_table || t->heap_cap == 0u) return NULL;
    const uint32_t mask = t->heap_cap - 1u;
    uint32_t idx = (uint32_t)gm_hazard_mix64(heap_id) & mask;
    for (uint32_t step = 0u; step < t->heap_cap; ++step) {
        const gm_hazard_heap_mark_t *e = &t->heap_table[idx];
        if (e->heap_id == 0ull) return NULL;
        if (e->heap_id == heap_id) return e;
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static bool gm_hazard_res_grow(gm_hazard_tracker_t *t) {
    if (t->res_cap >= (1u << 18)) return false;
    const uint32_t new_cap = t->res_cap * 2u;
    gm_hazard_res_mark_t *nt = (gm_hazard_res_mark_t *)calloc(new_cap, sizeof(*nt));
    if (!nt) return false;
    const uint32_t mask = new_cap - 1u;
    const uint64_t gen = t->gen;
    const uint64_t ind_gen = t->indirect_gen;
    uint32_t live = 0u;
    uint32_t ind_live = 0u;
    for (uint32_t i = 0u; i < t->res_cap; ++i) {
        const gm_hazard_res_mark_t *old = &t->res_table[i];
        if (old->res_id == 0ull) continue;
        if (!gm_hazard_res_entry_live(old, gen, ind_gen)) continue;
        uint32_t idx = (uint32_t)gm_hazard_mix64(old->res_id) & mask;
        while (nt[idx].res_id != 0ull) idx = (idx + 1u) & mask;
        nt[idx] = *old;
        live++;
        if (old->indirect_write_gen == ind_gen) ind_live++;
    }
    if (t->res_table != t->res_inline) free(t->res_table);
    t->res_table = nt;
    t->res_cap = new_cap;
    t->res_live = live;
    t->indirect_res_live = ind_live;
    return true;
}

static gm_hazard_res_mark_t *gm_hazard_res_upsert(gm_hazard_tracker_t *t, uint64_t res_id) {
    if (!res_id || !t->res_table || t->res_cap == 0u) return NULL;
    if (t->res_live * 2u >= t->res_cap) {
        (void)gm_hazard_res_grow(t);
    }
    const uint32_t mask = t->res_cap - 1u;
    const uint64_t gen = t->gen;
    const uint64_t ind_gen = t->indirect_gen;
    uint32_t idx = (uint32_t)gm_hazard_mix64(res_id) & mask;
    gm_hazard_res_mark_t *stale = NULL;
    for (uint32_t step = 0u; step < t->res_cap; ++step) {
        gm_hazard_res_mark_t *e = &t->res_table[idx];
        if (e->res_id == res_id) {
            if (!gm_hazard_res_entry_live(e, gen, ind_gen)) t->res_live++;
            return e;
        }
        if (e->res_id == 0ull) {
            gm_hazard_res_mark_t *dst = stale ? stale : e;
            dst->res_id = res_id;
            dst->read_gen = 0ull;
            dst->write_gen = 0ull;
            dst->indirect_write_gen = 0ull;
            t->res_live++;
            return dst;
        }
        if (!stale && !gm_hazard_res_entry_live(e, gen, ind_gen)) {
            stale = e;
        }
        idx = (idx + 1u) & mask;
    }
    if (stale) {
        stale->res_id = res_id;
        stale->read_gen = 0ull;
        stale->write_gen = 0ull;
        stale->indirect_write_gen = 0ull;
        t->res_live++;
        return stale;
    }
    return NULL;
}

static bool gm_hazard_heap_grow(gm_hazard_tracker_t *t) {
    if (t->heap_cap >= (1u << 14)) return false;
    const uint32_t new_cap = t->heap_cap * 2u;
    gm_hazard_heap_mark_t *nt = (gm_hazard_heap_mark_t *)calloc(new_cap, sizeof(*nt));
    if (!nt) return false;
    const uint32_t mask = new_cap - 1u;
    const uint64_t gen = t->gen;
    const uint64_t ind_gen = t->indirect_gen;
    uint32_t live = 0u;
    uint32_t ind_live = 0u;
    for (uint32_t i = 0u; i < t->heap_cap; ++i) {
        const gm_hazard_heap_mark_t *old = &t->heap_table[i];
        if (old->heap_id == 0ull) continue;
        if (!gm_hazard_heap_entry_live(old, gen, ind_gen)) continue;
        uint32_t idx = (uint32_t)gm_hazard_mix64(old->heap_id) & mask;
        while (nt[idx].heap_id != 0ull) idx = (idx + 1u) & mask;
        nt[idx] = *old;
        live++;
        if (old->indirect_any_write_gen == ind_gen || old->indirect_wild_write_gen == ind_gen) {
            ind_live++;
        }
    }
    if (t->heap_table != t->heap_inline) free(t->heap_table);
    t->heap_table = nt;
    t->heap_cap = new_cap;
    t->heap_live = live;
    t->indirect_heap_live = ind_live;
    return true;
}

static gm_hazard_heap_mark_t *gm_hazard_heap_upsert(gm_hazard_tracker_t *t, uint64_t heap_id) {
    if (!heap_id || !t->heap_table || t->heap_cap == 0u) return NULL;
    if (t->heap_live * 2u >= t->heap_cap) {
        (void)gm_hazard_heap_grow(t);
    }
    const uint32_t mask = t->heap_cap - 1u;
    const uint64_t gen = t->gen;
    const uint64_t ind_gen = t->indirect_gen;
    uint32_t idx = (uint32_t)gm_hazard_mix64(heap_id) & mask;
    gm_hazard_heap_mark_t *stale = NULL;
    for (uint32_t step = 0u; step < t->heap_cap; ++step) {
        gm_hazard_heap_mark_t *e = &t->heap_table[idx];
        if (e->heap_id == heap_id) {
            if (!gm_hazard_heap_entry_live(e, gen, ind_gen)) {
                t->heap_live++;
            }
            return e;
        }
        if (e->heap_id == 0ull) {
            gm_hazard_heap_mark_t *dst = stale ? stale : e;
            memset(dst, 0, sizeof(*dst));
            dst->heap_id = heap_id;
            t->heap_live++;
            return dst;
        }
        if (!stale && !gm_hazard_heap_entry_live(e, gen, ind_gen)) {
            stale = e;
        }
        idx = (idx + 1u) & mask;
    }
    if (stale) {
        memset(stale, 0, sizeof(*stale));
        stale->heap_id = heap_id;
        t->heap_live++;
        return stale;
    }
    return NULL;
}

static bool gm_hazard_range_push(gm_hazard_range_t **arr,
                                 gm_hazard_range_t *inline_arr,
                                 uint32_t *count,
                                 uint32_t *cap,
                                 uint64_t owner_id,
                                 uint64_t offset,
                                 uint64_t size,
                                 bool is_write) {
    for (uint32_t i = 0u; i < *count; ++i) {
        gm_hazard_range_t *r = &(*arr)[i];
        if (r->owner_id == owner_id && r->offset == offset && r->size == size) {
            if (is_write) r->is_write = true;
            return true;
        }
    }
    if (*count >= GM_HAZARD_MAX_ACTIVE_RANGES) return false;
    if (*count >= *cap) {
        uint32_t new_cap = (*cap < GM_HAZARD_MAX_ACTIVE_RANGES) ? (*cap * 2u) : GM_HAZARD_MAX_ACTIVE_RANGES;
        if (new_cap > GM_HAZARD_MAX_ACTIVE_RANGES) new_cap = GM_HAZARD_MAX_ACTIVE_RANGES;
        gm_hazard_range_t *na = (gm_hazard_range_t *)malloc((size_t)new_cap * sizeof(*na));
        if (!na) return false;
        memcpy(na, *arr, (size_t)(*count) * sizeof(*na));
        if (*arr != inline_arr) free(*arr);
        *arr = na;
        *cap = new_cap;
    }
    (*arr)[*count] = (gm_hazard_range_t){
        .owner_id = owner_id,
        .offset = offset,
        .size = size,
        .is_write = is_write,
    };
    (*count)++;
    return true;
}

static bool gm_hazard_ranges_conflict(const gm_hazard_range_t *arr,
                                      uint32_t count,
                                      uint64_t owner_id,
                                      uint64_t offset,
                                      uint64_t size,
                                      bool is_write) {
    for (uint32_t i = 0u; i < count; ++i) {
        const gm_hazard_range_t *r = &arr[i];
        if (r->owner_id != owner_id) continue;
        if (!r->is_write && !is_write) continue; /* RAR is never a hazard */
        if (gm_hazard_ranges_overlap(r->offset, r->size, offset, size)) {
            return true;
        }
    }
    return false;
}

GM_HOT bool gm_hazard_needs_barrier(const gm_hazard_tracker_t *t, const gm_hazard_dispatch_t *d) {
    if (!t || !t->res_table || !d) return false;
    const uint64_t gen = t->gen;
    const uint64_t ind_gen = t->indirect_gen;

    /* Kill-switch GARNET_HAZARD_TRACK=0 restores conservative per-dispatch barriers. */
    if (!t->enabled) {
        return (t->any_dispatch_gen == gen) ||
               (d->indirect && t->indirect_any_dispatch_gen == ind_gen);
    }

    /* Check DRAW_INDIRECT write hazards against the independent indirect_gen epoch
     * before the direct-gen fast exit: direct compute barriers advance gen without
     * synchronizing SHADER_WRITE -> INDIRECT_COMMAND_READ. */
    if (d->indirect) {
        bool has_explicit_indirect = false;
        for (uint32_t i = 0u; i < d->count; ++i) {
            if (d->accesses[i].is_indirect) {
                has_explicit_indirect = true;
                break;
            }
        }
        if (d->wild_read || d->wild_write || (!has_explicit_indirect && d->count == 0u)) {
            if (t->indirect_saturated || t->indirect_any_write_gen == ind_gen) {
                return true;
            }
        }
        if (t->indirect_saturated || t->indirect_any_write_gen == ind_gen) {
            for (uint32_t i = 0u; i < d->count; ++i) {
                const gm_hazard_access_t *a = &d->accesses[i];
                if (has_explicit_indirect && !a->is_indirect) continue;
                if (!gm_hazard_is_tracked(a->hazard_mode, a->heap_id != 0ull, a->heap_mode)) {
                    continue;
                }
                if (t->indirect_saturated) return true;

                if (a->res_id != 0ull) {
                    const gm_hazard_res_mark_t *m = gm_hazard_res_find(t, a->res_id);
                    if (m && m->indirect_write_gen == ind_gen) return true;
                }
                if (a->mem_id != 0ull && t->indirect_mem_range_count > 0u) {
                    if (gm_hazard_ranges_conflict(t->indirect_mem_ranges, t->indirect_mem_range_count,
                                                  a->mem_id, a->mem_offset, a->mem_size, false)) {
                        return true;
                    }
                }
                if (a->heap_id != 0ull) {
                    const gm_hazard_heap_mark_t *hm = gm_hazard_heap_find(t, a->heap_id);
                    if (a->aliasable || a->heap_size == 0ull) {
                        if (hm && hm->indirect_any_write_gen == ind_gen) return true;
                    } else {
                        if (hm && hm->indirect_wild_write_gen == ind_gen) return true;
                        if (t->indirect_heap_range_count > 0u &&
                            gm_hazard_ranges_conflict(t->indirect_heap_ranges, t->indirect_heap_range_count,
                                                      a->heap_id, a->heap_offset, a->heap_size, false)) {
                            return true;
                        }
                    }
                }
            }
        }
    }

    /* Fast exit if nothing has been recorded in the current direct generation. */
    if (t->any_dispatch_gen != gen) return false;

    /* Wild accesses conflict conservatively with prior tracked accesses in this gen. */
    if (d->wild_write) {
        if (t->any_read_gen == gen || t->any_write_gen == gen ||
            t->wild_read_gen == gen || t->wild_write_gen == gen) {
            return true;
        }
    }
    if (d->wild_read) {
        if (t->any_write_gen == gen || t->wild_write_gen == gen) {
            return true;
        }
    }

    const bool prior_wild_write = (t->wild_write_gen == gen);
    const bool prior_wild_read  = (t->wild_read_gen == gen);

    for (uint32_t i = 0u; i < d->count; ++i) {
        const gm_hazard_access_t *a = &d->accesses[i];
        if (!gm_hazard_is_tracked(a->hazard_mode, a->heap_id != 0ull, a->heap_mode)) {
            continue;
        }

        if (prior_wild_write) return true;
        if (a->is_write && prior_wild_read) return true;

        /* 1. Direct resource ID marks[res_id] = [read_gen, write_gen]. */
        if (a->res_id != 0ull) {
            const gm_hazard_res_mark_t *m = gm_hazard_res_find(t, a->res_id);
            if (m) {
                if (m->write_gen == gen) return true;                /* RAW or WAW */
                if (a->is_write && m->read_gen == gen) return true;  /* WAR */
            }
        }

        /* 2. Sub-allocation range overlap on shared VkDeviceMemory. */
        if (a->mem_id != 0ull && t->mem_range_count > 0u) {
            if (gm_hazard_ranges_conflict(t->mem_ranges, t->mem_range_count,
                                          a->mem_id, a->mem_offset, a->mem_size, a->is_write)) {
                return true;
            }
        }

        /* 3. MTLHeap aliasing (whole-heap/aliasable marks + placement range overlaps). */
        if (a->heap_id != 0ull) {
            const gm_hazard_heap_mark_t *hm = gm_hazard_heap_find(t, a->heap_id);
            if (a->aliasable || a->heap_size == 0ull) {
                if (hm) {
                    if (hm->any_write_gen == gen) return true;
                    if (a->is_write && hm->any_read_gen == gen) return true;
                }
            } else {
                if (hm) {
                    if (hm->wild_write_gen == gen) return true;
                    if (a->is_write && hm->wild_read_gen == gen) return true;
                }
                if (t->heap_range_count > 0u &&
                    gm_hazard_ranges_conflict(t->heap_ranges, t->heap_range_count,
                                              a->heap_id, a->heap_offset, a->heap_size, a->is_write)) {
                    return true;
                }
            }
        }
    }

    return false;
}

GM_HOT void gm_hazard_record_dispatch(gm_hazard_tracker_t *t, const gm_hazard_dispatch_t *d) {
    if (!t || !t->res_table || !d) return;
    const uint64_t gen = t->gen;
    const uint64_t ind_gen = t->indirect_gen;
    t->any_dispatch_gen = gen;
    t->indirect_any_dispatch_gen = ind_gen;

    if (!t->enabled) return;

    if (d->wild_read) t->wild_read_gen = gen;
    if (d->wild_write) {
        t->wild_write_gen = gen;
        t->indirect_saturated = true;
    }

    for (uint32_t i = 0u; i < d->count; ++i) {
        const gm_hazard_access_t *a = &d->accesses[i];
        if (!gm_hazard_is_tracked(a->hazard_mode, a->heap_id != 0ull, a->heap_mode)) {
            continue;
        }

        if (a->is_write) {
            t->any_write_gen = gen;
            t->indirect_any_write_gen = ind_gen;
        } else {
            t->any_read_gen = gen;
        }

        if (a->res_id != 0ull) {
            gm_hazard_res_mark_t *m = gm_hazard_res_upsert(t, a->res_id);
            if (m) {
                if (a->is_write) {
                    m->write_gen = gen;
                    if (m->indirect_write_gen != ind_gen) {
                        m->indirect_write_gen = ind_gen;
                        t->indirect_res_live++;
                    }
                } else {
                    m->read_gen = gen;
                }
            } else {
                /* Fail closed on table overflow/OOM: never drop a hazard. */
                if (a->is_write) {
                    t->wild_write_gen = gen;
                    t->indirect_saturated = true;
                } else {
                    t->wild_read_gen = gen;
                }
            }
        }

        if (a->mem_id != 0ull) {
            if (!gm_hazard_range_push(&t->mem_ranges, t->mem_ranges_inline,
                                      &t->mem_range_count, &t->mem_range_cap,
                                      a->mem_id, a->mem_offset, a->mem_size, a->is_write)) {
                if (a->is_write) {
                    t->wild_write_gen = gen;
                    t->indirect_saturated = true;
                } else {
                    t->wild_read_gen = gen;
                }
            }
            if (a->is_write) {
                if (!gm_hazard_range_push(&t->indirect_mem_ranges, t->indirect_mem_ranges_inline,
                                          &t->indirect_mem_range_count, &t->indirect_mem_range_cap,
                                          a->mem_id, a->mem_offset, a->mem_size, true)) {
                    t->indirect_saturated = true;
                }
            }
        }

        if (a->heap_id != 0ull) {
            gm_hazard_heap_mark_t *hm = gm_hazard_heap_upsert(t, a->heap_id);
            if (hm) {
                if (a->is_write) {
                    const bool was_ind_live = (hm->indirect_any_write_gen == ind_gen ||
                                               hm->indirect_wild_write_gen == ind_gen);
                    hm->any_write_gen = gen;
                    hm->indirect_any_write_gen = ind_gen;
                    if (!was_ind_live) t->indirect_heap_live++;
                } else {
                    hm->any_read_gen = gen;
                }
                if (a->aliasable || a->heap_size == 0ull) {
                    if (a->is_write) {
                        hm->wild_write_gen = gen;
                        hm->indirect_wild_write_gen = ind_gen;
                    } else {
                        hm->wild_read_gen = gen;
                    }
                } else {
                    if (!gm_hazard_range_push(&t->heap_ranges, t->heap_ranges_inline,
                                              &t->heap_range_count, &t->heap_range_cap,
                                              a->heap_id, a->heap_offset, a->heap_size, a->is_write)) {
                        if (a->is_write) {
                            hm->wild_write_gen = gen;
                            hm->indirect_wild_write_gen = ind_gen;
                            t->indirect_saturated = true;
                        } else {
                            hm->wild_read_gen = gen;
                        }
                    }
                    if (a->is_write) {
                        if (!gm_hazard_range_push(&t->indirect_heap_ranges, t->indirect_heap_ranges_inline,
                                                  &t->indirect_heap_range_count, &t->indirect_heap_range_cap,
                                                  a->heap_id, a->heap_offset, a->heap_size, true)) {
                            hm->indirect_wild_write_gen = ind_gen;
                            t->indirect_saturated = true;
                        }
                    }
                }
            } else {
                if (a->is_write) {
                    t->wild_write_gen = gen;
                    t->indirect_saturated = true;
                } else {
                    t->wild_read_gen = gen;
                }
            }
        }
    }
}

GM_HOT bool gm_hazard_evaluate_and_record(gm_hazard_tracker_t *t, const gm_hazard_dispatch_t *d) {
    if (!t || !t->res_table || !d) return false;
    t->dispatches_checked++;
    const bool had_prior = (t->any_dispatch_gen == t->gen) ||
                           (d->indirect && t->indirect_any_dispatch_gen == t->indirect_gen);
    const bool need = gm_hazard_needs_barrier(t, d);
    if (need) {
        t->barriers_emitted++;
        if (d->wild_read || d->wild_write ||
            t->wild_read_gen == t->gen || t->wild_write_gen == t->gen ||
            (d->indirect && t->indirect_saturated)) {
            t->wild_barriers++;
        }
        gm_hazard_on_barrier(t, d->indirect);
    } else if (had_prior) {
        t->barriers_elided++;
    }
    gm_hazard_record_dispatch(t, d);
    return need;
}
