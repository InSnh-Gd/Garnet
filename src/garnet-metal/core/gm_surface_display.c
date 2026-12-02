/*
 * gm_surface_display.c - Pure C11 implementation of CRC32, IOSurface import cache,
 * WindowServer OPTIMAL hi-pool VRAM surface cache, alias detection, resource ledger,
 * and multi-slot scanout flip with adaptive condvar Present Hold.
 */
#include "gm_surface_display.h"

/* ---- CRC32 ---- */

uint32_t gm_crc32_update(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t c = ~crc;
    for (size_t i = 0u; i < len; ++i) {
        c ^= (uint32_t)p[i];
        for (int b = 0; b < 8; ++b) {
            c = (c & 1u) ? ((c >> 1u) ^ 0xEDB88320u) : (c >> 1u);
        }
    }
    return ~c;
}

uint32_t gm_crc32(const void *data, size_t len) {
    return gm_crc32_update(0u, data, len);
}

uint32_t gm_surface_row_crc(const uint8_t *base, uint32_t width, uint32_t height,
                            uint32_t bpp, size_t bytes_per_row, uint32_t sample_rows) {
    if (!base || width == 0u || height == 0u || bpp == 0u || bytes_per_row < (size_t)width * bpp)
        return 0u;
    uint32_t rows = (sample_rows == 0u || sample_rows > height) ? height : sample_rows;
    uint32_t crc = 0u;
    size_t row_bytes = (size_t)width * bpp;
    for (uint32_t i = 0u; i < rows; ++i) {
        uint32_t y = (rows == height) ? i : (uint32_t)(((uint64_t)i * (uint64_t)height) / rows);
        crc = gm_crc32_update(crc, base + (size_t)y * bytes_per_row, row_bytes);
    }
    return crc;
}

/* ---- IOSurface Import & Linear VkImage Reuse Cache ---- */

static bool gm_imp_key_eq(const gm_imp_key_t *a, const gm_imp_key_t *b) {
    return a->iosurface_id == b->iosurface_id &&
           a->width == b->width &&
           a->height == b->height &&
           a->mtl_fmt == b->mtl_fmt &&
           a->bytes_per_row == b->bytes_per_row &&
           a->plane == b->plane;
}

void gm_impcache_init(gm_impcache_t *c, gm_vk_device_t *vkd, bool is_ws, uint32_t fault_every) {
    if (!c) return;
    memset(c, 0, sizeof(*c));
    c->vkd = vkd;
    c->cap = is_ws ? GM_IMPCACHE_WS_CAP : GM_IMPCACHE_APP_CAP;
    c->fault_inject_every = fault_every;
    c->entries = (gm_imp_entry_t *)calloc(c->cap, sizeof(*c->entries));
    gm_mutex_init(&c->mu, GM_LOCK_RANK_SURFACE, "impcache_mu");
}

static void gm_imp_release_entry(gm_impcache_t *c, gm_imp_entry_t *e) {
    if (!e->occupied) return;
    if (c->vkd) {
        if (e->linear_img != VK_NULL_HANDLE && c->vkd->vk.destroy_image)
            c->vkd->vk.destroy_image(c->vkd->dev, e->linear_img, NULL);
        if (e->mem != VK_NULL_HANDLE && c->vkd->vk.free_memory)
            c->vkd->vk.free_memory(c->vkd->dev, e->mem, NULL);
    }
    memset(e, 0, sizeof(*e));
    if (c->count > 0u) c->count--;
}

void gm_impcache_destroy(gm_impcache_t *c) {
    if (!c) return;
    gm_mutex_lock(&c->mu);
    if (c->entries) {
        for (uint32_t i = 0u; i < c->cap; ++i)
            gm_imp_release_entry(c, &c->entries[i]);
        free(c->entries);
        c->entries = NULL;
    }
    gm_mutex_unlock(&c->mu);
    gm_mutex_destroy(&c->mu);
}

