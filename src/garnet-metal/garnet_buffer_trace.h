#ifndef GARNET_BUFFER_TRACE_H
#define GARNET_BUFFER_TRACE_H

#include <ctype.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    RDNA4_BT_RING_CAP = 512,
    RDNA4_BT_MAX_FRAMES = 6,
};

typedef enum {
    RDNA4_BT_NONE = 0,
    RDNA4_BT_ALLOC = 1,
    RDNA4_BT_ALLOC_HEAP = 2,
    RDNA4_BT_ALLOC_NOCOPY = 3,
    RDNA4_BT_ALIASABLE = 4,
    RDNA4_BT_DEALLOC = 5,
} rdna4_bt_kind_t;

typedef struct {
    uint64_t seq;
    uint64_t gen;
    uint64_t obj;
    uint64_t heap;
    uint64_t length;
    uint64_t tid;
    uint32_t kind;
    uint32_t nframes;
    uintptr_t frames[RDNA4_BT_MAX_FRAMES];
} rdna4_bt_entry_t;

typedef struct {
    rdna4_bt_entry_t entries[RDNA4_BT_RING_CAP];
    uint64_t next_seq;
} rdna4_bt_ring_t;

static inline const char *rdna4_bt_kind_name(uint32_t kind) {
    switch (kind) {
    case RDNA4_BT_ALLOC: return "ALLOC";
    case RDNA4_BT_ALLOC_HEAP: return "ALLOC_HEAP";
    case RDNA4_BT_ALLOC_NOCOPY: return "ALLOC_NOCOPY";
    case RDNA4_BT_ALIASABLE: return "ALIASABLE";
    case RDNA4_BT_DEALLOC: return "DEALLOC";
    default: return "NONE";
    }
}

/*
 * Check whether `proc_name` matches a comma/newline-separated filter string.
 * Empty or whitespace-only filter matches every process.
 */
static inline int rdna4_bt_proc_matches(const char *filter, const char *proc_name) {
    if (!filter) return 1;
    const char *p = filter;
    while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
    if (!*p) return 1;
    if (!proc_name || !*proc_name) return 0;
    const char *base = strrchr(proc_name, '/');
    const char *name = base ? base + 1 : proc_name;
    size_t nlen = strlen(name);
    if (!nlen) return 0;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',')) p++;
        if (!*p) break;
        const char *start = p;
        while (*p && !isspace((unsigned char)*p) && *p != ',') p++;
        size_t tlen = (size_t)(p - start);
        if ((tlen == 1u && start[0] == '*') ||
            (tlen == nlen && memcmp(start, name, nlen) == 0))
            return 1;
    }
    return 0;
}

static inline void rdna4_bt_ring_init(rdna4_bt_ring_t *ring) {
    if (!ring) return;
    memset(ring, 0, sizeof(*ring));
}

static inline uint64_t rdna4_bt_ring_record(rdna4_bt_ring_t *ring,
                                            rdna4_bt_kind_t kind,
                                            uint64_t obj, uint64_t gen,
                                            uint64_t heap, uint64_t length,
                                            uint64_t tid,
                                            const uintptr_t *frames, uint32_t nframes) {
    if (!ring) return 0;
    uint64_t seq = ++ring->next_seq;
    rdna4_bt_entry_t *slot = &ring->entries[(seq - 1u) % RDNA4_BT_RING_CAP];
    memset(slot, 0, sizeof(*slot));
    slot->seq = seq;
    slot->gen = gen;
    slot->obj = obj;
    slot->heap = heap;
    slot->length = length;
    slot->tid = tid;
    slot->kind = (uint32_t)kind;
    if (frames && nframes) {
        uint32_t n = nframes > RDNA4_BT_MAX_FRAMES ? RDNA4_BT_MAX_FRAMES : nframes;
        slot->nframes = n;
        memcpy(slot->frames, frames, (size_t)n * sizeof(*frames));
    }
    return seq;
}

/*
 * Copy up to `max_out` matching events for `obj` (newest first).
 * Returns the number of entries written to `out`.
 */
static inline uint32_t rdna4_bt_ring_find_obj(const rdna4_bt_ring_t *ring,
                                              uint64_t obj,
                                              rdna4_bt_entry_t *out,
                                              uint32_t max_out) {
    if (!ring || !obj || !out || !max_out || !ring->next_seq) return 0;
    uint64_t stored = ring->next_seq < RDNA4_BT_RING_CAP ? ring->next_seq : RDNA4_BT_RING_CAP;
    uint32_t found = 0;
    for (uint64_t step = 0; step < stored && found < max_out; ++step) {
        uint64_t seq = ring->next_seq - step;
        const rdna4_bt_entry_t *slot = &ring->entries[(seq - 1u) % RDNA4_BT_RING_CAP];
        if (slot->seq == seq && slot->obj == obj)
            out[found++] = *slot;
    }
    return found;
}

static inline size_t rdna4_bt_format_entry(const rdna4_bt_entry_t *entry, char *buf, size_t cap) {
    if (!entry || !buf || !cap) return 0;
    int n = snprintf(buf, cap,
                     "buftrace seq=%llu event=%s obj=0x%llx gen=%llu len=%llu heap=0x%llx tid=0x%llx pc=",
                     (unsigned long long)entry->seq,
                     rdna4_bt_kind_name(entry->kind),
                     (unsigned long long)entry->obj,
                     (unsigned long long)entry->gen,
                     (unsigned long long)entry->length,
                     (unsigned long long)entry->heap,
                     (unsigned long long)entry->tid);
    if (n < 0) { buf[0] = '\0'; return 0; }
    size_t used = (size_t)n < cap ? (size_t)n : cap - 1u;
    for (uint32_t i = 0; i < entry->nframes && used + 1u < cap; ++i) {
        int m = snprintf(buf + used, cap - used, "%s0x%llx",
                         i ? "," : "", (unsigned long long)entry->frames[i]);
        if (m < 0) break;
        used += (size_t)m < cap - used ? (size_t)m : cap - used - 1u;
    }
    return used;
}

static inline int rdna4_bt_should_enable(const char *env_val, const char *env_proc,
                                         const char *flag_file_path, const char *proc_name) {
    if (env_val && env_val[0] && strcmp(env_val, "0") != 0)
        return rdna4_bt_proc_matches(env_proc, proc_name);
    if (!flag_file_path) return 0;
    FILE *f = fopen(flag_file_path, "r");
    if (!f) return 0;
    char line[256] = {0};
    (void)fgets(line, sizeof(line), f);
    fclose(f);
    if (env_proc && env_proc[0]) return rdna4_bt_proc_matches(env_proc, proc_name);
    return rdna4_bt_proc_matches(line, proc_name);
}

#endif
