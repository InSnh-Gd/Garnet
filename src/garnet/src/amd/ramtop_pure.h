/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Garnet Contributors. */
/* Pure EFI memory-map RAM-top derivation and host physical-page range guard. */

#ifndef RDNA4_RAMTOP_PURE_H
#define RDNA4_RAMTOP_PURE_H

#include <stdint.h>

#define RDNA4_RT_PAGE            4096ull
#define RDNA4_RT_HOLE_LO         0xA0000000ull
#define RDNA4_RT_FIXED_MMIO_LO   0xFEC00000ull
#define RDNA4_RT_HOLE_HI         0x100000000ull
#define RDNA4_RT_LEGACY_TOP      0x800000000ull
#define RDNA4_RT_DMA_CEILING     (1ull << 44)
#define RDNA4_RT_ADDR_MAX        (1ull << 48)
#define RDNA4_RT_MAX_RAM_RANGES  64u

#define RDNA4_RT_DESC_MIN        40u
#define RDNA4_RT_DESC_MAX        256u
#define RDNA4_RT_DESC_COUNT_MAX  1024u
#define RDNA4_RT_TOPS            3u

/* UEFI EFI_MEMORY_DESCRIPTOR byte offsets. */
#define RDNA4_RT_OFF_TYPE        0u
#define RDNA4_RT_OFF_START       8u
#define RDNA4_RT_OFF_PAGES       24u

/* Standard UEFI memory types. */
#define RDNA4_RT_EFI_RESERVED      0u
#define RDNA4_RT_EFI_LOADER_CODE   1u
#define RDNA4_RT_EFI_LOADER_DATA   2u
#define RDNA4_RT_EFI_BS_CODE       3u
#define RDNA4_RT_EFI_BS_DATA       4u
#define RDNA4_RT_EFI_RS_CODE       5u
#define RDNA4_RT_EFI_RS_DATA       6u
#define RDNA4_RT_EFI_CONVENTIONAL  7u
#define RDNA4_RT_EFI_UNUSABLE      8u
#define RDNA4_RT_EFI_ACPI_RECLAIM  9u
#define RDNA4_RT_EFI_ACPI_NVS      10u
#define RDNA4_RT_EFI_MMIO          11u
#define RDNA4_RT_EFI_MMIO_PORT     12u
#define RDNA4_RT_EFI_PAL_CODE      13u

/* Evaluation status codes. */
enum {
    RDNA4_RT_OK             = 0u,
    RDNA4_RT_NO_MAP         = 1u,
    RDNA4_RT_BAD_HEADER     = 2u,
    RDNA4_RT_BAD_DESC       = 3u,
    RDNA4_RT_NO_RAM         = 4u,
    RDNA4_RT_TOTAL_MISMATCH = 5u,
    RDNA4_RT_TOP_ABOVE_PHYS = 6u,
    RDNA4_RT_APERTURE       = 7u,
};

/* Per-page refusal verdicts. */
enum {
    RDNA4_RT_ACCEPT      = 0u,
    RDNA4_RT_REFUSE_HOLE = 1u,
    RDNA4_RT_REFUSE_TOP  = 2u,
};

struct rdna4_rt_map {
    const uint8_t *desc;
    uint64_t       bytes;
    uint32_t       desc_size;
    uint64_t       phys_mem;
    uint64_t       floor;
};

struct rdna4_rt_range {
    uint64_t start;
    uint64_t end;
};

struct rdna4_rt_res {
    uint32_t reason;
    uint64_t value;
    uint64_t derived;
    uint64_t floor;
    uint32_t descs;
    uint32_t ram_descs;
    uint32_t dev_descs;
    uint32_t empty_descs;
    uint32_t unsorted;
    uint64_t ram_bytes;
    uint32_t tops;
    uint64_t top_start[RDNA4_RT_TOPS];
    uint64_t top_end[RDNA4_RT_TOPS];
    uint32_t top_type[RDNA4_RT_TOPS];
    uint32_t ram_range_count;
    uint32_t ram_range_overflow;
    struct rdna4_rt_range ram_ranges[RDNA4_RT_MAX_RAM_RANGES];
    uint32_t bad_index;
    uint32_t bad_type;
    uint64_t bad_start;
    uint64_t bad_end;
};