bool gm_impcache_lookup(gm_impcache_t *c, const gm_imp_key_t *key, uint64_t now_ns,
                        VkDeviceMemory *out_mem, VkImage *out_img, bool *out_inited) {
    if (!c || !key || !c->entries) return false;
    gm_mutex_lock(&c->mu);
    c->import_calls++;
    if (c->fault_inject_every > 0u && (c->import_calls % c->fault_inject_every) == 0u) {
        gm_mutex_unlock(&c->mu);
        return false;
    }
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_imp_entry_t *e = &c->entries[i];
        if (!e->occupied) continue;
        if (gm_imp_key_eq(&e->key, key)) {
            e->refcnt++;
            e->last_used_ns = now_ns;
            c->hits++;
            if (out_mem) *out_mem = e->mem;
            if (out_img) *out_img = e->linear_img;
            if (out_inited) *out_inited = e->inited;
            gm_mutex_unlock(&c->mu);
            return true;
        }
    }
    c->misses++;
    gm_mutex_unlock(&c->mu);
    return false;
}

bool gm_impcache_insert(gm_impcache_t *c, const gm_imp_key_t *key,
                        VkDeviceMemory mem, VkImage linear_img, uint64_t now_ns) {
    if (!c || !key || !c->entries || mem == VK_NULL_HANDLE) return false;
    gm_mutex_lock(&c->mu);
    int free_slot = -1;
    int lru_slot = -1;
    uint64_t oldest = UINT64_MAX;
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_imp_entry_t *e = &c->entries[i];
        if (!e->occupied) {
            if (free_slot < 0) free_slot = (int)i;
            continue;
        }
        if (e->refcnt == 0u && e->last_used_ns < oldest) {
            oldest = e->last_used_ns;
            lru_slot = (int)i;
        }
    }
    int slot = free_slot;
    if (slot < 0) {
        if (lru_slot < 0) {
            gm_mutex_unlock(&c->mu);
            return false;
        }
        gm_imp_release_entry(c, &c->entries[lru_slot]);
        c->evictions++;
        slot = lru_slot;
    }
    c->entries[slot] = (gm_imp_entry_t){
        .key = *key,
        .mem = mem,
        .linear_img = linear_img,
        .inited = false,
        .refcnt = 1u,
        .last_used_ns = now_ns,
        .occupied = true,
    };
    c->count++;
    gm_mutex_unlock(&c->mu);
    return true;
}

void gm_impcache_unref(gm_impcache_t *c, VkDeviceMemory mem, uint64_t now_ns) {
    if (!c || !c->entries || mem == VK_NULL_HANDLE) return;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        if (c->entries[i].occupied && c->entries[i].mem == mem) {
            if (c->entries[i].refcnt > 0u) c->entries[i].refcnt--;
            c->entries[i].last_used_ns = now_ns;
            break;
        }
    }
    gm_mutex_unlock(&c->mu);
}

uint32_t gm_impcache_evict_idle(gm_impcache_t *c, uint64_t now_ns) {
    if (!c || !c->entries) return 0u;
    uint32_t evicted = 0u;
    gm_mutex_lock(&c->mu);
    for (uint32_t i = 0u; i < c->cap; ++i) {
        gm_imp_entry_t *e = &c->entries[i];
        if (!e->occupied || e->refcnt != 0u) continue;
        if (now_ns >= e->last_used_ns && (now_ns - e->last_used_ns) >= GM_IMPCACHE_IDLE_NS) {
            gm_imp_release_entry(c, e);
            c->evictions++;
            evicted++;
        }
    }
    gm_mutex_unlock(&c->mu);
    return evicted;
}

/* ---- WindowServer OPTIMAL Hi-Pool VRAM Surface Cache ---- */

void gm_vs_cache_init(gm_vram_surf_cache_t *vc, gm_vk_device_t *vkd,
                      gm_memory_pool_t *pool, bool is_ws, bool kill_flag) {
    if (!vc) return;
    memset(vc, 0, sizeof(*vc));
    vc->vkd = vkd;
    vc->pool = pool;
    vc->enabled = is_ws && !kill_flag;
    vc->next_id = 1ull;
    gm_mutex_init(&vc->surface_mu, GM_LOCK_RANK_SURFACE, "surface_mu");
}

