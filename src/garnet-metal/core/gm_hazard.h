/*
 * gm_hazard.h - Per-command-buffer resource hazard tracker.
 *
 * Replaces blind serial compute barriers with generation-counter resource
 * tracking (marks[id] = [read_gen, write_gen]), O(1) barrier generation clear,
 * sub-allocation VkDeviceMemory byte-range overlap detection, MTLHeap aliasing,
 * strict MTLHazardTrackingModeUntracked compliance, and conservative
 * wild_read/wild_write fallback for untracked BDA, argument buffers, and
 * indirect accesses.
 *
 * Default-ON with kill-switch GARNET_HAZARD_TRACK=0 restoring conservative
 * per-dispatch barriers.
 */
#ifndef GARNET_METAL_CORE_GM_HAZARD_H
#define GARNET_METAL_CORE_GM_HAZARD_H

#include "gm_common.h"
#include "gm_memory_pool.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Initial inline hash table capacity (power of 2) — zero heap allocs for typical CBs. */
#define GM_HAZARD_INLINE_RES_CAP    128u
#define GM_HAZARD_INLINE_HEAP_CAP    16u
#define GM_HAZARD_INLINE_RANGE_CAP   64u
#define GM_HAZARD_MAX_ACTIVE_RANGES 512u
#define GM_HAZARD_MAX_INLINE_ACCESS 192u

/* Access descriptor for a single resource bound to a compute dispatch. */
typedef struct {
    uint64_t res_id;          /* Unique non-zero resource identifier (_resUid) */
    uint64_t mem_id;          /* Backing VkDeviceMemory handle (0 if none/dedicated-only) */
    uint64_t mem_offset;      /* Byte offset inside backing VkDeviceMemory */
    uint64_t mem_size;        /* Byte length inside backing VkDeviceMemory (0 = unknown/whole mem if mem_id != 0) */
    uint64_t heap_id;         /* Owning MTLHeap identifier (0 if not heap-backed) */
    uint64_t heap_offset;     /* Byte offset inside owning MTLHeap */
    uint64_t heap_size;       /* Byte length inside owning MTLHeap (0 = whole-heap conservative) */
    uint8_t  hazard_mode;     /* Resource GM_HAZARD_{DEFAULT,UNTRACKED,TRACKED} */
    uint8_t  heap_mode;       /* Owning heap GM_HAZARD_{DEFAULT,UNTRACKED,TRACKED} */
    bool     is_write;        /* True if shader/op may write; false for read-only */
    bool     aliasable;       /* True if makeAliasable was called on a heap resource */
    bool     is_indirect;     /* True if read by DRAW_INDIRECT (indirect dispatch buffer) */
} gm_hazard_access_t;

/* Complete access set for a single compute dispatch. */
typedef struct {
    const gm_hazard_access_t *accesses;
    uint32_t                  count;
    bool                      wild_read;  /* May read arbitrary tracked memory (e.g., BDA/argbuf/indirect) */
    bool                      wild_write; /* May write arbitrary tracked memory (e.g., BDA/argbuf/ICB/no plan) */
    bool                      indirect;   /* True for indirect compute dispatch or compute ICB execution */
} gm_hazard_dispatch_t;

/* Open-addressed per-resource generation marks: marks[res_id] = [read_gen, write_gen, indirect_write_gen]. */
typedef struct {
    uint64_t res_id;
    uint64_t read_gen;
    uint64_t write_gen;
    uint64_t indirect_write_gen; /* Independent epoch for DRAW_INDIRECT visibility */
} gm_hazard_res_mark_t;

/* Open-addressed per-heap generation marks for MTLHeap aliasing. */
typedef struct {
    uint64_t heap_id;
    uint64_t any_read_gen;            /* Any tracked read on this heap in gen */
    uint64_t any_write_gen;           /* Any tracked write on this heap in gen */
    uint64_t wild_read_gen;           /* Aliasable or whole-heap read on this heap in gen */
    uint64_t wild_write_gen;          /* Aliasable or whole-heap write on this heap in gen */
    uint64_t indirect_any_write_gen;  /* Any tracked write on this heap in indirect_gen */
    uint64_t indirect_wild_write_gen; /* Aliasable or whole-heap write on this heap in indirect_gen */
} gm_hazard_heap_mark_t;

/* Active byte-range record within the current generation (cleared in O(1) on barrier). */
typedef struct {
    uint64_t owner_id;        /* mem_id (for VkDeviceMemory ranges) or heap_id (for heap ranges) */
    uint64_t offset;
    uint64_t size;            /* 0 means full owner_id range [0, UINT64_MAX] */
    bool     is_write;
} gm_hazard_range_t;