static inline uint32_t rdna4_rt_ld32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

static inline uint64_t rdna4_rt_ld64(const uint8_t *p) {
    return static_cast<uint64_t>(rdna4_rt_ld32(p)) |
           (static_cast<uint64_t>(rdna4_rt_ld32(p + 4u)) << 32);
}

static inline int rdna4_rt_type_ok(uint32_t t) {
    return (t <= RDNA4_RT_EFI_PAL_CODE || t >= 0x70000000u) ? 1 : 0;
}

static inline int rdna4_rt_is_ram(uint32_t t) {
    switch (t) {
        case RDNA4_RT_EFI_LOADER_CODE:
        case RDNA4_RT_EFI_LOADER_DATA:
        case RDNA4_RT_EFI_BS_CODE:
        case RDNA4_RT_EFI_BS_DATA:
        case RDNA4_RT_EFI_RS_CODE:
        case RDNA4_RT_EFI_RS_DATA:
        case RDNA4_RT_EFI_CONVENTIONAL:
        case RDNA4_RT_EFI_ACPI_RECLAIM:
        case RDNA4_RT_EFI_ACPI_NVS:
        case RDNA4_RT_EFI_PAL_CODE:
            return 1;
        default:
            return 0;
    }
}

static inline int rdna4_rt_is_device(uint32_t t) {
    return (t == RDNA4_RT_EFI_MMIO || t == RDNA4_RT_EFI_MMIO_PORT) ? 1 : 0;
}

static inline uint64_t rdna4_rt_fallback(const struct rdna4_rt_map *m) {
    if (m) {
        if (m->floor != 0ull) return m->floor;
        if (m->phys_mem != 0ull) return m->phys_mem;
    }
    return RDNA4_RT_LEGACY_TOP;
}

static inline void rdna4_rt_top_push(struct rdna4_rt_res *r, uint64_t start,
                                     uint64_t end, uint32_t type) {
    uint32_t pos = r->tops;
    for (uint32_t i = 0u; i < r->tops; ++i) {
        if (end > r->top_end[i]) {
            pos = i;
            break;
        }
    }
    if (pos >= RDNA4_RT_TOPS) return;
    uint32_t limit = (r->tops < RDNA4_RT_TOPS) ? r->tops : (RDNA4_RT_TOPS - 1u);
    for (uint32_t j = limit; j > pos; --j) {
        r->top_start[j] = r->top_start[j - 1u];
        r->top_end[j]   = r->top_end[j - 1u];
        r->top_type[j]  = r->top_type[j - 1u];
    }
    r->top_start[pos] = start;
    r->top_end[pos]   = end;
    r->top_type[pos]  = type;
    if (r->tops < RDNA4_RT_TOPS) r->tops++;
}