void gm_vs_cache_destroy(gm_vram_surf_cache_t *vc) {
    if (!vc) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied) continue;
        if (e->opt_img != VK_NULL_HANDLE && vc->vkd && vc->vkd->vk.destroy_image)
            vc->vkd->vk.destroy_image(vc->vkd->dev, e->opt_img, NULL);
        if (e->vram_mem.mem != VK_NULL_HANDLE && vc->pool)
            gm_memory_pool_free(vc->pool, &e->vram_mem, 0ull);
        memset(e, 0, sizeof(*e));
    }
    gm_mutex_unlock(&vc->surface_mu);
    gm_mutex_destroy(&vc->surface_mu);
}

bool gm_vs_caller_is_capture(const char *caller_sym) {
    if (!caller_sym || !caller_sym[0]) return false;
    return strstr(caller_sym, "ScreenCapture") != NULL ||
           strstr(caller_sym, "SCStream") != NULL ||
           strstr(caller_sym, "CGWindowListCreateImage") != NULL ||
           strstr(caller_sym, "CGDisplayCreateImage") != NULL ||
           strstr(caller_sym, "SLDisplayStream") != NULL ||
           strstr(caller_sym, "CaptureReadback") != NULL;
}

VkResult gm_vs_cache_observe_and_bind(gm_vram_surf_cache_t *vc,
                                      uint32_t iosurface_id,
                                      uint32_t width, uint32_t height,
                                      uint32_t mtl_fmt,
                                      const char *caller_sym,
                                      uint64_t now_ns,
                                      VkImage *out_img,
                                      uint64_t *out_vs_id) {
    if (out_img) *out_img = VK_NULL_HANDLE;
    if (out_vs_id) *out_vs_id = 0ull;
    if (!vc || !vc->enabled || !vc->vkd || !vc->pool || iosurface_id == 0u)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    if (gm_vs_caller_is_capture(caller_sym)) {
        vc->capture_exclusions++;
        return VK_ERROR_NOT_PERMITTED_KHR;
    }
    if (width < GM_VS_CLASS2_MIN_DIM || height < GM_VS_CLASS2_MIN_DIM)
        return VK_ERROR_FEATURE_NOT_PRESENT;

    const gm_fmt_info_t *fmt = gm_fmt_lookup(mtl_fmt);
    if (!fmt || fmt->block_dim != 1u || gm_fmt_is_depth_stencil(mtl_fmt))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    /* Lock order: surface_mu (Rank 3) BEFORE pool_mu (Rank 5 inside gm_memory_pool_alloc). */
    gm_mutex_lock(&vc->surface_mu);
    gm_vram_surf_entry_t *slot = NULL;
    gm_vram_surf_entry_t *empty = NULL;
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied) {
            if (!empty) empty = e;
            continue;
        }
        if (e->iosurface_id == iosurface_id && e->width == width &&
            e->height == height && e->mtl_fmt == mtl_fmt) {
            slot = e;
            break;
        }
    }
    if (!slot) {
        if (!empty) {
            gm_mutex_unlock(&vc->surface_mu);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        memset(empty, 0, sizeof(*empty));
        empty->occupied = true;
        empty->iosurface_id = iosurface_id;
        empty->width = width;
        empty->height = height;
        empty->mtl_fmt = mtl_fmt;
        empty->vs_id = vc->next_id++;
        slot = empty;
    }

    slot->observed_writes++;
    slot->last_write_ns = now_ns;
    if (!slot->admitted && slot->observed_writes < GM_VS_CLASS2_WRITES_ADMIT) {
        gm_mutex_unlock(&vc->surface_mu);
        return VK_INCOMPLETE;
    }

    if (slot->opt_img == VK_NULL_HANDLE) {
        /* Pair VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT with VkImageFormatListCreateInfo
         * so RADV preserves GFX12 DCC compression on mutable WindowServer targets. */
        VkFormat fmt_list[2] = { fmt->vk_fmt, fmt->srgb_partner };
        uint32_t fmt_cnt = (fmt->srgb_partner != VK_FORMAT_UNDEFINED) ? 2u : 1u;
        VkImageFormatListCreateInfo flci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO,
            .viewFormatCount = fmt_cnt,
            .pViewFormats = fmt_list,
        };
        VkImageCreateInfo ici = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = (fmt_cnt > 1u) ? &flci : NULL,
            .flags = (fmt_cnt > 1u) ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0u,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = fmt->vk_fmt,
            .extent = { width, height, 1u },
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        };
        VkImage img = VK_NULL_HANDLE;
        VkResult r = vc->vkd->vk.create_image(vc->vkd->dev, &ici, NULL, &img);
        if (r != VK_SUCCESS) {
            gm_mutex_unlock(&vc->surface_mu);
            return r;
        }
        VkMemoryRequirements mr;
        memset(&mr, 0, sizeof(mr));
        mr.size = (uint64_t)width * (uint64_t)height * (uint64_t)fmt->bytes_per_block;
        mr.alignment = 65536ull;
        mr.memoryTypeBits = UINT32_MAX;
        if (vc->vkd->vk.get_image_memory_requirements)
            vc->vkd->vk.get_image_memory_requirements(vc->vkd->dev, img, &mr);

        int vram_mt = gm_vk_find_mem_type(&vc->vkd->mem_props, mr.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0u, 0u);
        if (vram_mt < 0) {
            vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
            gm_mutex_unlock(&vc->surface_mu);
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
        gm_mem_alloc_t vmem;
        r = gm_memory_pool_alloc(vc->pool, (uint32_t)vram_mt, mr.size, mr.alignment,
                                 false, false, false, &vmem);
        if (r != VK_SUCCESS) {
            vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
            gm_mutex_unlock(&vc->surface_mu);
            return r;
        }
        r = vc->vkd->vk.bind_image_memory(vc->vkd->dev, img, vmem.mem, vmem.offset);
        if (r != VK_SUCCESS) {
            gm_memory_pool_free(vc->pool, &vmem, 0ull);
            vc->vkd->vk.destroy_image(vc->vkd->dev, img, NULL);
            gm_mutex_unlock(&vc->surface_mu);
            return r;
        }
        slot->opt_img = img;
        slot->vram_mem = vmem;
        slot->admitted = true;
    }

    slot->refcnt++;
    if (out_img) *out_img = slot->opt_img;
    if (out_vs_id) *out_vs_id = slot->vs_id;
    gm_mutex_unlock(&vc->surface_mu);
    return VK_SUCCESS;
}