typedef struct {
    uint64_t               gen;              /* Monotonic barrier generation for COMPUTE_SHADER (starts at 1) */
    uint64_t               indirect_gen;     /* Independent barrier epoch covering DRAW_INDIRECT (starts at 1) */
    bool                   enabled;          /* Default true; false when GARNET_HAZARD_TRACK=0 */
    bool                   indirect_saturated; /* Forced barrier on next indirect dispatch (overflow/wild_write/non-compute write) */

    /* Current-generation summary flags (cleared in O(1) by advancing gen / indirect_gen). */
    uint64_t               any_dispatch_gen;          /* Last gen that recorded any dispatch */
    uint64_t               indirect_any_dispatch_gen; /* Last indirect_gen that recorded any dispatch */
    uint64_t               any_read_gen;              /* Last gen with any tracked resource read */
    uint64_t               any_write_gen;             /* Last gen with any tracked resource write */
    uint64_t               indirect_any_write_gen;    /* Last indirect_gen with any tracked resource write */
    uint64_t               wild_read_gen;             /* Last gen with a wild_read dispatch */
    uint64_t               wild_write_gen;            /* Last gen with a wild_write dispatch */

    /* Resource mark table (inline fast storage + optional heap growth). */
    gm_hazard_res_mark_t  *res_table;
    uint32_t               res_cap;
    uint32_t               res_live;          /* Live entries in gen or indirect_gen */
    uint32_t               indirect_res_live; /* Entries with indirect_write_gen == indirect_gen */
    gm_hazard_res_mark_t   res_inline[GM_HAZARD_INLINE_RES_CAP];

    /* Heap mark table (inline fast storage + optional heap growth). */
    gm_hazard_heap_mark_t *heap_table;
    uint32_t               heap_cap;
    uint32_t               heap_live;
    uint32_t               indirect_heap_live;
    gm_hazard_heap_mark_t  heap_inline[GM_HAZARD_INLINE_HEAP_CAP];

    /* Active sub-allocation VkDeviceMemory ranges in current gen (O(1) clear: count = 0). */
    gm_hazard_range_t     *mem_ranges;
    uint32_t               mem_range_count;
    uint32_t               mem_range_cap;
    gm_hazard_range_t      mem_ranges_inline[GM_HAZARD_INLINE_RANGE_CAP];

    /* Active non-aliasable MTLHeap placement ranges in current gen (O(1) clear: count = 0). */
    gm_hazard_range_t     *heap_ranges;
    uint32_t               heap_range_count;
    uint32_t               heap_range_cap;
    gm_hazard_range_t      heap_ranges_inline[GM_HAZARD_INLINE_RANGE_CAP];

    /* Active write-only VkDeviceMemory ranges in current indirect_gen (O(1) clear on indirect/full barrier). */
    gm_hazard_range_t     *indirect_mem_ranges;
    uint32_t               indirect_mem_range_count;
    uint32_t               indirect_mem_range_cap;
    gm_hazard_range_t      indirect_mem_ranges_inline[GM_HAZARD_INLINE_RANGE_CAP];

    /* Active write-only non-aliasable MTLHeap ranges in current indirect_gen. */
    gm_hazard_range_t     *indirect_heap_ranges;
    uint32_t               indirect_heap_range_count;
    uint32_t               indirect_heap_range_cap;
    gm_hazard_range_t      indirect_heap_ranges_inline[GM_HAZARD_INLINE_RANGE_CAP];

    /* Telemetry counters. */
    uint64_t               dispatches_checked;
    uint64_t               barriers_emitted;
    uint64_t               barriers_elided;
    uint64_t               wild_barriers;
} gm_hazard_tracker_t;

/* Parse GARNET_HAZARD_TRACK env string: default true, "0" disables (restores conservative barriers). */
bool gm_hazard_env_enabled(const char *env_val);

/* Resolve effective Metal hazard tracking semantics for a resource. */
bool gm_hazard_is_tracked(uint8_t res_mode, bool has_heap, uint8_t heap_mode);

/* Half-open interval overlap check with overflow saturation. size==0 means full [0, UINT64_MAX]. */
bool gm_hazard_ranges_overlap(uint64_t off_a, uint64_t size_a, uint64_t off_b, uint64_t size_b);

/* Lifecycle. */
void gm_hazard_init(gm_hazard_tracker_t *t, bool enabled);
void gm_hazard_destroy(gm_hazard_tracker_t *t);

/* O(1) generation advance on barrier. Direct barriers (covers_indirect == false) advance
 * gen only, preserving indirect_gen write hazards and indirect_saturated. Global indirect
 * and full barriers (covers_indirect == true) advance both epochs and clear saturation. */
void gm_hazard_on_barrier(gm_hazard_tracker_t *t, bool covers_indirect);

/* Force the next indirect dispatch to emit a barrier until a global indirect/full barrier runs. */
void gm_hazard_mark_indirect_saturated(gm_hazard_tracker_t *t);

/* Pure query: returns true if the dispatch conflicts with recorded accesses in the current gen. */
GM_HOT bool gm_hazard_needs_barrier(const gm_hazard_tracker_t *t, const gm_hazard_dispatch_t *d);

/* Record all tracked accesses of a dispatch into the current generation. */
GM_HOT void gm_hazard_record_dispatch(gm_hazard_tracker_t *t, const gm_hazard_dispatch_t *d);

/* Convenience combined step: checks hazard, advances generation if needed, records dispatch. */
GM_HOT bool gm_hazard_evaluate_and_record(gm_hazard_tracker_t *t, const gm_hazard_dispatch_t *d);

#ifdef __cplusplus
}
#endif

#endif /* GARNET_METAL_CORE_GM_HAZARD_H */