static inline void rdna4_rt_range_add(struct rdna4_rt_res *r, uint64_t start, uint64_t end) {
    if (start >= RDNA4_RT_DMA_CEILING) return;
    if (end > RDNA4_RT_DMA_CEILING) end = RDNA4_RT_DMA_CEILING;
    if (end <= start) return;
    for (uint32_t i = 0u; i < r->ram_range_count; ++i) {
        if (start <= r->ram_ranges[i].end && end >= r->ram_ranges[i].start) {
            if (start < r->ram_ranges[i].start) r->ram_ranges[i].start = start;
            if (end > r->ram_ranges[i].end)     r->ram_ranges[i].end   = end;
            // Merge any subsequent overlapping/adjacent ranges.
            uint32_t j = 0u;
            while (j < r->ram_range_count) {
                if (j != i &&
                    r->ram_ranges[j].start <= r->ram_ranges[i].end &&
                    r->ram_ranges[j].end   >= r->ram_ranges[i].start) {
                    if (r->ram_ranges[j].start < r->ram_ranges[i].start) {
                        r->ram_ranges[i].start = r->ram_ranges[j].start;
                    }
                    if (r->ram_ranges[j].end > r->ram_ranges[i].end) {
                        r->ram_ranges[i].end = r->ram_ranges[j].end;
                    }
                    r->ram_ranges[j] = r->ram_ranges[r->ram_range_count - 1u];
                    r->ram_range_count--;
                    if (i == r->ram_range_count) i = j;
                    j = 0u;
                    continue;
                }
                ++j;
            }
            return;
        }
    }
    if (r->ram_range_count < RDNA4_RT_MAX_RAM_RANGES) {
        r->ram_ranges[r->ram_range_count].start = start;
        r->ram_ranges[r->ram_range_count].end   = end;
        r->ram_range_count++;
    } else {
        r->ram_range_overflow = 1u;
    }
}

static inline const char *rdna4_rt_reason_name(uint32_t reason) {
    switch (reason) {
        case RDNA4_RT_OK:             return "OK";
        case RDNA4_RT_NO_MAP:         return "NO EFI MEMORY MAP - FALLBACK";
        case RDNA4_RT_BAD_HEADER:     return "BAD EFI MEMORY MAP HEADER - FALLBACK";
        case RDNA4_RT_BAD_DESC:       return "BAD EFI MEMORY DESCRIPTOR - FALLBACK";
        case RDNA4_RT_NO_RAM:         return "NO RAM DESCRIPTORS IN EFI MAP - FALLBACK";
        case RDNA4_RT_TOTAL_MISMATCH: return "EFI RAM TOTAL MISMATCH - FALLBACK";
        case RDNA4_RT_TOP_ABOVE_PHYS: return "DERIVED TOP ABOVE 44-BIT GFX12 DMA CEILING - FALLBACK";
        case RDNA4_RT_APERTURE:       return "MMIO APERTURE OVERLAPS EFI RAM DESCRIPTOR - FALLBACK";
        default:                      return "UNKNOWN";
    }
}

static inline int rdna4_rt_map_addr_ok(uint64_t physAddr, uint64_t lenBytes) {
    if (physAddr == 0ull || lenBytes == 0ull) return 0;
    if ((physAddr & (RDNA4_RT_PAGE - 1ull)) != 0ull) return 0;
    const uint64_t maxMap = static_cast<uint64_t>(RDNA4_RT_DESC_MAX) * RDNA4_RT_DESC_COUNT_MAX;
    if (lenBytes > maxMap) return 0;
    if (physAddr > UINT64_MAX - lenBytes) return 0;
    const uint64_t end = physAddr + lenBytes;
    if (end > RDNA4_RT_ADDR_MAX) return 0;
    if (physAddr < RDNA4_RT_HOLE_HI && end > RDNA4_RT_FIXED_MMIO_LO) return 0;
    return 1;
}

static inline uint32_t rdna4_rt_refuse(uint64_t pagePhys, uint64_t ramTop) {
    if (pagePhys >= RDNA4_RT_FIXED_MMIO_LO && pagePhys < RDNA4_RT_HOLE_HI) {
        return RDNA4_RT_REFUSE_HOLE;
    }
    if (pagePhys >= ramTop) {
        return RDNA4_RT_REFUSE_TOP;
    }
    return RDNA4_RT_ACCEPT;
}