void gm_vs_cache_mark_dirty(gm_vram_surf_cache_t *vc, uint64_t vs_id, uint64_t now_ns) {
    if (!vc || vs_id == 0ull) return;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        if (vc->entries[i].occupied && vc->entries[i].vs_id == vs_id) {
            vc->entries[i].dirty_for_ios = true;
            vc->entries[i].last_write_ns = now_ns;
            break;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
}

uint32_t gm_vs_cache_flush_idle(gm_vram_surf_cache_t *vc, uint64_t now_ns,
                                void (*flush_cb)(void *ctx, const gm_vram_surf_entry_t *e),
                                void *ctx) {
    if (!vc) return 0u;
    uint32_t flushed = 0u;
    gm_mutex_lock(&vc->surface_mu);
    for (uint32_t i = 0u; i < GM_VS_CACHE_CAP; ++i) {
        gm_vram_surf_entry_t *e = &vc->entries[i];
        if (!e->occupied || !e->admitted || !e->dirty_for_ios) continue;
        if (now_ns >= e->last_write_ns && (now_ns - e->last_write_ns) >= GM_VS_IDLE_FLUSH_NS) {
            if (flush_cb) flush_cb(ctx, e);
            e->dirty_for_ios = false;
            vc->flushes_completed++;
            flushed++;
        }
    }
    gm_mutex_unlock(&vc->surface_mu);
    return flushed;
}

/* ---- IOSurface Byte-Range Alias Detector ---- */

void gm_ioalias_init(gm_ioalias_t *a, bool enabled) {
    if (!a) return;
    memset(a, 0, sizeof(*a));
    a->enabled = enabled;
}

bool gm_ioalias_register(gm_ioalias_t *a, uintptr_t tex, uint32_t sid,
                         uint64_t offset, uint64_t length) {
    if (!a || !tex || !sid || length == 0ull) return false;
    if (offset > UINT64_MAX - length) return false;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (a->items[i].active && a->items[i].tex_handle == tex) {
            a->items[i].iosurface_id = sid;
            a->items[i].offset = offset;
            a->items[i].length = length;
            return true;
        }
    }
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (!a->items[i].active) {
            a->items[i] = (gm_alias_binding_t){
                .tex_handle = tex, .iosurface_id = sid,
                .offset = offset, .length = length,
                .dirty = false, .active = true,
            };
            a->count++;
            return true;
        }
    }
    return false;
}

void gm_ioalias_unregister(gm_ioalias_t *a, uintptr_t tex) {
    if (!a || !tex) return;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (a->items[i].active && a->items[i].tex_handle == tex) {
            memset(&a->items[i], 0, sizeof(a->items[i]));
            if (a->count > 0u) a->count--;
            return;
        }
    }
}

static bool gm_ranges_overlap(uint64_t o1, uint64_t l1, uint64_t o2, uint64_t l2) {
    return (o1 < o2 + l2) && (o2 < o1 + l1);
}

bool gm_ioalias_overlaps(const gm_ioalias_t *a, uintptr_t tex_a, uintptr_t tex_b) {
    if (!a || !a->enabled || !tex_a || !tex_b) return false;
    const gm_alias_binding_t *ba = NULL, *bb = NULL;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (!a->items[i].active) continue;
        if (a->items[i].tex_handle == tex_a) ba = &a->items[i];
        if (a->items[i].tex_handle == tex_b) bb = &a->items[i];
    }
    if (!ba || !bb || ba->iosurface_id != bb->iosurface_id) return false;
    return gm_ranges_overlap(ba->offset, ba->length, bb->offset, bb->length);
}

uint32_t gm_ioalias_mark_overlapping_dirty(gm_ioalias_t *a, uintptr_t writer_tex) {
    if (!a || !a->enabled || !writer_tex) return 0u;
    const gm_alias_binding_t *w = NULL;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        if (a->items[i].active && a->items[i].tex_handle == writer_tex) {
            w = &a->items[i];
            break;
        }
    }
    if (!w) return 0u;
    uint32_t marked = 0u;
    for (uint32_t i = 0u; i < GM_ALIAS_MAX_ENTRIES; ++i) {
        gm_alias_binding_t *e = &a->items[i];
        if (!e->active || e->tex_handle == writer_tex) continue;
        if (e->iosurface_id == w->iosurface_id &&
            gm_ranges_overlap(e->offset, e->length, w->offset, w->length)) {
            e->dirty = true;
            marked++;
        }
    }
    return marked;
}

/* ---- Resource Ledger ---- */

void gm_ledger_init(gm_ledger_t *l) {
    if (!l) return;
    memset(l, 0, sizeof(*l));
}

bool gm_ledger_insert(gm_ledger_t *l, uint64_t id, uint32_t kind, uint64_t bytes) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            l->entries[i].kind = kind;
            l->entries[i].bytes = bytes;
            return true;
        }
    }
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (!l->entries[i].occupied) {
            l->entries[i] = (gm_ledger_entry_t){
                .resource_id = id, .kind = kind, .bytes = bytes,
                .active_uses = 0u, .touch_count = 0ull, .occupied = true,
            };
            l->count++;
            return true;
        }
    }
    return false;
}

bool gm_ledger_touch(gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            l->entries[i].active_uses++;
            l->entries[i].touch_count++;
            return true;
        }
    }
    return false;
}

bool gm_ledger_untouch(gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            if (l->entries[i].active_uses > 0u) {
                l->entries[i].active_uses--;
                l->total_releases++;
                return true;
            }
            return false;
        }
    }
    return false;
}

bool gm_ledger_remove(gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return false;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id) {
            memset(&l->entries[i], 0, sizeof(l->entries[i]));
            if (l->count > 0u) l->count--;
            return true;
        }
    }
    return false;
}