static inline int rdna4_rt_range_in_ram(const struct rdna4_rt_res *r, uint64_t phys, uint64_t len) {
    if (!r || r->reason != RDNA4_RT_OK || len == 0ull || phys > UINT64_MAX - len) return 0;
    const uint64_t end = phys + len;
    if (phys < RDNA4_RT_HOLE_HI && end > RDNA4_RT_FIXED_MMIO_LO) return 0;
    if (end > r->value || end > RDNA4_RT_DMA_CEILING) return 0;
    if (r->ram_range_overflow != 0u || r->ram_range_count == 0u) {
        return (rdna4_rt_refuse(phys, r->value) == RDNA4_RT_ACCEPT) ? 1 : 0;
    }
    for (uint32_t i = 0u; i < r->ram_range_count; ++i) {
        if (phys >= r->ram_ranges[i].start && end <= r->ram_ranges[i].end) {
            return 1;
        }
    }
    return 0;
}

static inline uint32_t rdna4_rt_eval(const struct rdna4_rt_map *m, struct rdna4_rt_res *r) {
    if (!r) return RDNA4_RT_NO_MAP;
    const uint64_t fb = rdna4_rt_fallback(m);
    struct rdna4_rt_res z;
    z.reason      = RDNA4_RT_NO_MAP;
    z.value       = fb;
    z.derived     = 0ull;
    z.floor       = fb;
    z.descs       = 0u;
    z.ram_descs   = 0u;
    z.dev_descs   = 0u;
    z.empty_descs = 0u;
    z.unsorted    = 0u;
    z.ram_bytes   = 0ull;
    z.tops               = 0u;
    z.ram_range_count    = 0u;
    z.ram_range_overflow = 0u;
    z.bad_index          = 0u;
    z.bad_type           = 0u;
    z.bad_start          = 0ull;
    z.bad_end            = 0ull;
    for (uint32_t k = 0u; k < RDNA4_RT_TOPS; ++k) {
        z.top_start[k] = 0ull;
        z.top_end[k]   = 0ull;
        z.top_type[k]  = 0u;
    }
    for (uint32_t k = 0u; k < RDNA4_RT_MAX_RAM_RANGES; ++k) {
        z.ram_ranges[k].start = 0ull;
        z.ram_ranges[k].end   = 0ull;
    }
    *r = z;

    if (!m || !m->desc) {
        r->reason = RDNA4_RT_NO_MAP;
        return r->reason;
    }
    if (m->desc_size < RDNA4_RT_DESC_MIN || m->desc_size > RDNA4_RT_DESC_MAX ||
        (m->desc_size % 8u) != 0u) {
        r->reason = RDNA4_RT_BAD_HEADER;
        return r->reason;
    }
    if (m->bytes == 0ull || (m->bytes % static_cast<uint64_t>(m->desc_size)) != 0ull) {
        r->reason = RDNA4_RT_BAD_HEADER;
        return r->reason;
    }
    const uint64_t count = m->bytes / static_cast<uint64_t>(m->desc_size);
    if (count == 0ull || count > static_cast<uint64_t>(RDNA4_RT_DESC_COUNT_MAX)) {
        r->reason = RDNA4_RT_BAD_HEADER;
        return r->reason;
    }

    uint64_t prevEnd = 0ull;
    for (uint64_t i = 0ull; i < count; ++i) {
        const uint8_t *p = m->desc + i * static_cast<uint64_t>(m->desc_size);
        const uint32_t type  = rdna4_rt_ld32(p + RDNA4_RT_OFF_TYPE);
        const uint64_t start = rdna4_rt_ld64(p + RDNA4_RT_OFF_START);
        const uint64_t pages = rdna4_rt_ld64(p + RDNA4_RT_OFF_PAGES);
        r->descs++;
        r->bad_index = static_cast<uint32_t>(i);
        r->bad_type  = type;
        r->bad_start = start;
        r->bad_end   = 0ull;

        if (!rdna4_rt_type_ok(type) ||
            (start & (RDNA4_RT_PAGE - 1ull)) != 0ull ||
            start >= RDNA4_RT_ADDR_MAX) {
            r->reason = RDNA4_RT_BAD_DESC;
            return r->reason;
        }
        if (pages == 0ull) {
            r->empty_descs++;
            continue;
        }
        if (pages > RDNA4_RT_ADDR_MAX / RDNA4_RT_PAGE) {
            r->reason = RDNA4_RT_BAD_DESC;
            return r->reason;
        }
        const uint64_t span = pages * RDNA4_RT_PAGE;
        const uint64_t end  = start + span;
        r->bad_end = end;
        if (end <= start || end > RDNA4_RT_ADDR_MAX) {
            r->reason = RDNA4_RT_BAD_DESC;
            return r->reason;
        }
        if (start < prevEnd) r->unsorted++;
        if (end > prevEnd) prevEnd = end;

        if (rdna4_rt_is_ram(type)) {
            r->ram_descs++;
            r->ram_bytes += span;
            if (start < RDNA4_RT_DMA_CEILING) {
                const uint64_t clampedEnd = (end > RDNA4_RT_DMA_CEILING) ? RDNA4_RT_DMA_CEILING : end;
                if (clampedEnd > r->derived) r->derived = clampedEnd;
                rdna4_rt_top_push(r, start, clampedEnd, type);
                rdna4_rt_range_add(r, start, clampedEnd);
            }
        } else if (rdna4_rt_is_device(type)) {
            r->dev_descs++;
        }
    }

    r->bad_index = 0u;
    r->bad_type  = 0u;
    r->bad_start = 0ull;
    r->bad_end   = 0ull;

    if (r->ram_descs == 0u || r->derived == 0ull) {
        r->reason = RDNA4_RT_NO_RAM;
        return r->reason;
    }

    if (m->phys_mem != 0ull) {
        if (r->ram_bytes < m->phys_mem - (m->phys_mem / 8ull) ||
            r->ram_bytes > m->phys_mem + (m->phys_mem / 64ull)) {
            r->reason = RDNA4_RT_TOTAL_MISMATCH;
            return r->reason;
        }
    } else if (r->ram_descs < 4u || r->ram_bytes < (1ull << 30)) {
        r->reason = RDNA4_RT_TOTAL_MISMATCH;
        return r->reason;
    }

    // Refuse if any EFI MMIO/device aperture (below or above 4 GiB) overlaps an EFI RAM descriptor.
    // Non-overlapping MMIO holes (e.g. <4 GiB PCI hole or Ryzen/Threadripper TOM2 / Mac Pro 7,1
    // >4 GiB holes between DRAM banks) are allowed because per-descriptor DRAM ranges exclude them.
    for (uint64_t i = 0ull; i < count; ++i) {
        const uint8_t *p = m->desc + i * static_cast<uint64_t>(m->desc_size);
        const uint32_t type  = rdna4_rt_ld32(p + RDNA4_RT_OFF_TYPE);
        const uint64_t start = rdna4_rt_ld64(p + RDNA4_RT_OFF_START);
        const uint64_t pages = rdna4_rt_ld64(p + RDNA4_RT_OFF_PAGES);
        if (pages == 0ull || !rdna4_rt_is_device(type)) continue;
        const uint64_t end = start + pages * RDNA4_RT_PAGE;
        if (start >= r->derived) continue;
        bool overlapsRam = false;
        if (r->ram_range_overflow != 0u) {
            overlapsRam = true;
        } else {
            for (uint32_t k = 0u; k < r->ram_range_count; ++k) {
                if (start < r->ram_ranges[k].end && end > r->ram_ranges[k].start) {
                    overlapsRam = true;
                    break;
                }
            }
        }
        if (overlapsRam) {
            r->bad_index = static_cast<uint32_t>(i);
            r->bad_type  = type;
            r->bad_start = start;
            r->bad_end   = end;
            r->reason    = RDNA4_RT_APERTURE;
            return r->reason;
        }
    }

    if (r->derived > RDNA4_RT_DMA_CEILING) {
        r->derived = RDNA4_RT_DMA_CEILING;
    }
    r->reason = RDNA4_RT_OK;
    r->value  = r->derived;
    return r->reason;
}

#endif /* RDNA4_RAMTOP_PURE_H */