const gm_ledger_entry_t *gm_ledger_find(const gm_ledger_t *l, uint64_t id) {
    if (!l || id == 0ull) return NULL;
    for (uint32_t i = 0u; i < GM_LEDGER_MAX_ENTRIES; ++i) {
        if (l->entries[i].occupied && l->entries[i].resource_id == id)
            return &l->entries[i];
    }
    return NULL;
}

/* ---- Scanout Flip & Adaptive Condvar Present Hold ---- */

void gm_dispflip_init(gm_dispflip_t *df, uint32_t num_slots) {
    if (!df) return;
    memset(df, 0, sizeof(*df));
    if (num_slots == 0u || num_slots > GM_DF_MAX_SLOTS) num_slots = GM_DF_MAX_SLOTS;
    df->num_slots = num_slots;
    df->active = true;
    df->hold_armed = true;
    df->hold_window_ns = GM_DF_HOLD_WINDOW_NS;
    gm_mutex_init(&df->surface_mu, GM_LOCK_RANK_SURFACE, "dispflip_surface_mu");
    pthread_cond_init(&df->hold_cond, NULL);
}

void gm_dispflip_destroy(gm_dispflip_t *df) {
    if (!df) return;
    pthread_cond_destroy(&df->hold_cond);
    gm_mutex_destroy(&df->surface_mu);
    memset(df, 0, sizeof(*df));
}

int gm_dispflip_acquire_slot(gm_dispflip_t *df, uint32_t sid, uint64_t commit_order,
                             const gm_rect_t *damage) {
    if (!df || !df->active || sid == 0u) return -1;
    gm_mutex_lock(&df->surface_mu);
    int chosen = -1;
    for (uint32_t i = 0u; i < df->num_slots; ++i) {
        if (!df->inflight[i]) {
            chosen = (int)i;
            break;
        }
    }
    if (chosen >= 0) {
        df->inflight[chosen] = true;
        df->superseded[chosen] = false;
        df->slot_sid[chosen] = sid;
        df->slot_commit[chosen] = commit_order;
        df->slot_retries[chosen] = 0u;
        df->slot_damage[chosen] = damage ? *damage : (gm_rect_t){ 0, 0, 0, 0 };
    }
    gm_mutex_unlock(&df->surface_mu);
    return chosen;
}

bool gm_dispflip_retry_slot(gm_dispflip_t *df, int slot) {
    if (!df || slot < 0 || (uint32_t)slot >= df->num_slots) return false;
    gm_mutex_lock(&df->surface_mu);
    bool ok = false;
    if (df->inflight[slot] && df->slot_retries[slot] < GM_DF_RETRY_CAP) {
        df->slot_retries[slot]++;
        ok = true;
    }
    gm_mutex_unlock(&df->surface_mu);
    return ok;
}

void gm_dispflip_complete_slot(gm_dispflip_t *df, int slot) {
    if (!df || slot < 0 || (uint32_t)slot >= df->num_slots) return;
    gm_mutex_lock(&df->surface_mu);
    df->inflight[slot] = false;
    df->superseded[slot] = false;
    df->slot_sid[slot] = 0u;
    df->slot_commit[slot] = 0ull;
    df->slot_retries[slot] = 0u;
    gm_mutex_unlock(&df->surface_mu);
}

void gm_dispflip_supersede_older(gm_dispflip_t *df, uint32_t sid, uint64_t newer_commit) {
    if (!df || sid == 0u) return;
    gm_mutex_lock(&df->surface_mu);
    bool any = false;
    for (uint32_t i = 0u; i < df->num_slots; ++i) {
        if (df->inflight[i] && df->slot_sid[i] == sid && df->slot_commit[i] < newer_commit) {
            df->superseded[i] = true;
            any = true;
        }
    }
    if (any) {
        df->wake_superseded_count++;
        pthread_cond_broadcast(&df->hold_cond);
    }
    gm_mutex_unlock(&df->surface_mu);
}

void gm_dispflip_note_frame(gm_dispflip_t *df, bool is_comp_commit, uint64_t now_ns) {
    if (!df) return;
    gm_mutex_lock(&df->surface_mu);
    if (is_comp_commit) {
        /* Post-hoc re-arm when COMP arrives within 3.0 ms window, and wake waiting thread. */
        if (df->last_single_submit_ns != 0ull && now_ns >= df->last_single_submit_ns &&
            (now_ns - df->last_single_submit_ns) <= GM_DF_HOLD_WINDOW_NS) {
            df->hold_armed = true;
            df->hold_window_ns = GM_DF_HOLD_WINDOW_NS;
        }
        df->single_pass_streak = 0u;
        df->wake_comp_count++;
        pthread_cond_broadcast(&df->hold_cond);
    } else {
        df->last_single_submit_ns = now_ns;
        df->single_pass_streak++;
        if (df->single_pass_streak >= GM_DF_HOLD_ADAPT_DECAY) {
            df->hold_armed = false;
            df->hold_window_ns = 0ull;
        }
    }
    gm_mutex_unlock(&df->surface_mu);
}

int gm_dispflip_present_hold_wait(gm_dispflip_t *df, int slot, uint64_t wait_ns) {
    if (!df || slot < 0 || (uint32_t)slot >= df->num_slots) return 0;
    gm_mutex_lock(&df->surface_mu);
    if (!df->hold_armed || wait_ns == 0ull) {
        gm_mutex_unlock(&df->surface_mu);
        return 0;
    }
    if (df->superseded[slot]) {
        gm_mutex_unlock(&df->surface_mu);
        return 1;
    }

    uint64_t comp_before = df->wake_comp_count;
    struct timespec ts;
#if defined(__APPLE__)
    ts.tv_sec = (time_t)(wait_ns / UINT64_C(1000000000));
    ts.tv_nsec = (long)(wait_ns % UINT64_C(1000000000));
    int rc = pthread_cond_timedwait_relative_np(&df->hold_cond, &df->surface_mu.mu, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ns = (uint64_t)ts.tv_nsec + wait_ns;
    ts.tv_sec += (time_t)(ns / UINT64_C(1000000000));
    ts.tv_nsec = (long)(ns % UINT64_C(1000000000));
    int rc = pthread_cond_timedwait(&df->hold_cond, &df->surface_mu.mu, &ts);
#endif
    int woken = (df->superseded[slot] || df->wake_comp_count != comp_before) ? 1 : 0;
    if (!woken && rc == ETIMEDOUT)
        df->wake_timeout_count++;
    gm_mutex_unlock(&df->surface_mu);
    return woken;
}

gm_rect_t gm_rect_union(gm_rect_t a, gm_rect_t b) {
    if (a.w <= 0 || a.h <= 0) return b;
    if (b.w <= 0 || b.h <= 0) return a;
    int32_t x0 = a.x < b.x ? a.x : b.x;
    int32_t y0 = a.y < b.y ? a.y : b.y;
    int32_t x1a = a.x + a.w, x1b = b.x + b.w;
    int32_t y1a = a.y + a.h, y1b = b.y + b.h;
    int32_t x1 = x1a > x1b ? x1a : x1b;
    int32_t y1 = y1a > y1b ? y1a : y1b;
    return (gm_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}

gm_rect_t gm_rect_clamp(gm_rect_t r, int32_t max_w, int32_t max_h) {
    if (max_w <= 0 || max_h <= 0 || r.w <= 0 || r.h <= 0)
        return (gm_rect_t){ 0, 0, 0, 0 };
    int32_t x0 = r.x < 0 ? 0 : r.x;
    int32_t y0 = r.y < 0 ? 0 : r.y;
    int32_t x1 = r.x + r.w;
    int32_t y1 = r.y + r.h;
    if (x1 > max_w) x1 = max_w;
    if (y1 > max_h) y1 = max_h;
    if (x1 <= x0 || y1 <= y0) return (gm_rect_t){ 0, 0, 0, 0 };
    return (gm_rect_t){ x0, y0, x1 - x0, y1 - y0 };
}
